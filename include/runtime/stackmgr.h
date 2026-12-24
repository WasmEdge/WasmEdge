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
#include "runtime/instance/module.h"

#include <algorithm>
#include <optional>
#include <vector>

namespace WasmEdge {
namespace Runtime {

class StackManager {
public:
  using Value = ValVariant;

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

  /// The record of a frame that is no call of an interpreted function, kept
  /// apart from the frames and only while the recording is enabled.
  struct NativeFrame {
    /// Index of the frame in the frame stack.
    uint32_t FrameIdx;
    /// The host or the compiled function of the frame, or nullptr for the
    /// scope of an instantiation.
    const Instance::FunctionInstance *Func;
  };

  /// Stack manager provides the stack control for Wasm execution with VALIDATED
  /// modules. All operations of instructions passed validation, therefore no
  /// unexpect operations will occur.
  /// Set `IsRecorded` to record the frames that are no call of an interpreted
  /// function. The coredump needs them to tell the frames apart.
  explicit StackManager(bool IsRecorded = false) noexcept
      : IsNativeFrameRecorded(IsRecorded) {
    ValueStack.reserve(2048U);
    FrameStack.reserve(16U);
  }
  ~StackManager() = default;

  /// Getter for stack size.
  size_t size() const noexcept { return ValueStack.size(); }

  /// Unsafe getter for the top entry of the stack.
  Value &getTop() { return ValueStack.back(); }

  /// Unsafe getter for the N-th value entry from the top of the stack.
  Value &getTopN(uint32_t Offset) noexcept {
    assuming(0 < Offset && Offset <= ValueStack.size());
    return ValueStack[ValueStack.size() - Offset];
  }

  /// Unsafe getter for the top N value entries of the stack.
  Span<Value> getTopSpan(uint32_t N) {
    return Span<Value>(ValueStack.end() - N, N);
  }

  /// Push a new value entry to the stack.
  template <typename T> void push(T &&Val) {
    ValueStack.push_back(std::forward<T>(Val));
  }

  /// Push a vector of values to the stack.
  void pushValVec(const std::vector<Value> &ValVec) {
    ValueStack.insert(ValueStack.end(), ValVec.begin(), ValVec.end());
  }

  /// Unsafe pop and return the top entry.
  Value pop() {
    Value V = std::move(ValueStack.back());
    ValueStack.pop_back();
    return V;
  }

  /// Unsafe pop and return the top N entries.
  std::vector<Value> pop(uint32_t N) {
    std::vector<Value> Vec;
    Vec.reserve(N);
    std::move(ValueStack.end() - N, ValueStack.end(), std::back_inserter(Vec));
    ValueStack.erase(ValueStack.end() - N, ValueStack.end());
    return Vec;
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
      ValueStack.erase(ValueStack.begin() + FrameStack.back().VPos -
                           FrameStack.back().Locals,
                       ValueStack.end() - LocalNum);
      FrameStack.back().Module = Module;
      FrameStack.back().Locals = LocalNum;
      FrameStack.back().Arity = Arity;
      FrameStack.back().VPos = static_cast<uint32_t>(ValueStack.size());
      FrameStack.back().HandlerStack.clear();
    }

    const auto FrameIdx = static_cast<uint32_t>(FrameStack.size() - 1);
    while (!NativeFrames.empty() && NativeFrames.back().FrameIdx >= FrameIdx) {
      NativeFrames.pop_back();
    }
  }

  /// Push the frame of a host or a compiled function, and record it. The other
  /// parameters are the ones of `pushFrame`.
  void pushNativeFrame(const Instance::FunctionInstance &Func,
                       AST::Instruction From, uint32_t LocalNum, uint32_t Arity,
                       bool IsTailCall, bool IsNativeEntry) noexcept {
    pushFrame(Func.getModule(), From, LocalNum, Arity, IsTailCall,
              IsNativeEntry);
    addNativeFrame(&Func);
  }

  /// Push the scope of the instantiation of `Module`, and record it.
  void pushInstantiationFrame(const Instance::ModuleInstance *Module) noexcept {
    pushFrame(Module, AST::Instruction());
    addNativeFrame(nullptr);
  }

  /// Get the record of the frame at `FrameIdx`, or nullptr when it is a call
  /// of an interpreted function or was pushed without the recording.
  const NativeFrame *getNativeFrame(uint32_t FrameIdx) const noexcept {
    // The records are in the order of the frames.
    const auto Iter =
        std::lower_bound(NativeFrames.begin(), NativeFrames.end(), FrameIdx,
                         [](const NativeFrame &Native, uint32_t Idx) {
                           return Native.FrameIdx < Idx;
                         });
    if (Iter == NativeFrames.end() || Iter->FrameIdx != FrameIdx ||
        FrameIdx >= FrameStack.size()) {
      return nullptr;
    }
    return &*Iter;
  }

  /// Unsafe pop top frame.
  AST::Instruction popFrame() noexcept {
    assuming(!FrameStack.empty());
    assuming(FrameStack.back().VPos >= FrameStack.back().Locals);
    assuming(FrameStack.back().VPos - FrameStack.back().Locals <=
             ValueStack.size() - FrameStack.back().Arity);
    ValueStack.erase(ValueStack.begin() + FrameStack.back().VPos -
                         FrameStack.back().Locals,
                     ValueStack.end() - FrameStack.back().Arity);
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
        ValueStack.erase(ValueStack.begin() + TopHandler.VPos,
                         ValueStack.end() - AssocValSize);
        return TopHandler;
      }
      if (Frame.NativeEntry) {
        break;
      }
      FrameStack.pop_back();
    }
    return std::nullopt;
  }

  /// Unsafe remove inactive handler.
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

  /// Unsafe erase value stack.
  void eraseValueStack(uint32_t EraseBegin, uint32_t EraseEnd) noexcept {
    assuming(EraseEnd <= EraseBegin && EraseBegin <= ValueStack.size());
    ValueStack.erase(ValueStack.end() - EraseBegin,
                     ValueStack.end() - EraseEnd);
  }

  // Get all Value
  Span<const Value> getValueSpan() const { return ValueStack; }

  /// Unsafe leave top label at the End instruction `Instr`.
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

  /// Unsafe getter of module address.
  const Instance::ModuleInstance *getModule() const noexcept {
    if (unlikely(FrameStack.empty())) {
      return nullptr;
    }
    return FrameStack.back().Module;
  }

  /// Reset stack.
  void reset() noexcept {
    ValueStack.clear();
    FrameStack.clear();
    NativeFrames.clear();
  }

private:
  /// Record that the top frame, which was just pushed, is no call of an
  /// interpreted function. `Func` is the host or the compiled function of the
  /// frame, or nullptr for the scope of an instantiation. Does nothing unless
  /// the recording is enabled.
  void addNativeFrame(const Instance::FunctionInstance *Func) noexcept {
    assuming(!FrameStack.empty());
    if (IsNativeFrameRecorded) {
      NativeFrames.push_back(
          {static_cast<uint32_t>(FrameStack.size() - 1), Func});
    }
  }

  /// \name Data of the stack manager.
  /// @{
  std::vector<Value> ValueStack;
  std::vector<Frame> FrameStack;
  std::vector<NativeFrame> NativeFrames;
  const bool IsNativeFrameRecorded;
  /// @}
};

} // namespace Runtime
} // namespace WasmEdge
