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
#include "gc/moduleregistry.h"
#include "runtime/containerrecord.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

namespace WasmEdge::GCAccess {

/// Address of a private member, through an explicit instantiation.
template <typename Tag, typename Tag::Type Member> struct MemberAccess {
  friend typename Tag::Type getMember(Tag) noexcept { return Member; }
};
struct RunCycleTag {
  using Type = bool (GC::Controller::*)(GC::CycleKind) noexcept;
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
struct VisitSeqTag {
  using Type = uint64_t Runtime::ContainerRecord::*;
  friend Type getMember(VisitSeqTag) noexcept;
};
template struct MemberAccess<VisitSeqTag, &Runtime::ContainerRecord::VisitSeq>;
struct OwnerNodeTag {
  using Type = GC::ModuleNode *Runtime::ContainerRecord::*;
  friend Type getMember(OwnerNodeTag) noexcept;
};
template struct MemberAccess<OwnerNodeTag,
                             &Runtime::ContainerRecord::OwnerNode>;
struct OwnerNextTag {
  using Type = Runtime::ContainerRecord *Runtime::ContainerRecord::*;
  friend Type getMember(OwnerNextTag) noexcept;
};
template struct MemberAccess<OwnerNextTag,
                             &Runtime::ContainerRecord::OwnerNext>;
struct ContainerNextTag {
  using Type = Runtime::ContainerRecord *Runtime::ContainerRecord::*;
  friend Type getMember(ContainerNextTag) noexcept;
};
template struct MemberAccess<ContainerNextTag, &Runtime::ContainerRecord::Next>;
struct ContainersTag {
  using Type = std::array<Runtime::ContainerRecord *, 2> GC::Allocator::*;
  friend Type getMember(ContainersTag) noexcept;
};
template struct MemberAccess<ContainersTag, &GC::Allocator::Containers>;
struct ContainerMutexTag {
  using Type = std::mutex GC::Allocator::*;
  friend Type getMember(ContainerMutexTag) noexcept;
};
template struct MemberAccess<ContainerMutexTag, &GC::Allocator::ContainerMtx>;
struct ClaimsTag {
  using Type = uint32_t Runtime::ContainerRecord::*;
  friend Type getMember(ClaimsTag) noexcept;
};
template struct MemberAccess<ClaimsTag, &Runtime::ContainerRecord::Claims>;

struct DeferredHeadTag {
  using Type = uint32_t GC::Allocator::*;
  friend Type getMember(DeferredHeadTag) noexcept;
};
template struct MemberAccess<DeferredHeadTag, &GC::Allocator::DeferredHead>;
struct RetiringHeadTag {
  using Type = uint32_t GC::Allocator::*;
  friend Type getMember(RetiringHeadTag) noexcept;
};
template struct MemberAccess<RetiringHeadTag, &GC::Allocator::RetiringHead>;

/// Run one cycle on this thread, like `Controller::collect`.
inline bool runCycle(GC::Controller &C) {
  const auto Window =
      GC::ExclusiveWindow::enter(C, GC::ExclusiveState::Collect);
  return Window && (C.*getMember(RunCycleTag()))(GC::CycleKind::Object);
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

/// Sequence number of the last cycle that visited the container, or 0. No cycle
/// runs meanwhile.
inline uint64_t getVisitSeq(const Runtime::ContainerRecord &R) {
  return R.*getMember(VisitSeqTag());
}

/// Whether the collector visits the container, which is registered in `A`.
inline bool isVisited(GC::Allocator &A, const Runtime::ContainerRecord &R) {
  const std::unique_lock Lock(A.*getMember(ContainerMutexTag()));
  return R.*getMember(ClaimsTag()) != 0;
}

/// Whether a function slot waits for the end of a cycle or of its destructor.
/// No cycle runs and no function ends meanwhile.
inline bool hasDeferredSlots(const GC::Allocator &A) {
  return A.*getMember(DeferredHeadTag()) != 0 ||
         A.*getMember(RetiringHeadTag()) != 0;
}

/// Node of the owner of the container, or null.
inline const GC::ModuleNode *getOwnerNode(const Runtime::ContainerRecord &R) {
  return R.*getMember(OwnerNodeTag());
}

/// The containers on the list of the node, from the last registered one on. No
/// other thread changes the list meanwhile.
inline std::vector<const Runtime::ContainerRecord *>
getContainers(const GC::ModuleNode &N) {
  std::vector<const Runtime::ContainerRecord *> List;
  for (const auto *R = N.Containers; R != nullptr;
       R = R->*getMember(OwnerNextTag())) {
    List.push_back(R);
  }
  return List;
}

/// Number of the registrations of the container in `A`. No other thread
/// registers or unregisters a container meanwhile.
inline uint32_t countRegistrations(const GC::Allocator &A,
                                   const Runtime::ContainerRecord &Record) {
  uint32_t Count = 0;
  for (const auto *Head : A.*getMember(ContainersTag())) {
    for (const auto *R = Head; R != nullptr;
         R = R->*getMember(ContainerNextTag())) {
      Count += R == &Record ? 1 : 0;
    }
  }
  return Count;
}

/// Whether `Record` is on the list that an object cycle reads. No other thread
/// registers a container meanwhile.
inline bool isOnObjectList(const GC::Allocator &A,
                           const Runtime::ContainerRecord &Record) {
  const auto *R = (A.*getMember(ContainersTag()))[1];
  while (R != nullptr && R != &Record) {
    R = R->*getMember(ContainerNextTag());
  }
  return R != nullptr;
}

/// Stop state of the innermost invocation of the calling thread, or null. It is
/// valid until the invocation ends, or until the component thread of the
/// invocation parks.
inline Executor::StopState *getCurrentStop() noexcept {
  auto *const Running = GC::getThreadRecord().Invocations;
  return Running != nullptr ? &Running->getStop() : nullptr;
}

} // namespace WasmEdge::GCAccess
