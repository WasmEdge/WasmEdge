// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "llvm/jit.h"

#include "data.h"
#include "jit_debug.h"
#include "llvm.h"
#include "runtime/sharedstate.h"
#include "spdlog/spdlog.h"
#include "system/coderange.h"

#include <llvm/ExecutionEngine/JITEventListener.h>
#include <llvm/ExecutionEngine/JITLink/JITLink.h>
#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/ExecutionEngine/Orc/ObjectLinkingLayer.h>
#include <llvm/ExecutionEngine/Orc/RTDyldObjectLinkingLayer.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Support/CBindingWrapping.h>

#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <type_traits>
#include <utility>
#include <vector>

#include <fmt/format.h>

namespace llvm {
DEFINE_SIMPLE_CONVERSION_FUNCTIONS(orc::LLJIT, LLVMOrcLLJITRef)
} // namespace llvm

namespace LLVM = WasmEdge::LLVM;
using namespace std::literals;

namespace {

std::string errorToString(LLVM::Error &&E) noexcept {
  auto Msg = E.message();
  return std::string(Msg.string_view());
}

static WasmEdge::Expect<LLVM::OrcLLJIT> createTunedLLJIT() noexcept {
  LLVMOrcLLJITBuilderRef Builder = LLVM::OrcLLJIT::getBuilder();
  if (!Builder) {
    Builder = LLVMOrcCreateLLJITBuilder();
  }

  LLVMTargetRef TheTarget = nullptr;
  LLVM::Message Triple = LLVM::getDefaultTargetTriple();
  char *TripleErr = nullptr;
  if (LLVMGetTargetFromTriple(Triple.string_view().data(), &TheTarget,
                              &TripleErr)) {
    spdlog::error("getTargetFromTriple failed: {}"sv,
                  TripleErr ? TripleErr : "");
    LLVMDisposeMessage(TripleErr);
    LLVMOrcDisposeLLJITBuilder(Builder);
    return WasmEdge::Unexpect(WasmEdge::ErrCode::Value::LazyCompilationError);
  }

  LLVM::Message CPU(LLVMGetHostCPUName());
  LLVM::Message Features(LLVMGetHostCPUFeatures());

  // LLVMCodeGenLevelNone is used deliberately here as a performance trade-off.
  // ORC's IRCompileLayer inherits the codegen optimisation level from this
  // target machine and applies it during every lazy materialisation.
  // Note that this codegen level is independent of the optimisation
  // level passed through WasmEdge::Configure, which governs the
  // IR compilation step, this setting only controls the ORC materialisation
  // pipeline for lazy JIT and for JIT with debug info.
  LLVMTargetMachineRef TM = LLVMCreateTargetMachine(
      TheTarget, Triple.string_view().data(), CPU.string_view().data(),
      Features.string_view().data(), LLVMCodeGenLevelNone, LLVMRelocDefault,
      LLVMCodeModelJITDefault);

  if (!TM) {
    spdlog::error("createTargetMachine failed"sv);
    LLVMOrcDisposeLLJITBuilder(Builder);
    return WasmEdge::Unexpect(WasmEdge::ErrCode::Value::LazyCompilationError);
  }

  LLVMOrcJITTargetMachineBuilderRef JTMB =
      LLVMOrcJITTargetMachineBuilderCreateFromTargetMachine(TM);
  LLVMOrcLLJITBuilderSetJITTargetMachineBuilder(Builder, JTMB);

  LLVM::OrcLLJIT Result;
  if (LLVMErrorRef CreateErr = LLVMOrcCreateLLJIT(&Result.unwrap(), Builder)) {
    LLVM::ErrorMessage Msg(LLVMGetErrorMessage(CreateErr));
    spdlog::error("LLVMOrcCreateLLJIT failed: {}"sv, Msg.string_view());
    return WasmEdge::Unexpect(WasmEdge::ErrCode::Value::LazyCompilationError);
  }
  return Result;
}

/// The range records of JIT code, by the key of the owner of the code.
template <typename KeyT> class CodeRangeOwners {
public:
  explicit CodeRangeOwners(WasmEdge::CodeRangeTable &T) noexcept : Table(T) {}
  CodeRangeOwners(const CodeRangeOwners &) = delete;
  CodeRangeOwners &operator=(const CodeRangeOwners &) = delete;
  ~CodeRangeOwners() noexcept {
    for (auto &Owner : Records) {
      retireRecords(Owner.second);
    }
  }

  /// Register the ranges `Ranges`. Retires the new records of a failure.
  WasmEdge::Expect<std::vector<uint32_t>>
  add(const std::vector<std::pair<uintptr_t, uintptr_t>> &Ranges) noexcept {
    std::vector<uint32_t> New;
    New.reserve(Ranges.size());
    for (const auto &[Start, End] : Ranges) {
      auto Record = Table.add(reinterpret_cast<const void *>(Start),
                              reinterpret_cast<const void *>(End));
      if (!Record) {
        retireRecords(New);
        return WasmEdge::Unexpect(Record);
      }
      New.push_back(*Record);
    }
    return New;
  }
  /// Give the records `New` to the owner `Key`.
  void own(KeyT Key, const std::vector<uint32_t> &New) noexcept {
    const std::lock_guard Lock(Mutex);
    auto &Owned = Records[Key];
    Owned.insert(Owned.end(), New.begin(), New.end());
  }
  /// Retire the records of the owner `Key`.
  void retire(KeyT Key) noexcept {
    std::vector<uint32_t> Owned;
    {
      const std::lock_guard Lock(Mutex);
      if (auto It = Records.find(Key); It != Records.end()) {
        Owned = std::move(It->second);
        Records.erase(It);
      }
    }
    retireRecords(Owned);
  }
  /// Give the records of the owner `Src` to the owner `Dst`.
  void transfer(KeyT Dst, KeyT Src) noexcept {
    const std::lock_guard Lock(Mutex);
    if (auto It = Records.find(Src); It != Records.end()) {
      auto Owned = std::move(It->second);
      Records.erase(It);
      auto &Target = Records[Dst];
      Target.insert(Target.end(), Owned.begin(), Owned.end());
    }
  }

  /// Retire the records `Owned`, which have no owner.
  void retireRecords(const std::vector<uint32_t> &Owned) noexcept {
    for (const uint32_t Record : Owned) {
      Table.retire(Record);
    }
  }

private:
  WasmEdge::CodeRangeTable &Table;
  std::mutex Mutex;
  std::map<KeyT, std::vector<uint32_t>> Records;
};

/// Registers the code of each graph that JITLink links, after the memory is
/// executable and before the graph is emitted, and retires it before the
/// memory is released. A failed registration fails the graph.
class CodeRangePlugin final : public llvm::orc::ObjectLinkingLayer::Plugin {
public:
  explicit CodeRangePlugin(WasmEdge::CodeRangeTable &T) noexcept : Owners(T) {}

