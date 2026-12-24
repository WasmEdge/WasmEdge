// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/common/gcaccess.h - Access to collector state -------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the access of the tests to the private members of the
/// collector and to the state of the calling thread. It runs cycles also if the
/// gate of the controller is closed.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "executor/producer.h"
#include "executor/stopstate.h"
#include "gc/allocator.h"
#include "gc/controller.h"

#include <atomic>
#include <cstdint>
#include <mutex>

namespace WasmEdge::GCAccess {

/// Address of a private member, through an explicit instantiation.
template <typename Tag, typename Tag::Type Member> struct MemberAccess {
  friend typename Tag::Type getMember(Tag) noexcept { return Member; }
};
struct RunCycleTag {
  using Type = bool (GC::Controller::*)() noexcept;
  friend Type getMember(RunCycleTag) noexcept;
};
template struct MemberAccess<RunCycleTag, &GC::Controller::runCycle>;
struct PollWordTag {
  using Type = std::atomic<uint32_t> GC::Controller::*;
  friend Type getMember(PollWordTag) noexcept;
};
template struct MemberAccess<PollWordTag, &GC::Controller::PollWord>;
struct RequestBitTag {
  using Type = const uint32_t *;
  friend Type getMember(RequestBitTag) noexcept;
};
template struct MemberAccess<RequestBitTag, &GC::Controller::kRequestBit>;
struct IsStoppingTag {
  using Type = bool (GC::Controller::*)() const noexcept;
  friend Type getMember(IsStoppingTag) noexcept;
};
template struct MemberAccess<IsStoppingTag, &GC::Controller::isStopping>;
struct WorkerStartTag {
  using Type = std::mutex GC::Controller::*;
  friend Type getMember(WorkerStartTag) noexcept;
};
template struct MemberAccess<WorkerStartTag, &GC::Controller::WorkerStartMtx>;
struct ControllerMutexTag {
  using Type = std::mutex GC::Controller::*;
  friend Type getMember(ControllerMutexTag) noexcept;
};
template struct MemberAccess<ControllerMutexTag,
                             &GC::Controller::ControllerMtx>;
struct NextTicketTag {
  using Type = uint64_t GC::Controller::*;
  friend Type getMember(NextTicketTag) noexcept;
};
template struct MemberAccess<NextTicketTag, &GC::Controller::NextTicket>;
struct ServedTicketTag {
  using Type = uint64_t GC::Controller::*;
  friend Type getMember(ServedTicketTag) noexcept;
};
template struct MemberAccess<ServedTicketTag, &GC::Controller::ServedTicket>;
struct WakeDriverTag {
  using Type = void (GC::Allocator::*)() noexcept;
  friend Type getMember(WakeDriverTag) noexcept;
};
template struct MemberAccess<WakeDriverTag, &GC::Allocator::wakeDriver>;

/// Run one cycle on this thread, like `Controller::collect`.
inline bool runCycle(GC::Controller &C) {
  const auto Window =
      GC::ExclusiveWindow::enter(C, GC::ExclusiveState::Collect);
  return Window && (C.*getMember(RunCycleTag()))();
}

/// Ask for a cycle, like `Controller::requestCycle`.
inline void requestCycle(GC::Controller &C) {
  (C.*getMember(PollWordTag())).fetch_or(*getMember(RequestBitTag()));
}

/// Let a worker run one cycle. The workers run.
inline void runCycleOnWorker(GC::Controller &C) {
  requestCycle(C);
  (C.getAllocator().*getMember(WakeDriverTag()))();
}

/// Whether a handshake is in progress.
inline bool isStopping(const GC::Controller &C) {
  return (C.*getMember(IsStoppingTag()))();
}

/// The mutex that serializes the worker starts.
inline std::mutex &getWorkerStartMutex(GC::Controller &C) {
  return C.*getMember(WorkerStartTag());
}

/// Whether a thread waits for the exclusive token.
inline bool hasTokenWaiter(GC::Controller &C) {
  const std::unique_lock Lock(C.*getMember(ControllerMutexTag()));
  return C.*getMember(NextTicketTag()) != C.*getMember(ServedTicketTag());
}

/// Stop state of the innermost invocation of the calling thread, or null. It is
/// valid until the invocation ends, or until the component thread of the
/// invocation parks.
inline Executor::StopState *getCurrentStop() noexcept {
  auto *const Running = GC::getThreadRecord().Invocations;
  return Running != nullptr ? &Running->getStop() : nullptr;
}

} // namespace WasmEdge::GCAccess
