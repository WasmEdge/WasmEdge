// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "LinkerCommonTestHelpers.h"
#include "LinkerTestHelpers.h"
#include "linker/architecture.h"
#include "linker/compact_unwind.h"
#include "linker/eh_frame.h"
#include "linker/layout.h"
#include "linker/link_graph.h"
#include "linker/macho_writer.h"
#include "linker/native_linker.h"
#include "linker/object_reader.h"
#include "linker/pe_writer.h"
#include "linker/relocation.h"
#include "linker/writer.h"
#include "lld.h"

#include "aot/version.h"
#include "common/spdlog.h"
#include "loader/loader.h"
#include "loader/shared_library.h"
#include "validator/validator.h"
#include "vm/vm.h"
#include "llvm/codegen.h"
#include "llvm/compiler.h"

#include <gtest/gtest.h>

#include <llvm/BinaryFormat/COFF.h>
#include <llvm/BinaryFormat/ELF.h>
#include <llvm/BinaryFormat/MachO.h>
#include <llvm/Config/llvm-config.h>

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4267)
#endif
#include <llvm/Object/COFF.h>
#include <llvm/Object/ELFObjectFile.h>
#include <llvm/Object/MachO.h>
#include <llvm/Object/ObjectFile.h>
#if LLVM_VERSION_MAJOR < 16
#include <llvm/Support/Host.h>
#else
#include <llvm/TargetParser/Host.h>
#endif
#include <llvm/Target/TargetOptions.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>
#if !WASMEDGE_OS_WINDOWS
#include <fcntl.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace {

using namespace WasmEdge::LLVM::Linker;

using namespace WasmEdge::LLVM::Test;

class LinkerTest : public LinkerOutputTest {};

TEST_F(LinkerTest, ARMFloatABI) {
  // Test the float ABI of ARM objects.
  //
  //   1.  Accept the ABI of the host.
  //   2.  Reject the other ABI.
  //   3.  Reject absent and contradictory flags.
  //   4.  Skip the check for other object formats.
  //   5.  Skip the check for other targets.

  // Accept the ABI of the host.
  EXPECT_TRUE(Internal::isARMFloatABICompatible(
      ObjectFormat::ELF, Target::ARM,
      llvm::ELF::EF_ARM_EABI_VER5 | llvm::ELF::EF_ARM_ABI_FLOAT_SOFT, false));
  EXPECT_TRUE(Internal::isARMFloatABICompatible(
      ObjectFormat::ELF, Target::ARM,
      llvm::ELF::EF_ARM_EABI_VER5 | llvm::ELF::EF_ARM_ABI_FLOAT_HARD, true));

  // Reject the other ABI.
  EXPECT_FALSE(Internal::isARMFloatABICompatible(
      ObjectFormat::ELF, Target::ARM, llvm::ELF::EF_ARM_ABI_FLOAT_HARD, false));
  EXPECT_FALSE(Internal::isARMFloatABICompatible(
      ObjectFormat::ELF, Target::ARM, llvm::ELF::EF_ARM_ABI_FLOAT_SOFT, true));

  // Reject absent and contradictory flags.
  {
    EXPECT_FALSE(Internal::isARMFloatABICompatible(ObjectFormat::ELF,
                                                   Target::ARM, 0, false));
    EXPECT_FALSE(Internal::isARMFloatABICompatible(ObjectFormat::ELF,
                                                   Target::ARM, 0, true));
    constexpr uint32_t Both =
        llvm::ELF::EF_ARM_ABI_FLOAT_SOFT | llvm::ELF::EF_ARM_ABI_FLOAT_HARD;
    EXPECT_FALSE(Internal::isARMFloatABICompatible(ObjectFormat::ELF,
                                                   Target::ARM, Both, false));
    EXPECT_FALSE(Internal::isARMFloatABICompatible(ObjectFormat::ELF,
                                                   Target::ARM, Both, true));
  }

  // Skip the check for other object formats.
  {
    for (const auto Format : {ObjectFormat::MachO, ObjectFormat::COFF}) {
      EXPECT_TRUE(
          Internal::isARMFloatABICompatible(Format, Target::ARM, 0, false));
      EXPECT_TRUE(Internal::isARMFloatABICompatible(
          Format, Target::ARM, llvm::ELF::EF_ARM_ABI_FLOAT_HARD, false));
    }
  }

  // Skip the check for other targets.
  {
    for (const auto TargetValue :
         {Target::X86_64, Target::AArch64, Target::RISCV64, Target::S390X}) {
      EXPECT_TRUE(Internal::isARMFloatABICompatible(ObjectFormat::ELF,
                                                    TargetValue, 0, false));
      EXPECT_TRUE(Internal::isARMFloatABICompatible(ObjectFormat::ELF,
                                                    TargetValue, 0, true));
    }
  }
}

TEST_F(LinkerTest, HostArchitecture) {
  // Test the architecture of the host.
  //
  //   1.  Match the architecture of the AOT format.
  //   2.  Map every target to an AOT architecture.

  // Match the architecture of the AOT format.
#if defined(__x86_64__) || defined(_M_X64)
  EXPECT_EQ(WasmEdge::AOT::kHostArchitecture,
            WasmEdge::AOT::Architecture::X86_64);
#elif defined(__aarch64__) || defined(_M_ARM64)
  EXPECT_EQ(WasmEdge::AOT::kHostArchitecture,
            WasmEdge::AOT::Architecture::AArch64);
#elif defined(__riscv) && __riscv_xlen == 64
  EXPECT_EQ(WasmEdge::AOT::kHostArchitecture,
            WasmEdge::AOT::Architecture::RISCV64);
#elif defined(__arm__) && __ARM_ARCH == 7 && defined(__ARM_PCS_VFP)
  EXPECT_EQ(WasmEdge::AOT::kHostArchitecture,
            WasmEdge::AOT::Architecture::ARMv7HardFloat);
#elif defined(__arm__) && __ARM_ARCH == 7
  EXPECT_EQ(WasmEdge::AOT::kHostArchitecture,
            WasmEdge::AOT::Architecture::ARMv7SoftFP);
#elif defined(_M_ARM) && _M_ARM == 7
  EXPECT_EQ(WasmEdge::AOT::kHostArchitecture,
            WasmEdge::AOT::Architecture::ARMv7SoftFP);
#elif defined(__s390x__)
  EXPECT_EQ(WasmEdge::AOT::kHostArchitecture,
            WasmEdge::AOT::Architecture::S390X);
#else
  EXPECT_EQ(WasmEdge::AOT::kHostArchitecture,
            WasmEdge::AOT::Architecture::Unsupported);
#endif

  // Map every target to an AOT architecture.
  {
    using WasmEdge::AOT::Architecture;
    const std::array<std::pair<Target, Architecture>, 5> Pairs{
        {{Target::X86_64, Architecture::X86_64},
         {Target::AArch64, Architecture::AArch64},
         {Target::ARM, Architecture::ARMv7SoftFP},
         {Target::RISCV64, Architecture::RISCV64},
         {Target::S390X, Architecture::S390X}}};
    for (const auto &[TargetValue, ArchitectureValue] : Pairs) {
      EXPECT_EQ(Internal::getArchitecture(TargetValue), ArchitectureValue);
      EXPECT_EQ(Internal::getTarget(ArchitectureValue), TargetValue);
    }
    EXPECT_EQ(Internal::getArchitecture(Target::ARM,
                                        llvm::ELF::EF_ARM_ABI_FLOAT_HARD),
              Architecture::ARMv7HardFloat);
    EXPECT_EQ(Internal::getArchitecture(Target::ARM,
                                        llvm::ELF::EF_ARM_ABI_FLOAT_SOFT),
              Architecture::ARMv7SoftFP);
    EXPECT_EQ(Internal::getTarget(Architecture::ARMv7HardFloat), Target::ARM);
    EXPECT_EQ(Internal::getTarget(Architecture::ARMv7Legacy), Target::ARM);
    EXPECT_NE(Internal::getArchitecture(Target::ARM),
              Architecture::ARMv7Legacy);
    EXPECT_FALSE(Internal::getTarget(Architecture::Unsupported));
    EXPECT_FALSE(Internal::getTarget(static_cast<Architecture>(0)));
    EXPECT_FALSE(Internal::getArchitecture(static_cast<Target>(UINT8_MAX)));
  }
}

TEST_F(LinkerTest, UniversalCodegenExecutesTinyFixture) {
  WasmEdge::Configure Conf;
  Conf.getCompilerConfigure().setOutputFormat(
      WasmEdge::CompilerConfigure::OutputFormat::Wasm);
  Conf.getRuntimeConfigure().setRunMode(WasmEdge::RunMode::AOT);
  WasmEdge::Loader::Loader Loader(Conf);
  WasmEdge::Validator::Validator Validator(Conf);
  WasmEdge::LLVM::Compiler Compiler(Conf);
  WasmEdge::LLVM::CodeGen CodeGen(Conf);
  WasmEdge::VM::VM VM(Conf);
  auto Module = Loader.parseModule(TinyWasm);
  ASSERT_TRUE(Module);
  ASSERT_TRUE(Validator.validate(**Module));
  auto Data =
      Compiler.compile(**Module, WasmEdge::LLVM::Compiler::Consumer::CodeGen);
  ASSERT_TRUE(Data);
  const auto Output = Directory / "execute.wasm";

  ASSERT_TRUE(CodeGen.codegen(TinyWasm, std::move(*Data), Output));
  ASSERT_TRUE(VM.loadWasm(Output));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());
  auto Result = VM.execute("f");
  ASSERT_TRUE(Result);
  ASSERT_EQ(Result->size(), 1U);
  EXPECT_EQ((*Result)[0].first.get<uint32_t>(), 7U);
}

TEST_F(LinkerTest, RejectsUnsupportedOutputAtomically) {
  const auto Output = Directory / "existing.wasm";
  const std::array<WasmEdge::Byte, 3> Existing{1, 2, 3};
  {
    std::ofstream File(Output, std::ios_base::binary);
    File.write(reinterpret_cast<const char *>(Existing.data()),
               Existing.size());
  }
  const auto Object = makeNativeObject();
  // (module)
  constexpr std::array<WasmEdge::Byte, 8> EmptyWasm{0x00, 0x61, 0x73, 0x6D,
                                                    0x01, 0x00, 0x00, 0x00};

#if WASMEDGE_OS_LINUX
  EXPECT_FALSE(
      NativeLinker::link(Object, EmptyWasm, Output, OutputKind::MachO));
#else
  EXPECT_FALSE(NativeLinker::link(Object, EmptyWasm, Output, OutputKind::ELF));
#endif
  EXPECT_EQ(readFile(Output),
            (std::vector<WasmEdge::Byte>(Existing.begin(), Existing.end())));
  expectNoTemporaryFiles();
}