  void modifyPassConfig(llvm::orc::MaterializationResponsibility &MR,
                        llvm::jitlink::LinkGraph &,
                        llvm::jitlink::PassConfiguration &Config) override {
    Config.PostFixupPasses.push_back(
        [this, &MR](llvm::jitlink::LinkGraph &G) -> llvm::Error {
          uint64_t Start = UINT64_MAX;
          uint64_t End = 0;
          for (auto &Sec : G.sections()) {
            using Prot = std::underlying_type_t<llvm::orc::MemProt>;
            if ((static_cast<Prot>(Sec.getMemProt()) &
                 static_cast<Prot>(llvm::orc::MemProt::Exec)) == 0 ||
                Sec.getMemLifetime() != llvm::orc::MemLifetime::Standard) {
              continue;
            }
            const llvm::jitlink::SectionRange Range(Sec);
            if (Range.empty()) {
              continue;
            }
            Start = std::min(Start, Range.getStart().getValue());
            End = std::max(End, Range.getEnd().getValue());
          }
          if (Start < End) {
            const std::lock_guard Lock(Mutex);
            Pending[&MR] = {static_cast<uintptr_t>(Start),
                            static_cast<uintptr_t>(End)};
          }
          return llvm::Error::success();
        });
  }

  llvm::Error
  notifyEmitted(llvm::orc::MaterializationResponsibility &MR) override {
    std::vector<std::pair<uintptr_t, uintptr_t>> Ranges;
    {
      const std::lock_guard Lock(Mutex);
      if (auto It = Pending.find(&MR); It != Pending.end()) {
        Ranges.push_back(It->second);
        Pending.erase(It);
      }
    }
    auto New = Owners.add(Ranges);
    if (!New) {
      return llvm::make_error<llvm::StringError>(
          "the range of JIT code cannot be registered",
          llvm::inconvertibleErrorCode());
    }
    if (auto Err = MR.withResourceKeyDo(
            [&](llvm::orc::ResourceKey Key) { Owners.own(Key, *New); })) {
      Owners.retireRecords(*New);
      return Err;
    }
    return llvm::Error::success();
  }

