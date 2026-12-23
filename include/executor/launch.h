// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/executor/launch.h - Launch of an async call --------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the launch of an async call, its rollback, and the
/// completion of its worker.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/async.h"
#include "common/errcode.h"
#include "common/span.h"
#include "common/spdlog.h"
#include "common/types.h"
#include "executor/producer.h"
#include "executor/stopstate.h"
#include "gc/allocator.h"
#include "gc/controller.h"

#include <memory>
#include <new>
#include <optional>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace Executor {

/// Part of the control block of an async call that the runtime uses while the
/// call runs.
struct AsyncCall {
  /// Reserve a root for each reference in the results of the types `Types`.
  /// `Owner` is the executor of the call. Call this at most once, before the
  /// function runs.
  Expect<void> reserveResults(const void *Owner,
                              Span<const ValType> Types) noexcept;

  StopState Stop;
  /// Roots of the results by their index, or null if none is a reference. The
  /// handle gets them when the call ended.
  std::shared_ptr<GC::RootReservation> Results;
};

/// Copies of the arguments of an async call. The references are roots until the
/// end of the object.
struct LaunchArgs {
  /// Throws `std::bad_alloc`.
  static Expect<LaunchArgs> make(const void *Owner, Span<const ValVariant> Vals,
                                 Span<const ValType> Types);

  std::vector<ValVariant> Params;
  std::vector<ValType> ParamTypes;
  std::optional<GC::RootReservation> Roots;
};

/// Base of a payload, which has what one kind of async calls owns: the inputs,
/// the roots of the arguments, and the holder of the module. A payload also has
/// a function `T run(AsyncCall &)`, which makes the call on the worker. Its
/// destructor drops the roots first and the holder of the module last.
struct LaunchPayload {
  /// Do the part of the launch that needs the admission.
  Expect<void> resolve(AsyncCall &) noexcept { return {}; }
};

namespace Detail {

template <typename T> struct ControlBlock : AsyncBlock<T>, AsyncCall {
  ControlBlock(Producer &P, const void *Lock) noexcept : Prod(P) {
    this->WorkerLock = Lock;
  }
  Producer &Prod;
};

/// What the launch hands to the worker. The end of the record drops the
/// reserved results, the payload, and the token, in this order.
template <typename T, typename PayloadT> struct LaunchRecord {
  LaunchRecord(std::shared_ptr<ControlBlock<T>> B, PayloadT &&P) noexcept
      : Block(std::move(B)), Payload(std::move(P)) {}
  ~LaunchRecord() noexcept {
    Block->Results.reset();
    Block.reset();
  }
  LaunchRecord(const LaunchRecord &) = delete;
  LaunchRecord &operator=(const LaunchRecord &) = delete;

  std::optional<AdmissionToken> Token;
  std::shared_ptr<ControlBlock<T>> Block;
  PayloadT Payload;
};

/// Body of a worker, which takes `Raw`.
template <typename T, typename PayloadT>
void runWorker(LaunchRecord<T, PayloadT> *Raw) {
  std::unique_ptr<LaunchRecord<T, PayloadT>> Record(Raw);
  // The end of the token is the last access to the producer.
  const AdmissionToken Token = std::move(*Record->Token);
  auto &Block = *Record->Block;
  const GC::ProducerScope Scope(Block.Prod.getKey());
  const auto Call = [&]() -> T {
    if (unlikely(Block.Stop.isStopped())) {
      spdlog::error(ErrCode::Value::Interrupted);
      return Unexpect(ErrCode::Value::Interrupted);
    }
    return Record->Payload.run(Block);
  };
  auto Res = Call();
  Block.complete(std::move(Res), std::move(Block.Results));
  Record.reset();
}

/// Launch a call with the control block `Block`. A failure leaves nothing
/// behind.
template <typename T, typename MakeT>
Expect<void> startWorker(const std::shared_ptr<ControlBlock<T>> &Block,
                         MakeT &&Make) noexcept {
  using PayloadT = typename std::invoke_result_t<MakeT &>::value_type;
  static_assert(std::is_nothrow_move_constructible_v<PayloadT>);
  try {
    EXPECTED_TRY(auto Payload, Make());
    // The thread has an async call of the producer until it gave the token away
    // or dropped the record.
    std::optional<GC::ProducerScope> Scope;
    auto Record =
        std::make_unique<LaunchRecord<T, PayloadT>>(Block, std::move(Payload));
    EXPECTED_TRY(auto Token, Block->Prod.admit(Block->Stop));
    Scope.emplace(Block->Prod.getKey());
    Record->Token.emplace(std::move(Token));
    Block->CancelFunc = [](void *Context) noexcept {
      auto &Target = *static_cast<ControlBlock<T> *>(Context);
      Target.Prod.cancel(Target.Stop);
    };
    Block->CancelContext = Block.get();
    EXPECTED_TRY(Record->Payload.resolve(*Block));
    std::thread Worker(runWorker<T, PayloadT>, Record.get());
    static_cast<void>(Record.release());
    Worker.detach();
    return {};
  } catch (const std::bad_alloc &) {
    return Unexpect(ErrCode::Value::AllocationFailed);
  } catch (const std::system_error &) {
    return Unexpect(ErrCode::Value::RuntimeInitFailed);
  }
}

} // namespace Detail

/// Launch an async call of `P` on a thread of its own. `Make` gives the payload
/// as an `Expect`. It copies the inputs and can throw `std::bad_alloc`.
///
/// A launch that fails gives a ready handle with the error. The handle has an
/// inline error if there was no memory for the control block. The error is
/// RuntimeInitFailed if the thread cannot start. `WorkerLock` is a mutex that
/// the payload takes in `run`, or null.
template <typename T, typename MakeT>
Async<T> launch(Producer &P, MakeT &&Make,
                const void *WorkerLock = nullptr) noexcept {
  GC::Controller::startWorkersAtEntry();
  std::shared_ptr<Detail::ControlBlock<T>> Block;
  try {
    Block = std::make_shared<Detail::ControlBlock<T>>(P, WorkerLock);
  } catch (const std::bad_alloc &) {
    spdlog::error(ErrCode::Value::AllocationFailed);
    return Async<T>::makeError(ErrCode::Value::AllocationFailed);
  }
  if (const auto Res = Detail::startWorker<T>(Block, Make); unlikely(!Res)) {
    spdlog::error(Res.error());
    Block->complete(Unexpect(Res), nullptr);
  }
  return Async<T>(std::move(Block));
}

} // namespace Executor
} // namespace WasmEdge