TEST_F(LinkerTest, Diagnostic) {
  // Test link diagnostics.
  //
  //   1.  Report an error of the object reader once.
  //   2.  Report the missing exports of a library.
  //   3.  Report a relocation error once.
  //   4.  Report the failed stage of a Mach-O link.

  // Report an error of the object reader once.
  {
    // (module)
    constexpr std::array<WasmEdge::Byte, 8> EmptyWasm{0x00, 0x61, 0x73, 0x6D,
                                                      0x01, 0x00, 0x00, 0x00};
    const auto Object = makeNativeObject(true);
#if WASMEDGE_OS_MACOS
    const std::string UndefinedName = "_value";
#else
    const std::string UndefinedName = "value";
#endif
    auto ReadResult = ObjectReader::read(Object, getNativeTarget());
    ASSERT_FALSE(ReadResult);
    EXPECT_EQ(ReadResult.error().Message, "undefined symbol");
    EXPECT_EQ(ReadResult.error().SymbolName, UndefinedName);
    std::vector<std::string> Logs;
    const auto OriginalLogger = spdlog::default_logger();
    const auto OriginalLevel = spdlog::get_level();
    WasmEdge::Log::setLoggingCallback(
        [&](const spdlog::details::log_msg &Value) {
          Logs.emplace_back(Value.payload.data(), Value.payload.size());
        });
    WasmEdge::Log::setErrorLoggingLevel();

    const auto Result =
        NativeLinker::link(Object, EmptyWasm, Directory / "diagnostic.wasm",
                           OutputKind::UniversalWasm);

    spdlog::set_default_logger(OriginalLogger);
    spdlog::set_level(OriginalLevel);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MalformedSection);
    ASSERT_EQ(Logs.size(), 1U);
    EXPECT_NE(Logs[0].find("native linker: undefined symbol"),
              std::string::npos);
    EXPECT_NE(Logs[0].find("symbol name='" + UndefinedName + "'"),
              std::string::npos);
  }

  // Report the missing exports of a library.
  {
#if WASMEDGE_OS_LINUX
    const auto Output = Directory / "missing-exports.so";
    constexpr auto Kind = OutputKind::ELF;
#elif WASMEDGE_OS_MACOS
    const auto Output = Directory / "missing-exports.dylib";
    constexpr auto Kind = OutputKind::MachO;
#else
    const auto Output = Directory / "missing-exports.dll";
    constexpr auto Kind = OutputKind::PE;
#endif
    const auto Object = compileTinyObject(TinyWasm, Directory / "seed.wasm");
    std::vector<std::string> Logs;
    const auto OriginalLogger = spdlog::default_logger();
    const auto OriginalLevel = spdlog::get_level();
    WasmEdge::Log::setLoggingCallback(
        [&](const spdlog::details::log_msg &Value) {
          Logs.emplace_back(Value.payload.data(), Value.payload.size());
        });
    WasmEdge::Log::setErrorLoggingLevel();

    const auto Result = NativeLinker::link(Object, TinyWasm, Output, Kind);

    spdlog::set_default_logger(OriginalLogger);
    spdlog::set_level(OriginalLevel);
    ASSERT_FALSE(Result);
    EXPECT_FALSE(std::filesystem::exists(Output));
    ASSERT_EQ(Logs.size(), 1U);
    EXPECT_EQ(Logs[0].rfind("native linker: object does not export ", 0), 0U)
        << Logs[0];
    expectNoTemporaryFiles();
  }

#if WASMEDGE_OS_LINUX && (defined(__x86_64__) || defined(_M_X64))
  // Report a relocation error once.
  {
    // (module)
    constexpr std::array<WasmEdge::Byte, 8> EmptyWasm{0x00, 0x61, 0x73, 0x6D,
                                                      0x01, 0x00, 0x00, 0x00};
    auto Object = makeNativeObject();
    const auto Header = findELF64RelocationSectionHeader(Object);
    const auto RelocationOffset = read64le(Object, Header + 24);
    write64le(Object, RelocationOffset + 16, static_cast<uint64_t>(INT64_MAX));
    auto ReadResult = ObjectReader::read(Object, getNativeTarget());
    ASSERT_TRUE(ReadResult);
    std::vector<std::string> Logs;
    const auto OriginalLogger = spdlog::default_logger();
    const auto OriginalLevel = spdlog::get_level();
    WasmEdge::Log::setLoggingCallback(
        [&](const spdlog::details::log_msg &Value) {
          Logs.emplace_back(Value.payload.data(), Value.payload.size());
        });
    WasmEdge::Log::setErrorLoggingLevel();

    const auto Result = NativeLinker::link(
        Object, EmptyWasm, Directory / "relocation-diagnostic.wasm",
        OutputKind::UniversalWasm);

    spdlog::set_default_logger(OriginalLogger);
    spdlog::set_level(OriginalLevel);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::AOTNotImpl);
    ASSERT_EQ(Logs.size(), 1U);
    EXPECT_NE(Logs[0].find("native linker:"), std::string::npos);
    EXPECT_NE(Logs[0].find("unsupported"), std::string::npos);
    EXPECT_NE(Logs[0].find("section="), std::string::npos);
    EXPECT_NE(Logs[0].find("symbol="), std::string::npos);
    EXPECT_NE(Logs[0].find("relocation="), std::string::npos);
    EXPECT_NE(Logs[0].find("offset="), std::string::npos);
  }
#endif

#if WASMEDGE_OS_MACOS
  // Report the failed stage of a Mach-O link.
  {
    // (module)
    constexpr std::array<WasmEdge::Byte, 8> EmptyWasm{0x00, 0x61, 0x73, 0x6D,
                                                      0x01, 0x00, 0x00, 0x00};
    const auto Output = Directory / "failed.dylib";
    std::vector<std::string> Logs;
    const auto OriginalLogger = spdlog::default_logger();
    const auto OriginalLevel = spdlog::get_level();
    WasmEdge::Log::setLoggingCallback(
        [&](const spdlog::details::log_msg &Value) {
          Logs.emplace_back(Value.payload.data(), Value.payload.size());
        });
    WasmEdge::Log::setErrorLoggingLevel();

    const auto Result =
        NativeLinker::link({}, EmptyWasm, Output, OutputKind::MachO);
    spdlog::set_default_logger(OriginalLogger);
    spdlog::set_level(OriginalLevel);

    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MalformedSection);
    EXPECT_FALSE(std::filesystem::exists(Output));
    ASSERT_EQ(Logs.size(), 1U);
    EXPECT_EQ(Logs[0], "native linker: empty object buffer");
  }
#endif
}

#if defined(__arm__)
TEST_F(LinkerTest, LoaderRejectsOtherARMFloatABI) {
  using WasmEdge::AOT::Architecture;
  const auto Output = Directory / "float-abi.wasm";
  const auto Object = compileTinyObject(TinyWasm, Directory / "seed.wasm");
  ASSERT_TRUE(
      NativeLinker::link(Object, TinyWasm, Output, OutputKind::UniversalWasm));
  EXPECT_FALSE(parseAOTMetadata(Output).Sections.empty());

  auto Bytes = readFile(Output);
  const std::array<WasmEdge::Byte, 11> Header{
      8,
      'w',
      'a',
      's',
      'm',
      'e',
      'd',
      'g',
      'e',
      0x03,
      static_cast<WasmEdge::Byte>(WasmEdge::AOT::kHostOSType)};
  const auto Found =
      std::search(Bytes.begin(), Bytes.end(), Header.begin(), Header.end());
  ASSERT_NE(Found, Bytes.end());
  const auto Arch = Found + static_cast<std::ptrdiff_t>(Header.size());
  ASSERT_NE(Arch, Bytes.end());
  ASSERT_EQ(*Arch,
            static_cast<WasmEdge::Byte>(WasmEdge::AOT::kHostArchitecture));
  const auto Other =
      WasmEdge::AOT::kHostArchitecture == Architecture::ARMv7HardFloat
          ? Architecture::ARMv7SoftFP
          : Architecture::ARMv7HardFloat;
  for (const auto Tag : {Other, Architecture::ARMv7Legacy}) {
    *Arch = static_cast<WasmEdge::Byte>(Tag);
    {
      std::ofstream File(Output, std::ios_base::binary | std::ios_base::trunc);
      File.write(reinterpret_cast<const char *>(Bytes.data()),
                 static_cast<std::streamsize>(Bytes.size()));
    }
    EXPECT_TRUE(parseAOTMetadata(Output).Sections.empty())
        << static_cast<int>(Tag);
  }
}

#endif

#if WASMEDGE_OS_LINUX
TEST_F(LinkerTest, LoadsAndExecutesNativeLibrary) {
  const auto Output = Directory / "native.so";
  const auto SecondOutput = Directory / "native-second.so";
  const auto Object = compileTinyObject(TinyWasm, Directory / "seed.so", true);
  ASSERT_FALSE(std::filesystem::exists(Directory / "seed.so"));

  ASSERT_TRUE(NativeLinker::link(Object, TinyWasm, Output, OutputKind::ELF));
  ASSERT_TRUE(
      NativeLinker::link(Object, TinyWasm, SecondOutput, OutputKind::ELF));
  EXPECT_EQ(readFile(Output), readFile(SecondOutput));
  auto Image = llvm::object::ObjectFile::createObjectFile(Output.string());
  ASSERT_TRUE(static_cast<bool>(Image));
  const auto *ELF =
      llvm::dyn_cast<llvm::object::ELFObjectFileBase>(Image->getBinary());
  ASSERT_NE(ELF, nullptr);
  std::set<std::string> DynamicSymbols;
  for (const auto &Symbol : ELF->getDynamicSymbolIterators()) {
    auto Name = Symbol.getName();
    ASSERT_TRUE(static_cast<bool>(Name));
#if LLVM_VERSION_MAJOR < 11
    if (Name->empty()) {
      continue;
    }
#endif
    if (!Name->empty()) {
      DynamicSymbols.emplace(Name->str());
      EXPECT_EQ(Symbol.getOther() & 0x3, llvm::ELF::STV_PROTECTED)
          << Name->str();
    }
    llvm::Expected<uint32_t> Flags = Symbol.getFlags();
    ASSERT_TRUE(static_cast<bool>(Flags));
    EXPECT_EQ(*Flags & llvm::object::SymbolRef::SF_Undefined, 0U);
  }
  for (const char *Name :
       {"f0", "version", "intrinsics", "wasm.code", "wasm.size"}) {
    EXPECT_TRUE(DynamicSymbols.count(Name)) << Name;
  }

  auto Library = std::make_shared<WasmEdge::Loader::SharedLibrary>();
  ASSERT_TRUE(Library->load(Output));
  EXPECT_TRUE(Library->get<uint32_t>("version"));
  EXPECT_TRUE(Library->get<const WasmEdge::Executable::IntrinsicsTable *>(
      "intrinsics"));
  EXPECT_TRUE(Library->get<uint8_t>("wasm.code"));
  EXPECT_TRUE(Library->get<uint32_t>("wasm.size"));
  EXPECT_EQ(execute(Output), 7U);
}

#endif

#if WASMEDGE_OS_MACOS
TEST_F(LinkerTest, LoadsAndExecutesNativeLibrary) {
  const auto Output = Directory / "native.dylib";
  const auto Object =
      compileTinyObject(TinyWasm, Directory / "seed.wasm", true);
  auto Input = ObjectReader::read(Object, getNativeTarget());
  ASSERT_TRUE(Input);
  const bool HasCompact = !Input->getCompactUnwind().empty();
  const bool NeedsDwarf = std::any_of(
      Input->getCompactUnwind().begin(), Input->getCompactUnwind().end(),
      [](const auto &Record) { return Record.FDE.has_value(); });
  const bool HasDwarfReferences = !Input->getEHFrameReferences().empty();
  const bool HasInputEHFrame =
      std::any_of(Input->getSections().begin(), Input->getSections().end(),
                  [](const auto &Section) {
                    return Section.Purpose == SectionPurpose::EHFrame;
                  });
  ASSERT_TRUE(NativeLinker::link(Object, TinyWasm, Output, OutputKind::MachO));

  auto Image = llvm::object::ObjectFile::createObjectFile(Output.string());
  ASSERT_TRUE(static_cast<bool>(Image));
  const auto *MachO =
      llvm::dyn_cast<llvm::object::MachOObjectFile>(Image->getBinary());
  ASSERT_NE(MachO, nullptr);
  std::set<std::string> Symbols;
  std::set<std::string> Sections;
  for (const auto &Section : MachO->sections()) {
    auto Name = getSectionName(Section);
    ASSERT_TRUE(static_cast<bool>(Name));
    Sections.emplace(Name->str());
  }
  EXPECT_EQ(Sections.count("__unwind_info") != 0, HasCompact);
  EXPECT_EQ(Sections.count("__eh_frame") != 0,
            HasInputEHFrame &&
                (!HasCompact || NeedsDwarf || HasDwarfReferences));
  EXPECT_FALSE(Sections.count("__compact_unwind"));
  for (const auto &Symbol : MachO->symbols()) {
    auto Name = Symbol.getName();
    llvm::Expected<uint32_t> Flags = Symbol.getFlags();
    ASSERT_TRUE(Name && Flags);
    EXPECT_EQ(*Flags & llvm::object::SymbolRef::SF_Undefined, 0U);
    Symbols.emplace(Name->str());
  }
  for (const char *Name :
       {"_f0", "_version", "_intrinsics", "_wasm.code", "_wasm.size"}) {
    EXPECT_TRUE(Symbols.count(Name)) << Name;
  }
  const auto Bytes = readFile(Output);
  size_t Command = sizeof(llvm::MachO::mach_header_64);
  bool HasDyldInfo = false;
  auto Read32 = [&](size_t Offset) { return read32le(Bytes, Offset); };
  for (uint32_t I = 0; I < Read32(16); ++I) {
    const uint32_t Type = Read32(Command);
    const uint32_t Size = Read32(Command + 4);
    ASSERT_GE(Size, 8U);
    if (Type == llvm::MachO::LC_DYLD_INFO_ONLY) {
      HasDyldInfo = true;
      for (const size_t Offset : {size_t{16}, size_t{20}, size_t{24},
                                  size_t{28}, size_t{32}, size_t{36}}) {
        EXPECT_EQ(Read32(Command + Offset), 0U);
      }
    }
    Command += Size;
  }
  EXPECT_TRUE(HasDyldInfo);

  auto Library = std::make_shared<WasmEdge::Loader::SharedLibrary>();
  ASSERT_TRUE(Library->load(Output));
  {
    auto Version = Library->get<uint32_t>("version");
    auto Intrinsics =
        Library->get<const WasmEdge::Executable::IntrinsicsTable *>(
            "intrinsics");
    auto F0 = Library->get<WasmEdge::Executable::Wrapper>("f0");
    auto WasmCode = Library->get<uint8_t>("wasm.code");
    auto WasmSize = Library->get<uint32_t>("wasm.size");
    EXPECT_TRUE(Version);
    EXPECT_TRUE(Intrinsics);
    EXPECT_TRUE(F0);
    EXPECT_TRUE(WasmCode);
    EXPECT_TRUE(WasmSize);
  }
  EXPECT_EQ(execute(Output), 7U);
  Library->unload();
  EXPECT_FALSE(Library->get<uint32_t>("version"));
}

