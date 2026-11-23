// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "llvm/codegen.h"

#include "aot/version.h"
#include "common/defines.h"
#include "common/filesystem.h"
#include "common/hash.h"
#include "data.h"
#include "experimental/scope.hpp"
#include "llvm.h"

#include <lld/Common/Driver.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Process.h>

#include <charconv>
#include <fstream>
#include <mutex>
#include <random>
#include <sstream>

#if LLVM_VERSION_MAJOR < 14
#else
#include <lld/Common/CommonLinkerContext.h>
#endif
#if LLVM_VERSION_MAJOR < 17
#else
#if WASMEDGE_OS_MACOS
LLD_HAS_DRIVER(macho)
#elif WASMEDGE_OS_LINUX
LLD_HAS_DRIVER(elf)
#elif WASMEDGE_OS_WINDOWS
LLD_HAS_DRIVER(coff)
#endif
#endif

#if WASMEDGE_OS_MACOS
#include <cerrno>
#include <crt_externs.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#include <llvm/Object/MachO.h>
#include <llvm/Support/MemoryBuffer.h>
#endif
#if WASMEDGE_OS_WINDOWS
#include <llvm/Object/COFF.h>
#endif

#if WASMEDGE_OS_LINUX
#define SYMBOL(X) X
#elif WASMEDGE_OS_MACOS
#define SYMBOL(X) "_" X
#elif WASMEDGE_OS_WINDOWS
#define SYMBOL(X) X
#endif

namespace LLVM = WasmEdge::LLVM;
using namespace std::literals;