  llvm::Error
  notifyFailed(llvm::orc::MaterializationResponsibility &MR) override {
    const std::lock_guard Lock(Mutex);
    Pending.erase(&MR);
    return llvm::Error::success();
  }

  llvm::Error notifyRemovingResources(llvm::orc::JITDylib &,
                                      llvm::orc::ResourceKey Key) override {
    Owners.retire(Key);
    return llvm::Error::success();
  }

  void notifyTransferringResources(llvm::orc::JITDylib &,
                                   llvm::orc::ResourceKey Dst,
                                   llvm::orc::ResourceKey Src) override {
    Owners.transfer(Dst, Src);
  }

private:
  CodeRangeOwners<llvm::orc::ResourceKey> Owners;
  std::mutex Mutex;
  /// The range of each graph between its fixups and its emission.
  std::map<const llvm::orc::MaterializationResponsibility *,
           std::pair<uintptr_t, uintptr_t>>
      Pending;
};

/// Registers the text sections of each object that RuntimeDyld loads, after
/// the memory is executable, and retires them before the memory is released.
/// One listener serves every layer of the copy. RuntimeDyld calls it after the
/// symbols are emitted and ignores its failures, so `hasCodeRange` checks each
/// code address before the JIT hands it out.
class CodeRangeListener final : public llvm::JITEventListener {
public:
  explicit CodeRangeListener(WasmEdge::CodeRangeTable &T) noexcept
      : Owners(T) {}

  void
  notifyObjectLoaded(ObjectKey Key, const llvm::object::ObjectFile &Obj,
                     const llvm::RuntimeDyld::LoadedObjectInfo &L) override {
    std::vector<std::pair<uintptr_t, uintptr_t>> Ranges;
    for (const auto &Sec : Obj.sections()) {
      const uint64_t Start = L.getSectionLoadAddress(Sec);
      if (Sec.isText() && Start != 0 && Sec.getSize() != 0) {
        Ranges.emplace_back(static_cast<uintptr_t>(Start),
                            static_cast<uintptr_t>(Start + Sec.getSize()));
      }
    }
    if (auto New = Owners.add(Ranges)) {
      Owners.own(Key, *New);
    } else {
      spdlog::error("the range of JIT code cannot be registered: {}"sv,
                    New.error());
    }
  }

  void notifyFreeingObject(ObjectKey Key) override { Owners.retire(Key); }

private:
  CodeRangeOwners<ObjectKey> Owners;
};

/// Whether the JIT code at `Address` is in a live range of this copy. The JIT
/// hands out no code address that fails this check. Each lookup materializes
/// its code on the calling thread, and the observers register the code before
/// the lookup returns.
bool hasCodeRange(const void *Address) noexcept {
  if (WasmEdge::Runtime::getSharedState().CodeRanges.contains(
          reinterpret_cast<uintptr_t>(Address))) {
    return true;
  }
  spdlog::error("the JIT code has no registered range"sv);
  return false;
}

/// Register the code that `J` emits in the range table of this copy.
WasmEdge::Expect<void> addCodeRangeObserver(LLVM::OrcLLJIT &J) noexcept {
  auto &Table = WasmEdge::Runtime::getSharedState().CodeRanges;
  auto &Layer = llvm::unwrap(J.unwrap())->getObjLinkingLayer();
  if (auto *Linking = llvm::dyn_cast<llvm::orc::ObjectLinkingLayer>(&Layer)) {
    Linking->addPlugin(std::make_unique<CodeRangePlugin>(Table));
    return {};
  }
  if (auto *RTDyld =
          llvm::dyn_cast<llvm::orc::RTDyldObjectLinkingLayer>(&Layer)) {
    static auto *const Listener = new CodeRangeListener(Table);
    RTDyld->registerJITEventListener(*Listener);
    return {};
  }
  spdlog::error("the JIT linker has no observer of code ranges"sv);
  return WasmEdge::Unexpect(WasmEdge::ErrCode::Value::HostFuncError);
}

} // namespace