#endif

#if WASMEDGE_OS_WINDOWS
TEST_F(LinkerTest, LoadsAndExecutesNativeLibrary) {
  const auto Output = Directory / "native.dll";
  const auto Object =
      compileTinyObject(TinyWasm, Directory / "seed.wasm", true);
  ASSERT_TRUE(NativeLinker::link(Object, TinyWasm, Output, OutputKind::PE));
  auto Image = llvm::object::ObjectFile::createObjectFile(Output.string());
  ASSERT_TRUE(static_cast<bool>(Image));
  const auto *PE =
      llvm::dyn_cast<llvm::object::COFFObjectFile>(Image->getBinary());
  ASSERT_NE(PE, nullptr);
  EXPECT_EQ(PE->import_directory_begin(), PE->import_directory_end());
  EXPECT_EQ(getPE32PlusHeader(*PE)->AddressOfEntryPoint, 0U);
  auto Library = std::make_shared<WasmEdge::Loader::SharedLibrary>();
  ASSERT_TRUE(Library->load(Output));
  EXPECT_TRUE(Library->get<uint32_t>("version"));
  EXPECT_TRUE(Library->get<const WasmEdge::Executable::IntrinsicsTable *>(
      "intrinsics"));
  EXPECT_TRUE(Library->get<WasmEdge::Executable::Wrapper>("f0"));
  EXPECT_TRUE(Library->get<uint8_t>("wasm.code"));
  EXPECT_TRUE(Library->get<uint32_t>("wasm.size"));
  EXPECT_EQ(execute(Output), 7U);
}

#endif

#if WASMEDGE_OS_MACOS
TEST_F(LinkerTest, NativeMachOWriterSupportsEmptyModule) {
  // (module)
  constexpr std::array<WasmEdge::Byte, 8> EmptyWasm{0x00, 0x61, 0x73, 0x6D,
                                                    0x01, 0x00, 0x00, 0x00};
  const auto Output = Directory / "empty.dylib";
  WasmEdge::Configure Conf;
  Conf.getCompilerConfigure().setOutputFormat(
      WasmEdge::CompilerConfigure::OutputFormat::Native);
  WasmEdge::Loader::Loader Loader(Conf);
  WasmEdge::Validator::Validator Validator(Conf);
  WasmEdge::LLVM::Compiler Compiler(Conf);
  WasmEdge::LLVM::CodeGen CodeGen(Conf);
  auto Module = Loader.parseModule(EmptyWasm);
  ASSERT_TRUE(Module);
  ASSERT_TRUE(Validator.validate(**Module));
  auto Data =
      Compiler.compile(**Module, WasmEdge::LLVM::Compiler::Consumer::CodeGen);
  ASSERT_TRUE(Data);
  ASSERT_TRUE(CodeGen.codegen(EmptyWasm, std::move(*Data), Output));

  auto Library = std::make_shared<WasmEdge::Loader::SharedLibrary>();
  ASSERT_TRUE(Library->load(Output));
  EXPECT_TRUE(Library->get<uint32_t>("version"));
  EXPECT_TRUE(Library->get<const WasmEdge::Executable::IntrinsicsTable *>(
      "intrinsics"));
  EXPECT_TRUE(Library->get<uint8_t>("wasm.code"));
  EXPECT_TRUE(Library->get<uint32_t>("wasm.size"));
}

#endif

TEST_F(LinkerTest, CreatesNoNativeTemporary) {
  const auto Output = Directory / "output.wasm";
  const auto Object = compileTinyObject(TinyWasm, Directory / "seed.wasm");

  ASSERT_TRUE(
      NativeLinker::link(Object, TinyWasm, Output, OutputKind::UniversalWasm));
  ASSERT_TRUE(std::filesystem::is_regular_file(Output));
  expectNoTemporaryFiles();
}

TEST_F(LinkerTest, KeepsPercentSignsInOutputPath) {
  const auto Parent = Directory / "100%";
  ASSERT_TRUE(std::filesystem::create_directory(Parent));
  const auto Output = Parent / "a%%b.wasm";
  const auto Object = compileTinyObject(TinyWasm, Directory / "seed.wasm");

  ASSERT_TRUE(
      NativeLinker::link(Object, TinyWasm, Output, OutputKind::UniversalWasm));
  ASSERT_TRUE(std::filesystem::is_regular_file(Output));
  std::vector<std::filesystem::path> Entries;
  for (const auto &Entry : std::filesystem::directory_iterator(Parent)) {
    Entries.push_back(Entry.path().filename());
  }
  EXPECT_EQ(Entries, std::vector<std::filesystem::path>{"a%%b.wasm"});
}

TEST_F(LinkerTest, ReplacesExistingOutputAtomically) {
  const auto Output = Directory / "replace.wasm";
  const auto Object = compileTinyObject(TinyWasm, Directory / "seed.wasm");
  const std::array<WasmEdge::Byte, 4> Sentinel{1, 2, 3, 4};
  {
    std::ofstream File(Output, std::ios_base::binary);
    File.write(reinterpret_cast<const char *>(Sentinel.data()),
               Sentinel.size());
    ASSERT_TRUE(File);
  }
#if !WASMEDGE_OS_WINDOWS
  constexpr std::filesystem::perms SentinelMode =
      std::filesystem::perms::owner_read | std::filesystem::perms::owner_write |
      std::filesystem::perms::group_read;
  std::filesystem::permissions(Output, SentinelMode,
                               std::filesystem::perm_options::replace);
#endif

  ASSERT_TRUE(
      NativeLinker::link(Object, TinyWasm, Output, OutputKind::UniversalWasm));
  EXPECT_NE(readFile(Output),
            (std::vector<WasmEdge::Byte>(Sentinel.begin(), Sentinel.end())));
  EXPECT_EQ(execute(Output), 7U);
#if !WASMEDGE_OS_WINDOWS
  EXPECT_EQ(std::filesystem::status(Output).permissions() &
                std::filesystem::perms::mask,
            SentinelMode);
#endif
  expectNoTemporaryFiles();
}

TEST_F(LinkerTest, CodegenReplacesHardLinkedSharedLibrary) {
  const auto Output = Directory / ("replace" WASMEDGE_LIB_EXTENSION);
  const auto Alias = Directory / ("alias" WASMEDGE_LIB_EXTENSION);
  const std::vector<WasmEdge::Byte> Sentinel{1, 2, 3, 4};
  {
    std::ofstream File(Output, std::ios_base::binary);
    File.write(reinterpret_cast<const char *>(Sentinel.data()),
               static_cast<std::streamsize>(Sentinel.size()));
    ASSERT_TRUE(File);
  }
  std::filesystem::create_hard_link(Output, Alias);

  compileTinyObject(TinyWasm, Output, true, true);
  EXPECT_EQ(readFile(Alias), Sentinel);
  EXPECT_NE(readFile(Output), Sentinel);
  EXPECT_EQ(execute(Output), 7U);
  std::set<std::filesystem::path> Entries;
  for (const auto &Entry : std::filesystem::directory_iterator(Directory)) {
    Entries.insert(Entry.path().filename());
  }
  EXPECT_EQ(Entries, (std::set<std::filesystem::path>{Output.filename(),
                                                      Alias.filename()}));
}

#if !WASMEDGE_OS_WINDOWS
TEST_F(LinkerTest, CodegenWritesLibraryThroughSymlink) {
  const auto Real = Directory / "real";
  ASSERT_TRUE(std::filesystem::create_directory(Real));
  const auto Target = Real / ("library" WASMEDGE_LIB_EXTENSION);
  const auto Output = Directory / ("link" WASMEDGE_LIB_EXTENSION);
  std::filesystem::create_symlink(Target, Output);

  compileTinyObject(TinyWasm, Output, true, true);
  EXPECT_TRUE(std::filesystem::is_symlink(Output));
  EXPECT_EQ(execute(Output), 7U);
  std::set<std::filesystem::path> Entries;
  for (const auto &Entry : std::filesystem::directory_iterator(Directory)) {
    Entries.insert(Entry.path().filename());
  }
  EXPECT_EQ(Entries, (std::set<std::filesystem::path>{Output.filename(),
                                                      Real.filename()}));
  Entries.clear();
  for (const auto &Entry : std::filesystem::directory_iterator(Real)) {
    Entries.insert(Entry.path().filename());
  }
  EXPECT_EQ(Entries, std::set<std::filesystem::path>{Target.filename()});
}

#endif

TEST_F(LinkerTest, OverwritesHardLinkedUniversalWasm) {
  const auto Output = Directory / "output.wasm";
  const auto Alias = Directory / "alias.wasm";
  const auto Object = compileTinyObject(TinyWasm, Directory / "seed.wasm");
  {
    std::ofstream File(Output, std::ios_base::binary);
    File.write("sentinel-longer-than-nothing", 28);
    ASSERT_TRUE(File);
  }
  std::filesystem::create_hard_link(Output, Alias);

  ASSERT_TRUE(
      NativeLinker::link(Object, TinyWasm, Output, OutputKind::UniversalWasm));
  EXPECT_EQ(std::filesystem::hard_link_count(Output), 2U);
  EXPECT_EQ(readFile(Alias), readFile(Output));
  EXPECT_EQ(execute(Alias), 7U);
  expectNoTemporaryFiles();
}

#if defined(__x86_64__) || defined(__aarch64__) || defined(_M_X64) ||          \
    defined(_M_ARM64)
TEST_F(LinkerTest, KeepsHardLinkedUniversalWasmOnFailure) {
  const auto Output = Directory / "output.wasm";
  const auto Alias = Directory / "alias.wasm";
  const auto Object =
      makeAssemblyObject(llvm::Triple(llvm::Triple::normalize(
                             llvm::sys::getDefaultTargetTriple())),
                         R"(.text
function:
  ret
.data
.p2align 3
.quad function
)");
  ASSERT_FALSE(Object.empty());
  const std::vector<WasmEdge::Byte> Sentinel{1, 2, 3, 4};
  {
    std::ofstream File(Output, std::ios_base::binary);
    File.write(reinterpret_cast<const char *>(Sentinel.data()),
               static_cast<std::streamsize>(Sentinel.size()));
    ASSERT_TRUE(File);
  }
  std::filesystem::create_hard_link(Output, Alias);

  EXPECT_FALSE(
      NativeLinker::link(Object, TinyWasm, Output, OutputKind::UniversalWasm));
  EXPECT_EQ(readFile(Output), Sentinel);
  EXPECT_EQ(readFile(Alias), Sentinel);
  expectNoTemporaryFiles();
}

#endif

#if !WASMEDGE_OS_WINDOWS
void writeFile(const std::filesystem::path &Path,
               const std::vector<WasmEdge::Byte> &Bytes) {
  std::ofstream File(Path, std::ios_base::binary);
  File.write(reinterpret_cast<const char *>(Bytes.data()),
             static_cast<std::streamsize>(Bytes.size()));
  ASSERT_TRUE(File);
}