namespace {

using namespace WasmEdge;

#if WASMEDGE_OS_MACOS
// Get current OS version
std::string getOSVersion() noexcept {
  struct utsname Info;
  if (::uname(&Info)) {
    // default os version
    return "13.0.0"s;
  }
  std::string_view Release = Info.release;
  auto GetNum = [](std::string_view &String) noexcept {
    uint64_t Result = 0;
    while (!String.empty() && std::isdigit(String[0])) {
      Result = Result * 10 + (String[0] - '0');
      String = String.substr(1);
    }
    return Result;
  };
  auto SkipDot = [](std::string_view &String) noexcept {
    if (!String.empty() && String[0] == '.')
      String = String.substr(1);
  };
  uint64_t Major = GetNum(Release);
  SkipDot(Release);
  uint64_t Minor = GetNum(Release);
  SkipDot(Release);
  uint64_t Micro = GetNum(Release);

  if (Major == 0) {
    Major = 8;
  }
  if (Major <= 19) {
    Micro = 0;
    Minor = Major - 4;
    Major = 10;
  } else {
    Micro = 0;
    Minor = 0;
    Major = 11 + Major - 20;
  }

  return fmt::format("{}.{}.{}"sv, Major, Minor, Micro);
}
// Get current SDK version
std::string getSDKVersion() noexcept {
  // TODO: parse SDKSettings.json to get real version
  return "12.1"s;
}
// Get current SDK version in pair
std::pair<uint32_t, uint32_t> getSDKVersionPair() noexcept {
  // TODO: parse SDKSettings.json to get real version
  return {UINT32_C(12), UINT32_C(1)};
}
#endif

Expect<void> WriteByte(std::ostream &OS, uint8_t Data) noexcept {
  OS.put(static_cast<char>(Data));
  return {};
}

Expect<void> WriteU32(std::ostream &OS, uint32_t Data) noexcept {
  do {
    uint8_t Byte = static_cast<uint8_t>(Data & UINT32_C(0x7f));
    Data >>= 7;
    if (Data > UINT32_C(0)) {
      Byte |= UINT8_C(0x80);
    }
    WriteByte(OS, Byte);
  } while (Data > UINT32_C(0));
  return {};
}

Expect<void> WriteU64(std::ostream &OS, uint64_t Data) noexcept {
  do {
    uint8_t Byte = static_cast<uint8_t>(Data & UINT64_C(0x7f));
    Data >>= 7;
    if (Data > UINT64_C(0)) {
      Byte |= UINT8_C(0x80);
    }
    WriteByte(OS, Byte);
  } while (Data > UINT64_C(0));
  return {};
}

Expect<void> WriteName(std::ostream &OS, std::string_view Data) noexcept {
  WriteU32(OS, static_cast<uint32_t>(Data.size()));
  for (const auto C : Data) {
    WriteByte(OS, static_cast<uint8_t>(C));
  }
  return {};
}

inline constexpr bool startsWith(std::string_view Value,
                                 std::string_view Prefix) noexcept {
  return Value.size() >= Prefix.size() &&
         Value.substr(0, Prefix.size()) == Prefix;
}

std::filesystem::path uniquePath(const std::filesystem::path Model) noexcept {
  using size_type = std::filesystem::path::string_type::size_type;
  using value_type = std::filesystem::path::value_type;
  static const auto Hex = "0123456789abcdef"sv;
  std::uniform_int_distribution<size_type> Distribution(0, Hex.size() - 1);
  auto String = Model.native();
  for (size_type N = String.size(), I = 0; I < N; ++I) {
    if (String[I] == static_cast<value_type>('%')) {
      String[I] = static_cast<value_type>(Hex[Distribution(Hash::RandEngine)]);
    }
  }
  return String;
}

/// Creates an empty file at a unique path from Base and a suffix, so no
/// other build can take the path. Only the `%` characters of the suffix
/// become random digits, so a `%` in Base stays.
std::filesystem::path reserveTemp(const std::filesystem::path &Base,
                                  std::string_view Suffix) noexcept {
  for (uint32_t Attempt = 0; Attempt < 128; ++Attempt) {
    auto Result = Base;
    Result += uniquePath(std::filesystem::u8path(Suffix));
    int FD = -1;
    const auto Error = llvm::sys::fs::openFileForWrite(
        u8string(Result), FD, llvm::sys::fs::CD_CreateNew);
    if (!Error) {
      llvm::sys::Process::SafelyCloseFileDescriptor(FD);
      return Result;
    }
    if (Error != std::errc::file_exists) {
      return {};
    }
  }
  return {};
}

bool hasDebugInfo(const LLVM::Module &M) noexcept {
  constexpr auto Name = "llvm.dbg.cu"sv;
  return LLVMGetNamedMetadata(M.unwrap(), Name.data(), Name.size()) != nullptr;
}

#if WASMEDGE_OS_MACOS
/// The object file that the debug map of a library names, with the
/// modification time that the linker recorded for it.
struct DebugObject {
  std::filesystem::path Path;
  uint32_t ModTime = 0;
};

/// Reads the debug object of a library that this compiler built. A library
/// without the version and intrinsics symbols of WasmEdge gives no object.
DebugObject debugObjectOf(const std::filesystem::path &Library) {
  auto Buffer = llvm::MemoryBuffer::getFile(u8string(Library));
  if (!Buffer) {
    return {};
  }
  auto Binary = llvm::object::createBinary((*Buffer)->getMemBufferRef());
  if (!Binary) {
    llvm::consumeError(Binary.takeError());
    return {};
  }
  const auto *MachO =
      llvm::dyn_cast<llvm::object::MachOObjectFile>(Binary->get());
  if (!MachO) {
    return {};
  }
  DebugObject Found;
  bool HasVersion = false;
  bool HasIntrinsics = false;
  for (const auto &Symbol : MachO->symbols()) {
    const auto Ref = Symbol.getRawDataRefImpl();
    uint8_t Type = 0;
    uint64_t Value = 0;
    if (MachO->is64Bit()) {
      const auto Entry = MachO->getSymbol64TableEntry(Ref);
      Type = Entry.n_type;
      Value = Entry.n_value;
    } else {
      const auto Entry = MachO->getSymbolTableEntry(Ref);
      Type = Entry.n_type;
      Value = Entry.n_value;
    }
    const bool Stab = (Type & llvm::MachO::N_STAB) != 0;
    if (Stab ? Type != llvm::MachO::N_OSO || !Found.Path.empty()
             : (Type & llvm::MachO::N_TYPE) != llvm::MachO::N_SECT) {
      continue;
    }
    auto Name = Symbol.getName();
    if (!Name) {
      llvm::consumeError(Name.takeError());
      return {};
    }
    if (Stab) {
      Found.Path = std::filesystem::u8path(Name->str());
      Found.ModTime = static_cast<uint32_t>(Value);
    } else if (*Name == SYMBOL("version")) {
      HasVersion = true;
    } else if (*Name == SYMBOL("intrinsics")) {
      HasIntrinsics = true;
    }
    if (!Found.Path.empty() && HasVersion && HasIntrinsics) {
      break;
    }
  }
  if (!HasVersion || !HasIntrinsics) {
    return {};
  }
  return Found;
}

bool isDebugObjectOf(const std::filesystem::path &Object,
                     const std::filesystem::path &Library) noexcept {
  if (Object.parent_path() != Library.parent_path()) {
    return false;
  }
  const auto Prefix = u8string(Library.stem()) + ".";
  const auto Name = u8string(Object.filename());
  if (Name.size() != Prefix.size() + "%%%%%%%%%%.o"sv.size() ||
      !startsWith(Name, Prefix) ||
      Name.compare(Name.size() - 2, 2, ".o") != 0) {
    return false;
  }
  const auto Random = std::string_view(Name).substr(Prefix.size(), 10);
  return Random.find_first_not_of("0123456789abcdef"sv) ==
         std::string_view::npos;
}

/// Deletes the debug object of a replaced library only when this compiler
/// owns it: the replaced library is a WasmEdge library, the object has the
/// name that this compiler gives, and the object is unchanged since the
/// link.
void removeReplacedObject(const DebugObject &Replaced,
                          const std::filesystem::path &Library,
                          const std::filesystem::path &Keep) noexcept {
  if (Replaced.Path.empty() || Replaced.Path == Keep || Replaced.ModTime == 0 ||
      !isDebugObjectOf(Replaced.Path, Library)) {
    return;
  }
  struct stat Status;
  if (::stat(u8string(Replaced.Path).c_str(), &Status) != 0 ||
      static_cast<uint32_t>(Status.st_mtime) != Replaced.ModTime) {
    return;
  }
  std::error_code Error;
  std::filesystem::remove(Replaced.Path, Error);
}

/// Signs Library with an ad hoc signature. The signature replaces one that
/// the linker wrote, because ld64.lld signs arm64 output by default. A
/// failure is logged, and the library keeps the signature of the linker, if
/// any. The child process starts with posix_spawn, so nothing runs in it
/// between fork and exec.
void signLibrary(const std::filesystem::path &Library) noexcept {
  std::string Program = "codesign";
  std::string Force = "--force";
  std::string Identity = "-s";
  std::string AdHoc = "-";
  std::string Path = u8string(Library);
  char *const Argv[] = {Program.data(), Force.data(), Identity.data(),
                        AdHoc.data(),   Path.data(),  nullptr};
  pid_t PID = 0;
  if (const int Error = ::posix_spawn(&PID, "/usr/bin/codesign", nullptr,
                                      nullptr, Argv, *_NSGetEnviron());
      Error != 0) {
    spdlog::error("codesign error on posix_spawn:{}"sv, std::strerror(Error));
    return;
  }
  int ChildStat = 0;
  pid_t Waited = 0;
  do {
    Waited = ::waitpid(PID, &ChildStat, 0);
  } while (Waited == -1 && errno == EINTR);
  if (Waited == -1) {
    spdlog::error("codesign error on waitpid:{}"sv, std::strerror(errno));
    return;
  }
  if (!WIFEXITED(ChildStat)) {
    spdlog::error("codesign did not exit normally"sv);
    return;
  }
  if (const int Status = WEXITSTATUS(ChildStat); Status != 0) {
    spdlog::error("codesign exited with status {}"sv, Status);
    return;
  }
}

#endif

/// Links OSVec into a native library at OutputPath. An Intermediate library
/// is new, so it replaces no earlier build.
Expect<void> outputNativeLibrary(const std::filesystem::path &OutputPath,
                                 const LLVM::MemoryBuffer &OSVec,
                                 bool DebugInfo,
                                 bool Intermediate = false) noexcept {
  spdlog::info("output start"sv);
  std::filesystem::path ObjectName;
  std::filesystem::path LinkPath(OutputPath);
  const bool KeepObject = WASMEDGE_OS_MACOS && DebugInfo;
  bool Committed = false;
  cxx20::scope_exit Cleanup([&]() noexcept {
    std::error_code Error;
    if (!ObjectName.empty() && (!Committed || !KeepObject)) {
      std::filesystem::remove(ObjectName, Error);
    }
    if (!Committed && LinkPath != OutputPath) {
      std::filesystem::remove(LinkPath, Error);
    }
  });
#if WASMEDGE_OS_MACOS
  // The library is linked and signed at a temporary path, and replaces the
  // output only when both steps succeed.
  std::filesystem::path Absolute;
  {
    std::error_code Error;
    Absolute = std::filesystem::absolute(OutputPath, Error);
  }
  if (!Absolute.empty()) {
    LinkPath =
        reserveTemp(Absolute.parent_path() / "wasmedge", ".%%%%%%%%%%.tmp"sv);
    if (KeepObject && !LinkPath.empty()) {
      ObjectName =
          reserveTemp(std::filesystem::path(Absolute).replace_extension(),
                      ".%%%%%%%%%%.o"sv);
    }
  }
  if (Absolute.empty() || LinkPath.empty() ||
      (KeepObject && ObjectName.empty())) {
    spdlog::error("so file creation failed:{}"sv, u8string(OutputPath));
    return Unexpect(ErrCode::Value::IllegalPath);
  }
#endif
  if (ObjectName.empty()) {
    ObjectName =
        reserveTemp(std::filesystem::path(OutputPath).replace_extension(),
#if WASMEDGE_OS_WINDOWS
                    ".%%%%%%%%%%.obj"sv
#else
                    ".%%%%%%%%%%.o"sv
#endif
        );
    if (ObjectName.empty()) {
      spdlog::error("so file creation failed:{}"sv, u8string(OutputPath));
      return Unexpect(ErrCode::Value::IllegalPath);
    }
  }
  {
    std::ofstream OS(ObjectName, std::ios_base::binary);
    OS.write(OSVec.data(), static_cast<std::streamsize>(OSVec.size()));
    OS.close();
    if (!OS) {
      spdlog::error("object file write failed:{}"sv, u8string(ObjectName));
      return Unexpect(ErrCode::Value::IllegalPath);
    }
  }

  // link
  // Serialize LLD invocations: CommonLinkerContext is a global singleton, so
  // concurrent link() calls from multiple threads would corrupt it.
  static std::mutex LldMutex;
  std::unique_lock<std::mutex> Lock(LldMutex);
  bool LinkResult = false;
#if WASMEDGE_OS_MACOS
  const auto OSVersion = getOSVersion();
  const auto SDKVersion = getSDKVersion();
#if LLVM_VERSION_MAJOR < 14
  LinkResult = lld::mach_o::link(
#else
  // LLVM 14 replaces the older mach_o lld implementation with the new one.
  // So we need to change the namespace after LLVM 14.x was released.
  // Reference: https://reviews.llvm.org/D114842
  LinkResult = lld::macho::link(
#endif
      std::initializer_list<const char *>{
          "lld", "-arch",
#if defined(__x86_64__)
          "x86_64",
#elif defined(__aarch64__)
          "arm64",
#else
#error Unsupported architecture on the MacOS!
#endif
#if LLVM_VERSION_MAJOR < 14
          "-sdk_version", SDKVersion.c_str(),
#else
          // LLVM 14 replaces the older mach_o lld implementation with the new
          // one. And it require -arch and -platform_version to always be
          // specified. Reference: https://reviews.llvm.org/D97799
          "-platform_version", "macos", OSVersion.c_str(), SDKVersion.c_str(),
#endif
          "-dylib", "-demangle", "-macosx_version_min", OSVersion.c_str(),
          "-syslibroot", "/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk",
          u8string(ObjectName).c_str(), "-install_name",
          u8string(OutputPath).c_str(), "-o", u8string(LinkPath).c_str()},
#elif WASMEDGE_OS_LINUX
  LinkResult = lld::elf::link(
      std::initializer_list<const char *>{"ld.lld", "--eh-frame-hdr",
                                          "--shared", "--gc-sections",
                                          "--discard-all", ObjectName.c_str(),
                                          "-o", u8string(OutputPath).c_str()},
#elif WASMEDGE_OS_WINDOWS
  LinkResult = lld::coff::link(
      std::initializer_list<const char *>{
          "lld-link", "-dll", "-base:0", "-nologo",
          DebugInfo ? "-debug:dwarf" : "-nologo", u8string(ObjectName).c_str(),
          ("-out:" + u8string(OutputPath)).c_str()},
#endif

#if LLVM_VERSION_MAJOR < 10
      false, llvm::errs()
#elif LLVM_VERSION_MAJOR < 14
      false, llvm::outs(), llvm::errs()
#else
      llvm::outs(), llvm::errs(), false, false
#endif
  );

#if LLVM_VERSION_MAJOR < 14
#else
  lld::CommonLinkerContext::destroy();
#endif
  Lock.unlock();

  if (!LinkResult) {
    spdlog::error("link error"sv);
    return Unexpect(ErrCode::Value::IllegalPath);
  }

#if WASMEDGE_OS_MACOS
  signLibrary(LinkPath);
  {
    static std::mutex ReplaceMutex;
    std::lock_guard<std::mutex> ReplaceLock(ReplaceMutex);
    const auto Replaced =
        Intermediate ? DebugObject{} : debugObjectOf(Absolute);
    std::error_code Error;
    std::filesystem::rename(LinkPath, OutputPath, Error);
    if (Error) {
      spdlog::error("so file creation failed:{}"sv, u8string(OutputPath));
      return Unexpect(ErrCode::Value::IllegalPath);
    }
    Committed = true;
    removeReplacedObject(Replaced, Absolute, ObjectName);
  }
#else
  static_cast<void>(Intermediate);
  Committed = true;
#endif
#if WASMEDGE_OS_WINDOWS
  {
    std::error_code Error;
    std::filesystem::path LibPath(OutputPath);
    LibPath.replace_extension(".lib"sv);
    std::filesystem::remove(LibPath, Error);
  }
#endif

  spdlog::info("codegen done"sv);
  return {};
}

Expect<void> outputWasmLibrary(LLVM::Context LLContext,
                               const std::filesystem::path &OutputPath,
                               Span<const Byte> Data,
                               const LLVM::MemoryBuffer &OSVec) noexcept {
  const auto SharedObjectName =
      reserveTemp(std::filesystem::path(OutputPath).replace_extension(),
                  ".%%%%%%%%%%" WASMEDGE_LIB_EXTENSION ""sv);
  if (SharedObjectName.empty()) {
    spdlog::error("so file creation failed:{}"sv, u8string(OutputPath));
    return Unexpect(ErrCode::Value::IllegalPath);
  }
  cxx20::scope_exit RemoveIntermediate([&SharedObjectName]() noexcept {
    std::error_code Error;
    std::filesystem::remove(SharedObjectName, Error);
  });

  EXPECTED_TRY(outputNativeLibrary(SharedObjectName, OSVec, false, true));

  LLVM::MemoryBuffer SOFile;
  if (auto [Res, ErrorMessage] =
          LLVM::MemoryBuffer::getFile(u8string(SharedObjectName).c_str());
      unlikely(ErrorMessage)) {
    spdlog::error("object file open error:{}"sv, ErrorMessage.string_view());
    return Unexpect(ErrCode::Value::IllegalPath);
  } else {
    SOFile = std::move(Res);
  }

  LLVM::Binary ObjFile;
  if (auto [Res, ErrorMessage] = LLVM::Binary::create(SOFile, LLContext);
      unlikely(ErrorMessage)) {
    spdlog::error("object file parse error:{}"sv, ErrorMessage.string_view());
    return Unexpect(ErrCode::Value::IllegalPath);
  } else {
    ObjFile = std::move(Res);
  }

  std::string OSCustomSecVec;
  {
    std::ostringstream OS;
    WriteName(OS, "wasmedge"sv);
    WriteU32(OS, AOT::kBinaryVersion);

#if WASMEDGE_OS_LINUX
    WriteByte(OS, UINT8_C(1));
#elif WASMEDGE_OS_MACOS
    WriteByte(OS, UINT8_C(2));
#elif WASMEDGE_OS_WINDOWS
    WriteByte(OS, UINT8_C(3));
#else
#error Unsupported operating system!
#endif

#if defined(__x86_64__)
    WriteByte(OS, UINT8_C(1));
#elif defined(__aarch64__)
    WriteByte(OS, UINT8_C(2));
#elif defined(__riscv) && __riscv_xlen == 64
    WriteByte(OS, UINT8_C(3));
#elif defined(__arm__) && __ARM_ARCH == 7
    WriteByte(OS, UINT8_C(4));
#elif defined(__s390x__)
    WriteByte(OS, UINT8_C(5));
#else
#error Unsupported hardware architecture!
#endif

    std::vector<std::pair<std::string, uint64_t>> SymbolTable;
#if !WASMEDGE_OS_WINDOWS
    for (auto Symbol = ObjFile.symbols();
         Symbol && !ObjFile.isSymbolEnd(Symbol); Symbol.next()) {
      SymbolTable.emplace_back(Symbol.getName(), Symbol.getAddress());
    }
#else
    for (auto &Symbol :
         llvm::object::unwrap<llvm::object::COFFObjectFile>(ObjFile.unwrap())
             ->export_directories()) {
      llvm::StringRef Name;
      if (auto Error = Symbol.getSymbolName(Name); unlikely(!!Error)) {
        continue;
      } else if (Name.empty()) {
        continue;
      }
      uint32_t Offset = 0;
      if (auto Error = Symbol.getExportRVA(Offset); unlikely(!!Error)) {
        continue;
      }
      SymbolTable.emplace_back(Name.str(), Offset);
    }
#endif
    uint64_t VersionAddress = 0, IntrinsicsAddress = 0;
    std::vector<uint64_t> Types;
    std::vector<uint64_t> Codes;
    uint64_t CodesMin = std::numeric_limits<uint64_t>::max();
    for (const auto &[Name, Address] : SymbolTable) {
      if (Name == SYMBOL("version"sv)) {
        VersionAddress = Address;
      } else if (Name == SYMBOL("intrinsics"sv)) {
        IntrinsicsAddress = Address;
      } else if (startsWith(Name, SYMBOL("t"sv))) {
        uint64_t Index = 0;
        std::from_chars(Name.data() + SYMBOL("t"sv).size(),
                        Name.data() + Name.size(), Index);
        if (Types.size() < Index + 1) {
          Types.resize(Index + 1);
        }
        Types[Index] = Address;
      } else if (startsWith(Name, SYMBOL("f"sv))) {
        uint64_t Index = 0;
        std::from_chars(Name.data() + SYMBOL("f"sv).size(),
                        Name.data() + Name.size(), Index);
        if (Codes.size() < Index + 1) {
          Codes.resize(Index + 1);
        }
        CodesMin = std::min(CodesMin, Index);
        Codes[Index] = Address;
      }
    }
    if (CodesMin != std::numeric_limits<uint64_t>::max()) {
      Codes.erase(Codes.begin(),
                  Codes.begin() + static_cast<int64_t>(CodesMin));
    }
    WriteU64(OS, VersionAddress);
    WriteU64(OS, IntrinsicsAddress);
    WriteU64(OS, Types.size());
    for (const uint64_t TypeAddress : Types) {
      WriteU64(OS, TypeAddress);
    }
    WriteU64(OS, Codes.size());
    for (const uint64_t CodeAddress : Codes) {
      WriteU64(OS, CodeAddress);
    }

    uint32_t SectionCount = 0;
    for (auto Section = ObjFile.sections(); !ObjFile.isSectionEnd(Section);
         Section.next()) {
      if (Section.getSize() == 0) {
        continue;
      }
      if (!Section.isEHFrame() && !Section.isPData() && !Section.isText() &&
          !Section.isData() && !Section.isBSS()) {
        continue;
      }
      ++SectionCount;
    }
    WriteU32(OS, SectionCount);

    for (auto Section = ObjFile.sections(); !ObjFile.isSectionEnd(Section);
         Section.next()) {
      if (Section.getSize() == 0) {
        continue;
      }
      std::vector<char> Content(Section.getSize());
      if (!Section.isVirtual()) {
        if (auto Res = Section.getContents(); unlikely(Res.empty())) {
          assumingUnreachable();
        } else {
          Content.assign(Res.begin(), Res.end());
        }
      }
      if (Section.isEHFrame() || Section.isPData()) {
        WriteByte(OS, UINT8_C(4));
      } else if (Section.isText()) {
        WriteByte(OS, UINT8_C(1));
      } else if (Section.isData()) {
        WriteByte(OS, UINT8_C(2));
      } else if (Section.isBSS()) {
        WriteByte(OS, UINT8_C(3));
      } else {
        continue;
      }

      WriteU64(OS, Section.getAddress());
      WriteU64(OS, Content.size());
      WriteName(OS, std::string_view(Content.data(), Content.size()));
    }
    OSCustomSecVec = OS.str();
  }

  spdlog::info("output start"sv);

  std::ofstream OS(OutputPath, std::ios_base::binary);
  if (!OS) {
    spdlog::error("output failed."sv);
    return Unexpect(ErrCode::Value::IllegalPath);
  }
  OS.write(reinterpret_cast<const char *>(Data.data()),
           static_cast<std::streamsize>(Data.size()));
  // Custom section id
  WriteByte(OS, UINT8_C(0x00));
  WriteName(OS, std::string_view(OSCustomSecVec.data(), OSCustomSecVec.size()));

  spdlog::info("output done"sv);
  return {};
}

} // namespace

namespace WasmEdge::LLVM {

Expect<void> CodeGen::codegen(Span<const Byte> WasmData, Data D,
                              std::filesystem::path OutputPath) noexcept {
  // CompileFromBuffer skips the loader, so reject empty path here.
  if (OutputPath.empty()) {
    spdlog::error("output failed: empty output path"sv);
    return Unexpect(ErrCode::Value::IllegalPath);
  }
  // The output embeds WasmData, so it must be the binary format. For WAT
  // text, the caller passes the result of Loader::compileBinary.
  if (WasmData.size() < 4 || WasmData[0] != 0x00 || WasmData[1] != 0x61 ||
      WasmData[2] != 0x73 || WasmData[3] != 0x6D) {
    spdlog::error("output failed: the input is not a WASM binary"sv);
    return Unexpect(ErrCode::Value::MalformedMagic);
  }

  auto LLContext = D.extract().getLLContext();
  auto &LLModule = D.extract().LLModule;
  auto &TM = D.extract().TM;
  std::filesystem::path LLPath(OutputPath);
  LLPath.replace_extension("ll"sv);

#if WASMEDGE_OS_WINDOWS
  {
    // create dummy dllmain function
    auto FTy = LLVM::Type::getFunctionType(LLContext.getInt32Ty(), {});
    auto F =
        LLModule.addFunction(FTy, LLVMExternalLinkage, "_DllMainCRTStartup");
    F.setVisibility(LLVMProtectedVisibility);
    F.setDSOLocal(true);
    F.addFnAttr(
        LLVM::Attribute::createString(LLContext, "no-stack-arg-probe"sv, {}));
    F.addFnAttr(
        LLVM::Attribute::createEnum(LLContext, LLVM::Core::StrictFP, 0));
    F.addFnAttr(LLVM::Attribute::createEnum(LLContext, LLVM::Core::UWTable,
                                            LLVM::Core::UWTableDefault));
    F.addFnAttr(
        LLVM::Attribute::createEnum(LLContext, LLVM::Core::NoReturn, 0));
    LLVM::Builder Builder(LLContext);
    Builder.positionAtEnd(LLVM::BasicBlock::create(LLContext, F, "entry"));
    Builder.createRet(LLContext.getInt32(1u));

    auto A = LLModule.addAlias(FTy, F, "_fltused");
    A.setLinkage(LLVMExternalLinkage);
    A.setVisibility(LLVMProtectedVisibility);
    A.setDSOLocal(true);
  }
#endif
#if WASMEDGE_OS_MACOS
  {
    const auto [Major, Minor] = getSDKVersionPair();
    LLModule.addFlag(LLVMModuleFlagBehaviorError, "SDK Version"sv,
                     LLVM::Value::getConstVector32(LLContext, {Major, Minor}));
  }
#endif

  if (Conf.getCompilerConfigure().getOutputFormat() !=
      CompilerConfigure::OutputFormat::Wasm) {
    // create wasm.code and wasm.size
    auto Int32Ty = LLContext.getInt32Ty();
    auto Content = LLVM::Value::getConstString(
        LLContext,
        {reinterpret_cast<const char *>(WasmData.data()), WasmData.size()},
        true);
    LLModule.addGlobal(Content.getType(), true, LLVMExternalLinkage, Content,
                       "wasm.code");
    LLModule.addGlobal(Int32Ty, true, LLVMExternalLinkage,
                       LLVM::Value::getConstInt(Int32Ty, WasmData.size()),
                       "wasm.size");
    for (auto Fn = LLModule.getFirstFunction(); Fn; Fn = Fn.getNextFunction()) {
      if (Fn.getLinkage() == LLVMInternalLinkage) {
        Fn.setLinkage(LLVMExternalLinkage);
        Fn.setVisibility(LLVMProtectedVisibility);
        Fn.setDSOLocal(true);
        Fn.setDLLStorageClass(LLVMDLLExportStorageClass);
      }
    }
  } else {
    for (auto Fn = LLModule.getFirstFunction(); Fn; Fn = Fn.getNextFunction()) {
      if (Fn.getLinkage() == LLVMInternalLinkage) {
        Fn.setLinkage(LLVMPrivateLinkage);
        Fn.setDSOLocal(true);
        Fn.setDLLStorageClass(LLVMDefaultStorageClass);
      }
    }
  }

  // set dllexport
  for (auto GV = LLModule.getFirstGlobal(); GV; GV = GV.getNextGlobal()) {
    if (GV.getLinkage() == LLVMExternalLinkage &&
        GV.getVisibility() != LLVMHiddenVisibility) {
      GV.setVisibility(LLVMProtectedVisibility);
      GV.setDSOLocal(true);
      GV.setDLLStorageClass(LLVMDLLExportStorageClass);
    }
  }

  if (Conf.getCompilerConfigure().isDumpIR()) {
    if (auto ErrorMessage = LLModule.printModuleToFile("wasm.ll");
        unlikely(ErrorMessage)) {
      spdlog::error("wasm.ll open error:{}"sv, ErrorMessage.string_view());
      return WasmEdge::Unexpect(WasmEdge::ErrCode::Value::IllegalPath);
    }
  }

  spdlog::info("codegen start"sv);
  // codegen
  {
    if (Conf.getCompilerConfigure().isDumpIR()) {
      if (auto ErrorMessage = LLModule.printModuleToFile("wasm-opt.ll")) {
        // TODO:return error
        spdlog::error("printModuleToFile failed"sv);
        return Unexpect(ErrCode::Value::IllegalPath);
      }
    }

    auto [OSVec, ErrorMessage] =
        TM.emitToMemoryBuffer(LLModule, LLVMObjectFile);
    if (ErrorMessage) {
      // TODO:return error
      spdlog::error("addPassesToEmitFile failed"sv);
      return Unexpect(ErrCode::Value::IllegalPath);
    }

    if (Conf.getCompilerConfigure().getOutputFormat() ==
        CompilerConfigure::OutputFormat::Wasm) {
      EXPECTED_TRY(outputWasmLibrary(LLContext, OutputPath, WasmData, OSVec));
    } else {
      EXPECTED_TRY(
          outputNativeLibrary(OutputPath, OSVec, hasDebugInfo(LLModule)));
    }
  }

  return {};
}

} // namespace WasmEdge::LLVM
