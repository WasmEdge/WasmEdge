// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "compiler/function_compiler.h"

#include "executor/stopstate.h"
#include "gc/controller.h"
#include "runtime/instance/function.h"
#include "runtime/refheap.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <iterator>
#include <limits>

using namespace std::literals;

namespace WasmEdge {

namespace {

/// The references in `Args`, the arguments of a compiled call after the two
/// contexts.
std::vector<LLVM::Value> getRefArgs(Span<const LLVM::Value> Args,
                                    Span<const ValType> Types) noexcept {
  std::vector<LLVM::Value> Refs;
  for (size_t I = 0; I < Types.size(); ++I) {
    if (Types[I].isRefType()) {
      Refs.push_back(Args[I + 2]);
    }
  }
  return Refs;
}

/// Number of references that the shadow frames of a function store before the
/// function gives each reference a slot of its own. Code that uses its
/// references more than it calls has many instructions for each frame, and then
/// it keeps them in registers.
constexpr size_t getSpillBudget(size_t NumInstrs) noexcept {
  return 64 + 8 * NumInstrs;
}

/// Number of references that one frame stores again at most. A frame with more
/// makes the function give each reference a slot of its own.
constexpr size_t kFrameSpillLimit = 64;

} // namespace

FunctionCompiler::FunctionCompiler(
    LLVM::Compiler::CompileContext &Context, LLVM::FunctionCallee F,
    Span<const ValType> Params, Span<const ValType> Locals, size_t ReturnArity,
    bool Interruptible, bool InstructionCounting, bool GasMeasuring,
    bool IsLazyJIT, bool StackCheck, const DebugInputs &Debug) noexcept
    : Context(Context), LLContext(Context.LLContext), ReturnArity(ReturnArity),
      Interruptible(Interruptible), IsLazyJIT(IsLazyJIT),
      ParamCount(Params.size()), F(F), Builder(LLContext) {
  if (F.Fn) {
    if (Context.DI) {
      DI = Context.DI->beginFunction(Debug.FuncIndex, Debug.DefinedIndex,
                                     F.Fn.unwrap(), Debug.ExtendLiveness);
    }
    Builder.positionAtEnd(LLVM::BasicBlock::create(LLContext, F.Fn, "entry"));
    if (DI) {
      DI->setArtificialLocation(Builder.unwrap());
    }
    ModCtx = Builder.createLoad(Context.ModCtxTy, F.Fn.getFirstParam());
    ExecCtx = Builder.createLoad(Context.ExecCtxTy,
                                 F.Fn.getFirstParam().getNextParam());
    GCStopFlag =
        Context.getGCStopFlag(Builder, F.Fn.getFirstParam().getNextParam());

    if (ReturnArity > 1) {
      ReturnBuffer = F.Fn.getFirstParam().getNextParam().getNextParam();
      for (size_t I = 3; I < F.Ty.getNumParams(); ++I) {
        ReturnBuffer = ReturnBuffer.getNextParam();
      }
    }

    // Create every frame slot first so nothing writes the frame before the
    // stack check.
    if (InstructionCounting) {
      LocalInstrCount = Builder.createAlloca(Context.Int64Ty);
    }
    if (GasMeasuring) {
      LocalGas = Builder.createAlloca(Context.Int64Ty);
    }
    CalleeCtxSlot = Builder.createAlloca(Context.ModCtxPtrTy);
    TmpValues = Builder.createArray(1, LLVM::kValSize);
    TmpValuesSize = 1;
    for (const auto Types : {Params, Locals}) {
      for (const auto &Type : Types) {
        LLVM::Type Ty = toLLVMType(LLContext, Type);
        if (Type.isRefType()) {
          RefLocals.push_back(Local.size());
        }
        Local.push_back({Type, Ty, Builder.createAlloca(Ty)});
      }
    }
    allocateDebugFrame();

    if (StackCheck || (DebugFrame && !DebugFrame->Addresses.empty())) {
      checkStackLimit();
      InitBlock = Builder.getInsertBlock();
    }

    if (LocalInstrCount) {
      Builder.createStore(LLContext.getInt64(0), LocalInstrCount);
    }
    if (LocalGas) {
      Builder.createStore(LLContext.getInt64(0), LocalGas);
    }
    auto LocalIt = Local.begin();
    for (LLVM::Value Arg = F.Fn.getFirstParam().getNextParam().getNextParam();
         Arg && Arg.unwrap() != ReturnBuffer.unwrap();
         Arg = Arg.getNextParam()) {
      Builder.createStore(Arg, (LocalIt++)->Ptr);
    }
    for (const auto &Type : Locals) {
      Builder.createStore(toLLVMConstantZero(LLContext, Type),
                          (LocalIt++)->Ptr);
    }
    bindDebugFrame(Debug.LocalsInMemory);
  }
}

void FunctionCompiler::allocateDebugFrame() noexcept {
  if (!DI || !DI->hasVariables()) {
    return;
  }
  DebugFrame = std::make_unique<DebugFrameSlots>();
  if (!Context.MemoryAddrTypes.empty()) {
    DebugFrame->Memory = Builder.createAlloca(Context.Int8PtrTy);
  }
  for (const auto &Slot : DI->getAddressSlots()) {
    const bool Bindable = isBindable(Slot);
    if (Bindable && Slot.K == LLVM::DebugInfo::AddressSlot::Kind::Global) {
      DebugFrame->GlobalAddresses.push_back(DebugFrame->Addresses.size());
    }
    DebugFrame->Addresses.push_back(
        Bindable ? Builder.createAlloca(Context.Int8PtrTy) : LLVM::Value());
  }
}

void FunctionCompiler::bindDebugFrame(bool LocalsInMemory) noexcept {
  if (!DebugFrame) {
    return;
  }
  storeMemoryBase();
  std::vector<LLVMValueRef> LocalRefs;
  LocalRefs.reserve(Local.size());
  for (const auto &L : Local) {
    LocalRefs.push_back(L.Ptr.unwrap());
  }
  std::vector<LLVMValueRef> SlotRefs;
  SlotRefs.reserve(DebugFrame->Addresses.size());
  for (size_t I = 0; I < DebugFrame->Addresses.size(); ++I) {
    updateAddressSlot(I);
    SlotRefs.push_back(DebugFrame->Addresses[I].unwrap());
  }
  DI->bindFrame(LocalRefs, DebugFrame->Memory.unwrap(), SlotRefs,
                LocalsInMemory);
}

void FunctionCompiler::storeMemoryBase() noexcept {
  if (!DebugFrame || !DebugFrame->Memory) {
    return;
  }
  auto Base = Context.getMemory(Builder, ModCtx, 0);
  Builder.createStore(Base, DebugFrame->Memory);
  publishMemoryBase(Base);
}

void FunctionCompiler::publishMemoryBase(LLVM::Value Base) noexcept {
  if (auto MB = LLVM::Value(Context.DI->getMemoryBaseGlobal())) {
    auto Store = Builder.createStore(Base, MB);
    Store.setOrdering(LLVMAtomicOrderingMonotonic);
    Store.setAlignment(8);
  }
}

void FunctionCompiler::reloadMemoryBase() noexcept {
#if !WASMEDGE_ALLOCATOR_IS_STABLE
  if (!DebugFrame || !DebugFrame->Memory) {
    return;
  }
  storeMemoryBase();
  refreshAddressSlots(true);
#endif
}

void FunctionCompiler::reloadAfterCall() noexcept {
#if WASMEDGE_ALLOCATOR_IS_STABLE
  if (DI) {
    refreshAddressSlots(false);
  }
#else
  reloadMemoryBase();
#endif
}

bool FunctionCompiler::isBindable(
    const LLVM::DebugInfo::AddressSlot &Slot) const noexcept {
  using Kind = LLVM::DebugInfo::AddressSlot::Kind;
  switch (Slot.K) {
  case Kind::Local:
    return DebugFrame->Memory && Slot.Index < Local.size() &&
           Local[Slot.Index].Ty.isIntegerTy();
  case Kind::Global:
    return DebugFrame->Memory && Slot.Index < Context.Globals.size() &&
           toLLVMType(LLContext, Context.Globals[Slot.Index]).isIntegerTy();
  case Kind::GlobalStorage:
    return Slot.Index < Context.Globals.size();
  }
  return false;
}

void FunctionCompiler::refreshAddressSlots(bool MemoryMoved) noexcept {
  using Kind = LLVM::DebugInfo::AddressSlot::Kind;
  if (!DebugFrame) {
    return;
  }
  if (!MemoryMoved) {
    for (const auto I : DebugFrame->GlobalAddresses) {
      updateAddressSlot(I);
    }
    return;
  }
  const auto Sources = DI->getAddressSlots();
  for (size_t I = 0; I < Sources.size(); ++I) {
    if (Sources[I].K == Kind::Global || Sources[I].K == Kind::Local) {
      updateAddressSlot(I);
    }
  }
}

void FunctionCompiler::refreshImportedGlobalSlots(uint32_t Written,
                                                  LLVM::Value Value) noexcept {
  if (!DebugFrame) {
    return;
  }
  const auto Sources = DI->getAddressSlots();
  for (const auto I : DebugFrame->GlobalAddresses) {
    if (Sources[I].Index == Written) {
      updateAddressSlot(I, Value);
    } else if (Sources[I].Index < Context.ImportedGlobalCount) {
      updateAddressSlot(I);
    }
  }
}

void FunctionCompiler::updateAddressSlot(size_t I, LLVM::Value Value) noexcept {
  using Kind = LLVM::DebugInfo::AddressSlot::Kind;
  auto Slot = DebugFrame->Addresses[I];
  if (!Slot) {
    return;
  }
  const auto Source = DI->getAddressSlots()[I];
  if (Source.K == Kind::GlobalStorage) {
    Builder.createStore(
        Builder.createBitCast(
            Context.getGlobal(Builder, ModCtx, Source.Index).second,
            Context.Int8PtrTy),
        Slot);
    return;
  }
  if (!Value && Source.K == Kind::Local) {
    Value = Builder.createLoad(Local[Source.Index].Ty, Local[Source.Index].Ptr);
  } else if (!Value) {
    const auto G = Context.getGlobal(Builder, ModCtx, Source.Index);
    Value = Builder.createLoad(G.first, G.second);
  }
  auto Offset = Builder.createZExtOrTrunc(Value, Context.Int64Ty);
  auto Base = Builder.createLoad(Context.Int8PtrTy, DebugFrame->Memory);
  Builder.createStore(Builder.createGEP1(Context.Int8Ty, Base, Offset), Slot);
}

void FunctionCompiler::updateAddressSlots(LLVM::DebugInfo::AddressSlot::Kind K,
                                          uint32_t Index,
                                          LLVM::Value Value) noexcept {
  if (!DI || DI->getAddressSlots().empty()) {
    return;
  }
  if (const auto Slot = DI->findAddressSlot(K, Index)) {
    updateAddressSlot(*Slot, Value);
  }
}

void FunctionCompiler::localWritten(uint32_t Index,
                                    LLVM::Value Value) noexcept {
  if (!DI) {
    return;
  }
  updateAddressSlots(LLVM::DebugInfo::AddressSlot::Kind::Local, Index, Value);
  DI->localWritten(Builder.unwrap(), Index, Value.unwrap());
}

LLVM::BasicBlock FunctionCompiler::getTrapBB(ErrCode::Value Error) noexcept {
  if (auto Iter = TrapBB.find(Error); Iter != TrapBB.end()) {
    return Iter->second;
  }
  auto BB = LLVM::BasicBlock::create(LLContext, F.Fn, "trap");
  TrapBB.emplace(Error, BB);
  return BB;
}

LLVM::Value FunctionCompiler::createRefGetFuncSymbol(LLVM::Type FTy,
                                                     uint32_t TypeIndex,
                                                     LLVM::Value Ref) noexcept {
  return Builder.createCall(
      Context.getIntrinsic(
          Builder, Executable::Intrinsics::kRefGetFuncSymbol,
          LLVM::Type::getFunctionType(FTy.getPointerTo(),
                                      {Context.Int8PtrTy, Context.Int32Ty,
                                       Context.RefTy,
                                       Context.ModCtxPtrTy.getPointerTo()},
                                      false)),
      {Context.getModuleInst(Builder, ModCtx), LLContext.getInt32(TypeIndex),
       Ref, CalleeCtxSlot});
}

void FunctionCompiler::createCallRef(uint32_t TypeIndex, LLVM::Value Ref,
                                     LLVM::Value Args,
                                     LLVM::Value Rets) noexcept {
  Builder.createCall(Context.getIntrinsic(
                         Builder, Executable::Intrinsics::kCallRef,
                         LLVM::Type::getFunctionType(
                             Context.VoidTy,
                             {Context.Int8PtrTy, Context.Int32Ty, Context.RefTy,
                              Context.Int8PtrTy, Context.Int8PtrTy},
                             false)),
                     {Context.getModuleInst(Builder, ModCtx),
                      LLContext.getInt32(TypeIndex), Ref, Args, Rets});
}

LLVM::Value FunctionCompiler::getTmpValues(size_t Num) noexcept {
  if (Num > TmpValuesSize) {
    LLVM::Builder EntryBuilder(LLContext);
    EntryBuilder.positionBefore(TmpValues);
    auto Values = EntryBuilder.createArray(Num, LLVM::kValSize);
    TmpValues.replaceAllUsesWith(Values);
    TmpValues.eraseFromParent();
    TmpValues = Values;
    TmpValuesSize = Num;
  }
  TmpValuesUsed = static_cast<uint64_t>(Num) * LLVM::kValSize;
  Builder.createLifetimeStart(TmpValues, TmpValuesUsed);
  return TmpValues;
}

void FunctionCompiler::endTmpValues() noexcept {
  Builder.createLifetimeEnd(TmpValues, TmpValuesUsed);
}

Expect<void> FunctionCompiler::compile(
    const AST::CodeSegment &Code,
    std::pair<std::vector<ValType>, std::vector<ValType>> Type) noexcept {
  auto RetBB = LLVM::BasicBlock::create(LLContext, F.Fn, "ret");
  Type.first.clear();
  enterBlock(RetBB, {}, {}, {}, std::move(Type));
  SpillBudget = getSpillBudget(static_cast<size_t>(std::distance(
      Code.getExpr().getInstrs().begin(), Code.getExpr().getInstrs().end())));
  checkStop(loadStop());
  checkSafepoint(true);
  EXPECTED_TRY(compile(Code.getExpr().getInstrs()));
  assuming(ControlStack.empty());
  compileReturn();
  resizeShadowArray();

  if (DI) {
    DI->setArtificialLocation(Builder.unwrap());
  }
  for (auto &[Error, BB] : TrapBB) {
    Builder.positionAtEnd(BB);
    updateInstrCount();
    updateGasAtTrap();
    auto CallTrap = Builder.createCall(
        Context.Trap, {LLContext.getInt32(static_cast<uint32_t>(Error))});
    CallTrap.addCallSiteAttribute(Context.NoReturn);
    Builder.createUnreachable();
  }

  if (UnwindBB) {
    // Escape path for uncaught exceptions: return with the pending state
    // set; the caller never reads the results.
    Builder.positionAtEnd(UnwindBB);
    updateInstrCount();
    updateGasAtTrap();
    auto Ty = F.Ty.getReturnType();
    if (Ty.isVoidTy()) {
      Builder.createRetVoid();
    } else {
      Builder.createRet(LLVM::Value::getUndef(Ty));
    }
  }

  if (DI) {
    DI->finish(LLVMGetEntryBasicBlock(F.Fn.unwrap()));
  }
  return {};
}

Expect<void> FunctionCompiler::compile(const AST::InstrBuf &Instrs) noexcept {
  auto Dispatch = [this,
                   &Instrs](const AST::Instruction &Instr) -> Expect<void> {
    switch (Instr.getOpCode()) {
    // Control instructions (for blocks)
    case OpCode::Block: {
      auto Block = LLVM::BasicBlock::create(LLContext, F.Fn, "block");
      auto EndBlock = LLVM::BasicBlock::create(LLContext, F.Fn, "block.end");
      Builder.createBr(Block);

      Builder.positionAtEnd(Block);
      auto Type = Context.resolveBlockType(Instr.getBlockType());
      const auto Arity = Type.first.size();
      std::vector<LLVM::Value> Args(Arity);
      if (isUnreachable()) {
        for (size_t I = 0; I < Arity; ++I) {
          auto Ty = toLLVMType(LLContext, Type.first[I]);
          Args[I] = LLVM::Value::getUndef(Ty);
        }
      } else {
        for (size_t I = 0; I < Arity; ++I) {
          const size_t J = Arity - 1 - I;
          Args[J] = stackPop();
        }
      }
      enterBlock(EndBlock, {}, {}, std::move(Args), std::move(Type));
      updateGas();
      return {};
    }
    case OpCode::Loop: {
      auto Curr = Builder.getInsertBlock();
      auto Loop = LLVM::BasicBlock::create(LLContext, F.Fn, "loop");
      auto EndLoop = LLVM::BasicBlock::create(LLContext, F.Fn, "loop.end");
      // Only a call can change the stop state that applies.
      const bool HasCall = hasCall(Instrs, Instr);
      StopValues Stop;
      if (!HasCall) {
        Stop = loadStop();
      }
      Builder.createBr(Loop);

      Builder.positionAtEnd(Loop);
      auto Type = Context.resolveBlockType(Instr.getBlockType());
      const auto Arity = Type.first.size();
      std::vector<LLVM::Value> Args(Arity);
      if (isUnreachable()) {
        for (size_t I = 0; I < Arity; ++I) {
          auto Ty = toLLVMType(LLContext, Type.first[I]);
          auto Value = LLVM::Value::getUndef(Ty);
          auto PHINode = Builder.createPHI(Ty);
          PHINode.addIncoming(Value, Curr);
          Args[I] = PHINode;
        }
      } else {
        for (size_t I = 0; I < Arity; ++I) {
          const size_t J = Arity - 1 - I;
          auto Value = stackPop();
          auto PHINode = Builder.createPHI(Value.getType());
          PHINode.addIncoming(Value, Curr);
          Args[J] = PHINode;
        }
      }
      enterBlock(Loop, EndLoop, {}, std::move(Args), std::move(Type));
      checkStop(HasCall ? loadStop() : Stop);
      checkSafepoint(false);
      updateGas();
      return {};
    }
    case OpCode::If: {
      auto Then = LLVM::BasicBlock::create(LLContext, F.Fn, "then");
      auto Else = LLVM::BasicBlock::create(LLContext, F.Fn, "else");
      auto EndIf = LLVM::BasicBlock::create(LLContext, F.Fn, "if.end");
      LLVM::Value Cond;
      if (isUnreachable()) {
        Cond = LLVM::Value::getUndef(LLContext.getInt1Ty());
      } else {
        Cond = Builder.createICmpNE(stackPop(), LLContext.getInt32(0));
      }
      Builder.createCondBr(Cond, Then, Else);

      Builder.positionAtEnd(Then);
      auto Type = Context.resolveBlockType(Instr.getBlockType());
      const auto Arity = Type.first.size();
      std::vector<LLVM::Value> Args(Arity);
      if (isUnreachable()) {
        for (size_t I = 0; I < Arity; ++I) {
          auto Ty = toLLVMType(LLContext, Type.first[I]);
          Args[I] = LLVM::Value::getUndef(Ty);
        }
      } else {
        for (size_t I = 0; I < Arity; ++I) {
          const size_t J = Arity - 1 - I;
          Args[J] = stackPop();
        }
      }
      enterBlock(EndIf, {}, Else, std::move(Args), std::move(Type));
      return {};
    }
    case OpCode::Try_table:
      compileTryTableOp(Instr);
      return {};
    case OpCode::End: {
      auto Entry = leaveBlock();
      if (Entry.ElseBlock) {
        auto Block = Builder.getInsertBlock();
        Builder.positionAtEnd(Entry.ElseBlock);
        enterBlock(Block, {}, {}, std::move(Entry.Args), std::move(Entry.Type),
                   std::move(Entry.ReturnPHI));
        Entry = leaveBlock();
      }
      buildPHI(Entry.Type.second, Entry.ReturnPHI);
      return {};
    }
    case OpCode::Else: {
      auto Entry = leaveBlock();
      Builder.positionAtEnd(Entry.ElseBlock);
      enterBlock(Entry.JumpBlock, {}, {}, std::move(Entry.Args),
                 std::move(Entry.Type), std::move(Entry.ReturnPHI));
      return {};
    }
    default:
      break;
    }

    if (isUnreachable()) {
      return {};
    }

    switch (Instr.getOpCode()) {
    // Control instructions
    case OpCode::Unreachable:
      Builder.createBr(getTrapBB(ErrCode::Value::Unreachable));
      setUnreachable();
      Builder.positionAtEnd(
          LLVM::BasicBlock::create(LLContext, F.Fn, "unreachable.end"));
      break;
    case OpCode::Nop:
      break;
    case OpCode::Throw:
      updateInstrCount();
      updateGas();
      compileThrowOp(Instr.getTargetIndex());
      break;
    case OpCode::Throw_ref:
      updateInstrCount();
      updateGas();
      compileThrowRefOp();
      break;
    case OpCode::Br: {
      const auto Label = Instr.getJump().TargetIndex;
      setLableJumpPHI(Label);
      Builder.createBr(getLabel(Label));
      setUnreachable();
      Builder.positionAtEnd(
          LLVM::BasicBlock::create(LLContext, F.Fn, "br.end"));
      break;
    }
    case OpCode::Br_if: {
      const auto Label = Instr.getJump().TargetIndex;
      auto Cond = Builder.createICmpNE(stackPop(), LLContext.getInt32(0));
      setLableJumpPHI(Label);
      auto Next = LLVM::BasicBlock::create(LLContext, F.Fn, "br_if.end");
      Builder.createCondBr(Cond, getLabel(Label), Next);
      Builder.positionAtEnd(Next);
      break;
    }
    case OpCode::Br_table: {
      auto LabelTable = Instr.getLabelList();
      assuming(LabelTable.size() <= std::numeric_limits<uint32_t>::max());
      const auto LabelTableSize = static_cast<uint32_t>(LabelTable.size() - 1);
      auto Value = stackPop();
      setLableJumpPHI(LabelTable[LabelTableSize].TargetIndex);
      auto Switch = Builder.createSwitch(
          Value, getLabel(LabelTable[LabelTableSize].TargetIndex),
          LabelTableSize);
      for (uint32_t I = 0; I < LabelTableSize; ++I) {
        setLableJumpPHI(LabelTable[I].TargetIndex);
        Switch.addCase(LLContext.getInt32(I),
                       getLabel(LabelTable[I].TargetIndex));
      }
      setUnreachable();
      Builder.positionAtEnd(
          LLVM::BasicBlock::create(LLContext, F.Fn, "br_table.end"));
      break;
    }
    case OpCode::Br_on_null: {
      const auto Label = Instr.getJump().TargetIndex;
      const auto Type = Stack.back().Type;
      auto Value = stackPop();
      auto Cond = Builder.createICmpEQ(Value, LLContext.getInt64(0));
      setLableJumpPHI(Label);
      auto Next = LLVM::BasicBlock::create(LLContext, F.Fn, "br_on_null.end");
      Builder.createCondBr(Cond, getLabel(Label), Next);
      Builder.positionAtEnd(Next);
      stackPush(Value, Type);
      break;
    }
    case OpCode::Br_on_non_null: {
      const auto Label = Instr.getJump().TargetIndex;
      auto Cond =
          Builder.createICmpNE(Stack.back().Value, LLContext.getInt64(0));
      setLableJumpPHI(Label);
      auto Next =
          LLVM::BasicBlock::create(LLContext, F.Fn, "br_on_non_null.end");
      Builder.createCondBr(Cond, getLabel(Label), Next);
      Builder.positionAtEnd(Next);
      stackPop();
      break;
    }
    case OpCode::Br_on_cast:
    case OpCode::Br_on_cast_fail: {
      auto Ref = Stack.back().Value;
      const auto Label = Instr.getBrCast().Jump.TargetIndex;
      std::array<uint8_t, 16> Buf = {0};
      std::copy_n(Instr.getBrCast().RType2.getRawData().cbegin(), 8,
                  Buf.begin());
      auto VType = Builder.createExtractElement(
          Builder.createBitCast(LLVM::Value::getConstVector8(LLContext, Buf),
                                Context.Int64x2Ty),
          LLContext.getInt64(0));
      auto IsRefTest = Builder.createCall(
          Context.getIntrinsic(
              Builder, Executable::Intrinsics::kRefTest,
              LLVM::Type::getFunctionType(
                  Context.Int32Ty,
                  {Context.Int8PtrTy, Context.RefTy, Context.Int64Ty}, false)),
          {Context.getModuleInst(Builder, ModCtx), Ref, VType});
      auto Cond = (Instr.getOpCode() == OpCode::Br_on_cast)
                      ? Builder.createICmpNE(IsRefTest, LLContext.getInt32(0))
                      : Builder.createICmpEQ(IsRefTest, LLContext.getInt32(0));
      setLableJumpPHI(Label);
      auto Next = LLVM::BasicBlock::create(LLContext, F.Fn, "br_on_cast.end");
      Builder.createCondBr(Cond, getLabel(Label), Next);
      Builder.positionAtEnd(Next);
      break;
    }
    case OpCode::Return:
      compileReturn();
      setUnreachable();
      Builder.positionAtEnd(
          LLVM::BasicBlock::create(LLContext, F.Fn, "ret.end"));
      break;
    case OpCode::Call:
      updateInstrCount();
      updateGas();
      compileCallOp(Instr.getTargetIndex());
      break;
    case OpCode::Call_indirect:
      updateInstrCount();
      updateGas();
      compileIndirectCallOp(Instr.getSourceIndex(), Instr.getTargetIndex());
      break;
    case OpCode::Return_call:
      updateInstrCount();
      updateGas();
      compileReturnCallOp(Instr.getTargetIndex());
      setUnreachable();
      Builder.positionAtEnd(
          LLVM::BasicBlock::create(LLContext, F.Fn, "ret_call.end"));
      break;
    case OpCode::Return_call_indirect:
      updateInstrCount();
      updateGas();
      compileReturnIndirectCallOp(Instr.getSourceIndex(),
                                  Instr.getTargetIndex());
      setUnreachable();
      Builder.positionAtEnd(
          LLVM::BasicBlock::create(LLContext, F.Fn, "ret_call_indir.end"));
      break;
    case OpCode::Call_ref:
      updateInstrCount();
      updateGas();
      compileCallRefOp(Instr.getTargetIndex());
      break;
    case OpCode::Return_call_ref:
      updateInstrCount();
      updateGas();
      compileReturnCallRefOp(Instr.getTargetIndex());
      setUnreachable();
      Builder.positionAtEnd(
          LLVM::BasicBlock::create(LLContext, F.Fn, "ret_call_ref.end"));
      break;

    // Reference Instructions
    case OpCode::Ref__null:
    case OpCode::Ref__is_null:
    case OpCode::Ref__func:
    case OpCode::Ref__eq:
    case OpCode::Ref__as_non_null:
    case OpCode::Struct__new:
    case OpCode::Struct__new_default:
    case OpCode::Struct__get:
    case OpCode::Struct__get_u:
    case OpCode::Struct__get_s:
    case OpCode::Struct__set:
    case OpCode::Array__new:
    case OpCode::Array__new_default:
    case OpCode::Array__new_fixed:
    case OpCode::Array__new_data:
    case OpCode::Array__new_elem:
    case OpCode::Array__get:
    case OpCode::Array__get_u:
    case OpCode::Array__get_s:
    case OpCode::Array__set:
    case OpCode::Array__len:
    case OpCode::Array__fill:
    case OpCode::Array__copy:
    case OpCode::Array__init_data:
    case OpCode::Array__init_elem:
    case OpCode::Ref__test:
    case OpCode::Ref__test_null:
    case OpCode::Ref__cast:
    case OpCode::Ref__cast_null:
    case OpCode::Any__convert_extern:
    case OpCode::Extern__convert_any:
    case OpCode::Ref__i31:
    case OpCode::I31__get_s:
    case OpCode::I31__get_u:
    case OpCode::Drop:
    case OpCode::Select:
    case OpCode::Select_t:
      return compileRefOp(Instr);
    case OpCode::Local__get: {
      const auto &L = Local[Instr.getTargetIndex()];
      stackPush(Builder.createLoad(L.Ty, L.Ptr), L.Type);
      break;
    }
    case OpCode::Local__set: {
      auto Value = stackPop();
      storeLocal(Instr.getTargetIndex(), Value);
      localWritten(Instr.getTargetIndex(), Value);
      break;
    }
    case OpCode::Local__tee:
      storeLocal(Instr.getTargetIndex(), Stack.back().Value);
      localWritten(Instr.getTargetIndex(), Stack.back().Value);
      break;
    case OpCode::Global__get: {
      const auto &Type = Context.Globals[Instr.getTargetIndex()];
      const auto G = Context.getGlobal(Builder, ModCtx, Instr.getTargetIndex());
      auto Value = Builder.createLoad(G.first, G.second);
      if (Type.isRefType()) {
        Value.setOrdering(LLVMAtomicOrderingAcquire);
        Value.setAlignment(alignof(uint64_t));
      }
      stackPush(Value, Type);
      break;
    }
    case OpCode::Global__set: {
      auto Value = stackPop();
      if (Context.Globals[Instr.getTargetIndex()].isRefType()) {
        Builder.createCall(
            Context.getIntrinsic<Executable::Intrinsics::kCoherentRefStore>(
                Builder),
            {Context.getModuleInst(Builder, ModCtx),
             LLContext.getInt32(
                 static_cast<uint32_t>(LLVM::RefSlotKind::Global)),
             LLContext.getInt32(Instr.getTargetIndex()), LLContext.getInt64(0),
             Value});
      } else {
        Builder.createStore(
            Value,
            Context.getGlobal(Builder, ModCtx, Instr.getTargetIndex()).second);
      }
      if (Instr.getTargetIndex() < Context.ImportedGlobalCount) {
        refreshImportedGlobalSlots(Instr.getTargetIndex(), Value);
      } else {
        updateAddressSlots(LLVM::DebugInfo::AddressSlot::Kind::Global,
                           Instr.getTargetIndex(), Value);
      }
      break;
    }

    // Table Instructions
    case OpCode::Table__get: {
      const auto TableIndex = Instr.getTargetIndex();
      auto Off = Builder.createZExt(stackPop(), Context.Int64Ty);
      auto OkBB = LLVM::BasicBlock::create(LLContext, F.Fn, "t_get.ok");
      Builder.createCondBr(
          Builder.createLikely(Builder.createICmpULT(
              Off, Context.getTableSize(Builder, ModCtx, TableIndex))),
          OkBB, getTrapBB(ErrCode::Value::TableOutOfBounds));
      Builder.positionAtEnd(OkBB);
      auto Ref = Builder.createLoad(
          Context.RefTy,
          Builder.createInBoundsGEP1(
              Context.RefTy, Context.getTable(Builder, ModCtx, TableIndex),
              Off));
      Ref.setOrdering(LLVMAtomicOrderingAcquire);
      Ref.setAlignment(alignof(uint64_t));
      stackPush(Ref, Context.TableTypes[TableIndex]);
      break;
    }
    case OpCode::Table__set: {
      const auto TableIndex = Instr.getTargetIndex();
      auto Ref = stackPop();
      auto Off = Builder.createZExt(stackPop(), Context.Int64Ty);
      auto OkBB = LLVM::BasicBlock::create(LLContext, F.Fn, "t_set.ok");
      Builder.createCondBr(
          Builder.createLikely(Builder.createICmpULT(
              Off, Context.getTableSize(Builder, ModCtx, TableIndex))),
          OkBB, getTrapBB(ErrCode::Value::TableOutOfBounds));
      Builder.positionAtEnd(OkBB);
      Builder.createCall(
          Context.getIntrinsic<Executable::Intrinsics::kCoherentRefStore>(
              Builder),
          {Context.getModuleInst(Builder, ModCtx),
           LLContext.getInt32(static_cast<uint32_t>(LLVM::RefSlotKind::Table)),
           LLContext.getInt32(TableIndex), Off, Ref});
      break;
    }
    case OpCode::Table__init: {
      auto Len = stackPop();
      auto Src = stackPop();
      auto Dst = Builder.createZExt(stackPop(), Context.Int64Ty);
      Builder.createCall(
          Context.getIntrinsic(
              Builder, Executable::Intrinsics::kTableInit,
              LLVM::Type::getFunctionType(Context.VoidTy,
                                          {Context.Int8PtrTy, Context.Int32Ty,
                                           Context.Int32Ty, Context.Int64Ty,
                                           Context.Int32Ty, Context.Int32Ty},
                                          false)),
          {Context.getModuleInst(Builder, ModCtx),
           LLContext.getInt32(Instr.getTargetIndex()),
           LLContext.getInt32(Instr.getSourceIndex()), Dst, Src, Len});
      break;
    }
    case OpCode::Elem__drop: {
      Builder.createCall(
          Context.getIntrinsic(
              Builder, Executable::Intrinsics::kElemDrop,
              LLVM::Type::getFunctionType(
                  Context.VoidTy, {Context.Int8PtrTy, Context.Int32Ty}, false)),
          {Context.getModuleInst(Builder, ModCtx),
           LLContext.getInt32(Instr.getTargetIndex())});
      break;
    }
    case OpCode::Table__copy: {
      auto Len = Builder.createZExt(stackPop(), Context.Int64Ty);
      auto Src = Builder.createZExt(stackPop(), Context.Int64Ty);
      auto Dst = Builder.createZExt(stackPop(), Context.Int64Ty);
      Builder.createCall(
          Context.getIntrinsic(
              Builder, Executable::Intrinsics::kTableCopy,
              LLVM::Type::getFunctionType(Context.VoidTy,
                                          {Context.Int8PtrTy, Context.Int32Ty,
                                           Context.Int32Ty, Context.Int64Ty,
                                           Context.Int64Ty, Context.Int64Ty},
                                          false)),
          {Context.getModuleInst(Builder, ModCtx),
           LLContext.getInt32(Instr.getTargetIndex()),
           LLContext.getInt32(Instr.getSourceIndex()), Dst, Src, Len});
      break;
    }
    case OpCode::Table__grow: {
      auto NewSize = Builder.createZExt(stackPop(), Context.Int64Ty);
      auto Val = stackPop();
      const auto Prev = pushShadowFrame();
      auto Size = Builder.createCall(
          Context.getIntrinsic(
              Builder, Executable::Intrinsics::kTableGrow,
              LLVM::Type::getFunctionType(Context.Int64Ty,
                                          {Context.Int8PtrTy, Context.Int32Ty,
                                           Context.RefTy, Context.Int64Ty},
                                          false)),
          {Context.getModuleInst(Builder, ModCtx),
           LLContext.getInt32(Instr.getTargetIndex()), Val, NewSize});
      popShadowFrame(Prev);
      stackPush(Builder.createTrunc(
          Size, Context.TableAddrTypes[Instr.getTargetIndex()]));
      break;
    }
    case OpCode::Table__size: {
      stackPush(Builder.createTrunc(
          Context.getTableSize(Builder, ModCtx, Instr.getTargetIndex()),
          Context.TableAddrTypes[Instr.getTargetIndex()]));
      break;
    }
    case OpCode::Table__fill: {
      auto Len = Builder.createZExt(stackPop(), Context.Int64Ty);
      auto Val = stackPop();
      auto Off = Builder.createZExt(stackPop(), Context.Int64Ty);
      Builder.createCall(
          Context.getIntrinsic(
              Builder, Executable::Intrinsics::kTableFill,
              LLVM::Type::getFunctionType(Context.VoidTy,
                                          {Context.Int8PtrTy, Context.Int32Ty,
                                           Context.Int64Ty, Context.RefTy,
                                           Context.Int64Ty},
                                          false)),
          {Context.getModuleInst(Builder, ModCtx),
           LLContext.getInt32(Instr.getTargetIndex()), Off, Val, Len});
      break;
    }

    // Memory Instructions
    case OpCode::I32__load:
    case OpCode::I64__load:
    case OpCode::F32__load:
    case OpCode::F64__load:
    case OpCode::I32__load8_s:
    case OpCode::I32__load8_u:
    case OpCode::I32__load16_s:
    case OpCode::I32__load16_u:
    case OpCode::I64__load8_s:
    case OpCode::I64__load8_u:
    case OpCode::I64__load16_s:
    case OpCode::I64__load16_u:
    case OpCode::I64__load32_s:
    case OpCode::I64__load32_u:
    case OpCode::I32__store:
    case OpCode::I64__store:
    case OpCode::F32__store:
    case OpCode::F64__store:
    case OpCode::I32__store8:
    case OpCode::I64__store8:
    case OpCode::I32__store16:
    case OpCode::I64__store16:
    case OpCode::I64__store32:
    case OpCode::Memory__size:
    case OpCode::Memory__grow:
    case OpCode::Memory__init:
    case OpCode::Data__drop:
    case OpCode::Memory__copy:
    case OpCode::Memory__fill:
    case OpCode::I32__const:
    case OpCode::I64__const:
    case OpCode::F32__const:
    case OpCode::F64__const:
      return compileMemoryOp(Instr);
    // Unary Numeric Instructions
    case OpCode::I32__eqz:
    case OpCode::I64__eqz:
    case OpCode::I32__clz:
    case OpCode::I64__clz:
    case OpCode::I32__ctz:
    case OpCode::I64__ctz:
    case OpCode::I32__popcnt:
    case OpCode::I64__popcnt:
    case OpCode::F32__abs:
    case OpCode::F64__abs:
    case OpCode::F32__neg:
    case OpCode::F64__neg:
    case OpCode::F32__ceil:
    case OpCode::F64__ceil:
    case OpCode::F32__floor:
    case OpCode::F64__floor:
    case OpCode::F32__trunc:
    case OpCode::F64__trunc:
    case OpCode::F32__nearest:
    case OpCode::F64__nearest:
    case OpCode::F32__sqrt:
    case OpCode::F64__sqrt:
    case OpCode::I32__wrap_i64:
    case OpCode::I32__trunc_f32_s:
    case OpCode::I32__trunc_f64_s:
    case OpCode::I32__trunc_f32_u:
    case OpCode::I32__trunc_f64_u:
    case OpCode::I64__extend_i32_s:
    case OpCode::I64__extend_i32_u:
    case OpCode::I64__trunc_f32_s:
    case OpCode::I64__trunc_f64_s:
    case OpCode::I64__trunc_f32_u:
    case OpCode::I64__trunc_f64_u:
    case OpCode::F32__convert_i32_s:
    case OpCode::F32__convert_i64_s:
    case OpCode::F32__convert_i32_u:
    case OpCode::F32__convert_i64_u:
    case OpCode::F64__convert_i32_s:
    case OpCode::F64__convert_i64_s:
    case OpCode::F64__convert_i32_u:
    case OpCode::F64__convert_i64_u:
    case OpCode::F32__demote_f64:
    case OpCode::F64__promote_f32:
    case OpCode::I32__reinterpret_f32:
    case OpCode::I64__reinterpret_f64:
    case OpCode::F32__reinterpret_i32:
    case OpCode::F64__reinterpret_i64:
    case OpCode::I32__extend8_s:
    case OpCode::I32__extend16_s:
    case OpCode::I64__extend8_s:
    case OpCode::I64__extend16_s:
    case OpCode::I64__extend32_s:
    case OpCode::I32__eq:
    case OpCode::I64__eq:
    case OpCode::I32__ne:
    case OpCode::I64__ne:
    case OpCode::I32__lt_s:
    case OpCode::I64__lt_s:
    case OpCode::I32__lt_u:
    case OpCode::I64__lt_u:
    case OpCode::I32__gt_s:
    case OpCode::I64__gt_s:
    case OpCode::I32__gt_u:
    case OpCode::I64__gt_u:
    case OpCode::I32__le_s:
    case OpCode::I64__le_s:
    case OpCode::I32__le_u:
    case OpCode::I64__le_u:
    case OpCode::I32__ge_s:
    case OpCode::I64__ge_s:
    case OpCode::I32__ge_u:
    case OpCode::I64__ge_u:
    case OpCode::F32__eq:
    case OpCode::F64__eq:
    case OpCode::F32__ne:
    case OpCode::F64__ne:
    case OpCode::F32__lt:
    case OpCode::F64__lt:
    case OpCode::F32__gt:
    case OpCode::F64__gt:
    case OpCode::F32__le:
    case OpCode::F64__le:
    case OpCode::F32__ge:
    case OpCode::F64__ge:
    case OpCode::I32__add:
    case OpCode::I64__add:
    case OpCode::I32__sub:
    case OpCode::I64__sub:
    case OpCode::I32__mul:
    case OpCode::I64__mul:
    case OpCode::I32__div_s:
    case OpCode::I64__div_s:
    case OpCode::I32__div_u:
    case OpCode::I64__div_u:
    case OpCode::I32__rem_s:
    case OpCode::I64__rem_s:
    case OpCode::I32__rem_u:
    case OpCode::I64__rem_u:
    case OpCode::I32__and:
    case OpCode::I64__and:
    case OpCode::I32__or:
    case OpCode::I64__or:
    case OpCode::I32__xor:
    case OpCode::I64__xor:
    case OpCode::I32__shl:
    case OpCode::I64__shl:
    case OpCode::I32__shr_s:
    case OpCode::I64__shr_s:
    case OpCode::I32__shr_u:
    case OpCode::I64__shr_u:
    case OpCode::I32__rotl:
    case OpCode::I32__rotr:
    case OpCode::I64__rotl:
    case OpCode::I64__rotr:
    case OpCode::F32__add:
    case OpCode::F64__add:
    case OpCode::F32__sub:
    case OpCode::F64__sub:
    case OpCode::F32__mul:
    case OpCode::F64__mul:
    case OpCode::F32__div:
    case OpCode::F64__div:
    case OpCode::F32__min:
    case OpCode::F64__min:
    case OpCode::F32__max:
    case OpCode::F64__max:
    case OpCode::F32__copysign:
    case OpCode::F64__copysign:
    case OpCode::I32__trunc_sat_f32_s:
    case OpCode::I32__trunc_sat_f32_u:
    case OpCode::I32__trunc_sat_f64_s:
    case OpCode::I32__trunc_sat_f64_u:
    case OpCode::I64__trunc_sat_f32_s:
    case OpCode::I64__trunc_sat_f32_u:
    case OpCode::I64__trunc_sat_f64_s:
    case OpCode::I64__trunc_sat_f64_u:
      return compileNumericOp(Instr);
    case OpCode::V128__load:
    case OpCode::V128__load8x8_s:
    case OpCode::V128__load8x8_u:
    case OpCode::V128__load16x4_s:
    case OpCode::V128__load16x4_u:
    case OpCode::V128__load32x2_s:
    case OpCode::V128__load32x2_u:
    case OpCode::V128__load8_splat:
    case OpCode::V128__load16_splat:
    case OpCode::V128__load32_splat:
    case OpCode::V128__load64_splat:
    case OpCode::V128__load32_zero:
    case OpCode::V128__load64_zero:
    case OpCode::V128__store:
    case OpCode::V128__load8_lane:
    case OpCode::V128__load16_lane:
    case OpCode::V128__load32_lane:
    case OpCode::V128__load64_lane:
    case OpCode::V128__store8_lane:
    case OpCode::V128__store16_lane:
    case OpCode::V128__store32_lane:
    case OpCode::V128__store64_lane:
    case OpCode::V128__const:
    case OpCode::I8x16__shuffle:
    case OpCode::I8x16__extract_lane_s:
    case OpCode::I8x16__extract_lane_u:
    case OpCode::I8x16__replace_lane:
    case OpCode::I16x8__extract_lane_s:
    case OpCode::I16x8__extract_lane_u:
    case OpCode::I16x8__replace_lane:
    case OpCode::I32x4__extract_lane:
    case OpCode::I32x4__replace_lane:
    case OpCode::I64x2__extract_lane:
    case OpCode::I64x2__replace_lane:
    case OpCode::F32x4__extract_lane:
    case OpCode::F32x4__replace_lane:
    case OpCode::F64x2__extract_lane:
    case OpCode::F64x2__replace_lane:
    case OpCode::I8x16__swizzle:
    case OpCode::I8x16__splat:
    case OpCode::I16x8__splat:
    case OpCode::I32x4__splat:
    case OpCode::I64x2__splat:
    case OpCode::F32x4__splat:
    case OpCode::F64x2__splat:
    case OpCode::I8x16__eq:
    case OpCode::I8x16__ne:
    case OpCode::I8x16__lt_s:
    case OpCode::I8x16__lt_u:
    case OpCode::I8x16__gt_s:
    case OpCode::I8x16__gt_u:
    case OpCode::I8x16__le_s:
    case OpCode::I8x16__le_u:
    case OpCode::I8x16__ge_s:
    case OpCode::I8x16__ge_u:
    case OpCode::I16x8__eq:
    case OpCode::I16x8__ne:
    case OpCode::I16x8__lt_s:
    case OpCode::I16x8__lt_u:
    case OpCode::I16x8__gt_s:
    case OpCode::I16x8__gt_u:
    case OpCode::I16x8__le_s:
    case OpCode::I16x8__le_u:
    case OpCode::I16x8__ge_s:
    case OpCode::I16x8__ge_u:
    case OpCode::I32x4__eq:
    case OpCode::I32x4__ne:
    case OpCode::I32x4__lt_s:
    case OpCode::I32x4__lt_u:
    case OpCode::I32x4__gt_s:
    case OpCode::I32x4__gt_u:
    case OpCode::I32x4__le_s:
    case OpCode::I32x4__le_u:
    case OpCode::I32x4__ge_s:
    case OpCode::I32x4__ge_u:
    case OpCode::I64x2__eq:
    case OpCode::I64x2__ne:
    case OpCode::I64x2__lt_s:
    case OpCode::I64x2__gt_s:
    case OpCode::I64x2__le_s:
    case OpCode::I64x2__ge_s:
    case OpCode::F32x4__eq:
    case OpCode::F32x4__ne:
    case OpCode::F32x4__lt:
    case OpCode::F32x4__gt:
    case OpCode::F32x4__le:
    case OpCode::F32x4__ge:
    case OpCode::F64x2__eq:
    case OpCode::F64x2__ne:
    case OpCode::F64x2__lt:
    case OpCode::F64x2__gt:
    case OpCode::F64x2__le:
    case OpCode::F64x2__ge:
    case OpCode::V128__not:
    case OpCode::V128__and:
    case OpCode::V128__andnot:
    case OpCode::V128__or:
    case OpCode::V128__xor:
    case OpCode::V128__bitselect:
    case OpCode::V128__any_true:
    case OpCode::I8x16__abs:
    case OpCode::I8x16__neg:
    case OpCode::I8x16__popcnt:
    case OpCode::I8x16__all_true:
    case OpCode::I8x16__bitmask:
    case OpCode::I8x16__narrow_i16x8_s:
    case OpCode::I8x16__narrow_i16x8_u:
    case OpCode::I8x16__shl:
    case OpCode::I8x16__shr_s:
    case OpCode::I8x16__shr_u:
    case OpCode::I8x16__add:
    case OpCode::I8x16__add_sat_s:
    case OpCode::I8x16__add_sat_u:
    case OpCode::I8x16__sub:
    case OpCode::I8x16__sub_sat_s:
    case OpCode::I8x16__sub_sat_u:
    case OpCode::I8x16__min_s:
    case OpCode::I8x16__min_u:
    case OpCode::I8x16__max_s:
    case OpCode::I8x16__max_u:
    case OpCode::I8x16__avgr_u:
    case OpCode::I16x8__abs:
    case OpCode::I16x8__neg:
    case OpCode::I16x8__all_true:
    case OpCode::I16x8__bitmask:
    case OpCode::I16x8__narrow_i32x4_s:
    case OpCode::I16x8__narrow_i32x4_u:
    case OpCode::I16x8__extend_low_i8x16_s:
    case OpCode::I16x8__extend_high_i8x16_s:
    case OpCode::I16x8__extend_low_i8x16_u:
    case OpCode::I16x8__extend_high_i8x16_u:
    case OpCode::I16x8__shl:
    case OpCode::I16x8__shr_s:
    case OpCode::I16x8__shr_u:
    case OpCode::I16x8__add:
    case OpCode::I16x8__add_sat_s:
    case OpCode::I16x8__add_sat_u:
    case OpCode::I16x8__sub:
    case OpCode::I16x8__sub_sat_s:
    case OpCode::I16x8__sub_sat_u:
    case OpCode::I16x8__mul:
    case OpCode::I16x8__min_s:
    case OpCode::I16x8__min_u:
    case OpCode::I16x8__max_s:
    case OpCode::I16x8__max_u:
    case OpCode::I16x8__avgr_u:
    case OpCode::I16x8__extmul_low_i8x16_s:
    case OpCode::I16x8__extmul_high_i8x16_s:
    case OpCode::I16x8__extmul_low_i8x16_u:
    case OpCode::I16x8__extmul_high_i8x16_u:
    case OpCode::I16x8__q15mulr_sat_s:
    case OpCode::I16x8__extadd_pairwise_i8x16_s:
    case OpCode::I16x8__extadd_pairwise_i8x16_u:
    case OpCode::I32x4__abs:
    case OpCode::I32x4__neg:
    case OpCode::I32x4__all_true:
    case OpCode::I32x4__bitmask:
    case OpCode::I32x4__extend_low_i16x8_s:
    case OpCode::I32x4__extend_high_i16x8_s:
    case OpCode::I32x4__extend_low_i16x8_u:
    case OpCode::I32x4__extend_high_i16x8_u:
    case OpCode::I32x4__shl:
    case OpCode::I32x4__shr_s:
    case OpCode::I32x4__shr_u:
    case OpCode::I32x4__add:
    case OpCode::I32x4__sub:
    case OpCode::I32x4__mul:
    case OpCode::I32x4__min_s:
    case OpCode::I32x4__min_u:
    case OpCode::I32x4__max_s:
    case OpCode::I32x4__max_u:
    case OpCode::I32x4__extmul_low_i16x8_s:
    case OpCode::I32x4__extmul_high_i16x8_s:
    case OpCode::I32x4__extmul_low_i16x8_u:
    case OpCode::I32x4__extmul_high_i16x8_u:
    case OpCode::I32x4__extadd_pairwise_i16x8_s:
    case OpCode::I32x4__extadd_pairwise_i16x8_u:
    case OpCode::I32x4__dot_i16x8_s:
    case OpCode::I64x2__abs:
    case OpCode::I64x2__neg:
    case OpCode::I64x2__all_true:
    case OpCode::I64x2__bitmask:
    case OpCode::I64x2__extend_low_i32x4_s:
    case OpCode::I64x2__extend_high_i32x4_s:
    case OpCode::I64x2__extend_low_i32x4_u:
    case OpCode::I64x2__extend_high_i32x4_u:
    case OpCode::I64x2__shl:
    case OpCode::I64x2__shr_s:
    case OpCode::I64x2__shr_u:
    case OpCode::I64x2__add:
    case OpCode::I64x2__sub:
    case OpCode::I64x2__mul:
    case OpCode::I64x2__extmul_low_i32x4_s:
    case OpCode::I64x2__extmul_high_i32x4_s:
    case OpCode::I64x2__extmul_low_i32x4_u:
    case OpCode::I64x2__extmul_high_i32x4_u:
    case OpCode::F32x4__abs:
    case OpCode::F32x4__neg:
    case OpCode::F32x4__sqrt:
    case OpCode::F32x4__add:
    case OpCode::F32x4__sub:
    case OpCode::F32x4__mul:
    case OpCode::F32x4__div:
    case OpCode::F32x4__min:
    case OpCode::F32x4__max:
    case OpCode::F32x4__pmin:
    case OpCode::F32x4__pmax:
    case OpCode::F32x4__ceil:
    case OpCode::F32x4__floor:
    case OpCode::F32x4__trunc:
    case OpCode::F32x4__nearest:
    case OpCode::F64x2__abs:
    case OpCode::F64x2__neg:
    case OpCode::F64x2__sqrt:
    case OpCode::F64x2__add:
    case OpCode::F64x2__sub:
    case OpCode::F64x2__mul:
    case OpCode::F64x2__div:
    case OpCode::F64x2__min:
    case OpCode::F64x2__max:
    case OpCode::F64x2__pmin:
    case OpCode::F64x2__pmax:
    case OpCode::F64x2__ceil:
    case OpCode::F64x2__floor:
    case OpCode::F64x2__trunc:
    case OpCode::F64x2__nearest:
    case OpCode::I32x4__trunc_sat_f32x4_s:
    case OpCode::I32x4__trunc_sat_f32x4_u:
    case OpCode::F32x4__convert_i32x4_s:
    case OpCode::F32x4__convert_i32x4_u:
    case OpCode::I32x4__trunc_sat_f64x2_s_zero:
    case OpCode::I32x4__trunc_sat_f64x2_u_zero:
    case OpCode::F64x2__convert_low_i32x4_s:
    case OpCode::F64x2__convert_low_i32x4_u:
    case OpCode::F32x4__demote_f64x2_zero:
    case OpCode::F64x2__promote_low_f32x4:
    case OpCode::I8x16__relaxed_swizzle:
    case OpCode::I32x4__relaxed_trunc_f32x4_s:
    case OpCode::I32x4__relaxed_trunc_f32x4_u:
    case OpCode::I32x4__relaxed_trunc_f64x2_s_zero:
    case OpCode::I32x4__relaxed_trunc_f64x2_u_zero:
    case OpCode::F32x4__relaxed_madd:
    case OpCode::F32x4__relaxed_nmadd:
    case OpCode::F64x2__relaxed_madd:
    case OpCode::F64x2__relaxed_nmadd:
    case OpCode::I8x16__relaxed_laneselect:
    case OpCode::I16x8__relaxed_laneselect:
    case OpCode::I32x4__relaxed_laneselect:
    case OpCode::I64x2__relaxed_laneselect:
    case OpCode::F32x4__relaxed_min:
    case OpCode::F32x4__relaxed_max:
    case OpCode::F64x2__relaxed_min:
    case OpCode::F64x2__relaxed_max:
    case OpCode::I16x8__relaxed_q15mulr_s:
    case OpCode::I16x8__relaxed_dot_i8x16_i7x16_s:
    case OpCode::I32x4__relaxed_dot_i8x16_i7x16_add_s:
      return compileVectorOp(Instr);
    case OpCode::Atomic__fence:
    case OpCode::Memory__atomic__notify:
    case OpCode::Memory__atomic__wait32:
    case OpCode::Memory__atomic__wait64:
    case OpCode::I32__atomic__load:
    case OpCode::I64__atomic__load:
    case OpCode::I32__atomic__load8_u:
    case OpCode::I32__atomic__load16_u:
    case OpCode::I64__atomic__load8_u:
    case OpCode::I64__atomic__load16_u:
    case OpCode::I64__atomic__load32_u:
    case OpCode::I32__atomic__store:
    case OpCode::I64__atomic__store:
    case OpCode::I32__atomic__store8:
    case OpCode::I32__atomic__store16:
    case OpCode::I64__atomic__store8:
    case OpCode::I64__atomic__store16:
    case OpCode::I64__atomic__store32:
    case OpCode::I32__atomic__rmw__add:
    case OpCode::I64__atomic__rmw__add:
    case OpCode::I32__atomic__rmw8__add_u:
    case OpCode::I32__atomic__rmw16__add_u:
    case OpCode::I64__atomic__rmw8__add_u:
    case OpCode::I64__atomic__rmw16__add_u:
    case OpCode::I64__atomic__rmw32__add_u:
    case OpCode::I32__atomic__rmw__sub:
    case OpCode::I64__atomic__rmw__sub:
    case OpCode::I32__atomic__rmw8__sub_u:
    case OpCode::I32__atomic__rmw16__sub_u:
    case OpCode::I64__atomic__rmw8__sub_u:
    case OpCode::I64__atomic__rmw16__sub_u:
    case OpCode::I64__atomic__rmw32__sub_u:
    case OpCode::I32__atomic__rmw__and:
    case OpCode::I64__atomic__rmw__and:
    case OpCode::I32__atomic__rmw8__and_u:
    case OpCode::I32__atomic__rmw16__and_u:
    case OpCode::I64__atomic__rmw8__and_u:
    case OpCode::I64__atomic__rmw16__and_u:
    case OpCode::I64__atomic__rmw32__and_u:
    case OpCode::I32__atomic__rmw__or:
    case OpCode::I64__atomic__rmw__or:
    case OpCode::I32__atomic__rmw8__or_u:
    case OpCode::I32__atomic__rmw16__or_u:
    case OpCode::I64__atomic__rmw8__or_u:
    case OpCode::I64__atomic__rmw16__or_u:
    case OpCode::I64__atomic__rmw32__or_u:
    case OpCode::I32__atomic__rmw__xor:
    case OpCode::I64__atomic__rmw__xor:
    case OpCode::I32__atomic__rmw8__xor_u:
    case OpCode::I32__atomic__rmw16__xor_u:
    case OpCode::I64__atomic__rmw8__xor_u:
    case OpCode::I64__atomic__rmw16__xor_u:
    case OpCode::I64__atomic__rmw32__xor_u:
    case OpCode::I32__atomic__rmw__xchg:
    case OpCode::I64__atomic__rmw__xchg:
    case OpCode::I32__atomic__rmw8__xchg_u:
    case OpCode::I32__atomic__rmw16__xchg_u:
    case OpCode::I64__atomic__rmw8__xchg_u:
    case OpCode::I64__atomic__rmw16__xchg_u:
    case OpCode::I64__atomic__rmw32__xchg_u:
    case OpCode::I32__atomic__rmw__cmpxchg:
    case OpCode::I64__atomic__rmw__cmpxchg:
    case OpCode::I32__atomic__rmw8__cmpxchg_u:
    case OpCode::I32__atomic__rmw16__cmpxchg_u:
    case OpCode::I64__atomic__rmw8__cmpxchg_u:
    case OpCode::I64__atomic__rmw16__cmpxchg_u:
    case OpCode::I64__atomic__rmw32__cmpxchg_u:
      return compileAtomicOp(Instr);

    // Wide Arithmetic Instructions
    case OpCode::I64__add128:
    case OpCode::I64__sub128:
    case OpCode::I64__mul_wide_s:
    case OpCode::I64__mul_wide_u:
      return compileNumericOp(Instr);

    default:
      assumingUnreachable();
    }
    return {};
  };

  for (const auto &Instr : Instrs) {
    if (DI) {
      DI->setLocation(Builder.unwrap(), Instr.getOffset());
    }
    // Update instruction count
    if (LocalInstrCount) {
      Builder.createStore(Builder.createAdd(Builder.createLoad(Context.Int64Ty,
                                                               LocalInstrCount),
                                            LLContext.getInt64(1)),
                          LocalInstrCount);
    }
    if (LocalGas) {
      auto NewGas = Builder.createAdd(
          Builder.createLoad(Context.Int64Ty, LocalGas),
          Builder.createLoad(
              Context.Int64Ty,
              Builder.createConstInBoundsGEP2_64(
                  LLVM::Type::getArrayType(Context.Int64Ty, UINT16_MAX + 1),
                  Context.getCostTable(Builder, ExecCtx), 0,
                  uint16_t(Instr.getOpCode()))));
      Builder.createStore(NewGas, LocalGas);
    }

    // Make the instruction node according to Code.
    EXPECTED_TRY(Dispatch(Instr));
  }
  return {};
}

void FunctionCompiler::compileReturn() noexcept {
  updateInstrCount();
  updateGas();
  if (ReturnArity == 0) {
    Builder.createRetVoid();
  } else if (ReturnArity > 1) {
    std::vector<LLVM::Value> Ret(ReturnArity);
    for (size_t I = 0; I < ReturnArity; ++I) {
      const size_t J = ReturnArity - 1 - I;
      Ret[J] = stackPop();
    }
    Builder.createArrayPtrStore(Ret, ReturnBuffer, Context.Int8Ty,
                                LLVM::kValSize);
    Builder.createRetVoid();
  } else {
    Builder.createRet(stackPop());
  }
}

void FunctionCompiler::checkStackLimit() noexcept {
  // Trap if the allocated but not yet written frame reaches below the limit.
  auto SP = Builder.createPtrToInt(Builder.createStackSave(Context.Int8PtrTy),
                                   Context.Int64Ty);
  auto Limit = Builder.createPtrToInt(Context.getStackLimit(Builder, ExecCtx),
                                      Context.Int64Ty);
  auto OkBB = LLVM::BasicBlock::create(LLContext, F.Fn, "stack_ok");
  auto IsOk = Builder.createLikely(Builder.createICmpULE(Limit, SP));
  Builder.createCondBr(IsOk, OkBB,
                       getTrapBB(ErrCode::Value::CallStackExhausted));
  Builder.positionAtEnd(OkBB);
}

void FunctionCompiler::updateInstrCount() noexcept {
  if (LocalInstrCount) {
    auto Store [[maybe_unused]] = Builder.createAtomicRMW(
        LLVMAtomicRMWBinOpAdd, Context.getInstrCount(Builder, ExecCtx),
        Builder.createLoad(Context.Int64Ty, LocalInstrCount),
        LLVMAtomicOrderingMonotonic);
#if LLVM_VERSION_MAJOR < 13
#else
    Store.setAlignment(8);
#endif
    Builder.createStore(LLContext.getInt64(0), LocalInstrCount);
  }
}

void FunctionCompiler::updateGas() noexcept {
  if (LocalGas) {
    auto CurrBB = Builder.getInsertBlock();
    auto CheckBB = LLVM::BasicBlock::create(LLContext, F.Fn, "gas_check");
    auto OkBB = LLVM::BasicBlock::create(LLContext, F.Fn, "gas_ok");
    auto EndBB = LLVM::BasicBlock::create(LLContext, F.Fn, "gas_end");

    auto Cost = Builder.createLoad(Context.Int64Ty, LocalGas);
    Cost.setAlignment(64);
    auto GasPtr = Context.getGas(Builder, ExecCtx);
    auto GasLimit = Context.getGasLimit(Builder, ExecCtx);
    auto Gas = Builder.createLoad(Context.Int64Ty, GasPtr);
    Gas.setAlignment(64);
    Gas.setOrdering(LLVMAtomicOrderingMonotonic);
    Builder.createBr(CheckBB);
    Builder.positionAtEnd(CheckBB);

    auto PHIOldGas = Builder.createPHI(Context.Int64Ty);
    auto NewGas = Builder.createAdd(PHIOldGas, Cost);
    auto IsGasRemain =
        Builder.createLikely(Builder.createICmpULE(NewGas, GasLimit));
    Builder.createCondBr(IsGasRemain, OkBB,
                         getTrapBB(ErrCode::Value::CostLimitExceeded));
    Builder.positionAtEnd(OkBB);

    auto RGasAndSucceed = Builder.createAtomicCmpXchg(
        GasPtr, PHIOldGas, NewGas, LLVMAtomicOrderingMonotonic,
        LLVMAtomicOrderingMonotonic);
#if LLVM_VERSION_MAJOR < 13
#else
    RGasAndSucceed.setAlignment(8);
#endif
    RGasAndSucceed.setWeak(true);
    auto RGas = Builder.createExtractValue(RGasAndSucceed, 0);
    auto Succeed = Builder.createExtractValue(RGasAndSucceed, 1);
    Builder.createCondBr(Builder.createLikely(Succeed), EndBB, CheckBB);
    Builder.positionAtEnd(EndBB);

    Builder.createStore(LLContext.getInt64(0), LocalGas);

    PHIOldGas.addIncoming(Gas, CurrBB);
    PHIOldGas.addIncoming(RGas, OkBB);
  }
}

void FunctionCompiler::updateGasAtTrap() noexcept {
  if (LocalGas) {
    auto Update [[maybe_unused]] = Builder.createAtomicRMW(
        LLVMAtomicRMWBinOpAdd, Context.getGas(Builder, ExecCtx),
        Builder.createLoad(Context.Int64Ty, LocalGas),
        LLVMAtomicOrderingMonotonic);
#if LLVM_VERSION_MAJOR < 13
#else
    Update.setAlignment(8);
#endif
  }
}

void FunctionCompiler::compileTryTableOp(
    const AST::Instruction &Instr) noexcept {
  const auto &TryDesc = Instr.getTryCatch();
  auto Type = Context.resolveBlockType(TryDesc.ResType);
  const auto Arity = Type.first.size();
  std::vector<LLVM::Value> Args(Arity);

  auto Block = LLVM::BasicBlock::create(LLContext, F.Fn, "try_table");
  auto EndBlock = LLVM::BasicBlock::create(LLContext, F.Fn, "try_table.end");

  if (isUnreachable()) {
    // The body is dead code, therefore no dispatch block is emitted and no
    // pending checks inside will target it.
    for (size_t I = 0; I < Arity; ++I) {
      auto Ty = toLLVMType(LLContext, Type.first[I]);
      Args[I] = LLVM::Value::getUndef(Ty);
    }
    Builder.createBr(Block);
    Builder.positionAtEnd(Block);
    enterBlock(EndBlock, {}, {}, std::move(Args), std::move(Type));
    updateGas();
    return;
  }

  for (size_t I = 0; I < Arity; ++I) {
    const size_t J = Arity - 1 - I;
    Args[J] = stackPop();
  }
  Builder.createBr(Block);

  LLVM::BasicBlock DispatchBB = {};
  const auto Catch = Instr.getCatchList();
  if (!Catch.empty()) {
    // Emit the dispatch in the outer label context: the catch clause label
    // indices are relative to the block enclosing this try_table.
    DispatchBB = LLVM::BasicBlock::create(LLContext, F.Fn, "try.dispatch");
    Builder.positionAtEnd(DispatchBB);

    // Clauses after a catch_all can never match, so no check is emitted for
    // them.
    auto PendingTagInst = Builder.createLoad(
        Context.Int8PtrTy, Context.getPendingExnTagAddr(Builder, ExecCtx));
    std::vector<
        std::pair<const AST::Instruction::CatchDescriptor *, LLVM::BasicBlock>>
        Cases;
    bool HasCatchAll = false;
    for (const auto &C : Catch) {
      auto CaseBB = LLVM::BasicBlock::create(LLContext, F.Fn, "catch");
      Cases.emplace_back(&C, CaseBB);
      if (C.IsAll) {
        Builder.createBr(CaseBB);
        HasCatchAll = true;
        break;
      }
      assuming(C.TagIndex < Context.Tags.size());
      auto NextBB =
          LLVM::BasicBlock::create(LLContext, F.Fn, "try.dispatch.next");
      auto IsMatch = Builder.createICmpEQ(
          PendingTagInst, Context.getTag(Builder, ModCtx, C.TagIndex));
      Builder.createCondBr(IsMatch, CaseBB, NextBB);
      Builder.positionAtEnd(NextBB);
    }
    if (!HasCatchAll) {
      Builder.createBr(getEHDispatchTarget());
    }

    for (const auto &[C, CaseBB] : Cases) {
      Builder.positionAtEnd(CaseBB);

      const size_t StackSizeBefore = Stack.size();
      Span<const ValType> Payload;
      if (!C->IsAll) {
        Payload = Context.CompositeTypes[Context.Tags[C->TagIndex]]
                      ->getFuncType()
                      .getParamTypes();
      }
      const size_t RefNum =
          static_cast<size_t>(
              std::count_if(Payload.begin(), Payload.end(),
                            [](const ValType &T) { return T.isRefType(); })) +
          (C->IsRef ? 1U : 0U);
      LLVM::Value Out = getTmpValues(Payload.size());
      size_t BufferIndex = 0;
      const auto Prev = pushShadowFrame(
          std::vector<LLVM::Value>(RefNum, LLContext.getInt64(0)),
          &BufferIndex);
      auto RefBuffer = RefNum > 0
                           ? ShadowSlots[BufferIndex]
                           : LLVM::Value::getConstNull(Context.Int64PtrTy);
      Builder.createCall(
          Context.getIntrinsic<Executable::Intrinsics::kCatchPop>(Builder),
          {Context.getModuleInst(Builder, ModCtx), Out,
           LLContext.getInt32(C->IsAll ? 0 : 1),
           LLContext.getInt32(C->IsRef ? 1 : 0), RefBuffer});
      popShadowFrame(Prev);

      size_t RefIdx = BufferIndex;
      const auto LoadRef = [&]() {
        auto Ref = Builder.createLoad(Context.RefTy, ShadowSlots[RefIdx++]);
        Ref.setAlignment(alignof(uint64_t));
        return Ref;
      };
      std::vector<LLVM::Value> Values(Payload.size());
      for (size_t I = 0; I < Payload.size(); ++I) {
        Values[I] =
            Payload[I].isRefType()
                ? LoadRef()
                : Builder.createValuePtrLoad(
                      toLLVMType(LLContext, Payload[I]), Out, Context.Int8Ty,
                      static_cast<uint64_t>(I) * LLVM::kValSize);
      }
      const auto Exn = C->IsRef ? LoadRef() : LLVM::Value();
      for (size_t I = 0; I < Payload.size(); ++I) {
        stackPush(Values[I], Payload[I]);
      }
      if (C->IsRef) {
        stackPush(Exn, TypeCode::ExnRef);
      }
      endTmpValues();
      setLableJumpPHI(C->Jump.TargetIndex);
      Builder.createBr(getLabel(C->Jump.TargetIndex));
      Stack.erase(Stack.begin() + static_cast<int64_t>(StackSizeBefore),
                  Stack.end());
    }
  }

  Builder.positionAtEnd(Block);
  enterBlock(EndBlock, {}, {}, std::move(Args), std::move(Type));
  ControlStack.back().TryDispatchBB = DispatchBB;
  updateGas();
}

void FunctionCompiler::compileThrowOp(const uint32_t TagIndex) noexcept {
  assuming(TagIndex < Context.Tags.size());
  const auto &TagFuncType =
      Context.CompositeTypes[Context.Tags[TagIndex]]->getFuncType();
  const auto Arity = static_cast<uint32_t>(TagFuncType.getParamTypes().size());

  std::vector<LLVM::Value> Payload(Arity);
  for (uint32_t I = 0; I < Arity; ++I) {
    Payload[Arity - 1 - I] = stackPop();
  }
  LLVM::Value Vals = getTmpValues(Arity);
  Builder.createArrayPtrStore(Payload, Vals, Context.Int8Ty, LLVM::kValSize);

  Builder.createCall(
      Context.getIntrinsic(
          Builder, Executable::Intrinsics::kThrow,
          LLVM::Type::getFunctionType(Context.VoidTy,
                                      {Context.Int8PtrTy, Context.Int32Ty,
                                       Context.Int8PtrTy, Context.Int32Ty},
                                      false)),
      {Context.getModuleInst(Builder, ModCtx), LLContext.getInt32(TagIndex),
       Vals, LLContext.getInt32(Arity)});
  endTmpValues();

  Builder.createBr(getEHDispatchTarget());
  setUnreachable();
  Builder.positionAtEnd(LLVM::BasicBlock::create(LLContext, F.Fn, "throw.end"));
}

void FunctionCompiler::compileThrowRefOp() noexcept {
  auto Ref = stackPop();
  auto OkBB = LLVM::BasicBlock::create(LLContext, F.Fn, "throw_ref.ok");
  auto IsRefNotNull =
      Builder.createLikely(Builder.createICmpNE(Ref, LLContext.getInt64(0)));
  Builder.createCondBr(IsRefNotNull, OkBB,
                       getTrapBB(ErrCode::Value::AccessNullException));
  Builder.positionAtEnd(OkBB);

  Builder.createCall(
      Context.getIntrinsic(
          Builder, Executable::Intrinsics::kThrowRef,
          LLVM::Type::getFunctionType(Context.VoidTy, {Context.RefTy}, false)),
      {Ref});

  Builder.createBr(getEHDispatchTarget());
  setUnreachable();
  Builder.positionAtEnd(
      LLVM::BasicBlock::create(LLContext, F.Fn, "throw_ref.end"));
}

LLVM::Value FunctionCompiler::getLazyFallback(uint32_t FuncIndex) noexcept {
  if (Context.LazyJITFallbacks.size() <= FuncIndex) {
    Context.LazyJITFallbacks.resize(Context.Functions.size());
  }
  auto &Fallback = Context.LazyJITFallbacks[FuncIndex];
  if (!Fallback) {
    Fallback = Context
                   .addCallThunk(FuncIndex,
                                 std::get<0>(Context.Functions[FuncIndex]), "")
                   .Fn;
  }
  return Fallback;
}

void FunctionCompiler::compileCallOp(const unsigned int FuncIndex) noexcept {
  const auto &FuncType =
      Context.CompositeTypes[std::get<0>(Context.Functions[FuncIndex])]
          ->getFuncType();
  const auto &Function = std::get<1>(Context.Functions[FuncIndex]);
  const auto &ParamTypes = FuncType.getParamTypes();

  std::vector<LLVM::Value> Args(ParamTypes.size() + 2);
  Args[0] = F.Fn.getFirstParam();
  Args[1] = F.Fn.getFirstParam().getNextParam();
  for (size_t I = 0; I < ParamTypes.size(); ++I) {
    const size_t J = ParamTypes.size() - 1 - I;
    Args[J + 2] = stackPop(ParamTypes[J]);
  }

  const size_t RetSize = FuncType.getReturnTypes().size();
  LLVM::Value Rets = nullptr;
  if (RetSize > 1) {
    Rets = getTmpValues(RetSize);
    Args.push_back(Rets);
  }

  LLVM::Value Ret;
  if (IsLazyJIT) {
    bool IsImport = std::get<2>(Context.Functions[FuncIndex]) == nullptr;
    if (IsImport) {
      const auto Prev = pushShadowFrame();
      Ret = Builder.createCall(Function, Args);
      popShadowFrame(Prev);
    } else {
      auto FTy = toLLVMType(LLContext, Context.ModCtxPtrTy,
                            Context.ExecCtxPtrTy, FuncType);

      if (Context.LazyJITCacheVars.size() <= FuncIndex) {
        Context.LazyJITCacheVars.resize(Context.Functions.size());
      }
      auto &CacheVar = Context.LazyJITCacheVars[FuncIndex];
      if (!CacheVar) {
        CacheVar = Context.LLModule.get().addGlobal(
            FTy.getPointerTo(), false, LLVMPrivateLinkage,
            LLVM::Value::getConstNull(FTy.getPointerTo()), "");
      }

      auto CheckBB = LLVM::BasicBlock::create(LLContext, F.Fn, "ic.check");
      auto ResolveBB = LLVM::BasicBlock::create(LLContext, F.Fn, "ic.resolve");
      auto CallBB = LLVM::BasicBlock::create(LLContext, F.Fn, "ic.call");

      Builder.createBr(CheckBB);
      Builder.positionAtEnd(CheckBB);

      auto CachedPtr = Builder.createLoad(FTy.getPointerTo(), CacheVar, false);
      CachedPtr.setAlignment(8);
      CachedPtr.setOrdering(LLVMAtomicOrderingAcquire);
      auto IsNull = Builder.createIsNull(CachedPtr);
      auto IsNotNull = Builder.createLikely(Builder.createNot(IsNull));
      Builder.createCondBr(IsNotNull, CallBB, ResolveBB);

      Builder.positionAtEnd(ResolveBB);
      const auto Prev = pushShadowFrame(getRefArgs(Args, ParamTypes));
      auto FPtr = Builder.createCall(
          Context.getIntrinsic(
              Builder, Executable::Intrinsics::kFuncGetFuncSymbol,
              LLVM::Type::getFunctionType(FTy.getPointerTo(),
                                          {Context.Int8PtrTy, Context.Int32Ty},
                                          false)),
          {Context.getModuleInst(Builder, ModCtx),
           LLContext.getInt32(FuncIndex)});
      popShadowFrame(Prev);
      auto Store = Builder.createStore(FPtr, CacheVar);
      Store.setAlignment(8);
      Store.setOrdering(LLVMAtomicOrderingRelease);
      auto Target = Builder.createSelect(Builder.createIsNull(FPtr),
                                         getLazyFallback(FuncIndex), FPtr);
      Builder.createBr(CallBB);

      Builder.positionAtEnd(CallBB);
      auto FinalPtr = Builder.createPHI(FTy.getPointerTo());
      FinalPtr.addIncoming(CachedPtr, CheckBB);
      FinalPtr.addIncoming(Target, ResolveBB);

      const auto CallPrev = pushShadowFrame();
      Ret = Builder.createCall(LLVM::FunctionCallee(FTy, FinalPtr), Args);
      popShadowFrame(CallPrev);
    }
  } else {
    const auto Prev = pushShadowFrame();
    Ret = Builder.createCall(Function, Args);
    popShadowFrame(Prev);
  }
  // A wasm call keeps its frame, so LLVM cannot turn recursion into a loop that
  // never exhausts the stack.
  Ret.setNoTailCall();
  reloadAfterCall();
  checkPendingException();

  if (RetSize == 0) {
    // nothing to do
  } else if (RetSize > 1) {
    const auto Vals = Builder.createArrayPtrLoad(
        toLLVMTypeVector(LLContext, FuncType.getReturnTypes()), Rets,
        Context.Int8Ty, LLVM::kValSize);
    for (size_t I = 0; I < Vals.size(); ++I) {
      stackPush(Vals[I], FuncType.getReturnTypes()[I]);
    }
  } else {
    stackPush(Ret, FuncType.getReturnTypes()[0]);
  }

  if (Rets) {
    endTmpValues();
  }
}

LLVM::Value
FunctionCompiler::compileFuncSlotDecode(LLVM::Value Ref,
                                        LLVM::BasicBlock SlowBB) noexcept {
  using Runtime::HeapKind;
  using Runtime::RefHeap;
  using Runtime::RefHeapDescriptor;
  auto Desc = Context.getRefHeap(Builder, ExecCtx);
  auto LoadDesc = [&](uint64_t Field, LLVM::Type Ty) {
    return Builder.createLoad(
        Ty, Builder.createBitCast(
                Builder.createInBoundsGEP1(Context.Int8Ty, Desc,
                                           LLContext.getInt64(Field)),
                Ty.getPointerTo()));
  };
  auto Off = Builder.createTrunc(Ref, Context.Int32Ty);
  auto Generation = Builder.createTrunc(
      Builder.createLShr(Ref, LLContext.getInt64(32)), Context.Int32Ty);
  auto Rel = Builder.createSub(
      Off, LLContext.getInt32(RefHeap::getPartBase(HeapKind::Function)));
  auto Top = Builder.createLoad(
      Context.Int32Ty,
      LoadDesc(offsetof(RefHeapDescriptor, FuncTop), Context.Int32PtrTy));
  Top.setOrdering(LLVMAtomicOrderingAcquire);
  Top.setAlignment(4);
  auto InPart = Builder.createAnd(
      Builder.createICmpULT(Rel, Top),
      Builder.createICmpEQ(
          Builder.createAnd(
              Rel, LLContext.getInt32(
                       RefHeap::getSlotStride(HeapKind::Function) - 1)),
          LLContext.getInt32(0)));
  auto InPartBB = LLVM::BasicBlock::create(LLContext, F.Fn, "c_i.in_part");
  Builder.createCondBr(Builder.createLikely(InPart), InPartBB, SlowBB);
  Builder.positionAtEnd(InPartBB);

  auto Pos = Builder.createShl(
      Builder.createZExt(
          Builder.createAnd(Off, LLContext.getInt32(~RefHeap::kTagObject)),
          Context.Int64Ty),
      LLContext.getInt64(RefHeap::kObjectShift));
  assuming(Context.HeapMode);
  Context.DecodesHeapOffsets = true;
  LLVM::Value SlotPtr;
  if (*Context.HeapMode == Runtime::HeapMode::Flat) {
    SlotPtr = Builder.createInBoundsGEP1(
        Context.Int8Ty,
        LoadDesc(offsetof(RefHeapDescriptor, ObjectBase), Context.Int8PtrTy),
        Pos);
  } else {
    auto Table =
        LoadDesc(offsetof(RefHeapDescriptor, ObjectTable), Context.Int8PtrTy);
    auto Entry = Builder.createLoad(
        Context.Int8PtrTy,
        Builder.createInBoundsGEP1(
            Context.Int8PtrTy,
            Builder.createBitCast(Table, Context.Int8PtrPtrTy),
            Builder.createLShr(Pos, LLContext.getInt64(RefHeap::kChunkShift))));
    Entry.setOrdering(LLVMAtomicOrderingMonotonic);
    Entry.setAlignment(alignof(void *));
    SlotPtr = Builder.createInBoundsGEP1(
        Context.Int8Ty, Entry,
        Builder.createAnd(Pos, LLContext.getInt64(RefHeap::kChunkSize - 1)));
  }
  auto Live = Builder.createLoad(
      Context.Int32Ty,
      Builder.createBitCast(
          Builder.createInBoundsGEP1(
              Context.Int8Ty, SlotPtr,
              LLContext.getInt64(offsetof(Runtime::HeapHeader, Generation))),
          Context.Int32PtrTy));
  Live.setOrdering(LLVMAtomicOrderingAcquire);
  Live.setAlignment(4);
  auto LiveBB = LLVM::BasicBlock::create(LLContext, F.Fn, "c_i.live");
  Builder.createCondBr(
      Builder.createLikely(Builder.createAnd(
          Builder.createICmpEQ(Live, Generation),
          Builder.createICmpNE(Generation, LLContext.getInt32(0)))),
      LiveBB, SlowBB);
  Builder.positionAtEnd(LiveBB);
  return Builder.createInBoundsGEP1(
      Context.Int8Ty, SlotPtr, LLContext.getInt64(sizeof(Runtime::HeapHeader)));
}

void FunctionCompiler::compileIndirectCallOp(
    const uint32_t TableIndex, const uint32_t FuncTypeIndex) noexcept {
  auto TryFastBB = LLVM::BasicBlock::create(LLContext, F.Fn, "c_i.tryfast");
  auto FastBB = LLVM::BasicBlock::create(LLContext, F.Fn, "c_i.fast");
  auto SlowBB = LLVM::BasicBlock::create(LLContext, F.Fn, "c_i.slow");
  auto NotNullBB = LLVM::BasicBlock::create(LLContext, F.Fn, "c_i.not_null");
  auto IsNullBB = LLVM::BasicBlock::create(LLContext, F.Fn, "c_i.is_null");
  auto EndBB = LLVM::BasicBlock::create(LLContext, F.Fn, "c_i.end");

  LLVM::Value FuncIndex = stackPop();
  const auto &FuncType = Context.CompositeTypes[FuncTypeIndex]->getFuncType();
  auto FTy = toLLVMType(Context.LLContext, Context.ModCtxPtrTy,
                        Context.ExecCtxPtrTy, FuncType);
  auto RTy = FTy.getReturnType();
  auto FPtrTy = FTy.getPointerTo();
  auto TableIdx = LLContext.getInt32(TableIndex);
  auto TypeIdx = LLContext.getInt32(FuncTypeIndex);

  const size_t ArgSize = FuncType.getParamTypes().size();
  const size_t RetSize = FuncType.getReturnTypes().size();
  std::vector<LLVM::Value> ArgsVec(ArgSize + 2, nullptr);
  ArgsVec[0] = F.Fn.getFirstParam();
  ArgsVec[1] = F.Fn.getFirstParam().getNextParam();
  for (size_t I = 0; I < ArgSize; ++I) {
    const size_t J = ArgSize - I + 1;
    ArgsVec[J] = stackPop(FuncType.getParamTypes()[J - 2]);
  }
  LLVM::Value CallRets = nullptr;
  if (RetSize > 1) {
    CallRets = getTmpValues(ArgSize + RetSize);
    CallRets = Builder.createConstInBoundsGEP1_64(Context.Int8Ty, CallRets,
                                                  ArgSize * LLVM::kValSize);
    ArgsVec.push_back(CallRets);
  }

  auto UnpackRets = [&](LLVM::Value Ret) -> std::vector<LLVM::Value> {
    if (RetSize == 0) {
      return {};
    } else if (RetSize == 1) {
      return {Ret};
    } else {
      return Builder.createArrayPtrLoad(
          toLLVMTypeVector(LLContext, FuncType.getReturnTypes()), CallRets,
          Context.Int8Ty, LLVM::kValSize);
    }
  };

  auto Idx64 = Builder.createZExt(FuncIndex, Context.Int64Ty);

  // Fast path: an in-bounds funcref defined in the running module with the
  // call site's type index and compiled code is called directly.
  std::vector<LLVM::Value> FastRetsVec;
  {
    Builder.createCondBr(
        Builder.createLikely(Builder.createICmpULT(
            Idx64, Context.getTableSize(Builder, ModCtx, TableIndex))),
        TryFastBB, SlowBB);
    Builder.positionAtEnd(TryFastBB);

    auto FuncInstInt = Builder.createLoad(
        Context.RefTy,
        Builder.createInBoundsGEP1(
            Context.RefTy, Context.getTable(Builder, ModCtx, TableIndex),
            Idx64));
    FuncInstInt.setOrdering(LLVMAtomicOrderingAcquire);
    FuncInstInt.setAlignment(alignof(uint64_t));

    auto FuncInstPtr = compileFuncSlotDecode(FuncInstInt, SlowBB);
    auto LoadField = [&](uint64_t Off, LLVM::Type Ty) {
      return Builder.createLoad(
          Ty, Builder.createBitCast(
                  Builder.createInBoundsGEP1(Context.Int8Ty, FuncInstPtr,
                                             LLContext.getInt64(Off)),
                  Ty.getPointerTo()));
    };
    using Runtime::Instance::FunctionInstance;
    auto DefModule =
        LoadField(FunctionInstance::getModuleOffset(), Context.Int8PtrTy);
    auto CalleeTypeIdx =
        LoadField(FunctionInstance::getTypeIndexOffset(), Context.Int32Ty);
    auto Code =
        LoadField(FunctionInstance::getCompiledCodeOffset(), Context.Int8PtrTy);
    Code.setOrdering(LLVMAtomicOrderingAcquire);
    Code.setAlignment(alignof(void *));
    auto Hit = Builder.createAnd(
        Builder.createAnd(Builder.createICmpEQ(DefModule, Context.getModuleInst(
                                                              Builder, ModCtx)),
                          Builder.createICmpEQ(CalleeTypeIdx, TypeIdx)),
        Builder.createNot(Builder.createIsNull(Code)));
    Builder.createCondBr(Builder.createLikely(Hit), FastBB, SlowBB);

    Builder.positionAtEnd(FastBB);
    const auto Prev = pushShadowFrame();
    auto FastRet = Builder.createCall(
        LLVM::FunctionCallee{FTy, Builder.createBitCast(Code, FPtrTy)},
        ArgsVec);
    FastRet.setNoTailCall();
    popShadowFrame(Prev);
    FastRetsVec = UnpackRets(FastRet);
    if (CallRets) {
      endTmpValues();
    }
    Builder.createBr(EndBB);
  }

  // Slow path: resolve through the runtime, which handles cross-module, host,
  // subtype, uninitialized, and not-yet-compiled cases.
  Builder.positionAtEnd(SlowBB);
  std::vector<LLVM::Value> FPtrRetsVec;
  {
    const auto Prev =
        pushShadowFrame(getRefArgs(ArgsVec, FuncType.getParamTypes()));
    auto FPtr = Builder.createCall(
        Context.getIntrinsic(
            Builder, Executable::Intrinsics::kTableGetFuncSymbol,
            LLVM::Type::getFunctionType(FPtrTy,
                                        {Context.Int8PtrTy, Context.Int32Ty,
                                         Context.Int32Ty, Context.Int64Ty,
                                         Context.ModCtxPtrTy.getPointerTo()},
                                        false)),
        {Context.getModuleInst(Builder, ModCtx), TableIdx, TypeIdx, Idx64,
         CalleeCtxSlot});
    popShadowFrame(Prev);
    Builder.createCondBr(
        Builder.createLikely(Builder.createNot(Builder.createIsNull(FPtr))),
        NotNullBB, IsNullBB);
    Builder.positionAtEnd(NotNullBB);

    auto Returned = Builder.createLoad(Context.ModCtxPtrTy, CalleeCtxSlot);
    std::vector<LLVM::Value> SlowArgsVec = ArgsVec;
    SlowArgsVec[0] = Builder.createSelect(Builder.createIsNull(Returned),
                                          F.Fn.getFirstParam(), Returned);
    const auto CallPrev = pushShadowFrame();
    auto FPtrRet =
        Builder.createCall(LLVM::FunctionCallee{FTy, FPtr}, SlowArgsVec);
    FPtrRet.setNoTailCall();
    popShadowFrame(CallPrev);
    FPtrRetsVec = UnpackRets(FPtrRet);
    if (CallRets) {
      endTmpValues();
    }
  }

  Builder.createBr(EndBB);
  Builder.positionAtEnd(IsNullBB);

  std::vector<LLVM::Value> RetsVec;
  {
    LLVM::Value Args = getTmpValues(ArgSize + RetSize);
    LLVM::Value Rets = Builder.createConstInBoundsGEP1_64(
        Context.Int8Ty, Args, ArgSize * LLVM::kValSize);
    Builder.createArrayPtrStore(Span<LLVM::Value>(ArgsVec.begin() + 2, ArgSize),
                                Args, Context.Int8Ty, LLVM::kValSize);

    const auto Prev = pushShadowFrame();
    Builder.createCall(
        Context.getIntrinsic(
            Builder, Executable::Intrinsics::kCallIndirect,
            LLVM::Type::getFunctionType(Context.VoidTy,
                                        {Context.Int8PtrTy, Context.Int32Ty,
                                         Context.Int32Ty, Context.Int64Ty,
                                         Context.Int8PtrTy, Context.Int8PtrTy},
                                        false)),
        {Context.getModuleInst(Builder, ModCtx), TableIdx, TypeIdx, Idx64, Args,
         Rets});
    popShadowFrame(Prev);

    if (RetSize == 0) {
      // nothing to do
    } else if (RetSize == 1) {
      RetsVec.push_back(Builder.createValuePtrLoad(RTy, Rets, Context.Int8Ty));
    } else {
      RetsVec = Builder.createArrayPtrLoad(
          toLLVMTypeVector(LLContext, FuncType.getReturnTypes()), Rets,
          Context.Int8Ty, LLVM::kValSize);
    }
    endTmpValues();
    Builder.createBr(EndBB);
    Builder.positionAtEnd(EndBB);
  }

  for (unsigned I = 0; I < RetSize; ++I) {
    auto PHIRet = Builder.createPHI(FPtrRetsVec[I].getType());
    PHIRet.addIncoming(FastRetsVec[I], FastBB);
    PHIRet.addIncoming(FPtrRetsVec[I], NotNullBB);
    PHIRet.addIncoming(RetsVec[I], IsNullBB);
    stackPush(PHIRet, FuncType.getReturnTypes()[I]);
  }

  reloadAfterCall();
  checkPendingException();
}

void FunctionCompiler::compileReturnCallOp(
    const unsigned int FuncIndex) noexcept {
  const auto &FuncType =
      Context.CompositeTypes[std::get<0>(Context.Functions[FuncIndex])]
          ->getFuncType();
  const auto &Function = std::get<1>(Context.Functions[FuncIndex]);
  const auto &ParamTypes = FuncType.getParamTypes();

  std::vector<LLVM::Value> Args(ParamTypes.size() + 2);
  Args[0] = F.Fn.getFirstParam();
  Args[1] = F.Fn.getFirstParam().getNextParam();
  for (size_t I = 0; I < ParamTypes.size(); ++I) {
    const size_t J = ParamTypes.size() - 1 - I;
    Args[J + 2] = stackPop(ParamTypes[J]);
  }

  if (FuncType.getReturnTypes().size() > 1) {
    Args.push_back(ReturnBuffer);
  }

  const bool IsImport = std::get<2>(Context.Functions[FuncIndex]) == nullptr;
  auto FTy = toLLVMType(LLContext, Context.ModCtxPtrTy, Context.ExecCtxPtrTy,
                        FuncType);

  // Known limitation: musttail is only valid when the caller and callee
  // prototypes match. A differing signature falls back to the tail hint, which
  // LLVM may decline, so such a tail call is not guaranteed constant-space.
  auto CreateTailRet = [&](LLVM::Value Ret) {
    if (Ret.getInstructionCalledFunctionType().unwrap() == F.Ty.unwrap()) {
      Ret.setMustTailCall();
    } else {
      Ret.setTailCall();
    }
    if (Ret.getType().isVoidTy()) {
      Builder.createRetVoid();
    } else {
      Builder.createRet(Ret);
    }
  };

  if (IsImport) {
    auto NotNullBB = LLVM::BasicBlock::create(LLContext, F.Fn, "rc.not_null");
    auto IsNullBB = LLVM::BasicBlock::create(LLContext, F.Fn, "rc.is_null");
    auto Ref = Builder.createCall(
        Context.getIntrinsic(
            Builder, Executable::Intrinsics::kRefFunc,
            LLVM::Type::getFunctionType(
                Context.RefTy, {Context.Int8PtrTy, Context.Int32Ty}, false)),
        {Context.getModuleInst(Builder, ModCtx),
         LLContext.getInt32(FuncIndex)});
    auto Refs = getRefArgs(Args, ParamTypes);
    Refs.push_back(Ref);
    const auto Prev = pushShadowSlots(Refs);
    auto FPtr = createRefGetFuncSymbol(
        FTy, std::get<0>(Context.Functions[FuncIndex]), Ref);
    popShadowFrame(Prev);
    Builder.createCondBr(
        Builder.createLikely(Builder.createNot(Builder.createIsNull(FPtr))),
        NotNullBB, IsNullBB);
    Builder.positionAtEnd(NotNullBB);

    auto Returned = Builder.createLoad(Context.ModCtxPtrTy, CalleeCtxSlot);
    std::vector<LLVM::Value> SlowArgsVec = Args;
    SlowArgsVec[0] = Builder.createSelect(Builder.createIsNull(Returned),
                                          F.Fn.getFirstParam(), Returned);
    CreateTailRet(
        Builder.createCall(LLVM::FunctionCallee(FTy, FPtr), SlowArgsVec));

    Builder.positionAtEnd(IsNullBB);
  }

  LLVM::Value Ret;
  if (IsLazyJIT) {
    if (IsImport) {
      Ret = Builder.createCall(Function, Args);
    } else {
      if (Context.LazyJITCacheVars.size() <= FuncIndex) {
        Context.LazyJITCacheVars.resize(Context.Functions.size());
      }
      auto &CacheVar = Context.LazyJITCacheVars[FuncIndex];
      if (!CacheVar) {
        CacheVar = Context.LLModule.get().addGlobal(
            FTy.getPointerTo(), false, LLVMPrivateLinkage,
            LLVM::Value::getConstNull(FTy.getPointerTo()), "");
      }

      auto CheckBB = LLVM::BasicBlock::create(LLContext, F.Fn, "rc.check");
      auto ResolveBB = LLVM::BasicBlock::create(LLContext, F.Fn, "rc.resolve");
      auto CallBB = LLVM::BasicBlock::create(LLContext, F.Fn, "rc.call");

      Builder.createBr(CheckBB);
      Builder.positionAtEnd(CheckBB);

      auto CachedPtr = Builder.createLoad(FTy.getPointerTo(), CacheVar, false);
      CachedPtr.setAlignment(8);
      CachedPtr.setOrdering(LLVMAtomicOrderingAcquire);
      auto IsNull = Builder.createIsNull(CachedPtr);
      auto IsNotNull = Builder.createLikely(Builder.createNot(IsNull));
      Builder.createCondBr(IsNotNull, CallBB, ResolveBB);

      Builder.positionAtEnd(ResolveBB);
      const auto Prev = pushShadowSlots(getRefArgs(Args, ParamTypes));
      auto FPtr = Builder.createCall(
          Context.getIntrinsic(
              Builder, Executable::Intrinsics::kFuncGetFuncSymbol,
              LLVM::Type::getFunctionType(FTy.getPointerTo(),
                                          {Context.Int8PtrTy, Context.Int32Ty},
                                          false)),
          {Context.getModuleInst(Builder, ModCtx),
           LLContext.getInt32(FuncIndex)});
      popShadowFrame(Prev);
      auto Store = Builder.createStore(FPtr, CacheVar);
      Store.setAlignment(8);
      Store.setOrdering(LLVMAtomicOrderingRelease);
      auto Target = Builder.createSelect(Builder.createIsNull(FPtr),
                                         getLazyFallback(FuncIndex), FPtr);
      Builder.createBr(CallBB);

      Builder.positionAtEnd(CallBB);
      auto FinalPtr = Builder.createPHI(FTy.getPointerTo());
      FinalPtr.addIncoming(CachedPtr, CheckBB);
      FinalPtr.addIncoming(Target, ResolveBB);

      Ret = Builder.createCall(LLVM::FunctionCallee(FTy, FinalPtr), Args);
    }
  } else {
    Ret = Builder.createCall(Function, Args);
  }

  CreateTailRet(Ret);
}

void FunctionCompiler::compileReturnIndirectCallOp(
    const uint32_t TableIndex, const uint32_t FuncTypeIndex) noexcept {
  auto NotNullBB = LLVM::BasicBlock::create(LLContext, F.Fn, "c_i.not_null");
  auto IsNullBB = LLVM::BasicBlock::create(LLContext, F.Fn, "c_i.is_null");

  LLVM::Value FuncIndex = stackPop();
  auto Idx64 = Builder.createZExt(FuncIndex, Context.Int64Ty);
  const auto &FuncType = Context.CompositeTypes[FuncTypeIndex]->getFuncType();
  auto FTy = toLLVMType(Context.LLContext, Context.ModCtxPtrTy,
                        Context.ExecCtxPtrTy, FuncType);
  auto RTy = FTy.getReturnType();

  const size_t ArgSize = FuncType.getParamTypes().size();
  const size_t RetSize = FuncType.getReturnTypes().size();
  std::vector<LLVM::Value> ArgsVec(ArgSize + 2, nullptr);
  ArgsVec[0] = F.Fn.getFirstParam();
  ArgsVec[1] = F.Fn.getFirstParam().getNextParam();
  for (size_t I = 0; I < ArgSize; ++I) {
    const size_t J = ArgSize - I + 1;
    ArgsVec[J] = stackPop(FuncType.getParamTypes()[J - 2]);
  }

  if (RetSize > 1) {
    ArgsVec.push_back(ReturnBuffer);
  }

  {
    const auto Prev =
        pushShadowSlots(getRefArgs(ArgsVec, FuncType.getParamTypes()));
    auto FPtr = Builder.createCall(
        Context.getIntrinsic(
            Builder, Executable::Intrinsics::kTableGetFuncSymbol,
            LLVM::Type::getFunctionType(FTy.getPointerTo(),
                                        {Context.Int8PtrTy, Context.Int32Ty,
                                         Context.Int32Ty, Context.Int64Ty,
                                         Context.ModCtxPtrTy.getPointerTo()},
                                        false)),
        {Context.getModuleInst(Builder, ModCtx), LLContext.getInt32(TableIndex),
         LLContext.getInt32(FuncTypeIndex), Idx64, CalleeCtxSlot});
    popShadowFrame(Prev);
    Builder.createCondBr(
        Builder.createLikely(Builder.createNot(Builder.createIsNull(FPtr))),
        NotNullBB, IsNullBB);
    Builder.positionAtEnd(NotNullBB);

    auto Returned = Builder.createLoad(Context.ModCtxPtrTy, CalleeCtxSlot);
    std::vector<LLVM::Value> SlowArgsVec = ArgsVec;
    SlowArgsVec[0] = Builder.createSelect(Builder.createIsNull(Returned),
                                          F.Fn.getFirstParam(), Returned);
    auto FPtrRet =
        Builder.createCall(LLVM::FunctionCallee(FTy, FPtr), SlowArgsVec);
    // Known limitation: a mismatched prototype rules musttail out and the tail
    // hint may be declined, so this tail call is not guaranteed constant-space.
    if (FPtrRet.getInstructionCalledFunctionType().unwrap() == F.Ty.unwrap()) {
      FPtrRet.setMustTailCall();
    } else {
      FPtrRet.setTailCall();
    }
    if (RetSize != 1) {
      Builder.createRetVoid();
    } else {
      Builder.createRet(FPtrRet);
    }
  }

  Builder.positionAtEnd(IsNullBB);

  {
    LLVM::Value Args = getTmpValues(ArgSize + (RetSize == 1 ? 1 : 0));
    LLVM::Value Rets = Builder.createConstInBoundsGEP1_64(
        Context.Int8Ty, Args, ArgSize * LLVM::kValSize);
    if (RetSize > 1) {
      Rets = ReturnBuffer;
    }
    Builder.createArrayPtrStore(Span<LLVM::Value>(ArgsVec.begin() + 2, ArgSize),
                                Args, Context.Int8Ty, LLVM::kValSize);

    Builder.createCall(
        Context.getIntrinsic(
            Builder, Executable::Intrinsics::kCallIndirect,
            LLVM::Type::getFunctionType(Context.VoidTy,
                                        {Context.Int8PtrTy, Context.Int32Ty,
                                         Context.Int32Ty, Context.Int64Ty,
                                         Context.Int8PtrTy, Context.Int8PtrTy},
                                        false)),
        {Context.getModuleInst(Builder, ModCtx), LLContext.getInt32(TableIndex),
         LLContext.getInt32(FuncTypeIndex), Idx64, Args, Rets});

    if (RetSize == 1) {
      auto Ret = Builder.createValuePtrLoad(RTy, Rets, Context.Int8Ty);
      endTmpValues();
      Builder.createRet(Ret);
    } else {
      endTmpValues();
      Builder.createRetVoid();
    }
  }
}

void FunctionCompiler::compileCallRefOp(const unsigned int TypeIndex) noexcept {
  auto NotNullBB = LLVM::BasicBlock::create(LLContext, F.Fn, "c_r.not_null");
  auto IsNullBB = LLVM::BasicBlock::create(LLContext, F.Fn, "c_r.is_null");
  auto EndBB = LLVM::BasicBlock::create(LLContext, F.Fn, "c_i.end");

  auto Ref = stackPop();
  auto OkBB = LLVM::BasicBlock::create(LLContext, F.Fn, "c_r.ref_not_null");
  auto IsRefNotNull =
      Builder.createLikely(Builder.createICmpNE(Ref, LLContext.getInt64(0)));
  Builder.createCondBr(IsRefNotNull, OkBB,
                       getTrapBB(ErrCode::Value::AccessNullFunc));
  Builder.positionAtEnd(OkBB);

  const auto &FuncType = Context.CompositeTypes[TypeIndex]->getFuncType();
  auto FTy = toLLVMType(Context.LLContext, Context.ModCtxPtrTy,
                        Context.ExecCtxPtrTy, FuncType);
  auto RTy = FTy.getReturnType();

  const size_t ArgSize = FuncType.getParamTypes().size();
  const size_t RetSize = FuncType.getReturnTypes().size();
  std::vector<LLVM::Value> ArgsVec(ArgSize + 2, nullptr);
  ArgsVec[0] = F.Fn.getFirstParam();
  ArgsVec[1] = F.Fn.getFirstParam().getNextParam();
  for (size_t I = 0; I < ArgSize; ++I) {
    const size_t J = ArgSize - I + 1;
    ArgsVec[J] = stackPop(FuncType.getParamTypes()[J - 2]);
  }

  LLVM::Value CallRets = nullptr;
  if (RetSize > 1) {
    CallRets = getTmpValues(ArgSize + RetSize);
    CallRets = Builder.createConstInBoundsGEP1_64(Context.Int8Ty, CallRets,
                                                  ArgSize * LLVM::kValSize);
    ArgsVec.push_back(CallRets);
  }

  std::vector<LLVM::Value> FPtrRetsVec;
  FPtrRetsVec.reserve(RetSize);
  {
    auto Refs = getRefArgs(ArgsVec, FuncType.getParamTypes());
    Refs.push_back(Ref);
    const auto Prev = pushShadowFrame(Refs);
    auto FPtr = createRefGetFuncSymbol(FTy, TypeIndex, Ref);
    popShadowFrame(Prev);
    Builder.createCondBr(
        Builder.createLikely(Builder.createNot(Builder.createIsNull(FPtr))),
        NotNullBB, IsNullBB);
    Builder.positionAtEnd(NotNullBB);

    auto Returned = Builder.createLoad(Context.ModCtxPtrTy, CalleeCtxSlot);
    std::vector<LLVM::Value> SlowArgsVec = ArgsVec;
    SlowArgsVec[0] = Builder.createSelect(Builder.createIsNull(Returned),
                                          F.Fn.getFirstParam(), Returned);
    const auto CallPrev = pushShadowFrame();
    auto FPtrRet =
        Builder.createCall(LLVM::FunctionCallee{FTy, FPtr}, SlowArgsVec);
    FPtrRet.setNoTailCall();
    popShadowFrame(CallPrev);
    if (RetSize == 0) {
      // nothing to do
    } else if (RetSize == 1) {
      FPtrRetsVec.push_back(FPtrRet);
    } else {
      for (auto Val : Builder.createArrayPtrLoad(
               toLLVMTypeVector(LLContext, FuncType.getReturnTypes()), CallRets,
               Context.Int8Ty, LLVM::kValSize)) {
        FPtrRetsVec.push_back(Val);
      }
    }
    if (CallRets) {
      endTmpValues();
    }
  }

  Builder.createBr(EndBB);
  Builder.positionAtEnd(IsNullBB);

  std::vector<LLVM::Value> RetsVec;
  {
    LLVM::Value Args = getTmpValues(ArgSize + RetSize);
    LLVM::Value Rets = Builder.createConstInBoundsGEP1_64(
        Context.Int8Ty, Args, ArgSize * LLVM::kValSize);
    Builder.createArrayPtrStore(Span<LLVM::Value>(ArgsVec.begin() + 2, ArgSize),
                                Args, Context.Int8Ty, LLVM::kValSize);

    const auto Prev = pushShadowFrame(std::array{Ref});
    createCallRef(TypeIndex, Ref, Args, Rets);
    popShadowFrame(Prev);

    if (RetSize == 0) {
      // nothing to do
    } else if (RetSize == 1) {
      RetsVec.push_back(Builder.createValuePtrLoad(RTy, Rets, Context.Int8Ty));
    } else {
      RetsVec = Builder.createArrayPtrLoad(
          toLLVMTypeVector(LLContext, FuncType.getReturnTypes()), Rets,
          Context.Int8Ty, LLVM::kValSize);
    }
    endTmpValues();
    Builder.createBr(EndBB);
    Builder.positionAtEnd(EndBB);
  }

  for (unsigned I = 0; I < RetSize; ++I) {
    auto PHIRet = Builder.createPHI(FPtrRetsVec[I].getType());
    PHIRet.addIncoming(FPtrRetsVec[I], NotNullBB);
    PHIRet.addIncoming(RetsVec[I], IsNullBB);
    stackPush(PHIRet, FuncType.getReturnTypes()[I]);
  }

  reloadAfterCall();
  checkPendingException();
}

void FunctionCompiler::compileReturnCallRefOp(
    const unsigned int TypeIndex) noexcept {
  auto NotNullBB = LLVM::BasicBlock::create(LLContext, F.Fn, "c_r.not_null");
  auto IsNullBB = LLVM::BasicBlock::create(LLContext, F.Fn, "c_r.is_null");

  auto Ref = stackPop();
  auto OkBB = LLVM::BasicBlock::create(LLContext, F.Fn, "c_r.ref_not_null");
  auto IsRefNotNull =
      Builder.createLikely(Builder.createICmpNE(Ref, LLContext.getInt64(0)));
  Builder.createCondBr(IsRefNotNull, OkBB,
                       getTrapBB(ErrCode::Value::AccessNullFunc));
  Builder.positionAtEnd(OkBB);

  const auto &FuncType = Context.CompositeTypes[TypeIndex]->getFuncType();
  auto FTy = toLLVMType(Context.LLContext, Context.ModCtxPtrTy,
                        Context.ExecCtxPtrTy, FuncType);
  auto RTy = FTy.getReturnType();

  const size_t ArgSize = FuncType.getParamTypes().size();
  const size_t RetSize = FuncType.getReturnTypes().size();
  std::vector<LLVM::Value> ArgsVec(ArgSize + 2, nullptr);
  ArgsVec[0] = F.Fn.getFirstParam();
  ArgsVec[1] = F.Fn.getFirstParam().getNextParam();
  for (size_t I = 0; I < ArgSize; ++I) {
    const size_t J = ArgSize - I + 1;
    ArgsVec[J] = stackPop(FuncType.getParamTypes()[J - 2]);
  }

  if (RetSize > 1) {
    ArgsVec.push_back(ReturnBuffer);
  }

  {
    auto Refs = getRefArgs(ArgsVec, FuncType.getParamTypes());
    Refs.push_back(Ref);
    const auto Prev = pushShadowSlots(Refs);
    auto FPtr = createRefGetFuncSymbol(FTy, TypeIndex, Ref);
    popShadowFrame(Prev);
    Builder.createCondBr(
        Builder.createLikely(Builder.createNot(Builder.createIsNull(FPtr))),
        NotNullBB, IsNullBB);
    Builder.positionAtEnd(NotNullBB);

    auto Returned = Builder.createLoad(Context.ModCtxPtrTy, CalleeCtxSlot);
    std::vector<LLVM::Value> SlowArgsVec = ArgsVec;
    SlowArgsVec[0] = Builder.createSelect(Builder.createIsNull(Returned),
                                          F.Fn.getFirstParam(), Returned);
    auto FPtrRet =
        Builder.createCall(LLVM::FunctionCallee(FTy, FPtr), SlowArgsVec);
    // Known limitation: a mismatched prototype rules musttail out and the tail
    // hint may be declined, so this tail call is not guaranteed constant-space.
    if (FPtrRet.getInstructionCalledFunctionType().unwrap() == F.Ty.unwrap()) {
      FPtrRet.setMustTailCall();
    } else {
      FPtrRet.setTailCall();
    }
    if (RetSize != 1) {
      Builder.createRetVoid();
    } else {
      Builder.createRet(FPtrRet);
    }
  }

  Builder.positionAtEnd(IsNullBB);

  {
    LLVM::Value Args = getTmpValues(ArgSize + (RetSize == 1 ? 1 : 0));
    LLVM::Value Rets = Builder.createConstInBoundsGEP1_64(
        Context.Int8Ty, Args, ArgSize * LLVM::kValSize);
    if (RetSize > 1) {
      Rets = ReturnBuffer;
    }
    Builder.createArrayPtrStore(Span<LLVM::Value>(ArgsVec.begin() + 2, ArgSize),
                                Args, Context.Int8Ty, LLVM::kValSize);

    const auto Prev = pushShadowSlots(std::array{Ref});
    createCallRef(TypeIndex, Ref, Args, Rets);
    popShadowFrame(Prev);

    if (RetSize == 1) {
      auto Ret = Builder.createValuePtrLoad(RTy, Rets, Context.Int8Ty);
      endTmpValues();
      Builder.createRet(Ret);
    } else {
      endTmpValues();
      Builder.createRetVoid();
    }
  }
}

void FunctionCompiler::enterBlock(
    LLVM::BasicBlock JumpBlock, LLVM::BasicBlock NextBlock,
    LLVM::BasicBlock ElseBlock, std::vector<LLVM::Value> Args,
    std::pair<std::vector<ValType>, std::vector<ValType>> Type,
    std::vector<Incoming> ReturnPHI) noexcept {
  assuming(Type.first.size() == Args.size());
  for (size_t I = 0; I < Args.size(); ++I) {
    stackPush(Args[I], Type.first[I]);
  }
  const auto Unreachable = isUnreachable();
  ControlStack.emplace_back(Stack.size() - Args.size(), Unreachable, JumpBlock,
                            NextBlock, ElseBlock, std::move(Args),
                            std::move(Type), std::move(ReturnPHI));
}

FunctionCompiler::Control FunctionCompiler::leaveBlock() noexcept {
  Control Entry = std::move(ControlStack.back());
  ControlStack.pop_back();

  auto NextBlock = Entry.NextBlock ? Entry.NextBlock : Entry.JumpBlock;
  if (!Entry.Unreachable) {
    const auto &ReturnType = Entry.Type.second;
    if (!ReturnType.empty()) {
      std::vector<LLVM::Value> Rets(ReturnType.size());
      for (size_t I = 0; I < Rets.size(); ++I) {
        const size_t J = Rets.size() - 1 - I;
        Rets[J] = stackPop(ReturnType[J]);
      }
      Entry.ReturnPHI.push_back({std::move(Rets), Builder.getInsertBlock()});
    }
    Builder.createBr(NextBlock);
  } else {
    Builder.createUnreachable();
  }
  Builder.positionAtEnd(NextBlock);
  Stack.erase(Stack.begin() + static_cast<int64_t>(Entry.StackSize),
              Stack.end());
  return Entry;
}

bool FunctionCompiler::hasCall(const AST::InstrBuf &Instrs,
                               AST::Instruction Loop) noexcept {
  if (NextCall < Loop) {
    NextCall = Loop;
  }
  while (NextCall != Instrs.end()) {
    const auto Code = NextCall.getOpCode();
    if (Code == OpCode::Call || Code == OpCode::Call_indirect ||
        Code == OpCode::Call_ref) {
      break;
    }
    ++NextCall;
  }
  return NextCall < Loop.getSeekTarget(static_cast<int32_t>(Loop.getJumpEnd()));
}

FunctionCompiler::StopValues FunctionCompiler::loadStop() noexcept {
  using Executor::StopState;
  if (!Interruptible) {
    return {};
  }
  const auto GetField =
      [this,
       State = Context.getStop(Builder, F.Fn.getFirstParam().getNextParam())](
          uint64_t Offset, LLVM::Type Ty) {
        return Builder.createBitCast(
            Builder.createInBoundsGEP1(Context.Int8Ty, State,
                                       LLContext.getInt64(Offset)),
            Ty.getPointerTo());
      };
  StopValues Stop;
  Stop.Flag = GetField(offsetof(StopState, Flag), Context.Int32Ty);
  Stop.Generation = Builder.createLoad(
      Context.Int64PtrTy,
      GetField(offsetof(StopState, Generation), Context.Int64PtrTy));
  Stop.Start = Builder.createLoad(
      Context.Int64Ty,
      GetField(offsetof(StopState, StartGeneration), Context.Int64Ty));
  return Stop;
}

void FunctionCompiler::checkStop(const StopValues &Stop) noexcept {
  if (!Interruptible) {
    return;
  }
  auto Flag = Builder.createLoad(Context.Int32Ty, Stop.Flag);
  Flag.setOrdering(LLVMAtomicOrderingMonotonic);
  Flag.setAlignment(4);
  auto Generation = Builder.createLoad(Context.Int64Ty, Stop.Generation);
  Generation.setOrdering(LLVMAtomicOrderingMonotonic);
  Generation.setAlignment(8);
  auto NotStopBB = LLVM::BasicBlock::create(LLContext, F.Fn, "NotStop");
  auto NotStop = Builder.createLikely(
      Builder.createAnd(Builder.createICmpEQ(Flag, LLContext.getInt32(0)),
                        Builder.createICmpEQ(Generation, Stop.Start)));
  Builder.createCondBr(NotStop, NotStopBB,
                       getTrapBB(ErrCode::Value::Interrupted));
  Builder.positionAtEnd(NotStopBB);
}

void FunctionCompiler::checkSafepoint(bool IsEntry) noexcept {
  auto Flag = Builder.createLoad(Context.Int32Ty, GCStopFlag);
  Flag.setOrdering(LLVMAtomicOrderingMonotonic);
  Flag.setAlignment(4);
  auto ParkBB = LLVM::BasicBlock::create(LLContext, F.Fn, "gcsp.park");
  auto ContBB = LLVM::BasicBlock::create(LLContext, F.Fn, "gcsp.cont");
  Builder.createCondBr(
      Builder.createLikely(Builder.createICmpEQ(Flag, LLContext.getInt32(0))),
      ContBB, ParkBB);
  Builder.positionAtEnd(ParkBB);
  LLVM::Value Prev;
  if (IsEntry) {
    std::vector<LLVM::Value> Params;
    auto Param = F.Fn.getFirstParam().getNextParam();
    for (size_t I = 0; I < ParamCount; ++I) {
      Param = Param.getNextParam();
      if (Local[I].Type.isRefType()) {
        Params.push_back(Param);
      }
    }
    Prev = pushShadowSlots(Params);
  } else {
    Prev = pushShadowFrame();
  }
  Builder
      .createCall(
          Context.getIntrinsic<Executable::Intrinsics::kGCSafepoint>(Builder),
          {})
      .addCallSiteAttribute(Context.Cold);
  popShadowFrame(Prev);
  Builder.createBr(ContBB);
  Builder.positionAtEnd(ContBB);
}

LLVM::Value FunctionCompiler::pushShadowFrame(Span<const LLVM::Value> Refs,
                                              size_t *RefsIndex) noexcept {
  const size_t Depth = getRefDepth();
  const size_t Kept = RefLocals.size() + Depth;
  if (Kept + Refs.size() == 0) {
    return nullptr;
  }
  if (!HasHomeSlots && (Kept > SpillBudget || Kept > kFrameSpillLimit)) {
    HasHomeSlots = true;
    addShadowSlots(RefLocals.size());
    for (size_t I = 0; I < RefLocals.size(); ++I) {
      for (auto User : Local[RefLocals[I]].Ptr.getUsers()) {
        if (User.isAStoreInst()) {
          LLVM::Builder At(LLContext);
          At.positionAfter(User);
          storeShadowSlot(At, I, User.getOperand(0));
        }
      }
    }
    RootSlots = ShadowSlots.size();
  }
  size_t Index = Kept;
  if (HasHomeSlots) {
    const auto End = Unrooted.lower_bound(Depth);
    for (auto It = Unrooted.begin(); It != End; ++It) {
      rootRef(RefStack[*It]);
    }
    Unrooted.erase(Unrooted.begin(), End);
    Index = RootSlots;
  } else {
    SpillBudget -= Kept;
    addShadowSlots(Kept);
    for (size_t I = 0; I < RefLocals.size(); ++I) {
      const auto &L = Local[RefLocals[I]];
      storeShadowSlot(Builder, I, Builder.createLoad(L.Ty, L.Ptr));
    }
    for (size_t I = 0; I < Depth; ++I) {
      storeShadowSlot(Builder, RefLocals.size() + I, RefStack[I]);
    }
  }
  addShadowSlots(Index + Refs.size());
  for (size_t I = 0; I < Refs.size(); ++I) {
    storeShadowSlot(Builder, Index + I, Refs[I]);
  }
  if (RefsIndex) {
    *RefsIndex = Index;
  }
  return publishShadowFrame(Index + Refs.size());
}

void FunctionCompiler::rootRef(LLVM::Value Value) noexcept {
  std::vector<LLVM::Value> Work{Value};
  while (!Work.empty()) {
    auto Ref = Work.back();
    Work.pop_back();
    if (Ref.isConstant()) {
      continue;
    }
    const auto It = RefRoots.find(Ref.unwrap());
    assuming(It != RefRoots.end());
    auto &Root = It->second;
    if (Root.IsRooted) {
      continue;
    }
    Root.IsRooted = true;
    if (Root.IsMerge) {
      for (unsigned int I = 0; I < Ref.countIncoming(); ++I) {
        Work.push_back(Ref.getIncomingValue(I));
      }
    } else {
      addShadowSlots(RootSlots + 1);
      LLVM::Builder PushBuilder(LLContext);
      PushBuilder.positionAfter(Root.Block, Root.Last);
      storeShadowSlot(PushBuilder, RootSlots++, Ref);
    }
  }
}

LLVM::Value
FunctionCompiler::pushShadowSlots(Span<const LLVM::Value> Refs) noexcept {
  if (Refs.empty()) {
    return nullptr;
  }
  addShadowSlots(Refs.size());
  for (size_t I = 0; I < Refs.size(); ++I) {
    storeShadowSlot(Builder, I, Refs[I]);
  }
  return publishShadowFrame(Refs.size());
}

void FunctionCompiler::addShadowSlots(size_t Count) noexcept {
  LLVM::Builder EntryBuilder(LLContext);
  EntryBuilder.positionBefore(TmpValues);
  if (!ShadowFrame) {
    ShadowHead = Context.getShadowHead(EntryBuilder, ExecCtx);
    ShadowFrame = EntryBuilder.createAlloca(Context.ShadowFrameTy);
    ShadowFrame.setAlignment(alignof(GC::ShadowFrame));
    ShadowArray = EntryBuilder.createAlloca(Context.RefTy);
    for (uint32_t I = 0; I < ShadowFields.size(); ++I) {
      ShadowFields[I] = EntryBuilder.createInBoundsGEP2(
          Context.ShadowFrameTy, ShadowFrame, LLContext.getInt64(0),
          LLContext.getInt32(I));
    }
  }
  while (ShadowSlots.size() < Count) {
    ShadowSlots.push_back(EntryBuilder.createInBoundsGEP1(
        Context.Int8Ty, ShadowArray,
        LLContext.getInt64(ShadowSlots.size() * sizeof(uint64_t))));
  }
}

void FunctionCompiler::resizeShadowArray() noexcept {
  if (!ShadowFrame) {
    return;
  }
  LLVM::Builder EntryBuilder(LLContext);
  EntryBuilder.positionBefore(ShadowArray);
  auto Array = EntryBuilder.createArrayAlloca(
      Context.RefTy, LLContext.getInt64(ShadowSlots.size()));
  Array.setAlignment(alignof(uint64_t));
  ShadowArray.replaceAllUsesWith(Array);
  ShadowArray.eraseFromParent();
  ShadowArray = Array;
  LLVM::Builder InitBuilder(LLContext);
  if (InitBlock) {
    InitBuilder.positionAfter(InitBlock, nullptr);
  } else {
    InitBuilder.positionBefore(TmpValues);
  }
  InitBuilder.createStore(Array, ShadowFields[2]);
  if (HasHomeSlots) {
    // A memset of a large array calls the C library, which an AOT file cannot
    // link.
    for (auto &Slot : ShadowSlots) {
      InitBuilder.createStore(LLContext.getInt64(0), Slot)
          .setAlignment(alignof(uint64_t));
    }
  }
}

void FunctionCompiler::storeShadowSlot(LLVM::Builder &At, size_t Index,
                                       LLVM::Value Ref) noexcept {
  At.createStore(Ref, ShadowSlots[Index]).setAlignment(alignof(uint64_t));
}

LLVM::Value FunctionCompiler::publishShadowFrame(size_t Count) noexcept {
  auto Prev = Builder.createLoad(Context.Int8PtrTy, ShadowHead);
  Builder.createStore(Prev, ShadowFields[0]);
  Builder.createStore(LLContext.getInt32(static_cast<uint32_t>(Count)),
                      ShadowFields[1]);
  storeShadowHead(Builder.createBitCast(ShadowFrame, Context.Int8PtrTy));
  return Prev;
}

void FunctionCompiler::popShadowFrame(LLVM::Value Prev) noexcept {
  if (Prev) {
    storeShadowHead(Prev);
  }
}

void FunctionCompiler::storeShadowHead(LLVM::Value Frame) noexcept {
  auto Store = Builder.createStore(Frame, ShadowHead);
  Store.setAlignment(alignof(void *));
  Store.setOrdering(LLVMAtomicOrderingRelease);
}

void FunctionCompiler::checkPendingException() noexcept {
  auto PendingTagInst = Builder.createLoad(
      Context.Int8PtrTy, Context.getPendingExnTagAddr(Builder, ExecCtx));
  auto NotPendingBB =
      LLVM::BasicBlock::create(LLContext, F.Fn, "no_pending_exn");
  auto NotPending = Builder.createLikely(Builder.createIsNull(PendingTagInst));
  Builder.createCondBr(NotPending, NotPendingBB, getEHDispatchTarget());
  Builder.positionAtEnd(NotPendingBB);
}

void FunctionCompiler::setUnreachable() noexcept {
  if (ControlStack.empty()) {
    IsUnreachable = true;
  } else {
    ControlStack.back().Unreachable = true;
  }
}

bool FunctionCompiler::isUnreachable() const noexcept {
  if (ControlStack.empty()) {
    return IsUnreachable;
  } else {
    return ControlStack.back().Unreachable;
  }
}

void FunctionCompiler::buildPHI(Span<const ValType> RetType,
                                Span<const Incoming> Incomings) noexcept {
  if (LLVM::isVoidReturn(RetType)) {
    return;
  }
  std::vector<LLVM::Value> Nodes;
  if (Incomings.size() == 0) {
    const auto &Types = toLLVMTypeVector(LLContext, RetType);
    Nodes.reserve(Types.size());
    for (LLVM::Type Type : Types) {
      Nodes.push_back(LLVM::Value::getUndef(Type));
    }
  } else if (Incomings.size() == 1) {
    Nodes = Incomings.front().Values;
  } else {
    const auto &Types = toLLVMTypeVector(LLContext, RetType);
    Nodes.reserve(Types.size());
    for (size_t I = 0; I < Types.size(); ++I) {
      auto PHIRet = Builder.createPHI(Types[I]);
      for (const auto &In : Incomings) {
        assuming(In.Values.size() == Types.size());
        PHIRet.addIncoming(In.Values[I], In.Block);
      }
      if (RetType[I].isRefType()) {
        RefRoots[PHIRet.unwrap()].IsMerge = true;
      }
      Nodes.push_back(PHIRet);
    }
  }
  for (size_t I = 0; I < Nodes.size(); ++I) {
    stackPush(Nodes[I], RetType[I]);
  }
}

void FunctionCompiler::setLableJumpPHI(unsigned int Index) noexcept {
  assuming(Index < ControlStack.size());
  auto &Entry = *(ControlStack.rbegin() + Index);
  if (Entry.NextBlock) { // is loop
    std::vector<LLVM::Value> Args(Entry.Type.first.size());
    for (size_t I = 0; I < Args.size(); ++I) {
      const size_t J = Args.size() - 1 - I;
      Args[J] = stackPop(Entry.Type.first[J]);
    }
    for (size_t I = 0; I < Args.size(); ++I) {
      Entry.Args[I].addIncoming(Args[I], Builder.getInsertBlock());
      stackPush(Args[I], Entry.Type.first[I]);
    }
  } else if (!Entry.Type.second.empty()) { // has return value
    std::vector<LLVM::Value> Rets(Entry.Type.second.size());
    for (size_t I = 0; I < Rets.size(); ++I) {
      const size_t J = Rets.size() - 1 - I;
      Rets[J] = stackPop(Entry.Type.second[J]);
    }
    for (size_t I = 0; I < Rets.size(); ++I) {
      stackPush(Rets[I], Entry.Type.second[I]);
    }
    Entry.ReturnPHI.push_back({std::move(Rets), Builder.getInsertBlock()});
  }
}

LLVM::BasicBlock FunctionCompiler::getLabel(unsigned int Index) const noexcept {
  return (ControlStack.rbegin() + Index)->JumpBlock;
}

LLVM::BasicBlock FunctionCompiler::getEHDispatchTarget() noexcept {
  for (auto It = ControlStack.rbegin(); It != ControlStack.rend(); ++It) {
    if (It->TryDispatchBB) {
      return It->TryDispatchBB;
    }
  }
  if (!UnwindBB) {
    UnwindBB = LLVM::BasicBlock::create(LLContext, F.Fn, "exn.unwind");
  }
  return UnwindBB;
}

void FunctionCompiler::storeLocal(uint32_t Index, LLVM::Value Value) noexcept {
  const auto &L = Local[Index];
  Builder.createStore(Value, L.Ptr);
  if (HasHomeSlots && L.Type.isRefType()) {
    const auto Slot = static_cast<size_t>(
        std::lower_bound(RefLocals.begin(), RefLocals.end(), Index) -
        RefLocals.begin());
    storeShadowSlot(Builder, Slot, Value);
  }
}

LLVM::Value FunctionCompiler::stackPop() noexcept {
  assuming(!ControlStack.empty() || !Stack.empty());
  assuming(ControlStack.empty() ||
           Stack.size() > ControlStack.back().StackSize);
  auto Value = Stack.back().Value;
  Stack.pop_back();
  return Value;
}

LLVM::Value
FunctionCompiler::stackPop([[maybe_unused]] const ValType &Type) noexcept {
  assert(Stack.back().Type.isRefType() == Type.isRefType());
  return stackPop();
}

size_t FunctionCompiler::getRefDepth() const noexcept {
  return Stack.empty() ? 0 : Stack.back().RefDepth;
}

void FunctionCompiler::stackPush(LLVM::Value Value,
                                 const ValType &Type) noexcept {
  size_t Depth = getRefDepth();
  // A constant is null or an i31, which need no root.
  if (Type.isRefType() && !Value.isConstant()) {
    RefStack.resize(Depth);
    RefStack.push_back(Value);
    auto [It, IsNew] = RefRoots.try_emplace(Value.unwrap());
    if (IsNew) {
      It->second.Block = Builder.getInsertBlock();
      It->second.Last = It->second.Block.getLastInstruction();
    }
    Unrooted.erase(Unrooted.lower_bound(Depth), Unrooted.end());
    if (!It->second.IsRooted) {
      Unrooted.insert(Depth);
    }
    ++Depth;
  }
  Stack.push_back({Value, Type, Depth});
}

void FunctionCompiler::stackPush(LLVM::Value Value) noexcept {
  const auto Ty = Value.getType();
  if (Ty.isVectorTy()) {
    stackPush(Value, TypeCode::V128);
  } else if (Ty.isFloatTy()) {
    stackPush(Value, TypeCode::F32);
  } else if (Ty.isDoubleTy()) {
    stackPush(Value, TypeCode::F64);
  } else {
    stackPush(Value,
              Ty.getIntegerBitWidth() == 64 ? TypeCode::I64 : TypeCode::I32);
  }
}

LLVM::Value FunctionCompiler::switchEndian(LLVM::Value Value) {
  if constexpr (Endian::native == Endian::big) {
    auto Type = Value.getType();
    if ((Type.isIntegerTy() && Type.getIntegerBitWidth() > 8) ||
        (Type.isVectorTy() && Type.getVectorSize() == 1)) {
      return Builder.createUnaryIntrinsic(LLVM::Core::Bswap, Value);
    }
    if (Type.isVectorTy()) {
      // Bswap operates on the total vector width, not the lane width.
      Value = Builder.createBitCast(
          Value, LLContext.getIntNTy(Type.getPrimitiveSizeInBits()));
      Value = Builder.createUnaryIntrinsic(LLVM::Core::Bswap, Value);
      return Builder.createBitCast(Value, Type);
    }
    if (Type.isFloatTy() || Type.isDoubleTy()) {
      LLVM::Type IntType = Type.isFloatTy() ? Context.Int32Ty : Context.Int64Ty;
      Value = Builder.createBitCast(Value, IntType);
      Value = Builder.createUnaryIntrinsic(LLVM::Core::Bswap, Value);
      return Builder.createBitCast(Value, Type);
    }
  }
  return Value;
}

} // namespace WasmEdge
