// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors
#pragma once

#include "compiler/context.h"

#include <cstdint>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace WasmEdge {

class FunctionCompiler {
  struct Control;

public:
  FunctionCompiler(LLVM::Compiler::CompileContext &Context,
                   LLVM::FunctionCallee F, Span<const ValType> ParamTypes,
                   Span<const ValType> Locals, bool Interruptible,
                   bool InstructionCounting, bool GasMeasuring, bool IsLazyJIT,
                   bool StackCheck) noexcept;

  LLVM::BasicBlock getTrapBB(ErrCode::Value Error) noexcept;

  Expect<void>
  compile(const AST::CodeSegment &Code,
          std::pair<std::vector<ValType>, std::vector<ValType>> Type) noexcept;

  Expect<void> compile(AST::InstrView Instrs) noexcept;
  Expect<void> compileAtomicOp(const AST::Instruction &Instr) noexcept;
  Expect<void> compileVectorOp(const AST::Instruction &Instr) noexcept;
  Expect<void> compileMemoryOp(const AST::Instruction &Instr) noexcept;
  Expect<void> compileNumericOp(const AST::Instruction &Instr) noexcept;
  Expect<void> compileRefOp(const AST::Instruction &Instr) noexcept;
  void compileSignedTrunc(LLVM::Type IntType) noexcept;
  void compileSignedTruncSat(LLVM::Type IntType) noexcept;
  void compileUnsignedTrunc(LLVM::Type IntType) noexcept;
  void compileUnsignedTruncSat(LLVM::Type IntType) noexcept;

  void compileAtomicCheckOffsetAlignment(LLVM::Value Offset,
                                         LLVM::Type IntType) noexcept;

  void compileMemoryFence() noexcept;
  void compileAtomicNotify(unsigned MemoryIndex,
                           uint64_t MemoryOffset) noexcept;
  void compileAtomicWait(unsigned MemoryIndex, uint64_t MemoryOffset,
                         LLVM::Type TargetType, uint32_t BitWidth) noexcept;
  void compileAtomicLoad(unsigned MemoryIndex, uint64_t MemoryOffset,
                         unsigned Alignment, LLVM::Type IntType,
                         LLVM::Type TargetType, bool Signed = false) noexcept;
  void compileAtomicStore(unsigned MemoryIndex, uint64_t MemoryOffset,
                          unsigned Alignment, LLVM::Type, LLVM::Type TargetType,
                          bool Signed = false) noexcept;

  void compileAtomicRMWOp(unsigned MemoryIndex, uint64_t MemoryOffset,
                          [[maybe_unused]] unsigned Alignment,
                          LLVMAtomicRMWBinOp BinOp, LLVM::Type IntType,
                          LLVM::Type TargetType, bool Signed = false) noexcept;
  void compileAtomicCompareExchange(unsigned MemoryIndex, uint64_t MemoryOffset,
                                    [[maybe_unused]] unsigned Alignment,
                                    LLVM::Type IntType, LLVM::Type TargetType,
                                    bool Signed = false) noexcept;

  void compileReturn() noexcept;

  void checkStackLimit() noexcept;

  void updateInstrCount() noexcept;

  void updateGas() noexcept;

  void updateGasAtTrap() noexcept;

private:
  void compileTryTableOp(const AST::Instruction &Instr) noexcept;

  void compileThrowOp(const uint32_t TagIndex) noexcept;

  void compileThrowRefOp() noexcept;

  void compileCallOp(const unsigned int FuncIndex) noexcept;

  void compileIndirectCallOp(const uint32_t TableIndex,
                             const uint32_t FuncTypeIndex) noexcept;

  void compileReturnCallOp(const unsigned int FuncIndex) noexcept;

  void compileReturnIndirectCallOp(const uint32_t TableIndex,
                                   const uint32_t FuncTypeIndex) noexcept;

  void compileCallRefOp(const unsigned int TypeIndex) noexcept;

  void compileReturnCallRefOp(const unsigned int TypeIndex) noexcept;

