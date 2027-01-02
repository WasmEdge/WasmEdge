// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "llvm/codegen.h"

#include "common/defines.h"
#include "data.h"
#include "linker/native_linker.h"
#include "llvm.h"
#include "runtime_libcalls.h"
#ifdef WASMEDGE_USE_LLD
#include "lld.h"
#endif

#include <filesystem>
#include <fstream>
#include <system_error>

namespace LLVM = WasmEdge::LLVM;
using namespace std::literals;

namespace {

using namespace WasmEdge;

#if WASMEDGE_OS_MACOS
// Get current SDK version in pair
std::pair<uint32_t, uint32_t> getSDKVersionPair() noexcept {
  // TODO: parse SDKSettings.json to get real version
  return {UINT32_C(12), UINT32_C(1)};
}
#endif

#ifdef WASMEDGE_USE_LLD
bool hasDebugInfo(const LLVM::Module &M) noexcept {
  constexpr auto Name = "llvm.dbg.cu"sv;
  return LLVMGetNamedMetadata(M.unwrap(), Name.data(), Name.size()) != nullptr;
}
#endif

// Files that the dump option writes in the current directory.
constexpr const char *DumpIRName = "wasm.ll";
constexpr const char *DumpOptIRName = "wasm-opt.ll";
constexpr const char *DumpObjectName = "wasm.o";

// Whether both paths name one file, which may not exist yet.
bool isSameFile(const std::filesystem::path &L,
                const std::filesystem::path &R) noexcept {
  std::error_code Error;
  if (std::filesystem::equivalent(L, R, Error)) {
    return true;
  }
  const auto Left = std::filesystem::absolute(L, Error);
  if (Error) {
    return false;
  }
  const auto Right = std::filesystem::absolute(R, Error);
  return !Error && Left.lexically_normal() == Right.lexically_normal();
}

} // namespace

namespace WasmEdge::LLVM {

Expect<void> CodeGen::checkDumpPaths(
    const std::filesystem::path &InputPath,
    const std::filesystem::path &OutputPath) const noexcept {
  if (!Conf.getCompilerConfigure().isDumpIR()) {
    return {};
  }
  for (const auto *Name : {DumpIRName, DumpOptIRName, DumpObjectName}) {
    for (const auto *Path : {&InputPath, &OutputPath}) {
      if (!Path->empty() && isSameFile(*Path, Name)) {
        spdlog::error("The dump option writes {} in the current directory, "
                      "which is also the {} file."sv,
                      Name, Path == &InputPath ? "input"sv : "output"sv);
        return Unexpect(ErrCode::Value::IllegalPath);
      }
    }
  }
  return {};
}

bool CodeGen::usesNativeLinker(
    [[maybe_unused]] const Configure &Conf) noexcept {
#ifdef WASMEDGE_USE_LLD
  return Conf.getCompilerConfigure().isNativeLinker();
#else
  return true;
#endif
}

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
#ifdef WASMEDGE_USE_LLD
  const bool NativeLinker = D.extract().NativeLinker;
  if (!NativeLinker) {
    LLD::prepareModule(LLContext, LLModule);
  }
#else
  const bool NativeLinker = true;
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
    if (auto ErrorMessage = LLModule.printModuleToFile(DumpIRName);
        unlikely(ErrorMessage)) {
      spdlog::error("{} open error:{}"sv, DumpIRName,
                    ErrorMessage.string_view());
      return WasmEdge::Unexpect(WasmEdge::ErrCode::Value::IllegalPath);
    }
  }

  spdlog::info("codegen start"sv);
  if (Conf.getCompilerConfigure().isDumpIR()) {
    if (auto ErrorMessage = LLModule.printModuleToFile(DumpOptIRName)) {
      // TODO:return error
      spdlog::error("printModuleToFile failed"sv);
      return Unexpect(ErrCode::Value::IllegalPath);
    }
  }

  if (NativeLinker) {
    EXPECTED_TRY(validateARMRuntimeLibcallsForNativeLinker(
        getHostARMRuntimeLibcallProfile()));
  }
#if LLVM_VERSION_MAJOR < 15
#else
  if (NativeLinker && Conf.getCompilerConfigure().getOutputFormat() ==
                          CompilerConfigure::OutputFormat::Wasm) {
    TM.setEmitDwarfUnwindAlways();
  }
#endif
  auto [OSVec, ErrorMessage] = TM.emitToMemoryBuffer(LLModule, LLVMObjectFile);
  if (ErrorMessage) {
    // TODO:return error
    spdlog::error("addPassesToEmitFile failed"sv);
    return Unexpect(ErrCode::Value::IllegalPath);
  }

  if (Conf.getCompilerConfigure().isDumpIR()) {
    std::ofstream OS(DumpObjectName, std::ios_base::binary);
    if (!OS) {
      spdlog::error("{} open error"sv, DumpObjectName);
      return Unexpect(ErrCode::Value::IllegalPath);
    }
    OS.write(OSVec.data(), static_cast<std::streamsize>(OSVec.size()));
    OS.close();
    if (!OS) {
      spdlog::error("{} write error"sv, DumpObjectName);
      return Unexpect(ErrCode::Value::IllegalPath);
    }
  }

#ifdef WASMEDGE_USE_LLD
  if (!NativeLinker) {
    if (Conf.getCompilerConfigure().getOutputFormat() ==
        CompilerConfigure::OutputFormat::Wasm) {
      return LLD::outputWasmLibrary(LLContext, OutputPath, WasmData,
                                    D.extract().Version, OSVec);
    }
    return LLD::outputNativeLibrary(OutputPath, OSVec, hasDebugInfo(LLModule));
  }
#endif

  const auto Object = Span<const Byte>(
      reinterpret_cast<const Byte *>(OSVec.data()), OSVec.size());
  const auto Kind = Conf.getCompilerConfigure().getOutputFormat() ==
                            CompilerConfigure::OutputFormat::Wasm
                        ? Linker::OutputKind::UniversalWasm
                        : LLVM::Linker::getHostNativeOutputKind();
  return Linker::NativeLinker::link(Object, WasmData, OutputPath, Kind,
                                    D.extract().Version);
}

} // namespace WasmEdge::LLVM
