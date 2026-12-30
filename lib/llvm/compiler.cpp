// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "llvm/compiler.h"

#include "compiler/context.h"
#include "compiler/function_compiler.h"

#include "common/spdlog.h"
#include "data.h"
#include "jit_debug.h"
#include "llvm.h"
#include "runtime/refheap.h"
#include "runtime_libcalls.h"
#include "llvm/codegen.h"

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace LLVM = WasmEdge::LLVM;
using namespace std::literals;

namespace {

struct RAIICleanup {
  RAIICleanup(LLVM::Compiler::CompileContext *&ContextRef,
              LLVM::Compiler::CompileContext *NewContext)
      : Context(ContextRef) {
    Context = NewContext;
  }
  ~RAIICleanup() { Context = nullptr; }
  LLVM::Compiler::CompileContext *&Context;
};

bool isOptimized(const WasmEdge::Configure &Conf) noexcept {
  return Conf.getCompilerConfigure().getOptimizationLevel() !=
         WasmEdge::CompilerConfigure::OptimizationLevel::O0;
}

// Translate Compiler::OptimizationLevel to llvm::PassBuilder version
#if LLVM_VERSION_MAJOR < 13
static inline std::pair<unsigned int, unsigned int>
toLLVMLevel(WasmEdge::CompilerConfigure::OptimizationLevel Level) noexcept {
  using OL = WasmEdge::CompilerConfigure::OptimizationLevel;
  switch (Level) {
  case OL::O0:
    return {0, 0};
  case OL::O1:
  case OL::Og:
    return {1, 0};
  case OL::O2:
    return {2, 0};
  case OL::O3:
    return {3, 0};
  case OL::Os:
    return {2, 1};
  case OL::Oz:
    return {2, 2};
  default:
    assumingUnreachable();
  }
}
#else
static inline const char *
toLLVMLevel(WasmEdge::CompilerConfigure::OptimizationLevel Level) noexcept {
  using OL = WasmEdge::CompilerConfigure::OptimizationLevel;
  switch (Level) {
  case OL::O0:
    return "default<O0>,function(tailcallelim)";
  case OL::O1:
  case OL::Og:
    return "default<O1>,function(tailcallelim)";
  case OL::O2:
    return "default<O2>";
  case OL::O3:
    return "default<O3>";
#if LLVM_VERSION_MAJOR < 23
  case OL::Os:
    return "default<Os>";
  case OL::Oz:
    return "default<Oz>";
#else
  case OL::Os:
  case OL::Oz:
    return "default<O2>";
#endif
  default:
    assumingUnreachable();
  }
}
#endif

static inline LLVMCodeGenOptLevel toLLVMCodeGenLevel(
    WasmEdge::CompilerConfigure::OptimizationLevel Level) noexcept {
  using OL = WasmEdge::CompilerConfigure::OptimizationLevel;
  switch (Level) {
  case OL::O0:
    return LLVMCodeGenLevelNone;
  case OL::O1:
  case OL::Og:
    return LLVMCodeGenLevelLess;
  case OL::O2:
    return LLVMCodeGenLevelDefault;
  case OL::O3:
    return LLVMCodeGenLevelAggressive;
  case OL::Os:
    return LLVMCodeGenLevelDefault;
  case OL::Oz:
    return LLVMCodeGenLevelDefault;
  default:
    assumingUnreachable();
  }
}
/// Address mode of the global heap. Compiled code that decodes offsets of that
/// heap cannot be compiled without one.
WasmEdge::Expect<WasmEdge::Runtime::HeapMode> getHeapMode() noexcept {
  return WasmEdge::Runtime::RefHeap::getGlobalMode().map_error([](auto E) {
    spdlog::error(E);
    return E;
  });
}

/// Whether a defined function has call_indirect, the only instruction that
/// decodes heap offsets in compiled code.
bool hasCallIndirect(const WasmEdge::AST::Module &Module) noexcept {
  for (const auto &Seg : Module.getCodeSection().getContent()) {
    for (const auto &Instr : Seg.getExpr().getInstrs()) {
      if (Instr.getOpCode() == WasmEdge::OpCode::Call_indirect) {
        return true;
      }
    }
  }
  return false;
}

std::optional<std::string>
verifyModule(LLVM::Module &M, LLVM::DebugInfo::ModuleDebugInfo *DI) noexcept {
  if (DI) {
    return DI->verify();
  }
  if (LLVM::Message Msg; M.hasVerificationError(Msg)) {
    return std::string(Msg.string_view());
  }
  return std::nullopt;
}
} // namespace