TEST_F(LinkerTest, HardLinkedOutputWaitsForLock) {
  constexpr auto HoldTime = std::chrono::milliseconds(500);
  const auto Output = Directory / "output.wasm";
  const auto Alias = Directory / "alias.wasm";
  const auto Object = compileTinyObject(TinyWasm, Directory / "seed.wasm");
  const std::vector<WasmEdge::Byte> Sentinel{1, 2, 3, 4};
  writeFile(Output, Sentinel);
  std::filesystem::create_hard_link(Output, Alias);

  // Hold the lock through one name while a link writes through the other.
  const int File = ::open(Alias.c_str(), O_RDONLY | O_CLOEXEC);
  ASSERT_GE(File, 0);
  const bool Locked = ::flock(File, LOCK_EX) == 0;
  auto Link = std::async(std::launch::async, [&] {
    return NativeLinker::link(Object, TinyWasm, Output,
                              OutputKind::UniversalWasm);
  });
  EXPECT_EQ(Link.wait_for(HoldTime), std::future_status::timeout);
  EXPECT_EQ(readFile(Alias), Sentinel);
  ::close(File);

  EXPECT_TRUE(Locked);
  EXPECT_TRUE(Link.get());
  EXPECT_TRUE(std::filesystem::equivalent(Output, Alias));
  EXPECT_EQ(execute(Alias), 7U);
}

TEST_F(LinkerTest, HardLinkedOutputWriteFailure) {
  constexpr rlim_t SizeLimit = 4096;
  const auto Output = Directory / "output.wasm";
  const auto Alias = Directory / "alias.wasm";
  const auto Object = compileTinyObject(TinyWasm, Directory / "seed.wasm");
  // A custom section with an empty name makes the output exceed the limit.
  std::vector<WasmEdge::Byte> LongWasm(TinyWasm.begin(), TinyWasm.end());
  Writer LongWriter(LongWasm);
  ASSERT_TRUE(LongWriter.writeByte(0));
  ASSERT_TRUE(LongWriter.writeULEB(4 * SizeLimit));
  ASSERT_TRUE(LongWriter.writeZeros(4 * SizeLimit));
  ASSERT_TRUE(LongWriter.flush());
  writeFile(Output, {1, 2, 3, 4});
  std::filesystem::create_hard_link(Output, Alias);

  // Limit the file size, so the write fails after the file is truncated.
  struct rlimit Old{};
  ASSERT_EQ(::getrlimit(RLIMIT_FSIZE, &Old), 0);
  const auto OldHandler = std::signal(SIGXFSZ, SIG_IGN);
  struct rlimit Limited = Old;
  Limited.rlim_cur = SizeLimit;
  const bool LimitSet = ::setrlimit(RLIMIT_FSIZE, &Limited) == 0;
  const auto Failed =
      NativeLinker::link(Object, LongWasm, Output, OutputKind::UniversalWasm);
  const bool LimitReset = ::setrlimit(RLIMIT_FSIZE, &Old) == 0;
  std::signal(SIGXFSZ, OldHandler);
  ASSERT_TRUE(LimitSet && LimitReset);
  EXPECT_FALSE(Failed);
  EXPECT_LE(std::filesystem::file_size(Output), SizeLimit);
  EXPECT_TRUE(std::filesystem::equivalent(Output, Alias));

  // The failed link released the lock, so the next link succeeds.
  ASSERT_TRUE(
      NativeLinker::link(Object, LongWasm, Output, OutputKind::UniversalWasm));
  EXPECT_TRUE(std::filesystem::equivalent(Output, Alias));
  EXPECT_EQ(execute(Alias), 7U);
}

TEST_F(LinkerTest, WritesThroughOutputSymlink) {
  const auto Target = Directory / "target.wasm";
  const auto Link = Directory / "link.wasm";
  const auto Object = compileTinyObject(TinyWasm, Directory / "seed.wasm");
  {
    std::ofstream File(Target, std::ios_base::binary);
    File.put(1);
    ASSERT_TRUE(File);
  }
  std::filesystem::create_symlink("target.wasm", Link);

  ASSERT_TRUE(
      NativeLinker::link(Object, TinyWasm, Link, OutputKind::UniversalWasm));
  EXPECT_TRUE(std::filesystem::is_symlink(Link));
  EXPECT_EQ(std::filesystem::read_symlink(Link), "target.wasm");
  EXPECT_EQ(execute(Target), 7U);
  expectNoTemporaryFiles();
}

TEST_F(LinkerTest, CreatesMissingTargetOfSymlinkChain) {
  const auto First = Directory / "first.wasm";
  const auto Second = Directory / "second.wasm";
  const auto Target = Directory / "target.wasm";
  const auto Object = compileTinyObject(TinyWasm, Directory / "seed.wasm");
  std::filesystem::create_symlink("second.wasm", First);
  std::filesystem::create_symlink("target.wasm", Second);

  ASSERT_TRUE(
      NativeLinker::link(Object, TinyWasm, First, OutputKind::UniversalWasm));
  EXPECT_EQ(std::filesystem::read_symlink(First), "second.wasm");
  EXPECT_EQ(std::filesystem::read_symlink(Second), "target.wasm");
  EXPECT_TRUE(std::filesystem::is_regular_file(
      std::filesystem::symlink_status(Target)));
  EXPECT_EQ(execute(Target), 7U);
  expectNoTemporaryFiles();
}

TEST_F(LinkerTest, RefusesReadOnlyOutput) {
  if (::geteuid() == 0) {
    GTEST_SKIP() << "root bypasses file permissions";
  }
  const auto Output = Directory / "readonly.wasm";
  const auto Object = compileTinyObject(TinyWasm, Directory / "seed.wasm");
  const std::vector<WasmEdge::Byte> Sentinel{1, 2, 3, 4};
  {
    std::ofstream File(Output, std::ios_base::binary);
    File.write(reinterpret_cast<const char *>(Sentinel.data()),
               static_cast<std::streamsize>(Sentinel.size()));
    ASSERT_TRUE(File);
  }
  std::filesystem::permissions(Output, std::filesystem::perms::owner_read,
                               std::filesystem::perm_options::replace);

  EXPECT_FALSE(
      NativeLinker::link(Object, TinyWasm, Output, OutputKind::UniversalWasm));
  EXPECT_EQ(readFile(Output), Sentinel);
  expectNoTemporaryFiles();
}

TEST_F(LinkerTest, WritesSpecialOutputInPlace) {
  const std::filesystem::path Output = "/dev/null";
  const auto Object = compileTinyObject(TinyWasm, Directory / "seed.wasm");

  ASSERT_TRUE(
      NativeLinker::link(Object, TinyWasm, Output, OutputKind::UniversalWasm));
  EXPECT_TRUE(std::filesystem::is_character_file(Output));
}

#endif

#if !WASMEDGE_OS_WINDOWS
#if WASMEDGE_OS_MACOS
TEST_F(LinkerTest, RejectsUnsignableMachOOutput) {
  const auto Object =
      compileTinyObject(TinyWasm, Directory / "seed.wasm", true);

  EXPECT_FALSE(
      NativeLinker::link(Object, TinyWasm, "/dev/null", OutputKind::MachO));
  expectNoTemporaryFiles();
}

#endif
#endif

TEST_F(LinkerTest, InvalidObject) {
  // Test invalid input objects.
  //
  //   1.  Reject malformed objects and keep the output.
  //   2.  Reject an archive and keep the output.
  //   3.  Reject an undefined symbol and keep the output.
  //   4.  Reject an undefined symbol with lld.
  //   5.  Link a valid object with lld after the failure.

  // Reject malformed objects and keep the output.
  {
    const auto Output = Directory / "existing.wasm";
    const std::array<WasmEdge::Byte, 3> Existing{1, 2, 3};
    // (module)
    constexpr std::array<WasmEdge::Byte, 8> EmptyWasm{0x00, 0x61, 0x73, 0x6D,
                                                      0x01, 0x00, 0x00, 0x00};
    for (const auto &Object :
         {std::vector<WasmEdge::Byte>{0, 1, 2}, makeNativeObject(true)}) {
      {
        std::ofstream File(Output,
                           std::ios_base::binary | std::ios_base::trunc);
        File.write(reinterpret_cast<const char *>(Existing.data()),
                   Existing.size());
      }
      EXPECT_FALSE(NativeLinker::link(Object, EmptyWasm, Output,
                                      OutputKind::UniversalWasm));
      EXPECT_EQ(readFile(Output), (std::vector<WasmEdge::Byte>(
                                      Existing.begin(), Existing.end())));
      expectNoTemporaryFiles();
    }
  }

  // Reject an archive and keep the output.
  {
    const auto Output = Directory / "existing.wasm";
    const std::array<WasmEdge::Byte, 3> Sentinel{1, 2, 3};
    // (module)
    constexpr std::array<WasmEdge::Byte, 8> EmptyWasm{0x00, 0x61, 0x73, 0x6D,
                                                      0x01, 0x00, 0x00, 0x00};
    const std::string ArchiveMagic = "!<arch>\n";
    const std::vector<WasmEdge::Byte> Archive(ArchiveMagic.begin(),
                                              ArchiveMagic.end());
    {
      std::ofstream File(Output, std::ios_base::binary | std::ios_base::trunc);
      File.write(reinterpret_cast<const char *>(Sentinel.data()),
                 Sentinel.size());
      ASSERT_TRUE(File);
    }
    EXPECT_FALSE(NativeLinker::link(Archive, EmptyWasm, Output,
                                    OutputKind::UniversalWasm));
    EXPECT_EQ(readFile(Output),
              (std::vector<WasmEdge::Byte>(Sentinel.begin(), Sentinel.end())));
    expectNoTemporaryFiles();
  }

  // Reject an undefined symbol and keep the output.
  {
    const auto Output = Directory / "existing.wasm";
    const std::array<WasmEdge::Byte, 3> Sentinel{1, 2, 3};
    // (module)
    constexpr std::array<WasmEdge::Byte, 8> EmptyWasm{0x00, 0x61, 0x73, 0x6D,
                                                      0x01, 0x00, 0x00, 0x00};
    const auto Object =
        makeSemanticObject(llvm::Triple(llvm::Triple::normalize(
                               llvm::sys::getDefaultTargetTriple())),
                           true);
    {
      std::ofstream File(Output, std::ios_base::binary | std::ios_base::trunc);
      File.write(reinterpret_cast<const char *>(Sentinel.data()),
                 Sentinel.size());
      ASSERT_TRUE(File);
    }
    EXPECT_FALSE(NativeLinker::link(Object, EmptyWasm, Output,
                                    OutputKind::UniversalWasm));
    EXPECT_EQ(readFile(Output),
              (std::vector<WasmEdge::Byte>(Sentinel.begin(), Sentinel.end())));
    expectNoTemporaryFiles();
  }

#if defined(WASMEDGE_USE_LLD) &&                                               \
    (!defined(__arm__) || (defined(__ARM_FP) && __ARM_FP != 0))
  // Reject an undefined symbol with lld.
  {
    const auto Output = Directory / "missing" WASMEDGE_LIB_EXTENSION;
    const auto Object =
        makeSemanticObject(llvm::Triple(llvm::Triple::normalize(
                               llvm::sys::getDefaultTargetTriple())),
                           true);
    const WasmEdge::LLVM::MemoryBuffer Buffer(
        LLVMCreateMemoryBufferWithMemoryRangeCopy(
            reinterpret_cast<const char *>(Object.data()), Object.size(),
            "undefined"));
    EXPECT_FALSE(WasmEdge::LLVM::LLD::outputNativeLibrary(Output, Buffer));
    EXPECT_FALSE(std::filesystem::exists(Output));
    expectNoTemporaryFiles();
  }

  // Link a valid object with lld after the failure.
  {
    const auto Output = Directory / "valid" WASMEDGE_LIB_EXTENSION;
    const auto Object = makeObject(llvm::Triple(llvm::Triple::normalize(
                                       llvm::sys::getDefaultTargetTriple())),
                                   false, false, "_DllMainCRTStartup");
    const WasmEdge::LLVM::MemoryBuffer Buffer(
        LLVMCreateMemoryBufferWithMemoryRangeCopy(
            reinterpret_cast<const char *>(Object.data()), Object.size(),
            "valid"));
    EXPECT_TRUE(WasmEdge::LLVM::LLD::outputNativeLibrary(Output, Buffer));
    EXPECT_TRUE(std::filesystem::exists(Output));
  }
#endif
}