  void boundsCheckMemory64(unsigned MemoryIndex, LLVM::Value Addr,
                           uint64_t Offset, uint64_t AccessSize) noexcept;
  void compileLoadOp(unsigned MemoryIndex, uint64_t Offset, unsigned Alignment,
                     LLVM::Type LoadTy) noexcept;
  void compileLoadOp(unsigned MemoryIndex, uint64_t Offset, unsigned Alignment,
                     LLVM::Type LoadTy, LLVM::Type ExtendTy,
                     bool Signed) noexcept;
  void compileVectorLoadOp(unsigned MemoryIndex, uint64_t Offset,
                           unsigned Alignment, LLVM::Type LoadTy) noexcept;
  void compileVectorLoadOp(unsigned MemoryIndex, uint64_t Offset,
                           unsigned Alignment, LLVM::Type LoadTy,
                           LLVM::Type ExtendTy, bool Signed) noexcept;
  void compileSplatLoadOp(unsigned MemoryIndex, uint64_t Offset,
                          unsigned Alignment, LLVM::Type LoadTy,
                          LLVM::Type VectorTy) noexcept;
  void compileLoadLaneOp(unsigned MemoryIndex, uint64_t Offset,
                         unsigned Alignment, unsigned Index, LLVM::Type LoadTy,
                         LLVM::Type VectorTy) noexcept;
  void compileStoreOp(uint32_t MemoryIndex, uint64_t Offset, uint32_t Alignment,
                      LLVM::Type LoadTy, bool Trunc = false,
                      bool BitCast = false) noexcept;
  void compileStoreLaneOp(uint32_t MemoryIndex, uint64_t Offset,
                          uint32_t Alignment, uint8_t Index, LLVM::Type LoadTy,
                          LLVM::Type VectorTy) noexcept;
  void compileSplatOp(LLVM::Type VectorTy) noexcept;
  void compileExtractLaneOp(LLVM::Type VectorTy, unsigned Index) noexcept;
  void compileExtractLaneOp(LLVM::Type VectorTy, unsigned Index,
                            LLVM::Type ExtendTy, bool Signed) noexcept;
  void compileReplaceLaneOp(LLVM::Type VectorTy, unsigned Index) noexcept;
  void compileVectorCompareOp(LLVM::Type VectorTy,
                              LLVMIntPredicate Predicate) noexcept;
  void compileVectorCompareOp(LLVM::Type VectorTy, LLVMRealPredicate Predicate,
                              LLVM::Type ResultTy) noexcept;
  template <typename Func>
  void compileVectorOp(LLVM::Type VectorTy, Func &&Op) noexcept {
    auto V = Builder.createBitCast(Stack.back(), VectorTy);
    Stack.back() = Builder.createBitCast(Op(V), Context.Int64x2Ty);
  }
  void compileVectorAbs(LLVM::Type VectorTy) noexcept;
  void compileVectorNeg(LLVM::Type VectorTy) noexcept;
  void compileVectorPopcnt() noexcept;
  template <typename Func>
  void compileVectorReduceIOp(LLVM::Type VectorTy, Func &&Op) noexcept {
    auto V = Builder.createBitCast(Stack.back(), VectorTy);
    Stack.back() = Builder.createZExt(Op(V), Context.Int32Ty);
  }
  void compileVectorAnyTrue() noexcept;
  void compileVectorAllTrue(LLVM::Type VectorTy) noexcept;
  void compileVectorBitMask(LLVM::Type VectorTy) noexcept;
  template <typename Func>
  void compileVectorShiftOp(LLVM::Type VectorTy, Func &&Op) noexcept {
    const bool Trunc = VectorTy.getElementType().getIntegerBitWidth() < 32;
    const uint32_t Mask = VectorTy.getElementType().getIntegerBitWidth() - 1;
    auto N = Builder.createAnd(stackPop(), LLContext.getInt32(Mask));
    auto RHS = Builder.createVectorSplat(
        VectorTy.getVectorSize(),
        Trunc ? Builder.createTrunc(N, VectorTy.getElementType())
              : Builder.createZExtOrTrunc(N, VectorTy.getElementType()));
    auto LHS = Builder.createBitCast(stackPop(), VectorTy);
    stackPush(Builder.createBitCast(Op(LHS, RHS), Context.Int64x2Ty));
  }
  void compileVectorShl(LLVM::Type VectorTy) noexcept;
  void compileVectorLShr(LLVM::Type VectorTy) noexcept;
  void compileVectorAShr(LLVM::Type VectorTy) noexcept;
  template <typename Func>
  void compileVectorVectorOp(LLVM::Type VectorTy, Func &&Op) noexcept {
    auto RHS = Builder.createBitCast(stackPop(), VectorTy);
    auto LHS = Builder.createBitCast(stackPop(), VectorTy);
    stackPush(Builder.createBitCast(Op(LHS, RHS), Context.Int64x2Ty));
  }
  void compileVectorVectorAdd(LLVM::Type VectorTy) noexcept;
  void compileVectorVectorAddSat(LLVM::Type VectorTy, bool Signed) noexcept;
  void compileVectorVectorSub(LLVM::Type VectorTy) noexcept;
  void compileVectorVectorSubSat(LLVM::Type VectorTy, bool Signed) noexcept;
  void compileVectorVectorMul(LLVM::Type VectorTy) noexcept;
  void compileVectorSwizzle() noexcept;

