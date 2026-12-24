// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "compiler/context.h"

#include <cstdint>
#include <initializer_list>
#include <string_view>
#include <utility>
#include <vector>

using namespace std::literals;

namespace WasmEdge::LLVM {

Compiler::CompileContext::CompileContext(
    LLVM::Context C, LLVM::Module &M, bool IsGenericBinary,
    std::optional<Runtime::HeapMode> Mode) noexcept
    : LLContext(C), LLModule(M),
      Cold(LLVM::Attribute::createEnum(C, LLVM::Core::Cold, 0)),
      NoAlias(LLVM::Attribute::createEnum(C, LLVM::Core::NoAlias, 0)),
      NoBuiltins(LLVM::Attribute::createString(C, "no-builtins"sv, {})),
      NoInline(LLVM::Attribute::createEnum(C, LLVM::Core::NoInline, 0)),
      NoReturn(LLVM::Attribute::createEnum(C, LLVM::Core::NoReturn, 0)),
      ReadOnly(LLVM::Attribute::createEnum(C, LLVM::Core::ReadOnly, 0)),
      StrictFP(LLVM::Attribute::createEnum(C, LLVM::Core::StrictFP, 0)),
      UWTable(LLVM::Attribute::createEnum(C, LLVM::Core::UWTable,
                                          LLVM::Core::UWTableDefault)),
      NoStackArgProbe(
          LLVM::Attribute::createString(C, "no-stack-arg-probe"sv, {})),
      VoidTy(LLContext.getVoidTy()), Int8Ty(LLContext.getInt8Ty()),
      Int16Ty(LLContext.getInt16Ty()), Int32Ty(LLContext.getInt32Ty()),
      Int64Ty(LLContext.getInt64Ty()), Int128Ty(LLContext.getInt128Ty()),
      FloatTy(LLContext.getFloatTy()), DoubleTy(LLContext.getDoubleTy()),
      Int8x16Ty(LLVM::Type::getVectorType(Int8Ty, 16)),
      Int16x8Ty(LLVM::Type::getVectorType(Int16Ty, 8)),
      Int32x4Ty(LLVM::Type::getVectorType(Int32Ty, 4)),
      Floatx4Ty(LLVM::Type::getVectorType(FloatTy, 4)),
      Int64x2Ty(LLVM::Type::getVectorType(Int64Ty, 2)),
      Doublex2Ty(LLVM::Type::getVectorType(DoubleTy, 2)),
      Int128x1Ty(LLVM::Type::getVectorType(Int128Ty, 1)), RefTy(Int64Ty),
      Int8PtrTy(Int8Ty.getPointerTo()), Int32PtrTy(Int32Ty.getPointerTo()),
      Int64PtrTy(Int64Ty.getPointerTo()), Int128PtrTy(Int128Ty.getPointerTo()),
      Int8PtrPtrTy(Int8PtrTy.getPointerTo()),
      ModCtxTy(LLVM::Type::getStructType(
          "ModCtx",
          std::initializer_list<LLVM::Type>{
#if WASMEDGE_ALLOCATOR_IS_STABLE
              // MemoryPtrs
              Int8PtrTy.getPointerTo(),
#else
              // MemoryPtrs
              Int8PtrPtrTy.getPointerTo(),
#endif
              // MemorySizes
              Int64PtrTy.getPointerTo(),
              // TableRefs
              RefTy.getPointerTo().getPointerTo().getPointerTo(),
              // TableSizes
              Int64PtrTy.getPointerTo(),
              // Globals
              Int128PtrTy.getPointerTo(),
              // ModuleInst
              Int8PtrTy,
              // Tags
              Int8PtrPtrTy,
          })),
      ModCtxPtrTy(ModCtxTy.getPointerTo()),
      ExecCtxTy(LLVM::Type::getStructType(
          "ExecCtx",
          std::initializer_list<LLVM::Type>{
              // InstrCount
              Int64PtrTy,
              // CostTable
              LLVM::Type::getArrayType(Int64Ty, UINT16_MAX + 1).getPointerTo(),
              // Gas
              Int64PtrTy,
              // GasLimit
              Int64Ty,
              // Stop
              Int8PtrTy,
              // PendingExnTagAddr
              Int8PtrPtrTy,
              // StackLimit
              Int8PtrTy,
              // Heap
              Int8PtrTy,
              // ShadowHead
              Int8PtrPtrTy,
              // GCStopFlag
              Int32PtrTy,
          })),
      ExecCtxPtrTy(ExecCtxTy.getPointerTo()),
      ShadowFrameTy(LLVM::Type::getStructType("ShadowFrame",
                                              std::initializer_list<LLVM::Type>{
                                                  // Prev
                                                  Int8PtrTy,
                                                  // Count
                                                  Int32Ty,
                                                  // Slots
                                                  Int64PtrTy,
                                              })),
      IntrinsicsTableTy(LLVM::Type::getArrayType(
          Int8Ty.getPointerTo(),
          static_cast<uint32_t>(Executable::Intrinsics::kIntrinsicMax))),
      IntrinsicsTablePtrTy(IntrinsicsTableTy.getPointerTo()),
      IntrinsicsTable(LLModule.get().addGlobal(IntrinsicsTablePtrTy, true,
                                               LLVMExternalLinkage,
                                               LLVM::Value(), "intrinsics")),
      HeapMode(Mode) {
  Trap.Ty = LLVM::Type::getFunctionType(VoidTy, {Int32Ty});
  Trap.Fn = LLModule.get().addFunction(Trap.Ty, LLVMPrivateLinkage, "trap");
  Trap.Fn.setDSOLocal(true);
  Trap.Fn.addFnAttr(NoStackArgProbe);
  Trap.Fn.addFnAttr(StrictFP);
  Trap.Fn.addFnAttr(UWTable);
  Trap.Fn.addFnAttr(NoReturn);
  Trap.Fn.addFnAttr(Cold);
  Trap.Fn.addFnAttr(NoInline);

  if (!IsGenericBinary) {
    SubtargetFeatures = LLVM::getHostCPUFeatures();
    auto Features = SubtargetFeatures.string_view();
    while (!Features.empty()) {
      std::string_view Feature;
      if (auto Pos = Features.find(','); Pos != std::string_view::npos) {
        Feature = Features.substr(0, Pos);
        Features = Features.substr(Pos + 1);
      } else {
        Feature = std::exchange(Features, std::string_view());
      }
      if (Feature[0] != '+') {
        continue;
      }
      Feature = Feature.substr(1);

#if defined(__x86_64__)
      if (!SupportXOP && Feature == "xop"sv) {
        SupportXOP = true;
      }
      if (!SupportSSE4_1 && Feature == "sse4.1"sv) {
        SupportSSE4_1 = true;
      }
      if (!SupportSSSE3 && Feature == "ssse3"sv) {
        SupportSSSE3 = true;
      }
#endif
    }
  }

  compileTrap();
}

LLVM::FunctionCallee
Compiler::CompileContext::addCallThunk(uint32_t FuncIndex, uint32_t TypeIdx,
                                       const char *Name) noexcept {
  const auto &FuncType = CompositeTypes[TypeIdx]->getFuncType();
  auto FTy = toLLVMType(LLContext, ModCtxPtrTy, ExecCtxPtrTy, FuncType);
  auto RTy = FTy.getReturnType();
  auto F = LLVM::FunctionCallee{
      FTy, LLModule.get().addFunction(FTy, LLVMInternalLinkage, Name)};
  F.Fn.setDSOLocal(true);
  F.Fn.addFnAttr(NoBuiltins);
  F.Fn.addFnAttr(NoStackArgProbe);
  F.Fn.addFnAttr(StrictFP);
  F.Fn.addFnAttr(UWTable);
  F.Fn.addParamAttr(0, ReadOnly);
  F.Fn.addParamAttr(0, NoAlias);

  LLVM::Builder Builder(LLContext);
  Builder.positionAtEnd(LLVM::BasicBlock::create(LLContext, F.Fn, "entry"));

  const auto ArgSize = FuncType.getParamTypes().size();
  const auto RetSize = FuncType.getReturnTypes().size();

  LLVM::Value Args = Builder.createArray(ArgSize, LLVM::kValSize);
  LLVM::Value Rets =
      Builder.createArray(RetSize > 1 ? 0 : RetSize, LLVM::kValSize);

  auto ModCtx = Builder.createLoad(ModCtxTy, F.Fn.getFirstParam());
  auto Arg = F.Fn.getFirstParam().getNextParam();
  for (unsigned I = 0; I < ArgSize; ++I) {
    Arg = Arg.getNextParam();
    Builder.createValuePtrStore(Arg, Args, Int8Ty, I * LLVM::kValSize);
  }

  if (RetSize > 1) {
    Rets = Arg.getNextParam();
  }

  Builder.createCall(
      getIntrinsic(
          Builder, Executable::Intrinsics::kCall,
          LLVM::Type::getFunctionType(
              VoidTy, {Int8PtrTy, Int32Ty, Int8PtrTy, Int8PtrTy}, false)),
      {getModuleInst(Builder, ModCtx), LLContext.getInt32(FuncIndex), Args,
       Rets});

  if (RetSize == 1) {
    Builder.createRet(Builder.createValuePtrLoad(RTy, Rets, Int8Ty));
  } else {
    Builder.createRetVoid();
  }
  return F;
}

bool isVoidReturn(Span<const ValType> ValTypes) noexcept {
  return ValTypes.empty();
}

LLVM::Type toLLVMType(LLVM::Context LLContext,
                      const ValType &ValType) noexcept {
  switch (ValType.getCode()) {
  case TypeCode::I32:
    return LLContext.getInt32Ty();
  case TypeCode::I64:
  case TypeCode::Ref:
  case TypeCode::RefNull:
    return LLContext.getInt64Ty();
  case TypeCode::V128:
    return LLVM::Type::getVectorType(LLContext.getInt64Ty(), 2);
  case TypeCode::F32:
    return LLContext.getFloatTy();
  case TypeCode::F64:
    return LLContext.getDoubleTy();
  default:
    assumingUnreachable();
  }
}

LLVM::Type toLLVMType(LLVM::Context LLContext,
                      const AddressType AddrType) noexcept {
  switch (AddrType) {
  case AddressType::I32:
    return LLContext.getInt32Ty();
  case AddressType::I64:
    return LLContext.getInt64Ty();
  default:
    assumingUnreachable();
  }
}

std::vector<LLVM::Type>
toLLVMTypeVector(LLVM::Context LLContext,
                 Span<const ValType> ValTypes) noexcept {
  std::vector<LLVM::Type> Result;
  Result.reserve(ValTypes.size());
  for (const auto &Type : ValTypes) {
    Result.push_back(toLLVMType(LLContext, Type));
  }
  return Result;
}

LLVM::Type toLLVMType(LLVM::Context LLContext, LLVM::Type ModCtxPtrTy,
                      LLVM::Type ExecCtxPtrTy,
                      const AST::FunctionType &FuncType) noexcept {
  const auto &ReturnTypes = FuncType.getReturnTypes();
  auto ArgsTy = toLLVMTypeVector(LLContext, FuncType.getParamTypes());
  ArgsTy.insert(ArgsTy.begin(), ExecCtxPtrTy);
  ArgsTy.insert(ArgsTy.begin(), ModCtxPtrTy);
  if (ReturnTypes.size() > 1) {
    ArgsTy.push_back(LLContext.getInt8Ty().getPointerTo());
  }
  auto RetTy = ReturnTypes.size() == 1
                   ? toLLVMType(LLContext, ReturnTypes.front())
                   : LLContext.getVoidTy();
  return LLVM::Type::getFunctionType(RetTy, ArgsTy);
}

LLVM::Value toLLVMConstantZero(LLVM::Context LLContext,
                               const ValType &ValType) noexcept {
  switch (ValType.getCode()) {
  case TypeCode::I32:
    return LLVM::Value::getConstNull(LLContext.getInt32Ty());
  case TypeCode::I64:
  case TypeCode::Ref:
  case TypeCode::RefNull:
    return LLVM::Value::getConstNull(LLContext.getInt64Ty());
  case TypeCode::V128:
    return LLVM::Value::getConstNull(
        LLVM::Type::getVectorType(LLContext.getInt64Ty(), 2));
  case TypeCode::F32:
    return LLVM::Value::getConstNull(LLContext.getFloatTy());
  case TypeCode::F64:
    return LLVM::Value::getConstNull(LLContext.getDoubleTy());
  default:
    assumingUnreachable();
  }
}

} // namespace WasmEdge::LLVM
