// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/runtime/stackmgr.h - Stack Manager definition ------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the definition of Stack Manager.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "ast/instruction.h"
#include "common/types.h"
#include "gc/controller.h"
#include "runtime/instance/module.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

// The SIMD element types stored on the value stack and popped through tuples.
#define WASMEDGE_FOR_EACH_SIMD_TYPE(X)                                         \
  X(int64x2_t)                                                                 \
  X(uint64x2_t)                                                                \
  X(int32x4_t)                                                                 \
  X(uint32x4_t)                                                                \
  X(int16x8_t)                                                                 \
  X(uint16x8_t) X(int8x16_t) X(uint8x16_t) X(doublex2_t) X(floatx4_t)

// clang-cl gives alignof(std::tuple<uint64x2_t>) 8 not 16, faulting aligned
// SIMD loads on a tuple slot. Over-align MS-STL's per-element _Tuple_val<T> to
// restore 16-byte alignment so StackManager can use plain std::tuple. clang-cl
// only (native Clang aligns; MSVC uses std::array).
// Ref: https://github.com/llvm/llvm-project/issues/134694
#if defined(_MSC_VER) && defined(__clang__)
namespace std {
#define WASMEDGE_X(T)                                                          \
  template <> struct alignas(WasmEdge::T) _Tuple_val<WasmEdge::T> {            \
    constexpr _Tuple_val() : _Val() {}                                         \
    template <typename OtherT>                                                 \
    constexpr _Tuple_val(OtherT &&Arg) : _Val(std::forward<OtherT>(Arg)) {}    \
    WasmEdge::T _Val;                                                          \
  };
WASMEDGE_FOR_EACH_SIMD_TYPE(WASMEDGE_X)
#undef WASMEDGE_X
} // namespace std
#endif