namespace WasmEdge {
namespace LLVM {

Expect<void> Compiler::checkConfigure() noexcept {
  if (Conf.hasProposal(Proposal::Annotations)) {
    spdlog::error(ErrCode::Value::InvalidAOTConfigure);
    spdlog::error("    Proposal Custom Annotation Syntax is not yet supported "
                  "in WasmEdge AOT/JIT."sv);
    return Unexpect(ErrCode::Value::InvalidAOTConfigure);
  }
  return {};
}

Expect<void> Compiler::createTargetMachine(LLVM::Module &LLModule,
                                           LLVM::TargetMachine &TM) noexcept {
  auto Triple = LLModule.getTarget();
  auto [TheTarget, ErrorMessage] = LLVM::Target::getFromTriple(Triple);
  if (ErrorMessage) {
    spdlog::error("getFromTriple failed:{}"sv, ErrorMessage.string_view());
    return Unexpect(ErrCode::Value::IllegalPath);
  }

  // On RISC-V, use generic-rv64 with the extensions that the build requires.
  // QEMU can report features that LLVM 20 rejects, such as zvl*b without v.
  std::string CPUName;
  std::string CPUFeatures;
#if defined(__riscv) && __riscv_xlen == 64
  CPUName = "generic-rv64"s;
  CPUFeatures = getRISCVTargetFeatures(getHostRISCVFeatureProfile());
#else
  if (!Conf.getCompilerConfigure().isGenericBinary()) {
    CPUName = LLVM::getHostCPUName().string_view();
    CPUFeatures = LLVM::getHostCPUFeatures().string_view();
  } else {
    CPUName = "generic"s;
#if defined(__s390x__) && defined(__VX__)
    // Compiled modules call each other directly, so every module passes v128
    // values in vector registers.
    CPUFeatures = "+vector"s;
#else
    CPUFeatures = getARMTargetFeatures(getHostARMRuntimeLibcallProfile());
#endif
  }
#endif

  TM = LLVM::TargetMachine::create(
      TheTarget, Triple, CPUName.c_str(), CPUFeatures.c_str(),
      toLLVMCodeGenLevel(Conf.getCompilerConfigure().getOptimizationLevel()),
      LLVMRelocPIC, LLVMCodeModelDefault);
#if LLVM_VERSION_MAJOR < 16 || UINTPTR_MAX == UINT32_MAX || defined(__s390x__)
  TM.setModuleDataLayout(LLModule);
#endif
  return {};
}

Expect<void> Compiler::optimize(LLVM::Module &LLModule,
                                LLVM::TargetMachine &TM) noexcept {
  spdlog::info("optimize start"sv);

#if LLVM_VERSION_MAJOR < 13
  auto FP = LLVM::PassManager::createForModule(LLModule);
  auto MP = LLVM::PassManager::create();
#if LLVM_VERSION_MAJOR < 10
  disableLibraryCalls(LLModule, FP);
  disableLibraryCalls(LLModule, MP);
#endif

  TM.addAnalysisPasses(MP);
  TM.addAnalysisPasses(FP);
  {
    auto PMB = LLVM::PassManagerBuilder::create();
    auto [OptLevel, SizeLevel] =
        toLLVMLevel(Conf.getCompilerConfigure().getOptimizationLevel());
    PMB.setOptLevel(OptLevel);
    PMB.setSizeLevel(SizeLevel);
    PMB.populateFunctionPassManager(FP);
    PMB.populateModulePassManager(MP);
  }
  switch (Conf.getCompilerConfigure().getOptimizationLevel()) {
  case CompilerConfigure::OptimizationLevel::O0:
  case CompilerConfigure::OptimizationLevel::O1:
  case CompilerConfigure::OptimizationLevel::Og:
    FP.addTailCallEliminationPass();
    break;
  default:
    break;
  }

  FP.initializeFunctionPassManager();
  for (auto Fn = LLModule.getFirstFunction(); Fn; Fn = Fn.getNextFunction()) {
    FP.runFunctionPassManager(Fn);
  }
  FP.finalizeFunctionPassManager();
  MP.runPassManager(LLModule);
#else
#if LLVM_VERSION_MAJOR < 23
#else
  {
    using OL = CompilerConfigure::OptimizationLevel;
    const auto Level = Conf.getCompilerConfigure().getOptimizationLevel();
    if (Level == OL::Os || Level == OL::Oz) {
      auto LLContext = LLModule.getContext();
      const auto OptSize = LLVM::Attribute::createEnum(
          LLContext, LLVM::Core::OptimizeForSize, 0);
      const auto MinSize =
          LLVM::Attribute::createEnum(LLContext, LLVM::Core::MinSize, 0);
      for (auto Fn = LLModule.getFirstFunction(); Fn;
           Fn = Fn.getNextFunction()) {
        if (Fn.isDeclaration()) {
          continue;
        }
        Fn.addFnAttr(OptSize);
        if (Level == OL::Oz) {
          Fn.addFnAttr(MinSize);
        }
      }
    }
  }
#endif
  auto PBO = LLVM::PassBuilderOptions::create();
  if (auto Error = PBO.runPasses(
          LLModule,
          toLLVMLevel(Conf.getCompilerConfigure().getOptimizationLevel()),
          TM)) {
    spdlog::error("{}"sv, Error.message().string_view());
  }
#endif

  spdlog::info("optimize done"sv);
  return {};
}

// Initialize the LLVM module held by the data for compilation: set the
// target triple and the PIC level, and return the LLVM context.
static LLVM::Context initLLVMModule(LLVM::Data &D) noexcept {
  auto LLContext = D.extract().getLLContext();
  LLVM::Core::init(LLContext.unwrap());
  auto &LLModule = D.extract().LLModule;
  LLModule.setTarget(LLVM::getDefaultTargetTriple().unwrap());
  LLModule.addFlag(LLVMModuleFlagBehaviorError, "PIC Level"sv, 2);
  return LLContext;
}

Expect<Data> Compiler::compile(const AST::Module &Module,
                               Consumer Destination) noexcept {
  // Check that the module is validated.
  if (unlikely(!Module.getIsValidated())) {
    spdlog::error(ErrCode::Value::NotValidated);
    return Unexpect(ErrCode::Value::NotValidated);
  }
  std::optional<Runtime::HeapMode> HeapMode;
  if (hasCallIndirect(Module)) {
    EXPECTED_TRY(HeapMode, getHeapMode());
  }

  std::unique_lock Lock(Mutex);
  spdlog::info("compile start"sv);

  LLVM::Data D;
  auto LLContext = initLLVMModule(D);
  auto &LLModule = D.extract().LLModule;
  // The builder takes the alignment of loads and stores from the data layout.
  auto &TM = D.extract().TM;
  EXPECTED_TRY(createTargetMachine(LLModule, TM));

  CompileContext NewContext(LLContext, LLModule,
                            Conf.getCompilerConfigure().isGenericBinary(),
                            HeapMode);
  RAIICleanup Cleanup(Context, &NewContext);
  std::unique_ptr<DebugInfo::ModuleDebugInfo> DI;
  if (shouldEmitDebugInfo(Destination)) {
    DI = DebugInfo::ModuleDebugInfo::create(
        Module, LLModule.unwrap(), DebugInfo::ModuleDebugInfo::Part::All,
        isOptimized(Conf));
    Context->DI = DI.get();
    D.extract().HasDebugInfo = DI != nullptr;
  }

  // Compile all sections and the function declarations.
  compileSections(Module, false);
  // Compile all function bodies.
  const auto DefinedCount = Module.getDefinedFuncCount();
  for (uint32_t I = 0; I < DefinedCount; ++I) {
    EXPECTED_TRY(compileFunctionBody(I));
  }
  D.extract().Version = Context->addVersionGlobal();
  // Compile ExportSection.
  compile(Module.getExportSection());
  // StartSection is not required for compilation.

  D.extract().NativeLinker =
      Destination == Consumer::CodeGen && CodeGen::usesNativeLinker(Conf);
  if (Destination == Consumer::CodeGen) {
    const auto Profile = getHostARMRuntimeLibcallProfile();
    EXPECTED_TRY(validateARMTargetFloatABI(Profile, LLModule.getTarget()));
    EXPECTED_TRY(addARMRuntimeLibcalls(LLModule, Profile));
    if (needsRoundingLibcalls(TM)) {
      EXPECTED_TRY(addRoundingLibcalls(LLModule));
    }
    if (needsMinMaxLibcalls(TM)) {
      EXPECTED_TRY(addMinMaxLibcalls(LLModule));
    }
  }

  if (DI) {
    DI->finalize();
  }

  spdlog::info("verify start"sv);
  if (auto VerifyMsg = verifyModule(LLModule, DI.get())) {
    spdlog::error("LLVM module verification failed: {}"sv, *VerifyMsg);
    return Unexpect(ErrCode::Value::InvalidAOTConfigure);
  }

  EXPECTED_TRY(optimize(LLModule, TM));
  if (auto VerifyMsg = verifyModule(LLModule, DI.get())) {
    spdlog::error("LLVM module verification failed after optimization: {}"sv,
                  *VerifyMsg);
    return Unexpect(ErrCode::Value::InvalidAOTConfigure);
  }

  // Set initializer for constant value
  Context->finalizeIntrinsicsTable();
  return Expect<Data>{std::move(D)};
}

Expect<std::vector<Data>>
Compiler::compile(const AST::Component::Component &Comp) noexcept {
  // Check that the component is validated. The validator marks only the root
  // component and the core modules, so the nested ones are not checked.
  if (unlikely(!Comp.getIsValidated())) {
    spdlog::error(ErrCode::Value::NotValidated);
    return Unexpect(ErrCode::Value::NotValidated);
  }

  std::vector<Data> Result;
  EXPECTED_TRY(compile(Comp, Result));
  return Expect<std::vector<Data>>{std::move(Result)};
}

Expect<void> Compiler::compile(const AST::Component::Component &Comp,
                               std::vector<Data> &Result) noexcept {
  for (const auto &Sec : Comp.getSections()) {
    if (const auto *ModSec =
            std::get_if<AST::Component::CoreModuleSection>(&Sec)) {
      EXPECTED_TRY(auto D, compile(ModSec->getContent(), Consumer::CodeGen));
      Result.push_back(std::move(D));
    } else if (const auto *CompSec =
                   std::get_if<AST::Component::ComponentSection>(&Sec)) {
      EXPECTED_TRY(compile(CompSec->getContent(), Result));
    }
  }
  return {};
}

void Compiler::compile(const AST::TypeSection &TypeSec,
                       bool DeclarationsOnly) noexcept {
  auto WrapperTy = LLVM::Type::getFunctionType(
      Context->VoidTy,
      {Context->ModCtxPtrTy, Context->ExecCtxPtrTy, Context->Int8PtrTy,
       Context->Int8PtrTy, Context->Int8PtrTy},
      false);
  auto SubTypes = TypeSec.getContent();
  const auto Size = SubTypes.size();
  if (Size == 0) {
    return;
  }
  Context->CompositeTypes.reserve(Size);
  Context->FunctionWrappers.reserve(Size);

  auto SetFuncAttributes = [&](auto FDecl) {
    FDecl.setVisibility(LLVMProtectedVisibility);
    FDecl.setDSOLocal(true);
    FDecl.setDLLStorageClass(LLVMDLLExportStorageClass);
    FDecl.addFnAttr(Context->NoBuiltins);
    FDecl.addFnAttr(Context->NoStackArgProbe);
    FDecl.addFnAttr(Context->StrictFP);
    FDecl.addFnAttr(Context->UWTable);
    FDecl.addParamAttr(0, Context->ReadOnly);
    FDecl.addParamAttr(0, Context->NoAlias);
    FDecl.addParamAttr(1, Context->ReadOnly);
    FDecl.addParamAttr(1, Context->NoAlias);
    FDecl.addParamAttr(2, Context->NoAlias);
    FDecl.addParamAttr(3, Context->NoAlias);
    FDecl.addParamAttr(4, Context->NoAlias);
  };

  // Iterate and compile types.
  for (size_t I = 0; I < Size; ++I) {
    const auto &CompType = SubTypes[I].getCompositeType();
    const auto Name = fmt::format("t{}"sv, Context->CompositeTypes.size());
    if (CompType.isFunc()) {
      // Check that the function type is unique.
      {
        bool Unique = true;
        for (size_t J = 0; J < I; ++J) {
          if (Context->CompositeTypes[J] &&
              Context->CompositeTypes[J]->isFunc()) {
            const auto &OldFuncType = Context->CompositeTypes[J]->getFuncType();
            if (OldFuncType == CompType.getFuncType()) {
              Unique = false;
              Context->CompositeTypes.push_back(Context->CompositeTypes[J]);
              if (DeclarationsOnly) {
                auto FDecl = Context->LLModule.get().addFunction(
                    WrapperTy, LLVMExternalLinkage, Name.c_str());
                SetFuncAttributes(FDecl);
                Context->FunctionWrappers.push_back(FDecl);
              } else {
                auto F = Context->FunctionWrappers[J];
                Context->FunctionWrappers.push_back(F);
                auto A = Context->LLModule.get().addAlias(WrapperTy, F,
                                                          Name.c_str());
                A.setLinkage(LLVMExternalLinkage);
                A.setVisibility(LLVMProtectedVisibility);
                A.setDSOLocal(true);
                A.setDLLStorageClass(LLVMDLLExportStorageClass);
              }
              break;
            }
          }
        }
        if (!Unique) {
          continue;
        }
      }

      // Create Wrapper
      auto F = Context->LLModule.get().addFunction(
          WrapperTy, LLVMExternalLinkage, Name.c_str());
      {
        SetFuncAttributes(F);

        if (!DeclarationsOnly) {
          LLVM::Builder Builder(Context->LLContext);
          Builder.positionAtEnd(
              LLVM::BasicBlock::create(Context->LLContext, F, "entry"));

          auto FTy = toLLVMType(Context->LLContext, Context->ModCtxPtrTy,
                                Context->ExecCtxPtrTy, CompType.getFuncType());
          auto RTy = FTy.getReturnType();
          std::vector<LLVM::Type> FPTy(FTy.getNumParams());
          FTy.getParamTypes(FPTy);

          const size_t ArgCount = CompType.getFuncType().getParamTypes().size();
          auto ModCtxPtr = F.getFirstParam();
          auto ExecCtxPtr = ModCtxPtr.getNextParam();
          auto RawFunc = LLVM::FunctionCallee{
              FTy, Builder.createBitCast(ExecCtxPtr.getNextParam(),
                                         FTy.getPointerTo())};
          auto RawArgs = ExecCtxPtr.getNextParam().getNextParam();
          auto RawRets = RawArgs.getNextParam();

          std::vector<LLVM::Value> Args;
          Args.reserve(FTy.getNumParams());
          Args.push_back(ModCtxPtr);
          Args.push_back(ExecCtxPtr);
          for (size_t J = 0; J < ArgCount; ++J) {
            Args.push_back(Builder.createValuePtrLoad(
                FPTy[J + 2], RawArgs, Context->Int8Ty, J * LLVM::kValSize));
          }

          if (CompType.getFuncType().getReturnTypes().size() > 1) {
            Args.push_back(RawRets);
          }
          auto Ret = Builder.createCall(RawFunc, Args);
          if (!RTy.isVoidTy()) {
            Builder.createValuePtrStore(Ret, RawRets, Context->Int8Ty);
          }
          Builder.createRetVoid();
        }
      }
      // Copy wrapper, param and return lists to module instance.
      Context->FunctionWrappers.push_back(F);
    } else {
      // Non function type case. Create empty wrapper.
      auto F = Context->LLModule.get().addFunction(
          WrapperTy, LLVMExternalLinkage, Name.c_str());
      {
        SetFuncAttributes(F);

        if (!DeclarationsOnly) {
          LLVM::Builder Builder(Context->LLContext);
          Builder.positionAtEnd(
              LLVM::BasicBlock::create(Context->LLContext, F, "entry"));
          Builder.createRetVoid();
        }
      }
      Context->FunctionWrappers.push_back(F);
    }
    Context->CompositeTypes.push_back(&CompType);
  }
}

void Compiler::compile(const AST::ImportSection &ImportSec) noexcept {
  // Iterate and compile import descriptions.
  for (const auto &ImpDesc : ImportSec.getContent()) {
    // Get data from import description.
    const auto &ExtType = ImpDesc.getExternalType();

    // Add the imports to the module instance.
    switch (ExtType) {
    case ExternalType::Function: // Function type index
    {
      const auto FuncID = static_cast<uint32_t>(Context->Functions.size());
      // Get the function type index in module.
      uint32_t TypeIdx = ImpDesc.getExternalFuncTypeIdx();
      assuming(TypeIdx < Context->CompositeTypes.size());
      assuming(Context->CompositeTypes[TypeIdx]->isFunc());
      const auto &FuncType = Context->CompositeTypes[TypeIdx]->getFuncType();
      auto FTy = toLLVMType(Context->LLContext, Context->ModCtxPtrTy,
                            Context->ExecCtxPtrTy, FuncType);
      auto RTy = FTy.getReturnType();
      auto F =
          LLVM::FunctionCallee{FTy, Context->LLModule.get().addFunction(
                                        FTy, LLVMInternalLinkage,
                                        fmt::format("f{}"sv, FuncID).c_str())};
      F.Fn.setDSOLocal(true);
      F.Fn.addFnAttr(Context->NoBuiltins);
      F.Fn.addFnAttr(Context->NoStackArgProbe);
      F.Fn.addFnAttr(Context->StrictFP);
      F.Fn.addFnAttr(Context->UWTable);
      F.Fn.addParamAttr(0, Context->ReadOnly);
      F.Fn.addParamAttr(0, Context->NoAlias);

      LLVM::Builder Builder(Context->LLContext);
      Builder.positionAtEnd(
          LLVM::BasicBlock::create(Context->LLContext, F.Fn, "entry"));

      const auto ArgSize = FuncType.getParamTypes().size();
      const auto RetSize = FuncType.getReturnTypes().size();

      LLVM::Value Args = Builder.createArray(ArgSize, LLVM::kValSize);
      LLVM::Value Rets =
          Builder.createArray(RetSize > 1 ? 0 : RetSize, LLVM::kValSize);

      auto ModCtx = Builder.createLoad(Context->ModCtxTy, F.Fn.getFirstParam());
      auto Arg = F.Fn.getFirstParam().getNextParam();
      for (unsigned I = 0; I < ArgSize; ++I) {
        Arg = Arg.getNextParam();
        Builder.createValuePtrStore(Arg, Args, Context->Int8Ty,
                                    I * LLVM::kValSize);
      }

      if (RetSize > 1) {
        Rets = Arg.getNextParam();
      }

      Builder.createCall(
          Context->getIntrinsic(Builder, Executable::Intrinsics::kCall,
                                LLVM::Type::getFunctionType(
                                    Context->VoidTy,
                                    {Context->Int8PtrTy, Context->Int32Ty,
                                     Context->Int8PtrTy, Context->Int8PtrTy},
                                    false)),
          {Context->getModuleInst(Builder, ModCtx),
           Context->LLContext.getInt32(FuncID), Args, Rets});

      if (RetSize == 1) {
        Builder.createRet(
            Builder.createValuePtrLoad(RTy, Rets, Context->Int8Ty));
      } else {
        Builder.createRetVoid();
      }

      Context->Functions.emplace_back(TypeIdx, F, nullptr);
      Context->ImportCount++;
      break;
    }
    case ExternalType::Table: // Table type
    {
      // Get table address type. External type checked in validation.
      const auto &TabType = ImpDesc.getExternalTableType();
      const auto AddrType = TabType.getLimit().getAddrType();
      auto Type = toLLVMType(Context->LLContext, AddrType);
      Context->TableAddrTypes.push_back(Type);
      break;
    }
    case ExternalType::Memory: // Memory type
    {
      // Get memory address type. External type checked in validation.
      const auto &MemType = ImpDesc.getExternalMemoryType();
      const auto AddrType = MemType.getLimit().getAddrType();
      auto Type = toLLVMType(Context->LLContext, AddrType);
      Context->MemoryAddrTypes.push_back(Type);
      Context->ImportedMemoryCount++;
      break;
    }
    case ExternalType::Global: // Global type
    {
      // Get global type. External type checked in validation.
      const auto &GlobType = ImpDesc.getExternalGlobalType();
      const auto &ValType = GlobType.getValType();
      auto Type = toLLVMType(Context->LLContext, ValType);
      Context->Globals.push_back(Type);
      Context->ImportedGlobalCount++;
      break;
    }
    case ExternalType::Tag: // Tag type
    {
      // Get the tag type index. External type checked in validation.
      const auto &TgType = ImpDesc.getExternalTagType();
      Context->Tags.push_back(TgType.getTypeIdx());
      break;
    }
    default:
      assumingUnreachable();
    }
  }
}

void Compiler::compile(const AST::ExportSection &) noexcept {}

void Compiler::compile(const AST::GlobalSection &GlobalSec) noexcept {
  for (const auto &GlobalSeg : GlobalSec.getContent()) {
    const auto &ValType = GlobalSeg.getGlobalType().getValType();
    auto Type = toLLVMType(Context->LLContext, ValType);
    Context->Globals.push_back(Type);
  }
}

void Compiler::compile(const AST::MemorySection &MemorySec,
                       const AST::DataSection &) noexcept {
  for (const auto &MemType : MemorySec.getContent()) {
    const auto AddrType = MemType.getLimit().getAddrType();
    auto Type = toLLVMType(Context->LLContext, AddrType);
    Context->MemoryAddrTypes.push_back(Type);
  }
}

void Compiler::compile(const AST::TableSection &TableSec,
                       const AST::ElementSection &) noexcept {
  for (const auto &TableSeg : TableSec.getContent()) {
    const auto AddrType = TableSeg.getTableType().getLimit().getAddrType();
    auto Type = toLLVMType(Context->LLContext, AddrType);
    Context->TableAddrTypes.push_back(Type);
  }
}

void Compiler::compile(const AST::TagSection &TagSec) noexcept {
  for (const auto &TgType : TagSec.getContent()) {
    Context->Tags.push_back(TgType.getTypeIdx());
  }
}

void Compiler::compileSections(const AST::Module &Module,
                               bool DeclarationsOnly) noexcept {
  // Compile Function Types
  compile(Module.getTypeSection(), DeclarationsOnly);
  // Compile ImportSection
  compile(Module.getImportSection());
  // Compile GlobalSection
  compile(Module.getGlobalSection());
  // Compile MemorySection (MemorySec, DataSec)
  compile(Module.getMemorySection(), Module.getDataSection());
  // Compile TableSection (TableSec, ElemSec)
  compile(Module.getTableSection(), Module.getElementSection());
  // Compile TagSection
  compile(Module.getTagSection());
  // Create function declarations without compiling bodies. (FunctionSec,
  // CodeSec)
  compileFunctionDeclarations(Module.getFunctionSection(),
                              Module.getCodeSection());
}

void Compiler::compileFunctionDeclarations(
    const AST::FunctionSection &FunctionSec,
    const AST::CodeSection &CodeSec) noexcept {
  const auto &TypeIdxs = FunctionSec.getContent();
  const auto &CodeSegs = CodeSec.getContent();
  assuming(TypeIdxs.size() == CodeSegs.size());

  for (size_t I = 0; I < CodeSegs.size(); ++I) {
    const auto &TypeIdx = TypeIdxs[I];
    const auto &Code = CodeSegs[I];
    assuming(TypeIdx < Context->CompositeTypes.size());
    assuming(Context->CompositeTypes[TypeIdx]->isFunc());
    const auto &FuncType = Context->CompositeTypes[TypeIdx]->getFuncType();
    const auto FuncID = Context->Functions.size();
    auto FTy = toLLVMType(Context->LLContext, Context->ModCtxPtrTy,
                          Context->ExecCtxPtrTy, FuncType);
    LLVM::FunctionCallee F = {FTy, Context->LLModule.get().addFunction(
                                       FTy, LLVMExternalLinkage,
                                       fmt::format("f{}"sv, FuncID).c_str())};
    F.Fn.setVisibility(LLVMProtectedVisibility);
    F.Fn.setDSOLocal(true);
    F.Fn.setDLLStorageClass(LLVMDLLExportStorageClass);
    F.Fn.addFnAttr(Context->NoBuiltins);
    F.Fn.addFnAttr(Context->NoStackArgProbe);
    F.Fn.addFnAttr(Context->StrictFP);
    F.Fn.addFnAttr(Context->UWTable);
    F.Fn.addParamAttr(0, Context->ReadOnly);
    F.Fn.addParamAttr(0, Context->NoAlias);
    F.Fn.addParamAttr(1, Context->ReadOnly);
    F.Fn.addParamAttr(1, Context->NoAlias);

    Context->Functions.emplace_back(TypeIdx, F, &Code);
  }
}

Expect<void> Compiler::compileFunctionBody(uint32_t LocalFuncIndex) noexcept {
  // Find the function in the Functions list
  // LocalFuncIndex is relative to the defined functions (not imports)
  uint32_t GlobalFuncIndex = Context->ImportCount + LocalFuncIndex;
  if (GlobalFuncIndex >= Context->Functions.size()) {
    spdlog::error("[lazy-jit]: function index {} out of range"sv,
                  LocalFuncIndex);
    return Unexpect(ErrCode::Value::IllegalPath);
  }

  auto &[T, F, Code] = Context->Functions[GlobalFuncIndex];
  if (!Code) {
    spdlog::error("[lazy-jit]: cannot compile import function {}"sv,
                  LocalFuncIndex);
    return Unexpect(ErrCode::Value::IllegalPath);
  }

  // Check if already compiled (function has basic blocks)
  if (F.Fn.countBasicBlocks() > 0) {
    spdlog::debug("[lazy-jit]: function {} already compiled"sv, LocalFuncIndex);
    return {};
  }

  spdlog::debug("[lazy-jit]: compiling function {}"sv, LocalFuncIndex);

  std::vector<ValType> Locals;
  for (const auto &Local : Code->getLocals()) {
    for (unsigned I = 0; I < Local.first; ++I) {
      Locals.push_back(Local.second);
    }
  }

  auto Type = Context->resolveBlockType(T);
  // A small leaf cannot recurse and its frame fits in the stack margin kept
  // below the limit, so it skips the stack limit check.
  const auto &Instrs = Code->getExpr().getInstrs();
  const bool IsSmallLeaf = Type.first.size() + Locals.size() <= 64 &&
                           std::distance(Instrs.begin(), Instrs.end()) <= 256 &&
                           std::none_of(Instrs.begin(), Instrs.end(),
                                        [](const AST::Instruction &Instr) {
                                          switch (Instr.getOpCode()) {
                                          case OpCode::Call:
                                          case OpCode::Call_indirect:
                                          case OpCode::Call_ref:
                                          case OpCode::Return_call:
                                          case OpCode::Return_call_indirect:
                                          case OpCode::Return_call_ref:
                                            return true;
                                          default:
                                            return false;
                                          }
                                        });
  const auto Level = Conf.getCompilerConfigure().getOptimizationLevel();
  FunctionCompiler::DebugInputs Debug;
  Debug.FuncIndex = GlobalFuncIndex;
  Debug.DefinedIndex = LocalFuncIndex;
  Debug.ExtendLiveness = Level == CompilerConfigure::OptimizationLevel::Og;
  Debug.LocalsInMemory = Level == CompilerConfigure::OptimizationLevel::O0;
  FunctionCompiler FC(*Context, F, Locals, Type.second.size(),
                      Conf.getCompilerConfigure().isInterruptible(),
                      Conf.getStatisticsConfigure().isInstructionCounting(),
                      Conf.getStatisticsConfigure().isCostMeasuring(),
                      Conf.getRuntimeConfigure().getRunMode() ==
                          RunMode::LazyJIT,
                      !IsSmallLeaf, Debug);
  EXPECTED_TRY(FC.compile(*Code, std::move(Type)));
  F.Fn.eliminateUnreachableBlocks();

  return {};
}

bool Compiler::shouldEmitDebugInfo(Consumer Destination,
                                   bool Warn) const noexcept {
  const auto &CC = Conf.getCompilerConfigure();
  if (!CC.isDebugInfo()) {
    return false;
  }
  if (Destination == Consumer::JIT) {
    if (!jitDebuggerSupported() && Warn) {
      spdlog::warn("debug info: the JIT gives a debugger no debug info on "
                   "this platform, option ignored"sv);
    }
    return jitDebuggerSupported();
  }
  if (CC.getOutputFormat() == CompilerConfigure::OutputFormat::Wasm) {
    spdlog::warn("debug info: universal wasm output gets no native debug "
                 "info, option ignored"sv);
    return false;
  }
  if (CodeGen::usesNativeLinker(Conf)) {
    spdlog::warn("debug info: the native linker does not write debug info, "
                 "option ignored"sv);
    return false;
  }
  return true;
}

Expect<LLVM::Data>
LLVM::Compiler::compileInfrastructure(const AST::Module &Module) noexcept {
  // Check the module is validated.
  if (unlikely(!Module.getIsValidated())) {
    spdlog::error(ErrCode::Value::NotValidated);
    return Unexpect(ErrCode::Value::NotValidated);
  }

  EXPECTED_TRY(const auto HeapMode, getHeapMode());

  std::unique_lock Lock(Mutex);
  spdlog::info("[lazy-jit]: compile infrastructure start"sv);

  Data D;
  auto LLContext = initLLVMModule(D);
  auto &LLModule = D.extract().LLModule;
  // The builder takes the alignment of loads and stores from the data layout.
  auto &TM = D.extract().TM;
  EXPECTED_TRY(createTargetMachine(LLModule, TM));

  CompileContext NewContext(LLContext, LLModule,
                            Conf.getCompilerConfigure().isGenericBinary(),
                            HeapMode);
  RAIICleanup Cleanup(Context, &NewContext);
  // The function bodies come in later batches, so the version keeps the
  // heap mode.
  Context->DecodesHeapOffsets = true;
  D.extract().Version = Context->addVersionGlobal();
  std::unique_ptr<DebugInfo::ModuleDebugInfo> DI;
  if (shouldEmitDebugInfo(Consumer::JIT)) {
    DI = DebugInfo::ModuleDebugInfo::create(
        Module, LLModule.unwrap(),
        DebugInfo::ModuleDebugInfo::Part::GlobalsOnly, D.extract().DebugReader,
        isOptimized(Conf));
    D.extract().HasDebugInfo = DI != nullptr;
  }

  // Compile all sections and the function declarations without bodies.
  compileSections(Module, false);
  // Compile ExportSection
  compile(Module.getExportSection());

  // Set initializer for constant value
  Context->finalizeIntrinsicsTable();
  if (DI) {
    DI->finalize();
  }

  if (auto VerifyMsg = verifyModule(LLModule, DI.get())) {
    spdlog::error("LLVM module verification failed: {}"sv, *VerifyMsg);
    return Unexpect(ErrCode::Value::InvalidAOTConfigure);
  }

  spdlog::info("[lazy-jit]: infrastructure compilation done"sv);

  return Expect<Data>{std::move(D)};
}

Expect<LLVM::Data>
Compiler::compileFunctions(Data &&LLData, const AST::Module &Module,
                           Span<const uint32_t> LocalFuncIndices) noexcept {
  if (unlikely(!Module.getIsValidated())) {
    spdlog::error(ErrCode::Value::NotValidated);
    return Unexpect(ErrCode::Value::NotValidated);
  }
  if (unlikely(LocalFuncIndices.empty())) {
    spdlog::error("[lazy-jit]: compileFunctions with empty index list"sv);
    return Unexpect(ErrCode::Value::IllegalPath);
  }

  EXPECTED_TRY(const auto HeapMode, getHeapMode());

  std::unique_lock Lock(Mutex);
  std::vector<uint32_t> Sorted(LocalFuncIndices.begin(),
                               LocalFuncIndices.end());
  std::sort(Sorted.begin(), Sorted.end());
  Sorted.erase(std::unique(Sorted.begin(), Sorted.end()), Sorted.end());

  spdlog::debug("[lazy-jit]: compile functions batch ({}) start"sv,
                Sorted.size());

  // Each batch starts from a fresh module sharing the same thread-safe
  // context: on success the previous batch module was consumed by the JIT,
  // and after a failed batch the leftover module must be discarded so its
  // declarations are not re-added on top of themselves.
  LLData.extract().resetModule();
  auto LLContext = initLLVMModule(LLData);
  auto &LLModule = LLData.extract().LLModule;
  // The builder takes the alignment of loads and stores from the data layout.
  auto &TM = LLData.extract().TM;
  EXPECTED_TRY(createTargetMachine(LLModule, TM));

  CompileContext NewContext(LLContext, LLModule,
                            Conf.getCompilerConfigure().isGenericBinary(),
                            HeapMode);
  RAIICleanup Cleanup(Context, &NewContext);
  std::unique_ptr<DebugInfo::ModuleDebugInfo> DI;
  if (shouldEmitDebugInfo(Consumer::JIT, false)) {
    DI = DebugInfo::ModuleDebugInfo::create(
        Module, LLModule.unwrap(),
        DebugInfo::ModuleDebugInfo::Part::FunctionsOnly,
        LLData.extract().DebugReader, isOptimized(Conf));
    Context->DI = DI.get();
  }

  // Emit the type wrappers as external declarations resolved against the
  // infrastructure module, then declare the functions and compile the
  // requested bodies.
  compileSections(Module, true);

  for (uint32_t FuncIndex : Sorted) {
    EXPECTED_TRY(compileFunctionBody(FuncIndex));
  }

  if (DI) {
    DI->finalize();
  }

  spdlog::info("[lazy-jit]: verify batch ({} funcs) start"sv, Sorted.size());
  if (auto VerifyMsg = verifyModule(LLModule, DI.get())) {
    spdlog::error("[lazy-jit]: batch verification failed: {}"sv, *VerifyMsg);
    return Unexpect(ErrCode::Value::InvalidAOTConfigure);
  }
  spdlog::info("[lazy-jit]: verify batch ({} funcs) done"sv, Sorted.size());

  EXPECTED_TRY(optimize(LLModule, TM));
  if (auto VerifyMsg = verifyModule(LLModule, DI.get())) {
    spdlog::error("LLVM module verification failed after optimization: {}"sv,
                  *VerifyMsg);
    return Unexpect(ErrCode::Value::InvalidAOTConfigure);
  }

  spdlog::debug("[lazy-jit]: compile functions batch ({}) done"sv,
                Sorted.size());
  return Expect<Data>{std::move(LLData)};
}

} // namespace LLVM
} // namespace WasmEdge