namespace WasmEdge::LLVM {

JITLibrary::JITLibrary(std::shared_ptr<LLVM::OrcLLJIT> JIT,
                       bool IsLazy) noexcept
    : J(std::move(JIT)), IsLazy(IsLazy) {}

JITLibrary::~JITLibrary() noexcept {}

Symbol<const Executable::IntrinsicsTable *>
JITLibrary::getIntrinsics() noexcept {
  if (auto Symbol = J->lookup<const IntrinsicsTable *>("intrinsics")) {
    return createSymbol<const IntrinsicsTable *>(*Symbol);
  } else {
    spdlog::error("failed to lookup intrinsics symbol: {}"sv,
                  errorToString(std::move(Symbol.error())));
    return {};
  }
}

bool JITLibrary::isGCCapable() noexcept {
  if (auto Symbol = J->lookup<const uint32_t>("gc.capable"); !Symbol) {
    spdlog::error("failed to lookup the GC marker symbol: {}"sv,
                  errorToString(std::move(Symbol.error())));
    return false;
  }
  return true;
}

std::vector<Symbol<Executable::Wrapper>>
JITLibrary::getTypes(size_t Size) noexcept {
  std::vector<Symbol<Wrapper>> Result;
  Result.reserve(Size);
  for (size_t I = 0; I < Size; ++I) {
    const std::string Name = fmt::format("t{}"sv, I);
    if (auto Symbol = J->lookup<Wrapper>(Name.c_str())) {
      if (!hasCodeRange(reinterpret_cast<const void *>(*Symbol))) {
        return {};
      }
      Result.push_back(createSymbol<Wrapper>(*Symbol));
    } else {
      spdlog::error("failed to lookup table symbol {}: {}"sv, Name,
                    errorToString(std::move(Symbol.error())));
      Result.emplace_back();
    }
  }

  return Result;
}

std::vector<Symbol<void>> JITLibrary::getCodes(size_t Offset,
                                               size_t Size) noexcept {
  std::vector<Symbol<void>> Result;
  Result.reserve(Size);
  for (size_t I = 0; I < Size; ++I) {
    const std::string Name = fmt::format("f{}"sv, I + Offset);
    void *Addr = nullptr;
    auto AddrOrErr = J->lookup<void *>(Name.c_str());
    if (AddrOrErr) {
      Addr = *AddrOrErr;
    } else {
      auto ErrMsg = errorToString(std::move(AddrOrErr.error()));
      // consuming only symbol not found errors for lazy-jit
      if (!IsLazy || ErrMsg.find("Symbols not found"sv) == std::string::npos) {
        spdlog::error("failed to lookup function symbol {}: {}"sv, Name,
                      ErrMsg);
      }
    }
    if (Addr) {
      if (!hasCodeRange(Addr)) {
        return {};
      }
      Result.push_back(createSymbol<void>(Addr));
    } else {
      if (IsLazy) {
        spdlog::debug("[lazy-jit]: function {} not yet compiled"sv, I + Offset);
      }
      Result.emplace_back();
    }
  }

  return Result;
}

Expect<std::shared_ptr<Executable>> JIT::load(Data D) noexcept {
  return loadImpl(D, false);
}

Expect<std::shared_ptr<Executable>> JIT::loadLazy(Data &D) noexcept {
  return loadImpl(D, true);
}

Expect<std::shared_ptr<Executable>> JIT::loadImpl(Data &D,
                                                  bool IsLazy) noexcept {
  OrcLLJIT LLJITInstance;
  const auto &CC = Conf.getCompilerConfigure();
  const bool WithDebugInfo = CC.isDebugInfo() && D.extract().HasDebugInfo;
  const bool DebugCodegen =
      jitDebuggerSupported() && WithDebugInfo &&
      CC.getOptimizationLevel() == CompilerConfigure::OptimizationLevel::O0;
  if (IsLazy || DebugCodegen) {
    auto R = createTunedLLJIT();
    if (!R) {
      spdlog::error("failed to create LLJIT"sv);
      if (!IsLazy) {
        return Unexpect(ErrCode::Value::HostFuncError);
      }
      return Unexpect(R.error());
    }
    LLJITInstance = std::move(*R);
  } else {
    auto R = OrcLLJIT::create();
    if (!R) {
      spdlog::error("failed to create LLJIT: {}"sv,
                    R.error().message().string_view());
      return Unexpect(ErrCode::Value::HostFuncError);
    }
    LLJITInstance = std::move(*R);
  }

  if (auto Res = addCodeRangeObserver(LLJITInstance); !Res) {
    return Unexpect(Res);
  }

  auto &LLModule = D.extract().LLModule;
  auto &TSContext = D.extract().getTSContext();

  if (Conf.getCompilerConfigure().isDumpIR()) {
    const auto *Filename = IsLazy ? "wasm-lazy-jit.ll" : "wasm-jit.ll";
    if (auto ErrorMessage = LLModule.printModuleToFile(Filename)) {
      spdlog::error("printModuleToFile failed"sv);
    }
  }

  if (WithDebugInfo) {
    if (auto Err = LLJITInstance.enableDebuggerSupport()) {
      spdlog::warn("debug info: JIT debugger registration failed: {}"sv,
                   Err.message().string_view());
    }
  }

  auto MainJD = LLJITInstance.getMainJITDylib();
  if (auto Err = LLJITInstance.addLLVMIRModule(
          MainJD, OrcThreadSafeModule(LLModule.release(), TSContext))) {
    spdlog::error("failed to add LLVM IR module: {}"sv,
                  Err.message().string_view());
    return Unexpect(ErrCode::Value::HostFuncError);
  }

  return std::make_shared<JITLibrary>(
      std::make_shared<OrcLLJIT>(std::move(LLJITInstance)), IsLazy);
}

Expect<std::vector<WasmFunctionCodeAddress>>
JIT::add(JITLibrary &Lib, Data &D,
         Span<const uint32_t> GlobalFuncIndices) noexcept {
  if (GlobalFuncIndices.empty()) {
    spdlog::error("JIT::add: empty function index list"sv);
    return Unexpect(ErrCode::Value::LazyCompilationError);
  }

  auto &LLModule = D.extract().LLModule;
  auto &TSContext = D.extract().getTSContext();

  auto JD = Lib.J->getMainJITDylib();
  auto RT = JD.createResourceTracker();
  if (!RT) {
    spdlog::error("[lazy-jit]: failed to create resource tracker"sv);
    return Unexpect(ErrCode::Value::LazyCompilationError);
  }

  if (auto Err = Lib.J->addLLVMIRModuleWithRT(
          RT, OrcThreadSafeModule(LLModule.release(), TSContext))) {
    spdlog::error("[lazy-jit]: failed to add LLVM IR module: {}"sv,
                  Err.message().string_view());
    return Unexpect(ErrCode::Value::LazyCompilationError);
  }

  std::vector<WasmFunctionCodeAddress> Addresses;
  Addresses.reserve(GlobalFuncIndices.size());
  for (uint32_t GlobalFuncIndex : GlobalFuncIndices) {
    const std::string SymName = fmt::format("f{}"sv, GlobalFuncIndex);
    auto AddrOrErr = Lib.J->lookup<void *>(SymName.c_str());
    if (!AddrOrErr) {
      spdlog::error("[lazy-jit]: failed to lookup function symbol {}: {}"sv,
                    SymName, errorToString(std::move(AddrOrErr.error())));
    }
    if (!AddrOrErr || !hasCodeRange(*AddrOrErr)) {
      if (auto RemoveErr = RT.remove()) {
        spdlog::error(
            "[lazy-jit]: failed to remove failed module from tracker: {}"sv,
            RemoveErr.message().string_view());
      }
      return Unexpect(ErrCode::Value::LazyCompilationError);
    }
    Addresses.push_back(*AddrOrErr);
  }
  return Addresses;
}
} // namespace WasmEdge::LLVM