// Outside the clang-cl guard above so any future alignment regression fails
// here at compile time, not at runtime.
#define WASMEDGE_X(T)                                                          \
  static_assert(alignof(std::tuple<WasmEdge::T>) == alignof(WasmEdge::T),      \
                "tuple<" #T "> alignment mismatch");
WASMEDGE_FOR_EACH_SIMD_TYPE(WASMEDGE_X)
#undef WASMEDGE_X
#undef WASMEDGE_FOR_EACH_SIMD_TYPE

namespace WasmEdge {

struct LayoutDigest;

namespace Executor {
struct Invocation;
} // namespace Executor

namespace Runtime {

class StackManager {
public:
  using Value = ValVariant;

  /// Whether this build keeps the width of each entry.
#ifndef NDEBUG
  static constexpr bool IsChecked = true;
#else
  static constexpr bool IsChecked = false;
#endif

  struct Handler {
    Handler(AST::Instruction TryIt, uint32_t V,
            Span<const AST::Instruction::CatchDescriptor> C)
        : Try(TryIt), VPos(V), CatchClause(C) {}
    AST::Instruction Try;
    uint32_t VPos;
    Span<const AST::Instruction::CatchDescriptor> CatchClause;
  };

  struct Frame {
    Frame() = delete;
    Frame(const Instance::ModuleInstance *Mod, AST::Instruction FromIt,
          uint32_t L, uint32_t A, uint32_t V, bool E) noexcept
        : Module(Mod), From(FromIt), Locals(L), Arity(A), VPos(V),
          NativeEntry(E) {}
    const Instance::ModuleInstance *Module;
    AST::Instruction From;
    uint32_t Locals;
    uint32_t Arity;
    uint32_t VPos;
    bool NativeEntry;
    std::vector<Handler> HandlerStack;
  };

  /// Stack manager provides the stack control for Wasm execution with VALIDATED
  /// modules. All operations of instructions passed validation, therefore no
  /// unexpect operations will occur.
  StackManager() noexcept {
    ValueStack.reserve(2048U);
    FrameStack.reserve(16U);
  }
  /// A stack that runs code on the calling thread. It is registered with the
  /// collector until it ends, as by `GC::Controller::registerStack`.
  StackManager(GC::Controller &Ctrl, GC::PendingExnRecord **Current) noexcept
      : StackManager() {
    Reg.emplace(Ctrl, ValueStack, Current,
                GC::FrameSource{&FrameStack, forEachFrameModule});
  }
  ~StackManager() = default;

  /// The invocation that runs code on this stack.
  Executor::Invocation &getInvocation() const noexcept {
    assuming(Running);
    return *Running;
  }
  void setInvocation(Executor::Invocation &Inv) noexcept { Running = &Inv; }

  /// Getter for the registration of a stack that runs code.
  GC::Registration &getRegistration() noexcept {
    assuming(Reg);
    return *Reg;
  }

  /// Safepoint of the thread that runs code on this stack. Each reference that
  /// the thread still needs is in a root.
  void pollSafepoint() noexcept {
    getRegistration().getController().gcSafepoint();
  }

  /// Getter for stack size.
  size_t size() const noexcept { return ValueStack.size(); }

  /// \name Writes of a value entry.
  /// Each write fills all 16 bytes of the entry. The bytes after the value are
  /// zero, so the collector can tell a reference from a part of a wider value.
  /// @{

  /// Push a value of the type `T`.
  template <typename T> void push(T Val) noexcept {
    ValueStack.push_back(makeCleanVal(Val));
    recordPush(sizeof(T));
  }

  /// Push a value of the type `Type` that comes from a buffer. The caller
  /// cleared the bytes after the value, with `makeCleanVal` if the writer of
  /// the buffer can leave them dirty.
  void pushTyped(const ValVariant &Val,
                 [[maybe_unused]] const ValType &Type) noexcept {
    ValueStack.push_back(Val);
    recordPush(getValWidth(Type));
  }

  /// Push a copy of the top N-th value entry.
  void pushCopy(uint32_t Offset) noexcept {
    assuming(0 < Offset && Offset <= ValueStack.size());
    const size_t From = ValueStack.size() - Offset;
    ValueStack.push_back(Value(ValueStack[From]));
    recordCopy(From, ValueStack.size() - 1);
  }

  /// Overwrite the top value entry with a value of the type `T`.
  template <typename T> void emplaceTop(T Val) noexcept {
    assuming(!ValueStack.empty());
    ValueStack.back() = makeCleanVal(Val);
    recordWrite(ValueStack.size() - 1, sizeof(T));
  }

  /// Overwrite the top N-th value entry with a copy of the top one.
  void copyTopTo(uint32_t Offset) noexcept {
    assuming(0 < Offset && Offset <= ValueStack.size());
    const size_t To = ValueStack.size() - Offset;
    ValueStack[To] = ValueStack.back();
    recordCopy(ValueStack.size() - 1, To);
  }
  /// @}

#ifndef NDEBUG
  /// Check that the entries written since the last call are zero after their
  /// values. Aborts if one is not. Skips the entries that left the stack, so
  /// the call comes before the written entries are popped.
  void checkWrittenSlots() noexcept {
    for (const size_t Pos : Written) {
      assuming(Pos >= ValueStack.size() ||
               isZeroAbove(ValueStack[Pos], Widths[Pos]));
    }
    Written.clear();
  }
#endif

  /// Pop and return the top entry.
  template <typename T> T pop() noexcept {
    assuming(!ValueStack.empty());
    Value V = std::move(ValueStack.back());
    ValueStack.pop_back();
#ifndef NDEBUG
    Widths.pop_back();
#endif
    return get<T>(V);
  }

  /// Pop the top entries into a tuple; first template argument is the topmost.
  /// Brace-init evaluates left-to-right, so pops run in template order.
  template <typename... ArgsT> std::tuple<ArgsT...> pops() noexcept {
    return std::tuple<ArgsT...>{pop<ArgsT>()...};
  }

  /// Getter of top entry of stack.
  template <typename T> T peekTop() const noexcept {
    assuming(!ValueStack.empty());
    return get<T>(ValueStack.back());
  }

  /// Getter of top N-th value entry of stack.
  template <typename T> T peekTopN(uint32_t Offset) const noexcept {
    assuming(0 < Offset && Offset <= ValueStack.size());
    return get<T>(ValueStack[ValueStack.size() - Offset]);
  }

  /// Pop the I-th operand, or peek (leave on the stack) the last one.
  template <std::size_t I, std::size_t Last, typename Ty>
  Ty popOrPeek() noexcept {
    if constexpr (I == Last) {
      return peekTop<Ty>();
    } else {
      return pop<Ty>();
    }
  }
  template <typename... ArgsT, std::size_t... Is>
  std::tuple<ArgsT...> popsPeekTopImpl(std::index_sequence<Is...>) noexcept {
    return std::tuple<ArgsT...>{
        popOrPeek<Is, sizeof...(ArgsT) - 1, ArgsT>()...};
  }
  /// Pop the top entries into a tuple but leave the last on the stack (peeked),
  /// so the result can be written back in place. First template argument is the
  /// topmost entry; the last is the peeked survivor.
  template <typename T, typename... ArgsT>
  std::tuple<T, ArgsT...> popsPeekTop() noexcept {
    return popsPeekTopImpl<T, ArgsT...>(std::index_sequence_for<T, ArgsT...>{});
  }

  /// Pop the top ValSpan.size() entries into ValSpan. ValSpan[0] receives the
  /// deepest (earliest-pushed) of the popped entries, ValSpan.back() the top.
  void popSpan(Span<Value> ValSpan) noexcept {
    assuming(ValSpan.size() <= ValueStack.size());
    const size_t Begin = ValueStack.size() - ValSpan.size();
    std::copy_n(ValueStack.begin() + static_cast<ptrdiff_t>(Begin),
                ValSpan.size(), ValSpan.begin());
    eraseSlots(Begin, ValueStack.size());
  }

  /// View of the top N entries while they remain on the stack. Used at the
  /// host/compiled-function boundary to pass the arguments in place. The span
  /// aliases the stack buffer and dangles after any growth (push realloc); do
  /// not hold it across such operations. A host function can write to its
  /// arguments, which leave the stack with its frame.
  Span<Value> getTopSpan(uint32_t N) noexcept {
    assuming(N <= ValueStack.size());
    return Span<Value>(ValueStack.end() - static_cast<ptrdiff_t>(N), N);
  }

  /// Push a new frame entry to the stack. Set `IsNativeEntry` for the frames
  /// entered from the native code, which the exception handler walk never
  /// crosses; tail calls inherit the flag from the replaced frame.
  void pushFrame(const Instance::ModuleInstance *Module, AST::Instruction From,
                 uint32_t LocalNum = 0, uint32_t Arity = 0,
                 bool IsTailCall = false, bool IsNativeEntry = false) noexcept {
    if (!IsTailCall) {
      FrameStack.emplace_back(Module, From, LocalNum, Arity,
                              static_cast<uint32_t>(ValueStack.size()),
                              IsNativeEntry);
    } else {
      assuming(!FrameStack.empty());
      assuming(FrameStack.back().VPos >= FrameStack.back().Locals);
      assuming(FrameStack.back().VPos - FrameStack.back().Locals <=
               ValueStack.size() - LocalNum);
      eraseSlots(FrameStack.back().VPos - FrameStack.back().Locals,
                 ValueStack.size() - LocalNum);
      FrameStack.back().Module = Module;
      FrameStack.back().Locals = LocalNum;
      FrameStack.back().Arity = Arity;
      FrameStack.back().VPos = static_cast<uint32_t>(ValueStack.size());
      FrameStack.back().HandlerStack.clear();
    }
  }

  /// Pop top frame.
  AST::Instruction popFrame() noexcept {
    assuming(!FrameStack.empty());
    assuming(FrameStack.back().VPos >= FrameStack.back().Locals);
    assuming(FrameStack.back().VPos - FrameStack.back().Locals <=
             ValueStack.size() - FrameStack.back().Arity);
    eraseSlots(FrameStack.back().VPos - FrameStack.back().Locals,
               ValueStack.size() - FrameStack.back().Arity);
    auto From = FrameStack.back().From;
    FrameStack.pop_back();
    return From;
  }

  // Get all frames
  Span<const Frame> getFramesSpan() const { return FrameStack; }

  /// Getter of the native entry flag of the top frame.
  bool isTopFrameNativeEntry() const noexcept {
    return !FrameStack.empty() && FrameStack.back().NativeEntry;
  }

  /// Push handler for try-catch block.
  void
  pushHandler(AST::Instruction TryIt, uint32_t BlockParamNum,
              Span<const AST::Instruction::CatchDescriptor> Catch) noexcept {
    assuming(!FrameStack.empty());
    FrameStack.back().HandlerStack.emplace_back(
        TryIt, static_cast<uint32_t>(ValueStack.size()) - BlockParamNum, Catch);
  }

  /// Pop the top handler on the stack. The walk stops without popping when
  /// reaching a frame entered from the native code.
  std::optional<Handler> popTopHandler(uint32_t AssocValSize) noexcept {
    while (!FrameStack.empty()) {
      auto &Frame = FrameStack.back();
      if (!Frame.HandlerStack.empty()) {
        auto TopHandler = std::move(Frame.HandlerStack.back());
        Frame.HandlerStack.pop_back();
        assuming(TopHandler.VPos <= ValueStack.size() - AssocValSize);
        eraseSlots(TopHandler.VPos, ValueStack.size() - AssocValSize);
        return TopHandler;
      }
      if (Frame.NativeEntry) {
        break;
      }
      FrameStack.pop_back();
    }
    return std::nullopt;
  }

  /// Remove inactive handler.
  void removeInactiveHandler(AST::Instruction PC) noexcept {
    assuming(!FrameStack.empty());
    // Pop the handlers the branch left behind. Callers must run this while the
    // inactive handlers are still on top: a handler buried under a later
    // try_table is indistinguishable from an active one here, so branchToLabel
    // cleans up before any new handler can be pushed over the stale ones.
    auto &HandlerStack = FrameStack.back().HandlerStack;
    while (!HandlerStack.empty()) {
      auto &Handler = HandlerStack.back();
      if (PC < Handler.Try ||
          PC > Handler.Try.getSeekTarget(Handler.Try.getTryCatch().JumpEnd)) {
        HandlerStack.pop_back();
      } else {
        break;
      }
    }
  }

  /// Erase value stack.
  void eraseValueStack(uint32_t EraseBegin, uint32_t EraseEnd) noexcept {
    assuming(EraseEnd <= EraseBegin && EraseBegin <= ValueStack.size());
    eraseSlots(ValueStack.size() - EraseBegin, ValueStack.size() - EraseEnd);
  }

  /// Drop the top N entries.
  void dropTop(uint32_t N) noexcept { eraseValueStack(N, 0); }

  // Get all Value
  Span<const Value> getValueSpan() const { return ValueStack; }

  /// Leave top label at the End instruction `Instr`.
  AST::Instruction maybePopFrameOrHandler(const AST::Instruction Instr,
                                          AST::Instruction PC) noexcept {
    if (Instr.isExprLast() && FrameStack.size() > 1) {
      // Noted that there's always a base frame in stack.
      return popFrame();
    }
    if (Instr.isTryBlockLast()) {
      FrameStack.back().HandlerStack.pop_back();
    }
    return PC;
  }

  /// Getter of module address.
  const Instance::ModuleInstance *getModule() const noexcept {
    if (unlikely(FrameStack.empty())) {
      return nullptr;
    }
    return FrameStack.back().Module;
  }

  /// Reset stack.
  void reset() noexcept {
    eraseSlots(0, ValueStack.size());
    FrameStack.clear();
  }

private:
  friend struct WasmEdge::LayoutDigest;

  /// \name Data of the stack manager.
  /// @{
  std::vector<Value> ValueStack;
  std::vector<Frame> FrameStack;
#ifndef NDEBUG
  /// Bytes that the value of each entry uses.
  std::vector<uint8_t> Widths;
  /// Entries written since the last check. An entry that left the stack
  /// meanwhile can stay here.
  std::vector<size_t> Written;
#endif
  /// Ends before the value stack.
  std::optional<GC::Registration> Reg;
  Executor::Invocation *Running = nullptr;
  /// @}

  // The functions below keep the width of each entry in a debug build.

  void recordPush([[maybe_unused]] uint32_t Width) noexcept {
#ifndef NDEBUG
    Widths.push_back(static_cast<uint8_t>(Width));
    Written.push_back(Widths.size() - 1);
#endif
  }
  void recordWrite([[maybe_unused]] size_t Pos,
                   [[maybe_unused]] uint32_t Width) noexcept {
#ifndef NDEBUG
    Widths[Pos] = static_cast<uint8_t>(Width);
    Written.push_back(Pos);
#endif
  }
  void recordCopy([[maybe_unused]] size_t From,
                  [[maybe_unused]] size_t To) noexcept {
#ifndef NDEBUG
    Widths.resize(ValueStack.size());
    recordWrite(To, Widths[From]);
#endif
  }

  /// The visitor of the `GC::FrameSource` of `FrameStack`.
  static void forEachFrameModule(const void *List, GC::FrameSource::VisitFn F,
                                 void *Data) {
    for (const auto &Entry : *static_cast<const std::vector<Frame> *>(List)) {
      if (Entry.Module != nullptr) {
        F(Data, *Entry.Module);
      }
    }
  }

  /// Erase the entries from `Begin` to `End`, and move the later ones down.
  void eraseSlots(size_t Begin, size_t End) noexcept {
    const auto First = static_cast<ptrdiff_t>(Begin);
    const auto Last = static_cast<ptrdiff_t>(End);
    ValueStack.erase(ValueStack.begin() + First, ValueStack.begin() + Last);
#ifndef NDEBUG
    Widths.erase(Widths.begin() + First, Widths.begin() + Last);
    for (size_t Pos = Begin; Pos < Widths.size(); ++Pos) {
      Written.push_back(Pos);
    }
#endif
  }

  template <typename T> static T get(const Value &V) noexcept {
    if constexpr (std::is_same_v<detail::remove_cvref_t<T>, Value>) {
      return V;
    } else {
      return V.get<T>();
    }
  }
};

} // namespace Runtime
} // namespace WasmEdge
