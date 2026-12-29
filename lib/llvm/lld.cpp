// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "lld.h"

#include "aot/version.h"
#include "common/defines.h"
#include "common/filesystem.h"
#include "common/spdlog.h"
#include "linker/output_file.h"
#include "linker/universal_wasm_writer.h"
#include "linker/writer.h"

#include <lld/Common/Driver.h>
#if LLVM_VERSION_MAJOR < 12
#include <lld/Common/ErrorHandler.h>
#endif
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Process.h>

#include <algorithm>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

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
#include <sys/utsname.h>
#endif
#if WASMEDGE_OS_LINUX
#include <llvm/BinaryFormat/ELF.h>
#include <llvm/Object/ELFObjectFile.h>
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

using namespace std::literals;

namespace WasmEdge::LLVM::LLD {

namespace {

static_assert(AOT::kHostOSType != AOT::OSType::Unsupported,
              "Unsupported operating system!");
static_assert(AOT::kHostArchitecture != AOT::Architecture::Unsupported,
              "Unsupported hardware architecture!");

// Size of a section in memory. For a COFF image, LLVM reports only the part
// that has data in the file.
uint64_t getSectionSize([[maybe_unused]] const Binary &ObjFile,
                        const SectionIterator &Section) noexcept {
#if WASMEDGE_OS_WINDOWS
  const auto &Ref = **reinterpret_cast<const llvm::object::section_iterator *>(
      Section.unwrap());
  return llvm::object::unwrap<llvm::object::COFFObjectFile>(ObjFile.unwrap())
      ->getCOFFSection(Ref)
      ->VirtualSize;
#else
  return Section.getSize();
#endif
}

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
    if (!String.empty() && String[0] == '.') {
      String = String.substr(1);
    }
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
#endif

inline constexpr bool startsWith(std::string_view Value,
                                 std::string_view Prefix) noexcept {
  return Value.size() >= Prefix.size() &&
         Value.substr(0, Prefix.size()) == Prefix;
}

Expect<Linker::TempFile> createSibling(const std::filesystem::path &Output,
                                       std::string_view Suffix) noexcept {
  auto Temp = Linker::createUniqueSibling(Output, Suffix);
  if (!Temp) {
    spdlog::error("temporary file creation failed:{}"sv, u8string(Output));
  }
  return Temp;
}

#if WASMEDGE_OS_MACOS
// Create the object that the debug map of a library names. Its name starts
// with the name of the library, cut to fit in the 255 bytes that file systems
// allow.
Expect<Linker::TempFile>
createDebugObject(const std::filesystem::path &Output) noexcept {
  std::error_code Error;
  const auto Absolute = std::filesystem::absolute(Output, Error);
  if (Error) {
    spdlog::error("temporary file creation failed:{}"sv, u8string(Output));
    return Unexpect(ErrCode::Value::IllegalPath);
  }
  constexpr auto Suffix = ".o"sv;
  constexpr size_t RandomSize = 16;
  auto Prefix = u8string(Absolute.stem());
  if (size_t Size = 255 - 1 - RandomSize - Suffix.size();
      Prefix.size() > Size) {
    while (Size > 0 && (static_cast<uint8_t>(Prefix[Size]) & 0xC0U) == 0x80U) {
      --Size;
    }
    Prefix.resize(Size);
  }
  Prefix += '.';
  auto Temp = Linker::createUniqueSibling(Absolute, Suffix, 0666, Prefix);
  if (!Temp) {
    spdlog::error("temporary file creation failed:{}"sv, u8string(Output));
  }
  return Temp;
}
#endif

Expect<Linker::TempFile>
createObject(const std::filesystem::path &Output,
             [[maybe_unused]] bool DebugInfo) noexcept {
#if WASMEDGE_OS_MACOS
  if (DebugInfo) {
    return createDebugObject(Output);
  }
#endif
#if WASMEDGE_OS_WINDOWS
  return createSibling(Output, ".obj"sv);
#else
  return createSibling(Output, ".o"sv);
#endif
}

} // namespace

void prepareModule([[maybe_unused]] Context LLContext,
                   [[maybe_unused]] Module &LLModule) noexcept {
#if WASMEDGE_OS_WINDOWS
  // create dummy dllmain function
  auto FTy = Type::getFunctionType(LLContext.getInt32Ty(), {});
  auto F = LLModule.addFunction(FTy, LLVMExternalLinkage, "_DllMainCRTStartup");
  F.setVisibility(LLVMProtectedVisibility);
  F.setDSOLocal(true);
  F.addFnAttr(Attribute::createString(LLContext, "no-stack-arg-probe"sv, {}));
  F.addFnAttr(Attribute::createEnum(LLContext, Core::StrictFP, 0));
  F.addFnAttr(
      Attribute::createEnum(LLContext, Core::UWTable, Core::UWTableDefault));
  F.addFnAttr(Attribute::createEnum(LLContext, Core::NoReturn, 0));
  Builder Builder(LLContext);
  Builder.positionAtEnd(BasicBlock::create(LLContext, F, "entry"));
  Builder.createRet(LLContext.getInt32(1u));

  auto A = LLModule.addAlias(FTy, F, "_fltused");
  A.setLinkage(LLVMExternalLinkage);
  A.setVisibility(LLVMProtectedVisibility);
  A.setDSOLocal(true);
#endif
}

namespace {

// Write the object, then link it with lld into OutputPath. The caller owns
// both files.
Expect<void> linkLibrary(const std::filesystem::path &OutputPath,
                         const MemoryBuffer &OSVec, Linker::TempGuard &Object,
                         [[maybe_unused]] bool DebugInfo) noexcept {
  {
    Linker::Writer OS(Object.release());
    if (!OS.write(Span<const Byte>(reinterpret_cast<const Byte *>(OSVec.data()),
                                   OSVec.size())) ||
        !OS.close()) {
      spdlog::error("object file write failed:{}"sv,
                    u8string(Object.getPath()));
      return Unexpect(ErrCode::Value::IllegalPath);
    }
  }
  const auto &ObjectName = Object.getPath();

  // link
  // Serialize LLD invocations: CommonLinkerContext is a global singleton, so
  // concurrent link() calls from multiple threads would corrupt it.
  static std::mutex LldMutex;
  std::unique_lock<std::mutex> Lock(LldMutex);
#if LLVM_VERSION_MAJOR < 12
  // LLD before LLVM 12 keeps the error count of the previous link.
  lld::errorHandler().errorCount = 0;
#endif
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
          "-dylib", "-install_name", "@rpath/libwasmedge-aot.dylib",
          "-demangle", "-macosx_version_min", OSVersion.c_str(), "-syslibroot",
          "/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk",
          u8string(ObjectName).c_str(), "-o", u8string(OutputPath).c_str()},
#elif WASMEDGE_OS_LINUX
  LinkResult = lld::elf::link(
      std::initializer_list<const char *>{
          "ld.lld", "--eh-frame-hdr", "--shared",
#if !defined(__arm__) || (defined(__ARM_FP) && __ARM_FP != 0)
          // A pure soft-float library takes its helpers from the process.
          "--no-undefined",
#endif
          "--gc-sections", "--discard-all", ObjectName.c_str(), "-o",
          u8string(OutputPath).c_str()},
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
#if WASMEDGE_OS_WINDOWS
  {
    std::error_code Error;
    std::filesystem::path LibPath(OutputPath);
    LibPath.replace_extension(".lib"sv);
    std::filesystem::remove(LibPath, Error);
  }
#endif
  return {};
}

// Link into a temporary sibling of Output. The guards remove it and the object.
Expect<std::filesystem::path>
linkTemporaryLibrary(const std::filesystem::path &Output,
                     const MemoryBuffer &OSVec, bool DebugInfo,
                     std::optional<Linker::TempGuard> &Object,
                     std::optional<Linker::TempGuard> &Guard) noexcept {
  EXPECTED_TRY(auto ObjectFile, createObject(Output, DebugInfo));
  Object.emplace(std::move(ObjectFile.Path), ObjectFile.File);
  EXPECTED_TRY(auto SharedObjectFile,
               createSibling(Output, WASMEDGE_LIB_EXTENSION ""sv));
  Guard.emplace(std::move(SharedObjectFile.Path), SharedObjectFile.File);
  if (llvm::sys::Process::SafelyCloseFileDescriptor(Guard->release())) {
    spdlog::error("temporary file close failed:{}"sv,
                  u8string(Guard->getPath()));
    return Unexpect(ErrCode::Value::IllegalPath);
  }
  EXPECTED_TRY(linkLibrary(Guard->getPath(), OSVec, *Object, DebugInfo));
  return Guard->getPath();
}

#if WASMEDGE_OS_LINUX
bool isThumbSymbol(const llvm::object::SymbolRef &Symbol) noexcept {
#if LLVM_VERSION_MAJOR < 11
  return (Symbol.getFlags() & llvm::object::SymbolRef::SF_Thumb) != 0;
#else
  auto Flags = Symbol.getFlags();
  if (!Flags) {
    llvm::consumeError(Flags.takeError());
    return false;
  }
  return (*Flags & llvm::object::SymbolRef::SF_Thumb) != 0;
#endif
}
#endif

} // namespace

Expect<void> outputNativeLibrary(const std::filesystem::path &OutputPath,
                                 const MemoryBuffer &OSVec,
                                 bool DebugInfo) noexcept {
  spdlog::info("output start"sv);
  std::optional<Linker::TempGuard> Object;
  std::optional<Linker::TempGuard> SharedObject;
  EXPECTED_TRY(
      auto SharedObjectName,
      linkTemporaryLibrary(OutputPath, OSVec, DebugInfo, Object, SharedObject));
  EXPECTED_TRY(Linker::publishOutputFile(SharedObjectName, OutputPath,
                                         Linker::getHostNativeOutputKind()));
  if (WASMEDGE_OS_MACOS && DebugInfo) {
    Object->publish();
  }
  spdlog::info("codegen done"sv);
  return {};
}

Expect<void> outputWasmLibrary(Context LLContext,
                               const std::filesystem::path &OutputPath,
                               Span<const Byte> Data, uint32_t Version,
                               const MemoryBuffer &OSVec) noexcept {
  std::optional<Linker::TempGuard> Object;
  std::optional<Linker::TempGuard> SharedObject;
  EXPECTED_TRY(
      auto SharedObjectName,
      linkTemporaryLibrary(OutputPath, OSVec, false, Object, SharedObject));

  MemoryBuffer SOFile;
  if (auto [Res, ErrorMessage] =
          MemoryBuffer::getFile(u8string(SharedObjectName).c_str());
      unlikely(ErrorMessage)) {
    spdlog::error("object file open error:{}"sv, ErrorMessage.string_view());
    return Unexpect(ErrCode::Value::IllegalPath);
  } else {
    SOFile = std::move(Res);
  }

  Binary ObjFile;
  if (auto [Res, ErrorMessage] = Binary::create(SOFile, LLContext);
      unlikely(ErrorMessage)) {
    spdlog::error("object file parse error:{}"sv, ErrorMessage.string_view());
    return Unexpect(ErrCode::Value::IllegalPath);
  } else {
    ObjFile = std::move(Res);
  }

#if WASMEDGE_OS_LINUX
  const auto *ELF = llvm::dyn_cast<llvm::object::ELFObjectFileBase>(
      llvm::object::unwrap(ObjFile.unwrap()));
  if (ELF) {
    for (const auto &Section : ELF->sections()) {
      const llvm::object::ELFSectionRef Ref(Section);
      const auto Type = Ref.getType();
      if ((Type == llvm::ELF::SHT_REL || Type == llvm::ELF::SHT_RELA ||
           Type == llvm::ELF::SHT_RELR) &&
          (Ref.getFlags() & llvm::ELF::SHF_ALLOC) != 0 && Ref.getSize() != 0) {
        spdlog::error(
            "universal Wasm output cannot carry dynamic relocations"sv);
        return Unexpect(ErrCode::Value::IllegalPath);
      }
    }
  }
#endif

  std::vector<std::pair<std::string, uint64_t>> SymbolTable;
#if !WASMEDGE_OS_WINDOWS
  std::vector<bool> ThumbSymbols;
#if WASMEDGE_OS_LINUX
  if (ELF) {
    for (const auto &Symbol : ELF->symbols()) {
      ThumbSymbols.push_back(isThumbSymbol(Symbol));
    }
  }
#endif
  size_t SymbolIndex = 0;
  for (auto Symbol = ObjFile.symbols(); Symbol && !ObjFile.isSymbolEnd(Symbol);
       Symbol.next(), ++SymbolIndex) {
    const bool Thumb =
        SymbolIndex < ThumbSymbols.size() && ThumbSymbols[SymbolIndex];
    SymbolTable.emplace_back(
        Symbol.getName(), Symbol.getAddress() | static_cast<uint64_t>(Thumb));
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
  std::vector<Linker::SemanticAddress> SemanticSymbols;
  for (const auto &[Name, Address] : SymbolTable) {
    if (startsWith(Name, SYMBOL(""sv))) {
      SemanticSymbols.push_back(
          {std::string_view(Name).substr(SYMBOL(""sv).size()), Address});
    }
  }
  auto Tables = Linker::UniversalWasmWriter::buildTables(SemanticSymbols);
  if (!Tables) {
    spdlog::error("{}"sv, Tables.error().Message);
    return Unexpect(ErrCode::Value::IllegalPath);
  }
  Tables->BinaryVersion = Version;

  std::vector<Linker::UniversalWasmSection> Sections;
  for (auto Section = ObjFile.sections(); !ObjFile.isSectionEnd(Section);
       Section.next()) {
    const uint64_t Size = getSectionSize(ObjFile, Section);
    if (Size == 0) {
      continue;
    }
    AOT::SectionKind Kind;
    if (Section.isEHFrame() || Section.isPData()) {
      Kind = AOT::SectionKind::Unwind;
    } else if (Section.isText()) {
      Kind = AOT::SectionKind::Text;
    } else if (Section.isData()) {
      Kind = AOT::SectionKind::Data;
    } else if (Section.isBSS()) {
      Kind = AOT::SectionKind::BSS;
    } else {
      continue;
    }
    Linker::UniversalWasmSection Output{Kind, Section.getAddress(), Size, {}};
    if (!Section.isVirtual()) {
      Output.Chunks.push_back(
          Linker::UniversalWasmChunk{0, Section.getContents()});
    }
    Sections.push_back(std::move(Output));
  }

  EXPECTED_TRY(Linker::writeOutputFile(
      OutputPath, Linker::OutputKind::UniversalWasm,
      [&](Linker::Writer &Encoded) -> Expect<void> {
        if (!Linker::UniversalWasmWriter::encode(Encoded, Data, *Tables,
                                                 Sections)) {
          spdlog::error("universal Wasm encoding failed."sv);
          return Unexpect(ErrCode::Value::IllegalPath);
        }
        return {};
      }));

  spdlog::info("output done"sv);
  return {};
}

} // namespace WasmEdge::LLVM::LLD
