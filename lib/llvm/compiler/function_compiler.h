// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors
#pragma once

#include "compiler/context.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <set>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace WasmEdge {

class FunctionCompiler {
  struct Control;

public:
  struct DebugInputs {
    uint32_t FuncIndex = 0;
    uint32_t DefinedIndex = 0;
    bool ExtendLiveness = false;
    bool LocalsInMemory = false;
  };

  FunctionCompiler(LLVM::Compiler::CompileContext &Context,
                   LLVM::FunctionCallee F, Span<const ValType> Params,
                   Span<const ValType> Locals, size_t ReturnArity,
                   bool Interruptible, bool InstructionCounting,
                   bool GasMeasuring, bool IsLazyJIT, bool StackCheck,
                   const DebugInputs &Debug) noexcept;

  LLVM::BasicBlock getTrapBB(ErrCode::Value Error) noexcept;

  Expect<void>
  compile(const AST::CodeSegment &Code,
          std::pair<std::vector<ValType>, std::vector<ValType>> Type) noexcept;

  Expect<void> compile(const AST::InstrBuf &Instrs) noexcept;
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
  /// Must come before the stack check, so nothing writes the frame earlier.
  void allocateDebugFrame() noexcept;
  void bindDebugFrame(bool LocalsInMemory) noexcept;
  void storeMemoryBase() noexcept;
  /// For raw debugger global lookup. The helpers read the frame slot.
  void publishMemoryBase(LLVM::Value Base) noexcept;
  void reloadMemoryBase() noexcept;
  void reloadAfterCall() noexcept;
  bool isBindable(const LLVM::DebugInfo::AddressSlot &Slot) const noexcept;
  void refreshAddressSlots(bool MemoryMoved) noexcept;
  /// Reloads all imported globals, because two can name one instance.
  void refreshImportedGlobalSlots(uint32_t Written, LLVM::Value Value) noexcept;
  /// Value is the local or global of slot I, if just written.
  void updateAddressSlot(size_t I, LLVM::Value Value = {}) noexcept;
  void updateAddressSlots(LLVM::DebugInfo::AddressSlot::Kind K, uint32_t Index,
                          LLVM::Value Value) noexcept;
  void localWritten(uint32_t Index, LLVM::Value Value) noexcept;

  void compileTryTableOp(const AST::Instruction &Instr) noexcept;

  void compileThrowOp(const uint32_t TagIndex) noexcept;

  void compileThrowRefOp() noexcept;

  /// The function that calls the function `FuncIndex` through the runtime.
  /// A lazy call that finds no code calls it.
  LLVM::Value getLazyFallback(uint32_t FuncIndex) noexcept;
  void compileCallOp(const unsigned int FuncIndex) noexcept;