TEST_F(LinkerTest, ForeignObject) {
  // Test objects that the host linker does not accept.
  //
  //   1.  Reject an object of another format or architecture.
  //   2.  Reject two concatenated COFF objects.

  // (module)
  constexpr std::array<WasmEdge::Byte, 8> EmptyWasm{0x00, 0x61, 0x73, 0x6D,
                                                    0x01, 0x00, 0x00, 0x00};
  const std::vector<WasmEdge::Byte> Sentinel{1, 2, 3};
  size_t Tested = 0;
  const auto ExpectRejected = [&](const std::vector<WasmEdge::Byte> &Object) {
    ++Tested;
    const auto Missing = Directory / "missing.wasm";
    EXPECT_FALSE(NativeLinker::link(Object, EmptyWasm, Missing,
                                    OutputKind::UniversalWasm));
    EXPECT_FALSE(std::filesystem::exists(Missing));
    const auto Existing = Directory / "existing.wasm";
    {
      std::ofstream File(Existing,
                         std::ios_base::binary | std::ios_base::trunc);
      File.write(reinterpret_cast<const char *>(Sentinel.data()),
                 static_cast<std::streamsize>(Sentinel.size()));
      ASSERT_TRUE(File);
    }
    EXPECT_FALSE(NativeLinker::link(Object, EmptyWasm, Existing,
                                    OutputKind::UniversalWasm));
    EXPECT_EQ(readFile(Existing), Sentinel);
    expectNoTemporaryFiles();
  };

  // Reject an object of another format or architecture.
  {
    struct Case {
      const char *Triple;
      Target Architecture;
      ObjectFormat Format;
    };
    for (const auto &Test : std::array<Case, 4>{
             {{"x86_64-unknown-linux-gnu", Target::X86_64, ObjectFormat::ELF},
              {"aarch64-unknown-linux-gnu", Target::AArch64, ObjectFormat::ELF},
              {"x86_64-apple-macosx", Target::X86_64, ObjectFormat::MachO},
              {"x86_64-pc-windows-msvc", Target::X86_64,
               ObjectFormat::COFF}}}) {
      SCOPED_TRACE(Test.Triple);
      const bool Host = Test.Format == getNativeFormat() &&
                        Test.Architecture == getNativeTarget();
      if (Host || !hasLLVMTarget(Test.Triple)) {
        continue;
      }
      ExpectRejected(makeSemanticObject(llvm::Triple(Test.Triple)));
      ExpectRejected(
          makeAssemblyObject(llvm::Triple(Test.Triple), ".text\nret\n"));
    }
  }

  // Reject two concatenated COFF objects.
  if (hasLLVMTarget("x86_64-pc-windows-msvc")) {
    auto Object = makeAssemblyObject(llvm::Triple("x86_64-pc-windows-msvc"),
                                     ".text\nretq\n");
    const auto Second = Object;
    Object.insert(Object.end(), Second.begin(), Second.end());
    ExpectRejected(Object);
  }
  if (Tested == 0) {
    GTEST_SKIP() << "no LLVM backend for a foreign target";
  }
}

TEST_F(LinkerTest, LinksCrossTargetObjects) {
  struct Case {
    const char *Triple;
    Target Architecture;
    ObjectFormat Format;
    OutputKind Kind;
  };
  const std::array<Case, 8> Cases{{
      {"x86_64-apple-macosx", Target::X86_64, ObjectFormat::MachO,
       OutputKind::MachO},
      {"arm64-apple-macosx", Target::AArch64, ObjectFormat::MachO,
       OutputKind::MachO},
      {"x86_64-pc-windows-msvc", Target::X86_64, ObjectFormat::COFF,
       OutputKind::PE},
      {"aarch64-pc-windows-msvc", Target::AArch64, ObjectFormat::COFF,
       OutputKind::PE},
      {"x86_64-unknown-linux-gnu", Target::X86_64, ObjectFormat::ELF,
       OutputKind::ELF},
      {"aarch64-unknown-linux-gnu", Target::AArch64, ObjectFormat::ELF,
       OutputKind::ELF},
      {"riscv64-unknown-linux-gnu", Target::RISCV64, ObjectFormat::ELF,
       OutputKind::ELF},
      {"s390x-unknown-linux-gnu", Target::S390X, ObjectFormat::ELF,
       OutputKind::ELF},
  }};
  size_t ForeignELF = 0;
  size_t HostUniversal = 0;
  for (const auto &Test : Cases) {
    SCOPED_TRACE(Test.Triple);
    const llvm::Triple Triple(Test.Triple);
    std::string Error;
    if (lookupLLVMTarget(Triple, Error) == nullptr) {
      continue;
    }
    if (Test.Format == ObjectFormat::ELF &&
        Test.Architecture != getNativeTarget()) {
      ++ForeignELF;
    }
    const bool COFF = Test.Format == ObjectFormat::COFF;
    const std::string Directives =
        COFF ? "/EXPORT:version,DATA /EXPORT:intrinsics,DATA "
               "/EXPORT:wasm.code,DATA /EXPORT:wasm.size,DATA"
             : "";
    const auto Object = makeObject(Triple, false, COFF, "f0", Directives, false,
                                   true, "generic", {}, true, false, false,
                                   false, false, false, {}, true, true);
    ASSERT_FALSE(Object.empty());
    // LLVM can omit unwind data for a leaf function, mostly on COFF.
    auto Input =
        llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
            llvm::StringRef(reinterpret_cast<const char *>(Object.data()),
                            Object.size()),
            Test.Triple));
    ASSERT_TRUE(static_cast<bool>(Input));
    const bool HasUnwind = std::any_of(
        (*Input)->section_begin(), (*Input)->section_end(),
        [](const llvm::object::SectionRef &Section) {
          auto Name = getSectionName(Section);
          return Name && Section.getSize() != 0 &&
                 (*Name == ".pdata" || *Name == ".eh_frame" ||
                  *Name == "__eh_frame" || *Name == "__compact_unwind");
        });
    for (const auto Kind : {Test.Kind, OutputKind::UniversalWasm}) {
      const bool Universal = Kind == OutputKind::UniversalWasm;
      const auto Output = Directory / (std::string(Test.Triple) +
                                       (Universal ? ".wasm" : ".so"));
      if (Universal) {
        const bool Host = Test.Architecture == getNativeTarget() &&
                          Test.Format == getNativeFormat();
        EXPECT_EQ(static_cast<bool>(
                      Internal::linkForTarget(Object, TinyWasm, Output, Kind,
                                              Test.Architecture, Test.Format)),
                  Host);
        EXPECT_EQ(std::filesystem::exists(Output), Host);
        if (Host) {
          const auto Metadata = parseAOTMetadata(Output);
          EXPECT_EQ(Metadata.Version, WasmEdge::AOT::kBinaryVersion);
          expectHostAOTHeader(Metadata.OS, Metadata.Arch);
          EXPECT_EQ(Metadata.Codes.size(), 1U);
          EXPECT_EQ(
              std::count_if(Metadata.Sections.begin(), Metadata.Sections.end(),
                            [](const auto &Section) {
                              return std::get<0>(Section) ==
                                     static_cast<uint8_t>(
                                         WasmEdge::AOT::SectionKind::Unwind);
                            }),
              HasUnwind ? 1 : 0);
        }
        HostUniversal += Host ? 1 : 0;
        continue;
      }
      ASSERT_TRUE(Internal::linkForTarget(Object, TinyWasm, Output, Kind,
                                          Test.Architecture, Test.Format));
      auto Image = llvm::object::ObjectFile::createObjectFile(Output.string());
      ASSERT_TRUE(static_cast<bool>(Image));
      const auto *Binary = Image->getBinary();
      EXPECT_EQ(Binary->isMachO(), Test.Format == ObjectFormat::MachO);
      EXPECT_EQ(Binary->isCOFF(), COFF);
      EXPECT_EQ(Binary->isELF(), Test.Format == ObjectFormat::ELF);
      EXPECT_EQ(Binary->getArch(), Triple.getArch());
    }
  }
  // ARM objects carry the float ABI of one host, so no case covers them.
  EXPECT_EQ(HostUniversal, getNativeTarget() == Target::ARM ? 0U : 1U);
  if (ForeignELF == 0) {
    GTEST_SKIP() << "no LLVM backend for a foreign ELF target";
  }
}

TEST_F(LinkerTest, DriverRejectsMismatchedTargetSettings) {
  REQUIRE_LLVM_TARGET("x86_64-apple-macosx");
  // (module)
  constexpr std::array<WasmEdge::Byte, 8> EmptyWasm{0x00, 0x61, 0x73, 0x6D,
                                                    0x01, 0x00, 0x00, 0x00};
  const auto Object = makeSemanticObject(llvm::Triple("x86_64-apple-macosx"));
  ASSERT_FALSE(Object.empty());
  EXPECT_FALSE(Internal::linkForTarget(
      Object, EmptyWasm, Directory / "mismatch.so", OutputKind::ELF,
      Target::X86_64, ObjectFormat::MachO));
  EXPECT_FALSE(Internal::linkForTarget(
      Object, EmptyWasm, Directory / "mismatch.wasm", OutputKind::UniversalWasm,
      Target::X86_64, ObjectFormat::ELF));
  EXPECT_FALSE(Internal::linkForTarget(Object, EmptyWasm, {}, OutputKind::MachO,
                                       Target::X86_64, ObjectFormat::MachO));
}

std::vector<WasmEdge::Byte> makeUnusedNativeObject() {
  return makeObject(llvm::Triple(llvm::Triple::normalize(
                        llvm::sys::getDefaultTargetTriple())),
                    false, false, "f0", {}, false, true, "generic", {}, true,
                    false, false, false, false, false, {}, true, false, false,
                    false, true);
}

TEST_F(LinkerTest, RetainsUnusedAllocatableSections) {
  const auto Object = makeUnusedNativeObject();
  auto Graph = ObjectReader::read(Object, getNativeTarget());
  ASSERT_TRUE(Graph);
  SectionId UnusedTextSection = InvalidSectionId;
  SectionId UnusedDataSection = InvalidSectionId;
  uint64_t UnusedDataOffset = 0;
  uint64_t UnusedDataSize = 0;
  for (const auto &Symbol : Graph->getSymbols()) {
    if (!Symbol.Exported && !Symbol.Global) {
      continue;
    }
    if (Symbol.Name == "unused_function" || Symbol.Name == "_unused_function") {
      UnusedTextSection = Symbol.Section;
    }
    if (Symbol.Name == "unused_data" || Symbol.Name == "_unused_data") {
      UnusedDataSection = Symbol.Section;
      UnusedDataOffset = Symbol.Offset;
      UnusedDataSize = Symbol.Size;
    }
  }
  ASSERT_LT(UnusedTextSection, Graph->getSections().size());
  ASSERT_LT(UnusedDataSection, Graph->getSections().size());
  const auto &UnusedText = Graph->getSections()[UnusedTextSection].Content;
  const auto &UnusedData = UnusedDataMarker;
  EXPECT_EQ(Graph->getSections()[UnusedTextSection].Kind, SectionKind::Text);
  EXPECT_TRUE(
      Graph->getSections()[UnusedDataSection].Kind == SectionKind::Data ||
      Graph->getSections()[UnusedDataSection].Kind == SectionKind::ReadOnly);
  ASSERT_FALSE(UnusedText.empty());
  auto Contains = [](const auto &Bytes, const auto &Marker) {
    return std::search(Bytes.begin(), Bytes.end(), Marker.begin(),
                       Marker.end()) != Bytes.end();
  };
  const auto &UnusedDataContent =
      Graph->getSections()[UnusedDataSection].Content;
  ASSERT_EQ(UnusedDataSize, UnusedData.size());
  ASSERT_LE(UnusedDataOffset, UnusedDataContent.size());
  ASSERT_LE(UnusedDataSize, UnusedDataContent.size() - UnusedDataOffset);
  using Difference = std::vector<WasmEdge::Byte>::difference_type;
  ASSERT_LE(UnusedDataOffset,
            static_cast<uint64_t>(std::numeric_limits<Difference>::max()));
  EXPECT_TRUE(std::equal(UnusedData.begin(), UnusedData.end(),
                         UnusedDataContent.begin() +
                             static_cast<Difference>(UnusedDataOffset)));

  if (Graph->getFormat() == ObjectFormat::MachO) {
    ASSERT_TRUE(convertCompactUnwindToEHFrame(*Graph));
    ASSERT_TRUE(layout(*Graph, 0, 0x4000));
    EXPECT_TRUE(normalizeMachOEHFrame(*Graph));
    EXPECT_TRUE(validateMachOEHFrameCoverage(*Graph));
  }

  const auto Universal = Directory / "retained.wasm";
  ASSERT_TRUE(NativeLinker::link(Object, TinyWasm, Universal,
                                 OutputKind::UniversalWasm));
  const auto Metadata = parseAOTMetadata(Universal);
  bool UniversalText = false;
  bool UniversalData = false;
  for (const auto &Section : Metadata.Sections) {
    const auto &Content = std::get<3>(Section);
    UniversalText |= Contains(Content, UnusedText);
    UniversalData |= Contains(Content, UnusedData);
  }
  EXPECT_TRUE(UniversalText);
  EXPECT_TRUE(UniversalData);

#if WASMEDGE_OS_LINUX
  const auto Native = Directory / "retained.so";
  ASSERT_TRUE(NativeLinker::link(Object, TinyWasm, Native, OutputKind::ELF));
  auto Image = llvm::object::ObjectFile::createObjectFile(Native.string());
  ASSERT_TRUE(static_cast<bool>(Image));
  bool NativeText = false;
  bool NativeData = false;
  for (const auto &Section : Image->getBinary()->sections()) {
    auto Content = Section.getContents();
    ASSERT_TRUE(static_cast<bool>(Content));
    const std::vector<WasmEdge::Byte> Bytes(Content->bytes_begin(),
                                            Content->bytes_end());
    const llvm::object::ELFSectionRef ELFSection(Section);
    NativeText |= Contains(Bytes, UnusedText) &&
                  (ELFSection.getFlags() & llvm::ELF::SHF_ALLOC) != 0 &&
                  (ELFSection.getFlags() & llvm::ELF::SHF_EXECINSTR) != 0;
    NativeData |= Contains(Bytes, UnusedData) &&
                  (ELFSection.getFlags() & llvm::ELF::SHF_ALLOC) != 0 &&
                  (ELFSection.getFlags() & llvm::ELF::SHF_WRITE) != 0;
  }
  EXPECT_TRUE(NativeText);
  EXPECT_TRUE(NativeData);
#endif
}