  void compileVectorVectorQ15MulSat() noexcept;
  void compileVectorVectorSMin(LLVM::Type VectorTy) noexcept;
  void compileVectorVectorUMin(LLVM::Type VectorTy) noexcept;
  void compileVectorVectorSMax(LLVM::Type VectorTy) noexcept;
  void compileVectorVectorUMax(LLVM::Type VectorTy) noexcept;
  void compileVectorVectorUAvgr(LLVM::Type VectorTy) noexcept;
  void compileVectorNarrow(LLVM::Type FromTy, bool Signed) noexcept;
  void compileVectorExtend(LLVM::Type FromTy, bool Signed, bool Low) noexcept;
  void compileVectorExtMul(LLVM::Type FromTy, bool Signed, bool Low) noexcept;
  void compileVectorExtAddPairwise(LLVM::Type VectorTy, bool Signed) noexcept;
  void compileVectorFAbs(LLVM::Type VectorTy) noexcept;
  void compileVectorFNeg(LLVM::Type VectorTy) noexcept;
  void compileVectorFSqrt(LLVM::Type VectorTy) noexcept;
  void compileVectorFCeil(LLVM::Type VectorTy) noexcept;
  void compileVectorFFloor(LLVM::Type VectorTy) noexcept;
  void compileVectorFTrunc(LLVM::Type VectorTy) noexcept;
  void compileVectorFNearest(LLVM::Type VectorTy) noexcept;
  void compileVectorVectorFAdd(LLVM::Type VectorTy) noexcept;
  void compileVectorVectorFSub(LLVM::Type VectorTy) noexcept;
  void compileVectorVectorFMul(LLVM::Type VectorTy) noexcept;
  void compileVectorVectorFDiv(LLVM::Type VectorTy) noexcept;
  void compileVectorVectorFMin(LLVM::Type VectorTy) noexcept;
  void compileVectorVectorFMax(LLVM::Type VectorTy) noexcept;
  LLVM::Value compileVectorQuietBit(LLVM::Value Vector) noexcept;
  void compileVectorVectorFPMin(LLVM::Type VectorTy) noexcept;
  void compileVectorVectorFPMax(LLVM::Type VectorTy) noexcept;
  void compileVectorTruncSatS32(LLVM::Type VectorTy, bool PadZero) noexcept;
  void compileVectorTruncSatU32(LLVM::Type VectorTy, bool PadZero) noexcept;
  void compileVectorConvertS(LLVM::Type VectorTy, LLVM::Type FPVectorTy,
                             bool Low) noexcept;
  void compileVectorConvertU(LLVM::Type VectorTy, LLVM::Type FPVectorTy,
                             bool Low) noexcept;
  void compileVectorDemote() noexcept;
  void compileVectorPromote() noexcept;

  void compileVectorVectorMAdd(LLVM::Type VectorTy) noexcept;

  void compileVectorVectorNMAdd(LLVM::Type VectorTy) noexcept;

  void compileVectorRelaxedIntegerDotProduct() noexcept;

  void compileVectorRelaxedIntegerDotProductAdd() noexcept;

  void
  enterBlock(LLVM::BasicBlock JumpBlock, LLVM::BasicBlock NextBlock,
             LLVM::BasicBlock ElseBlock, std::vector<LLVM::Value> Args,
             std::pair<std::vector<ValType>, std::vector<ValType>> Type,
             std::vector<std::tuple<std::vector<LLVM::Value>, LLVM::BasicBlock>>
                 ReturnPHI = {}) noexcept;

  Control leaveBlock() noexcept;

  void checkStop() noexcept;

  void checkPendingException() noexcept;

  // GC cooperative safepoint poll. Emitted at every function entry and loop
  // header: inline load of the controller stop flag (from the ExecCtx), and on
  // a set flag a call to the kGCSafepoint intrinsic which parks this mutator so
  // a concurrent collection's stop-the-world does not hang on a compute-only
  // compiled loop or a loop-free deep recursion.
  void checkGCSafepoint() noexcept;

  // Read the 128-bit (type, pointer) reference slot at SlotPtr through the
  // kCoherentRefLoad intrinsic, so a concurrent coherent store can never hand
  // back a torn pair. Returns the loaded Int64x2 value.
  LLVM::Value emitCoherentRefLoad(LLVM::Value SlotPtr) noexcept;

  // Write Val to the 128-bit reference slot at SlotPtr through the
  // kCoherentRefStore intrinsic, which shades the overwritten and new
  // references (SATB) and publishes the new (type, pointer) pair atomically.
  void emitCoherentRefStore(LLVM::Value SlotPtr, LLVM::Value Val) noexcept;

  void setUnreachable() noexcept;

  bool isUnreachable() const noexcept;

  void
  buildPHI(Span<const ValType> RetType,
           Span<const std::tuple<std::vector<LLVM::Value>, LLVM::BasicBlock>>
               Incomings) noexcept;

  void setLableJumpPHI(unsigned int Index) noexcept;

  LLVM::BasicBlock getLabel(unsigned int Index) const noexcept;

