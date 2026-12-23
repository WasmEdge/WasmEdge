// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/common/async.h - Asynchronous execution class definition -===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file defines the Async class and the control block that it shares with
/// the worker of its call.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/errcode.h"
#include "gc/controller.h"

#include <cassert>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

namespace WasmEdge {

/// Control block of an async call, which its handle and its worker share. `T`
/// is an `Expect` type.
template <typename T> struct AsyncBlock {
  AsyncBlock() = default;
  AsyncBlock(const AsyncBlock &) = delete;
  AsyncBlock &operator=(const AsyncBlock &) = delete;

  /// Make the block ready. Call this once, with no lock held. A cancel after it
  /// does nothing.
  void complete(T Res, std::shared_ptr<void> Bag) noexcept {
    Result.emplace(std::move(Res));
    ResultBag = std::move(Bag);
    {
      std::unique_lock Lock(Mutex);
      Done = true;
      CancelContext = nullptr;
    }
    DoneCond.notify_all();
  }

  /// Guards `Done` and the context of the cancel. It comes before the locks of
  /// a producer.
  std::mutex Mutex;
  std::condition_variable DoneCond;
  bool Done = false;
  /// Result or error. Does not change after `Done`.
  std::optional<T> Result;
  /// Roots of the references in the result, or null. Does not change after
  /// `Done`.
  std::shared_ptr<void> ResultBag;
  /// Argument of `CancelFunc`, or null if a cancel does nothing.
  void *CancelContext = nullptr;
  /// Stops the call. Runs with `Mutex` held.
  void (*CancelFunc)(void *) noexcept = nullptr;
  /// Mutex that the worker takes before the block is ready, or null.
  const void *WorkerLock = nullptr;
};

/// Handle of an async call. `T` is an `Expect` type.
///
/// A default-constructed or moved-from handle is empty: it has no result, and
/// `cancel` does nothing. Only `valid`, `cancel`, a move, and the destructor
/// accept it.
///
/// The handle owns the results. It can outlive the VM or the executor of the
/// call, and a reference in the result stays alive until the handle ends. A
/// handle that is ready tells only that the result is there. The worker can
/// still hold the module of the function for a short time.
///
/// A wait for a call of a VM in a host function that the same VM runs is not
/// supported, because the call can need the lock that the VM holds. A debug
/// build asserts.
///
/// A thread that runs the finalizer of a module cannot wait. `get` gives
/// WrongVMWorkflow there, `wait` returns, and `waitFor` and `waitUntil` return
/// false, all at once. A handle of `makeError` works there as elsewhere.
template <typename T> class Async {
public:
  Async() noexcept = default;
  explicit Async(std::shared_ptr<AsyncBlock<T>> B) noexcept
      : Block(std::move(B)) {}
  Async(const Async &) = delete;
  Async(Async &&Other) noexcept : Async() { swap(*this, Other); }
  Async &operator=(const Async &) = delete;
  Async &operator=(Async &&Other) noexcept {
    Async Taken(std::move(Other));
    swap(*this, Taken);
    return *this;
  }

  /// Make a ready handle that holds only an error. It has no control block.
  static Async makeError(ErrCode Err) noexcept {
    Async Res;
    Res.Error = Err;
    return Res;
  }

  bool valid() const noexcept { return Block != nullptr || hasInlineError(); }
  /// Whether the handle comes from `makeError`.
  bool hasInlineError() const noexcept { return Error.has_value(); }

  /// Wait for the end of the call and get its result. Each call gives the same
  /// one.
  T get() const {
    if (Error) {
      return Unexpect(*Error);
    }
    if (unlikely(!waitForever())) {
      return Unexpect(ErrCode::Value::WrongVMWorkflow);
    }
    std::unique_lock Lock(Block->Mutex);
    return *Block->Result;
  }

  void wait() const { waitForever(); }

  /// Wait for the end of the call, but not longer than `Timeout`. Returns
  /// whether the handle is ready.
  template <typename RT, typename PT>
  bool waitFor(const std::chrono::duration<RT, PT> &Timeout) const {
    return waitWith([&](auto &Lock, auto IsDone) {
      return Block->DoneCond.wait_for(Lock, Timeout, IsDone);
    });
  }

  template <typename CT, typename DT>
  bool waitUntil(const std::chrono::time_point<CT, DT> &Timeout) const {
    return waitWith([&](auto &Lock, auto IsDone) {
      return Block->DoneCond.wait_until(Lock, Timeout, IsDone);
    });
  }

  friend void swap(Async &LHS, Async &RHS) noexcept {
    using std::swap;
    swap(LHS.Block, RHS.Block);
    swap(LHS.Error, RHS.Error);
  }

  /// Stop the call and no other one. Does nothing if the handle is ready.
  void cancel() noexcept {
    if (Block) {
      std::unique_lock Lock(Block->Mutex);
      if (Block->CancelContext != nullptr) {
        Block->CancelFunc(Block->CancelContext);
      }
    }
  }

private:
  bool waitForever() const {
    return waitWith([this](auto &Lock, auto IsDone) {
      Block->DoneCond.wait(Lock, IsDone);
      return true;
    });
  }

  /// Run `Wait` if the handle is not ready. It waits in a NativeScope, so that
  /// no handshake waits for the thread. Returns whether the handle is ready, or
  /// false on a thread that runs a finalizer.
  template <typename WaitT> bool waitWith(WaitT &&Wait) const {
    if (Error) {
      return true;
    }
    if (unlikely(GC::Controller::isFinalizing())) {
      return false;
    }
    const auto IsDone = [this]() { return Block->Done; };
    {
      std::unique_lock Lock(Block->Mutex);
      if (IsDone()) {
        return true;
      }
    }
    assert((Block->WorkerLock == nullptr ||
            !GC::Controller::holdsLongLock(Block->WorkerLock)) &&
           "wait for an async call of a VM under the lock of the VM");
    std::optional<GC::NativeScope> Native;
    GC::enterNative(Native);
    std::unique_lock Lock(Block->Mutex);
    return Wait(Lock, IsDone);
  }

  std::shared_ptr<AsyncBlock<T>> Block;
  std::optional<ErrCode> Error;
};

} // namespace WasmEdge