TEST_F(LinkerTest, InputWasm) {
  // Test the input Wasm of a link.
  //
  //   1.  Reject invalid framing and keep the output.
  //   2.  Accept valid framing without a check of the contents.

  // Reject invalid framing and keep the output.
  {
    const auto Output = Directory / "malformed.wasm";
    const auto Object = compileTinyObject(TinyWasm, Directory / "seed.wasm");
    const std::array<std::vector<WasmEdge::Byte>, 5> Invalid{{
        {0x01, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00},
        {0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00},
        {0x00, 0x61, 0x73, 0x6D, 0x02, 0x00, 0x00, 0x00},
        {0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00, 0x01, 0x02, 0x00},
        {0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00, 0x01, 0x80, 0x80, 0x80,
         0x80, 0x10},
    }};
    for (const auto &Wasm : Invalid) {
      EXPECT_FALSE(
          NativeLinker::link(Object, Wasm, Output, OutputKind::UniversalWasm));
      EXPECT_FALSE(std::filesystem::exists(Output));
      expectNoTemporaryFiles();
    }
  }

  // Accept valid framing without a check of the contents.
  {
    // The module header and two empty type sections.
    constexpr std::array<WasmEdge::Byte, 14> DuplicateTypeSections{
        0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00,
        0x00, 0x01, 0x01, 0x00, 0x01, 0x01, 0x00};
    const auto Object = compileTinyObject(TinyWasm, Directory / "seed.wasm");
    const auto Output = Directory / "validated-input.wasm";

    ASSERT_TRUE(NativeLinker::link(Object, DuplicateTypeSections, Output,
                                   OutputKind::UniversalWasm));
    const auto Bytes = readFile(Output);
    ASSERT_GE(Bytes.size(), DuplicateTypeSections.size());
    EXPECT_TRUE(std::equal(DuplicateTypeSections.begin(),
                           DuplicateTypeSections.end(), Bytes.begin()));
  }
}

TEST_F(LinkerTest, ConcurrentLink) {
  // Test concurrent links.
  //
  //   1.  Publish to different paths and leave no temporary file.
  //   2.  Publish to one path.
  //   3.  Write outputs of different sizes through two hard links of one file.

  // Publish to different paths and leave no temporary file.
  {
    const auto Object = compileTinyObject(TinyWasm, Directory / "seed.wasm");
    std::promise<void> Start;
    const auto Ready = Start.get_future().share();
    auto Link = [&](const char *Name) {
      Ready.wait();
      return NativeLinker::link(Object, TinyWasm, Directory / Name,
                                OutputKind::UniversalWasm);
    };
    auto First = std::async(std::launch::async, Link, "first.wasm");
    auto Second = std::async(std::launch::async, Link, "second.wasm");
    Start.set_value();

    EXPECT_TRUE(First.get());
    EXPECT_TRUE(Second.get());
    EXPECT_EQ(parseAOTMetadata(Directory / "first.wasm").Sections,
              parseAOTMetadata(Directory / "second.wasm").Sections);
    expectNoTemporaryFiles();
  }

  // Publish to one path.
  {
    const auto Output = Directory / "shared.wasm";
    const auto Object = compileTinyObject(TinyWasm, Directory / "seed.wasm");
    std::promise<void> Start;
    const auto Ready = Start.get_future().share();
    auto Link = [&] {
      Ready.wait();
      return NativeLinker::link(Object, TinyWasm, Output,
                                OutputKind::UniversalWasm);
    };
    auto First = std::async(std::launch::async, Link);
    auto Second = std::async(std::launch::async, Link);
    Start.set_value();

    EXPECT_TRUE(First.get());
    EXPECT_TRUE(Second.get());
    EXPECT_EQ(execute(Output), 7U);
    expectNoTemporaryFiles();
  }

  // Write outputs of different sizes through two hard links of one file.
  {
    constexpr unsigned Rounds = 32;
    constexpr uint32_t PaddingSize = UINT32_C(1) << 20;
    const auto Object = compileTinyObject(TinyWasm, Directory / "seed.wasm");
    // A custom section with an empty name and zeros makes the long input.
    std::vector<WasmEdge::Byte> LongWasm(TinyWasm.begin(), TinyWasm.end());
    Writer LongWriter(LongWasm);
    ASSERT_TRUE(LongWriter.writeByte(0));
    ASSERT_TRUE(LongWriter.writeULEB(PaddingSize));
    ASSERT_TRUE(LongWriter.writeZeros(PaddingSize));
    ASSERT_TRUE(LongWriter.flush());
    const auto Short = Directory / "short.wasm";
    const auto Long = Directory / "long.wasm";
    const auto Output = Directory / "linked.wasm";
    const auto Alias = Directory / "linked-alias.wasm";
    ASSERT_TRUE(
        NativeLinker::link(Object, TinyWasm, Short, OutputKind::UniversalWasm));
    ASSERT_TRUE(
        NativeLinker::link(Object, LongWasm, Long, OutputKind::UniversalWasm));
    const auto ShortBytes = readFile(Short);
    const auto LongBytes = readFile(Long);
    std::filesystem::copy_file(Short, Output);
    std::filesystem::create_hard_link(Output, Alias);
    for (unsigned Round = 0; Round < Rounds; ++Round) {
      std::promise<void> Start;
      const auto Ready = Start.get_future().share();
      auto Link = [&](const auto &Wasm, const std::filesystem::path &Path) {
        Ready.wait();
        return NativeLinker::link(Object, Wasm, Path,
                                  OutputKind::UniversalWasm);
      };
      auto First = std::async(std::launch::async,
                              [&] { return Link(TinyWasm, Output); });
      auto Second =
          std::async(std::launch::async, [&] { return Link(LongWasm, Alias); });
      Start.set_value();
      EXPECT_TRUE(First.get());
      EXPECT_TRUE(Second.get());
      const auto Bytes = readFile(Output);
      ASSERT_TRUE(Bytes == ShortBytes || Bytes == LongBytes);
      ASSERT_TRUE(std::filesystem::equivalent(Output, Alias));
    }
    expectNoTemporaryFiles();
  }
}

void expectMachOBuildVersionsEqual(
    const std::vector<MachOBuildVersion> &Actual,
    const std::vector<MachOBuildVersion> &Expected) {
  ASSERT_EQ(Actual.size(), Expected.size());
  for (size_t I = 0; I < Expected.size(); ++I) {
    EXPECT_EQ(Actual[I].Platform, Expected[I].Platform);
    EXPECT_EQ(Actual[I].VersionMin, Expected[I].VersionMin);
    EXPECT_EQ(Actual[I].MinimumOS, Expected[I].MinimumOS);
    EXPECT_EQ(Actual[I].SDK, Expected[I].SDK);
    ASSERT_EQ(Actual[I].Tools.size(), Expected[I].Tools.size());
    for (size_t J = 0; J < Expected[I].Tools.size(); ++J) {
      EXPECT_EQ(Actual[I].Tools[J].Tool, Expected[I].Tools[J].Tool);
      EXPECT_EQ(Actual[I].Tools[J].Version, Expected[I].Tools[J].Version);
    }
  }
}

TEST_F(LinkerTest, LinksGeneratedMacOSObjects) {
  size_t Tested = 0;
  for (const auto &Test : std::array<ObjectArchitectureCase, 3>{
           {{"x86_64-apple-macosx10.13.0", Target::X86_64},
            {"x86_64-apple-macosx10.15.0", Target::X86_64},
            {"arm64-apple-macosx10.15.0", Target::AArch64}}}) {
    SCOPED_TRACE(Test.Triple);
    if (!hasLLVMTarget(Test.Triple)) {
      continue;
    }
    ++Tested;
    const auto Triple = Test.Triple;
    const auto Architecture = Test.Architecture;
    const auto Object =
        makeObject(llvm::Triple(Triple), false, false, "f0", {}, false, false,
                   "generic", {}, true, false, false, false, false, false, {},
                   true, true, false, false, false, true);
    auto Parsed =
        llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
            llvm::StringRef(reinterpret_cast<const char *>(Object.data()),
                            Object.size()),
            "generated.o"));
    ASSERT_TRUE(static_cast<bool>(Parsed));
    std::set<std::string> InputSections;
    for (const auto &Section : (*Parsed)->sections()) {
      auto Name = getSectionName(Section);
      ASSERT_TRUE(static_cast<bool>(Name));
      InputSections.emplace(Name->str());
    }
    EXPECT_EQ(InputSections.count("__compact_unwind") != 0,
              Architecture == Target::AArch64)
        << Triple;
    EXPECT_EQ(InputSections.count("__eh_frame") != 0,
              Architecture == Target::X86_64)
        << Triple;
    auto Graph = ObjectReader::read(Object, Architecture);
    ASSERT_TRUE(Graph) << Triple;
    const auto InputBuildVersions = Graph->getMachOBuildVersions();
#if LLVM_VERSION_MAJOR < 11
#else
    ASSERT_FALSE(InputBuildVersions.empty()) << Triple;