  LLVM::BasicBlock getEHDispatchTarget() noexcept;

  LLVM::Value getTmpValues(size_t Num) noexcept;
  void endTmpValues() noexcept;

  void stackPush(LLVM::Value Value) noexcept { Stack.push_back(Value); }
  LLVM::Value stackPop() noexcept;

  // GC shadow-root spill. Around every site that can take this thread out of
  // the Running state (a call that may reach a host function, table.grow's
  // exclusive-op park, atomic.wait's block), spill every live ref local and
  // every ref-typed operand-stack entry into the prologue-reserved shadow
  // slots and publish a ShadowFrame on the thread's shadow-head chain, so a
  // remote collector scanning this NativeRunning/Blocked thread finds them (a
  // parked-at-safepoint thread scans its own native stack conservatively; a
  // remote scan cannot, so the spill is the only root for register-held refs).
  // pushShadowFrame returns the previous head (to restore); popShadowFrame
  // restores it. Both are no-ops when nothing is live to spill at the site.
  LLVM::Value pushShadowFrame() noexcept;
  void popShadowFrame(LLVM::Value Prev) noexcept;

  LLVM::Value switchEndian(LLVM::Value Value);

  LLVM::Compiler::CompileContext &Context;
  LLVM::Context LLContext;
  std::vector<std::pair<LLVM::Type, LLVM::Value>> Local;
  std::vector<LLVM::Value> Stack;
  LLVM::Value LocalInstrCount = nullptr;
  LLVM::Value LocalGas = nullptr;
  // Entry-block slot reused by every call that resolves its callee at runtime.
  // Only entry-block allocas become static frame slots; one inside a loop body
  // grows the native stack on every iteration.
  LLVM::Value CalleeCtxSlot = nullptr;
  // Entry-block buffer for the temporary values passed to or from the runtime.
  LLVM::Value TmpValues = nullptr;
  size_t TmpValuesSize = 0;
  uint64_t TmpValuesUsed = 0;
  // GC shadow-root spill state. Indices into Local of ref-typed locals;
  // prologue-reserved slot array + frame node. The slot array is an
  // entry-block array alloca whose constant element count is patched to
  // MaxShadowSlots once the body is compiled (the operand-stack depth at each
  // spill site is only known then). The thread always runs compiled code under
  // a registered StackManager, so ExecCtx.ShadowHead is non-null (no runtime
  // guard needed).
  std::vector<uint32_t> RefLocalIndices;
  LLVM::Value ShadowSlotsAlloca = nullptr;
  LLVM::Value ShadowFrameAlloca = nullptr;
  uint32_t MaxShadowSlots = 0;
  // One scratch cell for the by-pointer 128-bit argument/result of the coherent
  // ref intrinsics. Reserved in the prologue and reused: an alloca emitted at
  // the access site would sit inside any enclosing loop body and grow the
  // native stack on every iteration until it hits the guard page. Unused in
  // functions with no coherent access -- the optimizer drops it.
  LLVM::Value CoherentSlotAlloca = nullptr;
  std::unordered_map<ErrCode::Value, LLVM::BasicBlock> TrapBB;
  bool IsUnreachable = false;
  bool Interruptible = false;
  struct Control {
    size_t StackSize;
    bool Unreachable;
    LLVM::BasicBlock JumpBlock;
    LLVM::BasicBlock NextBlock;
    LLVM::BasicBlock ElseBlock;
    LLVM::BasicBlock TryDispatchBB;
    std::vector<LLVM::Value> Args;
    std::pair<std::vector<ValType>, std::vector<ValType>> Type;
    std::vector<std::tuple<std::vector<LLVM::Value>, LLVM::BasicBlock>>
        ReturnPHI;
    Control(size_t S, bool U, LLVM::BasicBlock J, LLVM::BasicBlock N,
            LLVM::BasicBlock E, std::vector<LLVM::Value> A,
            std::pair<std::vector<ValType>, std::vector<ValType>> T,
            std::vector<std::tuple<std::vector<LLVM::Value>, LLVM::BasicBlock>>
                R) noexcept
        : StackSize(S), Unreachable(U), JumpBlock(J), NextBlock(N),
          ElseBlock(E), TryDispatchBB(), Args(std::move(A)), Type(std::move(T)),
          ReturnPHI(std::move(R)) {}
    Control(const Control &) = default;
    Control(Control &&) = default;
    Control &operator=(const Control &) = default;
    Control &operator=(Control &&) = default;
  };
  bool IsLazyJIT;
  std::vector<Control> ControlStack;
  LLVM::FunctionCallee F;
  LLVM::Value ModCtx;
  LLVM::Value ExecCtx;
  LLVM::BasicBlock UnwindBB;
  LLVM::Builder Builder;
};

} // namespace WasmEdge
