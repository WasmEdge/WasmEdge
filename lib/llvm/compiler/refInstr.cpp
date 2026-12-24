// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "compiler/function_compiler.h"

#include <algorithm>
#include <array>

namespace WasmEdge {

Expect<void>
FunctionCompiler::compileRefOp(const AST::Instruction &Instr) noexcept {
  switch (Instr.getOpCode()) {
  case OpCode::Ref__null: {
    stackPush(LLContext.getInt64(0), Instr.getValType());
    break;
  }
  case OpCode::Ref__is_null:
    stackPush(Builder.createZExt(
        Builder.createICmpEQ(stackPop(), LLContext.getInt64(0)),
        Context.Int32Ty));
    break;
  case OpCode::Ref__func:
    stackPush(Builder.createCall(
                  Context.getIntrinsic(
                      Builder, Executable::Intrinsics::kRefFunc,
                      LLVM::Type::getFunctionType(
                          Context.RefTy, {Context.Int8PtrTy, Context.Int32Ty},
                          false)),
                  {Context.getModuleInst(Builder, ModCtx),
                   LLContext.getInt32(Instr.getTargetIndex())}),
              TypeCode::FuncRef);
    break;
  case OpCode::Ref__eq: {
    LLVM::Value RHS = stackPop();
    LLVM::Value LHS = stackPop();
    stackPush(
        Builder.createZExt(Builder.createICmpEQ(LHS, RHS), Context.Int32Ty));
    break;
  }
  case OpCode::Ref__as_non_null: {
    auto Next = LLVM::BasicBlock::create(LLContext, F.Fn, "ref_as_non_null.ok");
    auto IsNotNull = Builder.createLikely(
        Builder.createICmpNE(Stack.back().Value, LLContext.getInt64(0)));
    Builder.createCondBr(IsNotNull, Next,
                         getTrapBB(ErrCode::Value::CastNullToNonNull));
    Builder.positionAtEnd(Next);
    break;
  }

  // Reference Instructions (GC proposal)
  case OpCode::Struct__new:
  case OpCode::Struct__new_default: {
    LLVM::Value Args = LLVM::Value::getConstPointerNull(Context.Int8PtrTy);
    assuming(Instr.getTargetIndex() < Context.CompositeTypes.size());
    const auto *CompType = Context.CompositeTypes[Instr.getTargetIndex()];
    assuming(CompType != nullptr && !CompType->isFunc());
    auto ArgSize = CompType->getFieldTypes().size();
    if (Instr.getOpCode() == OpCode::Struct__new) {
      std::vector<LLVM::Value> ArgsVec(ArgSize, nullptr);
      for (size_t I = 0; I < ArgSize; ++I) {
        ArgsVec[ArgSize - I - 1] = stackPop();
      }
      Args = getTmpValues(ArgSize);
      Builder.createArrayPtrStore(ArgsVec, Args, Context.Int8Ty,
                                  LLVM::kValSize);
    } else {
      ArgSize = 0;
    }
    const auto Prev = pushShadowFrame();
    auto Ref = Builder.createCall(
        Context.getIntrinsic(
            Builder, Executable::Intrinsics::kStructNew,
            LLVM::Type::getFunctionType(Context.RefTy,
                                        {Context.Int8PtrTy, Context.Int32Ty,
                                         Context.Int8PtrTy, Context.Int32Ty},
                                        false)),
        {Context.getModuleInst(Builder, ModCtx),
         LLContext.getInt32(Instr.getTargetIndex()), Args,
         LLContext.getInt32(static_cast<uint32_t>(ArgSize))});
    popShadowFrame(Prev);
    stackPush(Ref, ValType(TypeCode::Ref, Instr.getTargetIndex()));
    if (Instr.getOpCode() == OpCode::Struct__new) {
      endTmpValues();
    }
    break;
  }
  case OpCode::Struct__get:
  case OpCode::Struct__get_u:
  case OpCode::Struct__get_s: {
    assuming(static_cast<size_t>(Instr.getTargetIndex()) <
             Context.CompositeTypes.size());
    const auto *CompType = Context.CompositeTypes[Instr.getTargetIndex()];
    assuming(CompType != nullptr && !CompType->isFunc());
    assuming(static_cast<size_t>(Instr.getSourceIndex()) <
             CompType->getFieldTypes().size());
    const auto &StorageType =
        CompType->getFieldTypes()[Instr.getSourceIndex()].getStorageType();
    auto Ref = stackPop();
    auto IsSigned = (Instr.getOpCode() == OpCode::Struct__get_s)
                        ? LLContext.getInt32(1)
                        : LLContext.getInt32(0);
    LLVM::Value Ret = getTmpValues(1);
    Builder.createCall(
        Context.getIntrinsic(
            Builder, Executable::Intrinsics::kStructGet,
            LLVM::Type::getFunctionType(Context.VoidTy,
                                        {Context.Int8PtrTy, Context.RefTy,
                                         Context.Int32Ty, Context.Int32Ty,
                                         Context.Int32Ty, Context.Int8PtrTy},
                                        false)),
        {Context.getModuleInst(Builder, ModCtx), Ref,
         LLContext.getInt32(Instr.getTargetIndex()),
         LLContext.getInt32(Instr.getSourceIndex()), IsSigned, Ret});

    const auto ResultType =
        StorageType.isPackType() ? ValType(TypeCode::I32) : StorageType;
    stackPush(Builder.createValuePtrLoad(toLLVMType(LLContext, ResultType), Ret,
                                         Context.Int8Ty),
              ResultType);
    endTmpValues();
    break;
  }
  case OpCode::Struct__set: {
    auto Val = stackPop();
    auto Ref = stackPop();
    LLVM::Value Arg = getTmpValues(1);
    Builder.createValuePtrStore(Val, Arg, Context.Int8Ty);
    Builder.createCall(
        Context.getIntrinsic(
            Builder, Executable::Intrinsics::kStructSet,
            LLVM::Type::getFunctionType(Context.VoidTy,
                                        {Context.Int8PtrTy, Context.RefTy,
                                         Context.Int32Ty, Context.Int32Ty,
                                         Context.Int8PtrTy},
                                        false)),
        {Context.getModuleInst(Builder, ModCtx), Ref,
         LLContext.getInt32(Instr.getTargetIndex()),
         LLContext.getInt32(Instr.getSourceIndex()), Arg});
    endTmpValues();
    break;
  }
  case OpCode::Array__new: {
    auto Length = stackPop();
    auto Val = stackPop();
    LLVM::Value Arg = getTmpValues(1);
    Builder.createValuePtrStore(Val, Arg, Context.Int8Ty);
    const auto Prev = pushShadowFrame();
    auto Ref = Builder.createCall(
        Context.getIntrinsic(
            Builder, Executable::Intrinsics::kArrayNew,
            LLVM::Type::getFunctionType(Context.RefTy,
                                        {Context.Int8PtrTy, Context.Int32Ty,
                                         Context.Int32Ty, Context.Int8PtrTy,
                                         Context.Int32Ty},
                                        false)),
        {Context.getModuleInst(Builder, ModCtx),
         LLContext.getInt32(Instr.getTargetIndex()), Length, Arg,
         LLContext.getInt32(1)});
    popShadowFrame(Prev);
    stackPush(Ref, ValType(TypeCode::Ref, Instr.getTargetIndex()));
    endTmpValues();
    break;
  }
  case OpCode::Array__new_default: {
    auto Length = stackPop();
    LLVM::Value Arg = LLVM::Value::getConstPointerNull(Context.Int8PtrTy);
    const auto Prev = pushShadowFrame();
    auto Ref = Builder.createCall(
        Context.getIntrinsic(
            Builder, Executable::Intrinsics::kArrayNew,
            LLVM::Type::getFunctionType(Context.RefTy,
                                        {Context.Int8PtrTy, Context.Int32Ty,
                                         Context.Int32Ty, Context.Int8PtrTy,
                                         Context.Int32Ty},
                                        false)),
        {Context.getModuleInst(Builder, ModCtx),
         LLContext.getInt32(Instr.getTargetIndex()), Length, Arg,
         LLContext.getInt32(0)});
    popShadowFrame(Prev);
    stackPush(Ref, ValType(TypeCode::Ref, Instr.getTargetIndex()));
    break;
  }
  case OpCode::Array__new_fixed: {
    const auto ArgSize = Instr.getSourceIndex();
    std::vector<LLVM::Value> ArgsVec(ArgSize, nullptr);
    for (size_t I = 0; I < ArgSize; ++I) {
      ArgsVec[ArgSize - I - 1] = stackPop();
    }
    LLVM::Value Args = getTmpValues(ArgSize);
    Builder.createArrayPtrStore(ArgsVec, Args, Context.Int8Ty, LLVM::kValSize);
    const auto Prev = pushShadowFrame();
    auto Ref = Builder.createCall(
        Context.getIntrinsic(
            Builder, Executable::Intrinsics::kArrayNew,
            LLVM::Type::getFunctionType(Context.RefTy,
                                        {Context.Int8PtrTy, Context.Int32Ty,
                                         Context.Int32Ty, Context.Int8PtrTy,
                                         Context.Int32Ty},
                                        false)),
        {Context.getModuleInst(Builder, ModCtx),
         LLContext.getInt32(Instr.getTargetIndex()),
         LLContext.getInt32(ArgSize), Args, LLContext.getInt32(ArgSize)});
    popShadowFrame(Prev);
    stackPush(Ref, ValType(TypeCode::Ref, Instr.getTargetIndex()));
    endTmpValues();
    break;
  }
  case OpCode::Array__new_data:
  case OpCode::Array__new_elem: {
    auto Length = stackPop();
    auto Start = stackPop();
    const auto Prev = pushShadowFrame();
    auto Ref = Builder.createCall(
        Context.getIntrinsic(
            Builder,
            ((Instr.getOpCode() == OpCode::Array__new_data)
                 ? Executable::Intrinsics::kArrayNewData
                 : Executable::Intrinsics::kArrayNewElem),
            LLVM::Type::getFunctionType(Context.RefTy,
                                        {Context.Int8PtrTy, Context.Int32Ty,
                                         Context.Int32Ty, Context.Int32Ty,
                                         Context.Int32Ty},
                                        false)),
        {Context.getModuleInst(Builder, ModCtx),
         LLContext.getInt32(Instr.getTargetIndex()),
         LLContext.getInt32(Instr.getSourceIndex()), Start, Length});
    popShadowFrame(Prev);
    stackPush(Ref, ValType(TypeCode::Ref, Instr.getTargetIndex()));
    break;
  }
  case OpCode::Array__get:
  case OpCode::Array__get_u:
  case OpCode::Array__get_s: {
    assuming(static_cast<size_t>(Instr.getTargetIndex()) <
             Context.CompositeTypes.size());
    const auto *CompType = Context.CompositeTypes[Instr.getTargetIndex()];
    assuming(CompType != nullptr && !CompType->isFunc());
    assuming(static_cast<size_t>(1) == CompType->getFieldTypes().size());
    const auto &StorageType = CompType->getFieldTypes()[0].getStorageType();
    auto Idx = stackPop();
    auto Ref = stackPop();
    auto IsSigned = (Instr.getOpCode() == OpCode::Array__get_s)
                        ? LLContext.getInt32(1)
                        : LLContext.getInt32(0);
    LLVM::Value Ret = getTmpValues(1);
    Builder.createCall(
        Context.getIntrinsic(
            Builder, Executable::Intrinsics::kArrayGet,
            LLVM::Type::getFunctionType(Context.VoidTy,
                                        {Context.Int8PtrTy, Context.RefTy,
                                         Context.Int32Ty, Context.Int32Ty,
                                         Context.Int32Ty, Context.Int8PtrTy},
                                        false)),
        {Context.getModuleInst(Builder, ModCtx), Ref,
         LLContext.getInt32(Instr.getTargetIndex()), Idx, IsSigned, Ret});

    const auto ResultType =
        StorageType.isPackType() ? ValType(TypeCode::I32) : StorageType;
    stackPush(Builder.createValuePtrLoad(toLLVMType(LLContext, ResultType), Ret,
                                         Context.Int8Ty),
              ResultType);
    endTmpValues();
    break;
  }
  case OpCode::Array__set: {
    auto Val = stackPop();
    auto Idx = stackPop();
    auto Ref = stackPop();
    LLVM::Value Arg = getTmpValues(1);
    Builder.createValuePtrStore(Val, Arg, Context.Int8Ty);
    Builder.createCall(
        Context.getIntrinsic(
            Builder, Executable::Intrinsics::kArraySet,
            LLVM::Type::getFunctionType(Context.VoidTy,
                                        {Context.Int8PtrTy, Context.RefTy,
                                         Context.Int32Ty, Context.Int32Ty,
                                         Context.Int8PtrTy},
                                        false)),
        {Context.getModuleInst(Builder, ModCtx), Ref,
         LLContext.getInt32(Instr.getTargetIndex()), Idx, Arg});
    endTmpValues();
    break;
  }
  case OpCode::Array__len: {
    auto Ref = stackPop();
    stackPush(Builder.createCall(
        Context.getIntrinsic(Builder, Executable::Intrinsics::kArrayLen,
                             LLVM::Type::getFunctionType(
                                 Context.Int32Ty, {Context.RefTy}, false)),
        {Ref}));
    break;
  }
  case OpCode::Array__fill: {
    auto Cnt = stackPop();
    auto Val = stackPop();
    auto Off = stackPop();
    auto Ref = stackPop();
    LLVM::Value Arg = getTmpValues(1);
    Builder.createValuePtrStore(Val, Arg, Context.Int8Ty);
    Builder.createCall(
        Context.getIntrinsic(
            Builder, Executable::Intrinsics::kArrayFill,
            LLVM::Type::getFunctionType(Context.VoidTy,
                                        {Context.Int8PtrTy, Context.RefTy,
                                         Context.Int32Ty, Context.Int32Ty,
                                         Context.Int32Ty, Context.Int8PtrTy},
                                        false)),
        {Context.getModuleInst(Builder, ModCtx), Ref,
         LLContext.getInt32(Instr.getTargetIndex()), Off, Cnt, Arg});
    endTmpValues();
    break;
  }
  case OpCode::Array__copy: {
    auto Cnt = stackPop();
    auto SrcOff = stackPop();
    auto SrcRef = stackPop();
    auto DstOff = stackPop();
    auto DstRef = stackPop();
    Builder.createCall(
        Context.getIntrinsic(
            Builder, Executable::Intrinsics::kArrayCopy,
            LLVM::Type::getFunctionType(Context.VoidTy,
                                        {Context.Int8PtrTy, Context.RefTy,
                                         Context.Int32Ty, Context.Int32Ty,
                                         Context.RefTy, Context.Int32Ty,
                                         Context.Int32Ty, Context.Int32Ty},
                                        false)),
        {Context.getModuleInst(Builder, ModCtx), DstRef,
         LLContext.getInt32(Instr.getTargetIndex()), DstOff, SrcRef,
         LLContext.getInt32(Instr.getSourceIndex()), SrcOff, Cnt});
    break;
  }
  case OpCode::Array__init_data:
  case OpCode::Array__init_elem: {
    auto Cnt = stackPop();
    auto SrcOff = stackPop();
    auto DstOff = stackPop();
    auto Ref = stackPop();
    Builder.createCall(
        Context.getIntrinsic(
            Builder,
            ((Instr.getOpCode() == OpCode::Array__init_data)
                 ? Executable::Intrinsics::kArrayInitData
                 : Executable::Intrinsics::kArrayInitElem),
            LLVM::Type::getFunctionType(Context.VoidTy,
                                        {Context.Int8PtrTy, Context.RefTy,
                                         Context.Int32Ty, Context.Int32Ty,
                                         Context.Int32Ty, Context.Int32Ty,
                                         Context.Int32Ty},
                                        false)),
        {Context.getModuleInst(Builder, ModCtx), Ref,
         LLContext.getInt32(Instr.getTargetIndex()),
         LLContext.getInt32(Instr.getSourceIndex()), DstOff, SrcOff, Cnt});
    break;
  }
  case OpCode::Ref__test:
  case OpCode::Ref__test_null: {
    auto Ref = stackPop();
    std::array<uint8_t, 16> Buf = {0};
    std::copy_n(Instr.getValType().getRawData().cbegin(), 8, Buf.begin());
    auto VType = Builder.createExtractElement(
        Builder.createBitCast(LLVM::Value::getConstVector8(LLContext, Buf),
                              Context.Int64x2Ty),
        LLContext.getInt64(0));
    stackPush(Builder.createCall(
        Context.getIntrinsic(
            Builder, Executable::Intrinsics::kRefTest,
            LLVM::Type::getFunctionType(
                Context.Int32Ty,
                {Context.Int8PtrTy, Context.RefTy, Context.Int64Ty}, false)),
        {Context.getModuleInst(Builder, ModCtx), Ref, VType}));
    break;
  }
  case OpCode::Ref__cast:
  case OpCode::Ref__cast_null: {
    auto Ref = stackPop();
    std::array<uint8_t, 16> Buf = {0};
    std::copy_n(Instr.getValType().getRawData().cbegin(), 8, Buf.begin());
    auto VType = Builder.createExtractElement(
        Builder.createBitCast(LLVM::Value::getConstVector8(LLContext, Buf),
                              Context.Int64x2Ty),
        LLContext.getInt64(0));
    stackPush(Builder.createCall(
                  Context.getIntrinsic(
                      Builder, Executable::Intrinsics::kRefCast,
                      LLVM::Type::getFunctionType(
                          Context.RefTy,
                          {Context.Int8PtrTy, Context.RefTy, Context.Int64Ty},
                          false)),
                  {Context.getModuleInst(Builder, ModCtx), Ref, VType}),
              Instr.getValType());
    break;
  }
  case OpCode::Any__convert_extern:
  case OpCode::Extern__convert_any:
    // A reference is the same value seen from inside and from outside.
    break;
  case OpCode::Ref__i31:
    stackPush(Builder.createZExt(
                  Builder.createOr(
                      Builder.createShl(stackPop(), LLContext.getInt32(1)),
                      LLContext.getInt32(RefVariant::kI31Tag)),
                  Context.RefTy),
              TypeCode::I31Ref);
    break;
  case OpCode::I31__get_s:
  case OpCode::I31__get_u: {
    auto Next = LLVM::BasicBlock::create(LLContext, F.Fn, "i31.get.ok");
    auto Val = Builder.createTrunc(stackPop(), Context.Int32Ty);
    auto IsNotNull = Builder.createLikely(Builder.createICmpNE(
        Builder.createAnd(Val, LLContext.getInt32(RefVariant::kI31Tag)),
        LLContext.getInt32(0)));
    Builder.createCondBr(IsNotNull, Next,
                         getTrapBB(ErrCode::Value::AccessNullI31));
    Builder.positionAtEnd(Next);
    if (Instr.getOpCode() == OpCode::I31__get_s) {
      stackPush(Builder.createAShr(Val, LLContext.getInt32(1)));
    } else {
      stackPush(Builder.createLShr(Val, LLContext.getInt32(1)));
    }
    break;
  }

  // Parametric Instructions
  case OpCode::Drop:
    stackPop();
    break;
  case OpCode::Select:
  case OpCode::Select_t: {
    auto Cond = Builder.createICmpNE(stackPop(), LLContext.getInt32(0));
    const auto Type = Stack.back().Type;
    auto False = stackPop();
    auto True = stackPop();
    stackPush(Builder.createSelect(Cond, True, False), Type);
    break;
  }

    // Variable Instructions
  default:
    assumingUnreachable();
  }
  return {};
}

} // namespace WasmEdge