#endif
    const bool HasCompact = !Graph->getCompactUnwind().empty();
    const bool NeedsDwarf = std::any_of(
        Graph->getCompactUnwind().begin(), Graph->getCompactUnwind().end(),
        [](const auto &Record) { return Record.FDE.has_value(); });
    const bool HasInputEHFrame =
        std::any_of(Graph->getSections().begin(), Graph->getSections().end(),
                    [](const auto &Section) {
                      return Section.Purpose == SectionPurpose::EHFrame;
                    });
    if (HasCompact) {
      ASSERT_TRUE(Graph->pruneUnreferencedMachOEHFrame()) << Triple;
    }
    if (!Graph->getCompactUnwind().empty()) {
      ASSERT_TRUE(reserveMachOUnwindInfo(*Graph)) << Triple;
    }
    ASSERT_TRUE(MachOWriter::layout(*Graph)) << Triple;
    ASSERT_TRUE(normalizeMachOEHFrame(*Graph)) << Triple;
    ASSERT_TRUE(validateMachOEHFrameCoverage(*Graph)) << Triple;
    ASSERT_TRUE(applyRelocations(*Graph)) << Triple;
    if (!Graph->getCompactUnwind().empty()) {
      ASSERT_TRUE(populateMachOUnwindInfo(*Graph)) << Triple;
      const auto Unwind =
          std::find_if(Graph->getSections().begin(), Graph->getSections().end(),
                       [](const auto &Section) {
                         return Section.Purpose == SectionPurpose::UnwindInfo;
                       });
      ASSERT_NE(Unwind, Graph->getSections().end()) << Triple;
    }
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(MachOWriter::write(*Graph, Output)) << Triple;
    auto Image =
        llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
            llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                            Bytes.size()),
            "generated.dylib"));
    ASSERT_TRUE(static_cast<bool>(Image))
        << Triple << " " << llvm::toString(Image.takeError());
    const auto *MachO = llvm::dyn_cast<llvm::object::MachOObjectFile>(&**Image);
    ASSERT_NE(MachO, nullptr) << Triple;
    std::vector<MachOBuildVersion> OutputBuildVersions;
    for (const auto &Command : MachO->load_commands()) {
      if (Command.C.cmd == llvm::MachO::LC_VERSION_MIN_MACOSX) {
        const auto VersionMin = MachO->getVersionMinLoadCommand(Command);
        OutputBuildVersions.push_back(
            MachOBuildVersion{llvm::MachO::PLATFORM_MACOS,
                              VersionMin.version,
                              VersionMin.sdk,
                              {},
                              true});
        continue;
      }
      if (Command.C.cmd != llvm::MachO::LC_BUILD_VERSION) {
        continue;
      }
      const WasmEdge::Span<const WasmEdge::Byte> CommandBytes(
          reinterpret_cast<const WasmEdge::Byte *>(Command.Ptr),
          Command.C.cmdsize);
      auto Version =
          Internal::parseMachOBuildVersion(CommandBytes, Endianness::Little);
      ASSERT_TRUE(Version) << Triple;
      OutputBuildVersions.push_back(std::move(*Version));
    }
    expectMachOBuildVersionsEqual(OutputBuildVersions, InputBuildVersions);
    bool HasEHFrame = false;
    std::vector<WasmEdge::Byte> FinalUnwind;
    for (const auto &Section : (*Image)->sections()) {
      auto Name = getSectionName(Section);
      ASSERT_TRUE(static_cast<bool>(Name));
      HasEHFrame |= *Name == "__eh_frame";
      if (*Name == "__unwind_info") {
        auto Content = Section.getContents();
        ASSERT_TRUE(static_cast<bool>(Content));
        FinalUnwind.assign(Content->bytes_begin(), Content->bytes_end());
      }
    }
    EXPECT_EQ(HasEHFrame, HasInputEHFrame && (!HasCompact || NeedsDwarf))
        << Triple;
    EXPECT_EQ(!FinalUnwind.empty(), HasCompact) << Triple;
    if (HasCompact) {
      const auto FunctionOffsets = getMachOUnwindFunctionStarts(FinalUnwind);
      ASSERT_TRUE(FunctionOffsets) << Triple;
      for (const std::string_view Name : {"_f0", "_t0"}) {
        const auto Symbol =
            std::find_if(Graph->getSymbols().begin(), Graph->getSymbols().end(),
                         [&](const auto &Value) { return Value.Name == Name; });
        ASSERT_NE(Symbol, Graph->getSymbols().end()) << Triple << " " << Name;
        const auto Address = static_cast<uint32_t>(
            Graph->getSections()[Symbol->Section].Address + Symbol->Offset);
        EXPECT_NE(std::find(FunctionOffsets->begin(), FunctionOffsets->end(),
                            Address),
                  FunctionOffsets->end())
            << Triple << " " << Name;
      }
    }
  }
  if (Tested == 0) {
    GTEST_SKIP() << "no LLVM backend for the tested targets";
  }
}

TEST_F(LinkerTest, LinksGeneratedWindowsObjects) {
  size_t Tested = 0;
  for (const auto &Test : std::array<ObjectArchitectureCase, 2>{
           {{"x86_64-pc-windows-msvc", Target::X86_64},
            {"aarch64-pc-windows-msvc", Target::AArch64}}}) {
    SCOPED_TRACE(Test.Triple);
    if (!hasLLVMTarget(Test.Triple)) {
      continue;
    }
    ++Tested;
    const auto Triple = Test.Triple;
    const auto Architecture = Test.Architecture;
    const auto Object = makeObject(
        llvm::Triple(Triple), false, false, "f0", "/EXPORT:f0 /EXPORT:value",
        false, false, "generic", {}, true, true, false, false, true);
    auto Graph = ObjectReader::read(Object, Architecture);
    ASSERT_TRUE(Graph) << Triple;
    const std::set<uint32_t> Allowed =
        Architecture == Target::X86_64
            ? std::set<uint32_t>{llvm::COFF::IMAGE_REL_AMD64_ADDR64,
                                 llvm::COFF::IMAGE_REL_AMD64_ADDR32NB,
                                 llvm::COFF::IMAGE_REL_AMD64_REL32,
                                 llvm::COFF::IMAGE_REL_AMD64_REL32_1,
                                 llvm::COFF::IMAGE_REL_AMD64_REL32_2,
                                 llvm::COFF::IMAGE_REL_AMD64_REL32_3,
                                 llvm::COFF::IMAGE_REL_AMD64_REL32_4,
                                 llvm::COFF::IMAGE_REL_AMD64_REL32_5}
            : std::set<uint32_t>{llvm::COFF::IMAGE_REL_ARM64_ADDR64,
                                 llvm::COFF::IMAGE_REL_ARM64_ADDR32NB,
                                 llvm::COFF::IMAGE_REL_ARM64_BRANCH26,
                                 llvm::COFF::IMAGE_REL_ARM64_PAGEBASE_REL21,
                                 llvm::COFF::IMAGE_REL_ARM64_PAGEOFFSET_12A,
                                 llvm::COFF::IMAGE_REL_ARM64_PAGEOFFSET_12L};
    const std::set<uint32_t> Core =
        Architecture == Target::X86_64
            ? std::set<uint32_t>{llvm::COFF::IMAGE_REL_AMD64_ADDR64,
                                 llvm::COFF::IMAGE_REL_AMD64_ADDR32NB,
                                 llvm::COFF::IMAGE_REL_AMD64_REL32}
            : std::set<uint32_t>{llvm::COFF::IMAGE_REL_ARM64_ADDR64,
                                 llvm::COFF::IMAGE_REL_ARM64_ADDR32NB,
                                 llvm::COFF::IMAGE_REL_ARM64_BRANCH26,
                                 llvm::COFF::IMAGE_REL_ARM64_PAGEBASE_REL21};
    const std::set<uint32_t> Expected =
        Architecture == Target::X86_64
            ? Core
            : std::set<uint32_t>{llvm::COFF::IMAGE_REL_ARM64_ADDR64,
                                 llvm::COFF::IMAGE_REL_ARM64_ADDR32NB,
                                 llvm::COFF::IMAGE_REL_ARM64_BRANCH26,
                                 llvm::COFF::IMAGE_REL_ARM64_PAGEBASE_REL21,
                                 llvm::COFF::IMAGE_REL_ARM64_PAGEOFFSET_12L};
    std::set<uint32_t> Actual;
    for (const auto &Relocation : Graph->getRelocations()) {
      Actual.insert(Relocation.Type);
      EXPECT_EQ(Relocation.PatchSize,
                Relocation.Type == llvm::COFF::IMAGE_REL_AMD64_ADDR64 ||
                        Relocation.Type == llvm::COFF::IMAGE_REL_ARM64_ADDR64
                    ? 8
                    : 4);
    }
    EXPECT_TRUE(std::includes(Allowed.begin(), Allowed.end(), Actual.begin(),
                              Actual.end()))
        << Triple;
    EXPECT_TRUE(
        std::includes(Actual.begin(), Actual.end(), Core.begin(), Core.end()))
        << Triple;
    EXPECT_EQ(Actual, Expected) << Triple;
    auto RawObject =
        llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
            llvm::StringRef(reinterpret_cast<const char *>(Object.data()),
                            Object.size()),
            "generated.obj"));
    ASSERT_TRUE(static_cast<bool>(RawObject));
    for (const auto &Symbol : (*RawObject)->symbols()) {
      auto Name = Symbol.getName();
      ASSERT_TRUE(static_cast<bool>(Name));
      EXPECT_NE(*Name, "_fltused");
      EXPECT_NE(*Name, "_DllMainCRTStartup");
    }
    ASSERT_TRUE(PEWriter::layout(*Graph)) << Triple;
    ASSERT_TRUE(applyRelocations(*Graph)) << Triple;
    ASSERT_FALSE(Graph->getRebases().empty()) << Triple;
    for (const auto &Rebase : Graph->getRebases()) {
      EXPECT_EQ(Rebase.Width, 8U);
      EXPECT_EQ(
          Rebase.Type,
          Architecture == Target::X86_64
              ? static_cast<uint32_t>(llvm::COFF::IMAGE_REL_AMD64_ADDR64)
              : static_cast<uint32_t>(llvm::COFF::IMAGE_REL_ARM64_ADDR64));
    }
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(PEWriter::write(*Graph, "generated.dll", Output)) << Triple;
    auto Image =
        llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
            llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                            Bytes.size()),
            "generated.dll"));
    ASSERT_TRUE(static_cast<bool>(Image))
        << Triple << " " << llvm::toString(Image.takeError());
    const auto *PE = llvm::dyn_cast<llvm::object::COFFObjectFile>(&**Image);
    ASSERT_NE(PE, nullptr);
    EXPECT_EQ(PE->import_directory_begin(), PE->import_directory_end());
    auto Read = [&](size_t Offset, uint8_t Width) {
      uint64_t Result = 0;
      for (uint8_t I = 0; I < Width; ++I) {
        Result |= static_cast<uint64_t>(Bytes[Offset + I]) << (I * 8);
      }
      return Result;
    };
    const uint32_t HeaderOffset = static_cast<uint32_t>(Read(0x3C, 4));
    const size_t Optional = HeaderOffset + 24;
    EXPECT_EQ(Read(Optional + 16, 4), 0U);
    for (const size_t Index : {size_t{1}, size_t{12}}) {
      EXPECT_EQ(Read(Optional + 112 + Index * 8, 8), 0U);
    }
    std::set<std::string> Exports;
    for (const auto &Export : PE->export_directories()) {
      llvm::StringRef Name;
      ASSERT_FALSE(Export.getSymbolName(Name));
      Exports.emplace(Name.str());
    }
    EXPECT_EQ(Exports, (std::set<std::string>{"f0", "value"}));
    EXPECT_FALSE(Exports.count("_fltused"));
    EXPECT_FALSE(Exports.count("_DllMainCRTStartup"));
  }
  if (Tested == 0) {
    GTEST_SKIP() << "no LLVM backend for the tested targets";
  }
}

const Symbol *findGraphSymbol(const LinkGraph &Graph, std::string_view Name) {
  const auto Found =
      std::find_if(Graph.getSymbols().begin(), Graph.getSymbols().end(),
                   [&](const auto &Value) {
                     return Value.Name == Name ||
                            (!Value.Name.empty() && Value.Name[0] == '_' &&
                             std::string_view(Value.Name).substr(1) == Name);
                   });
  return Found == Graph.getSymbols().end() ? nullptr : &*Found;
}

std::vector<WasmEdge::Byte> makeConstantDataObject(const llvm::Triple &Triple) {
  return makeObject(
      Triple, false, false, "f0",
      Triple.isOSBinFormatCOFF() ? "/EXPORT:f0 /EXPORT:value" : "", false,
      false, "generic", {}, true, true, false, false, true, false, {}, true);
}