  /// Decode a function reference. Returns the address of the function
  /// instance, or branches to SlowBB if the reference does not name a live
  /// function of its generation.
  LLVM::Value compileFuncSlotDecode(LLVM::Value Ref,
                                    LLVM::BasicBlock SlowBB) noexcept;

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
    auto V = Builder.createBitCast(stackPop(), VectorTy);
    stackPush(Builder.createBitCast(Op(V), Context.Int64x2Ty));
  }
  void compileVectorAbs(LLVM::Type VectorTy) noexcept;
  void compileVectorNeg(LLVM::Type VectorTy) noexcept;
  void compileVectorPopcnt() noexcept;
  template <typename Func>
  void compileVectorReduceIOp(LLVM::Type VectorTy, Func &&Op) noexcept {
    auto V = Builder.createBitCast(stackPop(), VectorTy);
    stackPush(Builder.createZExt(Op(V), Context.Int32Ty));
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

  /// Values that an edge carries to the end of a block.
  struct Incoming {
    std::vector<LLVM::Value> Values;
    LLVM::BasicBlock Block;
  };
  void enterBlock(LLVM::BasicBlock JumpBlock, LLVM::BasicBlock NextBlock,
                  LLVM::BasicBlock ElseBlock, std::vector<LLVM::Value> Args,
                  std::pair<std::vector<ValType>, std::vector<ValType>> Type,
                  std::vector<Incoming> ReturnPHI = {}) noexcept;

  Control leaveBlock() noexcept;

  /// Whether a call is in the body of `Loop`, an instruction of `Instrs`. The
  /// caller asks for the loops of the function in their order.
  bool hasCall(const AST::InstrBuf &Instrs, AST::Instruction Loop) noexcept;

  /// What a stop check needs of the stop state of the running invocation. The
  /// values are valid until the next call.
  struct StopValues {
    /// Addresses of the flag and of the generation of the producer.
    LLVM::Value Flag, Generation;
    /// Generation at the start of the invocation.
    LLVM::Value Start;
  };
  StopValues loadStop() noexcept;
  /// Trap if the invocation is stopped. Emits nothing for code that is not
  /// interruptible.
  void checkStop(const StopValues &Stop) noexcept;

  /// Poll for a collection. At the entry of the function, the parameters are
  /// its only references.
  void checkSafepoint(bool IsEntry) noexcept;

  /// Put a shadow frame around a call that can reach a safepoint or a
  /// `NativeScope`. The frame holds `Refs`, the reference locals, and the
  /// references on the operand stack, so the caller first pops the operands
  /// that the call consumes. Returns the value for `popShadowFrame`. Emits
  /// nothing if there is no such reference.
  ///
  /// The frame stores each reference again, so LLVM can keep the references in
  /// registers between the calls. After the spill budget of the function, or
  /// from the first frame with more references than one frame stores again,
  /// each write of a local also writes its slot, and the frame stores only
  /// `Refs`, after the slots of the roots. An operand then has a root of its
  /// own (see `RefRoot`), and each frame holds the slots of all roots that
  /// exist at its place in the code. So the size of the code stays linear in
  /// the number of the references and the calls. If `RefsIndex` is not null,
  /// it gets the index of the slot of the first entry of `Refs`. A root of a
  /// later push can take the slots of `Refs`, so code that reads them after
  /// the frame reads all of them before it pushes a value.
  LLVM::Value pushShadowFrame(Span<const LLVM::Value> Refs = {},
                              size_t *RefsIndex = nullptr) noexcept;
  /// Give each operand that `Value` needs a slot, after the spill budget.
  void rootRef(LLVM::Value Value) noexcept;
  /// As `pushShadowFrame`, but the frame holds only `Refs`. This is for a call
  /// after which the function does not go on, or for the parameters at the
  /// entry. The reference parameters come first in both kinds of frames.
  LLVM::Value pushShadowSlots(Span<const LLVM::Value> Refs) noexcept;
  /// Make sure that there are `Count` slots. Each address is a byte offset,
  /// which is the form that InstCombine keeps. Each rewrite of an address
  /// makes InstCombine visit the array again, and a visit walks all addresses.
  void addShadowSlots(size_t Count) noexcept;
  /// Give the array of the slots its final size, and set up the frame.
  void resizeShadowArray() noexcept;
  void storeShadowSlot(LLVM::Builder &At, size_t Index,
                       LLVM::Value Ref) noexcept;
  /// Put the frame with the first `Count` slots on the list. Returns the value
  /// for `popShadowFrame`. The entry of the function stores the address of the
  /// slots in the frame once, so that it does not live on in a register.
  LLVM::Value publishShadowFrame(size_t Count) noexcept;
  void storeShadowHead(LLVM::Value Frame) noexcept;
  /// Take the frame off the list. It comes before each jump out of the
  /// function and before the check for a pending exception.
  void popShadowFrame(LLVM::Value Prev) noexcept;

  void checkPendingException() noexcept;

  void setUnreachable() noexcept;

  bool isUnreachable() const noexcept;

  void buildPHI(Span<const ValType> RetType,
                Span<const Incoming> Incomings) noexcept;

  void setLableJumpPHI(unsigned int Index) noexcept;

  LLVM::BasicBlock getLabel(unsigned int Index) const noexcept;

  LLVM::BasicBlock getEHDispatchTarget() noexcept;

  LLVM::Value getTmpValues(size_t Num) noexcept;
  void endTmpValues() noexcept;

  /// Native symbol of the function in `Ref` if its type matches `TypeIndex`,
  /// else null. The callee context goes to `CalleeCtxSlot`.
  LLVM::Value createRefGetFuncSymbol(LLVM::Type FTy, uint32_t TypeIndex,
                                     LLVM::Value Ref) noexcept;
  /// Call the function in `Ref` through the runtime with the arguments in
  /// `Args` and the results to `Rets`.
  void createCallRef(uint32_t TypeIndex, LLVM::Value Ref, LLVM::Value Args,
                     LLVM::Value Rets) noexcept;

  /// Push a number.
  void stackPush(LLVM::Value Value) noexcept;
  void stackPush(LLVM::Value Value, const ValType &Type) noexcept;
  /// Set the local `Index`. After the spill budget, a reference also goes to
  /// the slot of the local.
  void storeLocal(uint32_t Index, LLVM::Value Value) noexcept;
  LLVM::Value stackPop() noexcept;
  /// Pop an operand where the validation found the type `Type`.
  LLVM::Value stackPop(const ValType &Type) noexcept;

  LLVM::Value switchEndian(LLVM::Value Value);

  LLVM::Compiler::CompileContext &Context;
  LLVM::Context LLContext;
  size_t ReturnArity;
  LLVM::Value ReturnBuffer = nullptr;
  struct Variable {
    ValType Type;
    LLVM::Type Ty;
    /// Entry-block slot.
    LLVM::Value Ptr;
  };
  /// The parameters and then the other locals.
  std::vector<Variable> Local;
  /// The type tells a reference from an `i64`, which have the same LLVM type.
  struct Operand {
    LLVM::Value Value;
    ValType Type;
    /// Number of the operands in `RefStack` up to and with this one.
    size_t RefDepth;
  };
  std::vector<Operand> Stack;
  /// The values of the operands that can refer to an object, by their place
  /// on the stack. An entry from `getRefDepth()` on is the last operand that
  /// was in its place.
  std::vector<LLVM::Value> RefStack;
  /// How a frame after the spill budget holds a value of `RefStack`. The value
  /// has a slot of its own, which the function zeroes at its entry. No other
  /// root gets the slot, and the place of the first push writes it. Before
  /// that, and on a path that does not run the place, the slot can hold a
  /// stale value: the `Refs` of an earlier frame. Under the candidate rule of
  /// S1 this is a false root, which is safe because nothing moves. This place
  /// dominates each later push of the value. The value does not live on over a
  /// jump back to a loop that holds the place: a loop gets its values by a PHI,
  /// which is a new value. So from the place to a frame with the value on the
  /// stack, only code after the place in the text runs. A frame on that path
  /// has the value on the stack, or the value is set aside and the path does
  /// not go through the frame. A frame gives each operand on the stack its
  /// root before it places its `Refs`. So no `Refs` go to the slot on that
  /// path, and the slot holds the value at each frame that has the value on the
  /// stack.
  /// A dead value can stay in its slot until the function returns.
  struct RefRoot {
    /// The place of the first push: the block, and its last instruction then,
    /// or null.
    LLVM::BasicBlock Block;
    LLVM::Value Last;
    /// A PHI at the end of a block has no slot, but its value on each edge has
    /// a root, which also holds the PHI.
    bool IsMerge = false;
    /// The value has its slot, or the values of its edges have their roots.
    bool IsRooted = false;
  };
  std::unordered_map<LLVMValueRef, RefRoot> RefRoots;
  /// Indices in `RefStack` of the operands without a root.
  std::set<size_t> Unrooted;
  /// Number of the slots of the reference locals, of the frames before the
  /// budget, and of the roots. The `Refs` of a frame come after them.
  size_t RootSlots = 0;
  size_t getRefDepth() const noexcept;
  /// Indices in `Local` of the references. Their slots come first.
  std::vector<size_t> RefLocals;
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
  struct DebugFrameSlots {
    /// Host address of memory 0.
    LLVM::Value Memory;
    std::vector<LLVM::Value> Addresses;
    /// Slots of wasm globals, which a call can change.
    std::vector<size_t> GlobalAddresses;
  };
  std::unique_ptr<DebugFrameSlots> DebugFrame;
  /// Entry-block slots of the shadow frame, or null if the function has none.
  /// The function has at most one frame on the list at a time. The entry block
  /// computes each address once. With a copy in each block that has a frame,
  /// the time of GVN grows with the square of their number.
  LLVM::Value ShadowFrame = nullptr;
  LLVM::Value ShadowArray = nullptr;
  LLVM::Value ShadowHead = nullptr;
  std::array<LLVM::Value, 3> ShadowFields;
  std::vector<LLVM::Value> ShadowSlots;
  /// Number of references that frames can still store again.
  size_t SpillBudget = 0;
  /// The budget is used up. Each store to a reference local also writes its
  /// slot, and the switch added such a store after each store before it.
  bool HasHomeSlots = false;
  /// The block after the stack check, or null if the function has no check.
  /// The frame is set up at its start, or else before `TmpValues`.
  LLVM::BasicBlock InitBlock;
  std::unordered_map<ErrCode::Value, LLVM::BasicBlock> TrapBB;
  bool IsUnreachable = false;
  bool Interruptible = false;
  /// The first call after the last loop that `hasCall` saw.
  AST::Instruction NextCall;
  struct Control {
    size_t StackSize;
    bool Unreachable;
    LLVM::BasicBlock JumpBlock;
    LLVM::BasicBlock NextBlock;
    LLVM::BasicBlock ElseBlock;
    LLVM::BasicBlock TryDispatchBB;
    std::vector<LLVM::Value> Args;
    std::pair<std::vector<ValType>, std::vector<ValType>> Type;
    std::vector<Incoming> ReturnPHI;
    Control(size_t S, bool U, LLVM::BasicBlock J, LLVM::BasicBlock N,
            LLVM::BasicBlock E, std::vector<LLVM::Value> A,
            std::pair<std::vector<ValType>, std::vector<ValType>> T,
            std::vector<Incoming> R) noexcept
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
  size_t ParamCount = 0;
  LLVM::FunctionCallee F;
  LLVM::Value ModCtx;
  LLVM::Value ExecCtx;
  LLVM::Value GCStopFlag;
  LLVM::BasicBlock UnwindBB;
  LLVM::Builder Builder;
  std::unique_ptr<LLVM::DebugInfo::FunctionDebugInfo> DI;
};

} // namespace WasmEdge