TEST_F(LinkerTest, PEConstantsStayReadOnly) {
  size_t Tested = 0;
  for (const auto &Test : std::array<ObjectArchitectureCase, 2>{
           {{"x86_64-pc-windows-msvc", Target::X86_64},
            {"aarch64-pc-windows-msvc", Target::AArch64}}}) {
    SCOPED_TRACE(Test.Triple);
    if (!hasLLVMTarget(Test.Triple)) {
      continue;
    }
    ++Tested;
    const auto Triple = Test.Triple;
    auto Graph = ObjectReader::read(
        makeConstantDataObject(llvm::Triple(Triple)), Test.Architecture);
    ASSERT_TRUE(Graph) << Triple;
    const auto *Version = findGraphSymbol(*Graph, "version");
    const auto *Table = findGraphSymbol(*Graph, "table");
    const auto *Value = findGraphSymbol(*Graph, "value");
    ASSERT_NE(Version, nullptr) << Triple;
    ASSERT_NE(Table, nullptr) << Triple;
    ASSERT_NE(Value, nullptr) << Triple;
    EXPECT_EQ(Graph->getSections()[Version->Section].Kind,
              SectionKind::ReadOnly)
        << Triple;
    EXPECT_EQ(Graph->getSections()[Table->Section].Kind, SectionKind::ReadOnly)
        << Triple;
    EXPECT_EQ(Graph->getSections()[Value->Section].Kind, SectionKind::Data)
        << Triple;

    ASSERT_TRUE(PEWriter::layout(*Graph)) << Triple;
    ASSERT_TRUE(applyRelocations(*Graph)) << Triple;
    EXPECT_TRUE(std::any_of(Graph->getRebases().begin(),
                            Graph->getRebases().end(),
                            [&](const auto &Rebase) {
                              return Rebase.Section == Table->Section &&
                                     Rebase.Offset == Table->Offset;
                            }))
        << Triple;
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(PEWriter::write(*Graph, "constants.dll", Output)) << Triple;
    auto Image =
        llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
            llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                            Bytes.size()),
            "constants.dll"));
    ASSERT_TRUE(static_cast<bool>(Image))
        << Triple << " " << llvm::toString(Image.takeError());
    const auto *PE = llvm::dyn_cast<llvm::object::COFFObjectFile>(&**Image);
    ASSERT_NE(PE, nullptr) << Triple;
    const uint64_t ImageBase = PE->getImageBase();
    const auto RVAOf = [&](const Symbol &Item) {
      return static_cast<uint32_t>(Graph->getSections()[Item.Section].Address +
                                   Item.Offset - ImageBase);
    };
    const auto OutputSection =
        [&](uint32_t RVA) -> const llvm::object::coff_section * {
      for (const auto &Section : (*Image)->sections()) {
        const auto *Header = PE->getCOFFSection(Section);
        if (RVA >= Header->VirtualAddress &&
            RVA - Header->VirtualAddress < Header->VirtualSize) {
          return Header;
        }
      }
      return nullptr;
    };
    constexpr uint32_t Writable = llvm::COFF::IMAGE_SCN_MEM_WRITE;
    for (const auto *Constant : {Version, Table}) {
      const auto *Header = OutputSection(RVAOf(*Constant));
      ASSERT_NE(Header, nullptr) << Triple << " " << Constant->Name;
      EXPECT_EQ(llvm::StringRef(Header->Name, 6), ".rdata")
          << Triple << " " << Constant->Name;
      EXPECT_EQ(Header->Characteristics & Writable, 0U)
          << Triple << " " << Constant->Name;
      EXPECT_NE(Header->Characteristics & llvm::COFF::IMAGE_SCN_MEM_READ, 0U)
          << Triple << " " << Constant->Name;
    }
    const auto *DataHeader = OutputSection(RVAOf(*Value));
    ASSERT_NE(DataHeader, nullptr) << Triple;
    EXPECT_NE(DataHeader->Characteristics & Writable, 0U) << Triple;

    auto Read = [&](size_t Offset, uint8_t Width) {
      uint64_t Result = 0;
      for (uint8_t I = 0; I < Width; ++I) {
        Result |= static_cast<uint64_t>(Bytes[Offset + I]) << (I * 8);
      }
      return Result;
    };
    const size_t Optional = static_cast<size_t>(Read(0x3C, 4)) + 24;
    constexpr size_t BaseRelocationDirectory = 5;
    const auto RelocationRVA = static_cast<uint32_t>(
        Read(Optional + 112 + BaseRelocationDirectory * 8, 4));
    const auto RelocationSize = static_cast<uint32_t>(
        Read(Optional + 112 + BaseRelocationDirectory * 8 + 4, 4));
    const auto *RelocationHeader = OutputSection(RelocationRVA);
    ASSERT_NE(RelocationHeader, nullptr) << Triple;
    const size_t RelocationOffset = RelocationHeader->PointerToRawData +
                                    RelocationRVA -
                                    RelocationHeader->VirtualAddress;
    ASSERT_LE(RelocationOffset + RelocationSize, Bytes.size()) << Triple;
    std::set<uint32_t> Rebased;
    for (size_t Block = RelocationOffset;
         Block + 8 <= RelocationOffset + RelocationSize;) {
      const auto Page = static_cast<uint32_t>(Read(Block, 4));
      const auto BlockSize = static_cast<uint32_t>(Read(Block + 4, 4));
      ASSERT_GE(BlockSize, 8U) << Triple;
      for (size_t Entry = Block + 8; Entry < Block + BlockSize; Entry += 2) {
        const auto Raw = static_cast<uint16_t>(Read(Entry, 2));
        if ((Raw >> 12) == llvm::COFF::IMAGE_REL_BASED_DIR64) {
          Rebased.insert(Page + (Raw & 0xFFF));
        }
      }
      Block += BlockSize;
    }
    EXPECT_EQ(Rebased.count(RVAOf(*Table)), 1U) << Triple;
  }
  if (Tested == 0) {
    GTEST_SKIP() << "no LLVM backend for the tested targets";
  }
}

std::string getSegmentName(const llvm::MachO::segment_command_64 &Segment) {
  return std::string(Segment.segname,
                     strnlen(Segment.segname, sizeof(Segment.segname)));
}

TEST_F(LinkerTest, MachOConstantsStayReadOnly) {
  size_t Tested = 0;
  for (const auto &Test : std::array<ObjectArchitectureCase, 3>{
           {{"x86_64-apple-macosx10.13.0", Target::X86_64},
            {"x86_64-apple-macosx10.15.0", Target::X86_64},
            {"arm64-apple-macosx10.15.0", Target::AArch64}}}) {
    SCOPED_TRACE(Test.Triple);
    if (!hasLLVMTarget(Test.Triple)) {
      continue;
    }
    ++Tested;
    const auto Triple = Test.Triple;
    const auto Object = makeConstantDataObject(llvm::Triple(Triple));
    auto Parsed =
        llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
            llvm::StringRef(reinterpret_cast<const char *>(Object.data()),
                            Object.size()),
            "constants.o"));
    ASSERT_TRUE(static_cast<bool>(Parsed));
    std::set<std::string> InputSections;
    for (const auto &Section : (*Parsed)->sections()) {
      const auto *MachO = llvm::cast<llvm::object::MachOObjectFile>(&**Parsed);
      auto Name = getSectionName(Section);
      ASSERT_TRUE(static_cast<bool>(Name));
      InputSections.emplace(
          MachO->getSectionFinalSegmentName(Section.getRawDataRefImpl()).str() +
          "," + Name->str());
    }
    EXPECT_TRUE(InputSections.count("__TEXT,__const")) << Triple;
    EXPECT_TRUE(InputSections.count("__DATA,__const")) << Triple;

    auto Graph = ObjectReader::read(Object, Test.Architecture);
    ASSERT_TRUE(Graph) << Triple;
    const auto *Version = findGraphSymbol(*Graph, "version");
    const auto *Table = findGraphSymbol(*Graph, "table");
    const auto *Value = findGraphSymbol(*Graph, "value");
    ASSERT_NE(Version, nullptr) << Triple;
    ASSERT_NE(Table, nullptr) << Triple;
    ASSERT_NE(Value, nullptr) << Triple;
    EXPECT_EQ(Graph->getSections()[Version->Section].Kind,
              SectionKind::ReadOnly)
        << Triple;
    EXPECT_EQ(Graph->getSections()[Table->Section].Kind, SectionKind::ReadOnly)
        << Triple;
    EXPECT_EQ(Graph->getSections()[Value->Section].Kind, SectionKind::Data)
        << Triple;

    if (!Graph->getCompactUnwind().empty()) {
      ASSERT_TRUE(Graph->pruneUnreferencedMachOEHFrame()) << Triple;
      ASSERT_TRUE(reserveMachOUnwindInfo(*Graph)) << Triple;
    }
    ASSERT_TRUE(MachOWriter::layout(*Graph)) << Triple;
    ASSERT_TRUE(normalizeMachOEHFrame(*Graph)) << Triple;
    ASSERT_TRUE(validateMachOEHFrameCoverage(*Graph)) << Triple;
    ASSERT_TRUE(applyRelocations(*Graph)) << Triple;
    if (!Graph->getCompactUnwind().empty()) {
      ASSERT_TRUE(populateMachOUnwindInfo(*Graph)) << Triple;
    }
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(MachOWriter::write(*Graph, Output)) << Triple;
    auto Image =
        llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
            llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                            Bytes.size()),
            "constants.dylib"));
    ASSERT_TRUE(static_cast<bool>(Image))
        << Triple << " " << llvm::toString(Image.takeError());
    auto *MachO = llvm::dyn_cast<llvm::object::MachOObjectFile>(&**Image);
    ASSERT_NE(MachO, nullptr) << Triple;
    const auto AddressOf = [&](const Symbol &Item) {
      return Graph->getSections()[Item.Section].Address + Item.Offset;
    };
    const auto SegmentOf = [&](uint64_t Address)
        -> std::optional<llvm::MachO::segment_command_64> {
      for (const auto &Command : MachO->load_commands()) {
        if (Command.C.cmd != llvm::MachO::LC_SEGMENT_64) {
          continue;
        }
        const auto Segment = MachO->getSegment64LoadCommand(Command);
        if (Address >= Segment.vmaddr &&
            Address - Segment.vmaddr < Segment.vmsize) {
          return Segment;
        }
      }
      return std::nullopt;
    };
    constexpr uint32_t SegmentReadOnly = 0x10;
    for (const auto *Constant : {Version, Table}) {
      const auto Segment = SegmentOf(AddressOf(*Constant));
      ASSERT_TRUE(Segment) << Triple << " " << Constant->Name;
      EXPECT_EQ(getSegmentName(*Segment), "__DATA_CONST")
          << Triple << " " << Constant->Name;
      EXPECT_EQ(Segment->flags & SegmentReadOnly, SegmentReadOnly)
          << Triple << " " << Constant->Name;
      EXPECT_EQ(Segment->initprot & llvm::MachO::VM_PROT_EXECUTE, 0U)
          << Triple << " " << Constant->Name;
    }
    const auto DataSegment = SegmentOf(AddressOf(*Value));
    ASSERT_TRUE(DataSegment) << Triple;
    EXPECT_EQ(getSegmentName(*DataSegment), "__DATA") << Triple;
    EXPECT_EQ(DataSegment->flags & SegmentReadOnly, 0U) << Triple;

    llvm::Error Error = llvm::Error::success();
    std::set<std::pair<std::string, uint64_t>> Rebased;
    for (const auto &Entry : MachO->rebaseTable(Error)) {
      Rebased.emplace(Entry.segmentName().str(), Entry.address());
    }
    ASSERT_FALSE(static_cast<bool>(Error))
        << Triple << " " << llvm::toString(std::move(Error));
    EXPECT_EQ(Rebased.count({"__DATA_CONST", AddressOf(*Table)}), 1U) << Triple;
  }
  if (Tested == 0) {
    GTEST_SKIP() << "no LLVM backend for the tested targets";
  }
}

TEST_F(LinkerTest, RejectsUnusableOutputPaths) {
  const auto Object = compileTinyObject(TinyWasm, Directory / "seed.wasm");
  EXPECT_FALSE(
      NativeLinker::link(Object, TinyWasm, {}, OutputKind::UniversalWasm));
  const auto Missing = Directory / "missing";
  EXPECT_FALSE(NativeLinker::link(Object, TinyWasm, Missing / "output.wasm",
                                  OutputKind::UniversalWasm));
  EXPECT_FALSE(std::filesystem::exists(Missing));
#if !WASMEDGE_OS_WINDOWS
  if (::geteuid() == 0) {
    GTEST_SKIP() << "permission checks do not apply to root";
  }
  const auto ReadOnly = Directory / "read-only";
  ASSERT_TRUE(std::filesystem::create_directory(ReadOnly));
  std::filesystem::permissions(ReadOnly,
                               std::filesystem::perms::owner_read |
                                   std::filesystem::perms::owner_exec,
                               std::filesystem::perm_options::replace);
  EXPECT_FALSE(NativeLinker::link(Object, TinyWasm, ReadOnly / "output.wasm",
                                  OutputKind::UniversalWasm));
  std::filesystem::permissions(ReadOnly, std::filesystem::perms::owner_all,
                               std::filesystem::perm_options::replace);
  EXPECT_TRUE(std::filesystem::is_empty(ReadOnly));
#endif
}

} // namespace
