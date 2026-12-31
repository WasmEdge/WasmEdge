// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "executor/component/executor.h"

#include "common/spdlog.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

using namespace std::literals;

namespace WasmEdge {
namespace Executor {

namespace {
// Visit the values within Val a host holds in another form: the stream and
// future ends, and the strings in transfer.
Expect<void>
forEachHostVal(ComponentValVariant &Val,
               const std::function<Expect<void>(ComponentValVariant &)> &Func) {
  auto *Comp = std::get_if<std::shared_ptr<ValComp>>(&Val);
  if (Comp == nullptr || !*Comp) {
    return {};
  }
  auto &Inner = (*Comp)->V;
  if (std::holds_alternative<StreamFutureVal>(Inner) ||
      std::holds_alternative<StringVal>(Inner)) {
    return Func(Val);
  }
  if (auto *Record = std::get_if<RecordVal>(&Inner)) {
    for (auto &Field : Record->Fields) {
      EXPECTED_TRY(forEachHostVal(Field, Func));
    }
  } else if (auto *Tuple = std::get_if<TupleVal>(&Inner)) {
    for (auto &Elem : Tuple->Values) {
      EXPECTED_TRY(forEachHostVal(Elem, Func));
    }
  } else if (auto *List = std::get_if<ListVal>(&Inner)) {
    for (auto &Elem : List->Elements) {
      EXPECTED_TRY(forEachHostVal(Elem, Func));
    }
  } else if (auto *Case = std::get_if<VariantVal>(&Inner)) {
    if (Case->Payload.has_value()) {
      EXPECTED_TRY(forEachHostVal(*Case->Payload, Func));
    }
  } else if (auto *Option = std::get_if<OptionVal>(&Inner)) {
    if (Option->Value.has_value()) {
      EXPECTED_TRY(forEachHostVal(*Option->Value, Func));
    }
  } else if (auto *Result = std::get_if<ResultVal>(&Inner)) {
    if (Result->Payload.has_value()) {
      EXPECTED_TRY(forEachHostVal(*Result->Payload, Func));
    }
  }
  return {};
}
} // namespace

// A stream or future the host holds. See
// "include/executor/component/executor.h".
std::pair<uint32_t, uint32_t>
ComponentExecutor::newHostStream(const Runtime::Component::CallingFrame &Frame,
                                 bool IsFuture,
                                 std::optional<ComponentValType> Elem) {
  auto *Root = Frame.getInstance()->getRoot();
  auto *S = Root->newStream(IsFuture, std::move(Elem), Frame.getInstance());
  const uint32_t WriteIdx = Root->addHostStreamHandle(
      *S, Runtime::Instance::Component::StreamInstance::Role::Writer);
  const uint32_t ReadIdx = Root->addHostStreamHandle(
      *S, Runtime::Instance::Component::StreamInstance::Role::Reader);
  return {WriteIdx, ReadIdx};
}

// The stream behind a host handle. See
// "include/executor/component/executor.h".
Expect<Runtime::Instance::Component::StreamInstance *>
ComponentExecutor::getHostStream(
    const Runtime::Component::CallingFrame &Frame, uint32_t HandleIdx,
    Runtime::Instance::Component::StreamInstance::Role Role) {
  const auto *Slot =
      Frame.getInstance()->getRoot()->findHostStreamHandle(HandleIdx);
  if (Slot == nullptr || Slot->Role != Role) {
    spdlog::error(ErrCode::Value::ComponentUnknownHandle);
    spdlog::error("    unknown host stream handle {}"sv, HandleIdx);
    return Unexpect(ErrCode::Value::ComponentUnknownHandle);
  }
  return Slot->Stream;
}

// A value enters a host. See "include/executor/component/executor.h".
Expect<void> ComponentExecutor::lowerHostValue(
    Runtime::Instance::ComponentInstance &HostRoot, ComponentValVariant &Val) {
  return forEachHostVal(
      Val, [&HostRoot](ComponentValVariant &HostVal) -> Expect<void> {
        if (isComponentVal<StringVal>(HostVal)) {
          std::string Str = getComponentVal<StringVal>(HostVal).Str;
          HostVal = std::move(Str);
          return {};
        }
        auto &End = std::get<StreamFutureVal>(
            std::get<std::shared_ptr<ValComp>>(HostVal)->V);
        if (End.Stream != nullptr) {
          End.HandleIdx = HostRoot.addHostStreamHandle(
              *End.Stream,
              Runtime::Instance::Component::StreamInstance::Role::Reader);
          End.Stream = nullptr;
        }
        return {};
      });
}

// A value leaves a host. See "include/executor/component/executor.h".
Expect<void>
ComponentExecutor::liftHostValue(Runtime::Instance::ComponentInstance &HostRoot,
                                 ComponentValVariant &Val) {
  return forEachHostVal(
      Val, [&HostRoot](ComponentValVariant &HostVal) -> Expect<void> {
        auto *Found = std::get_if<StreamFutureVal>(
            &std::get<std::shared_ptr<ValComp>>(HostVal)->V);
        if (Found == nullptr) {
          return {};
        }
        StreamFutureVal &End = *Found;
        const auto *Slot = HostRoot.findHostStreamHandle(End.HandleIdx);
        if (Slot == nullptr ||
            Slot->Role !=
                Runtime::Instance::Component::StreamInstance::Role::Reader) {
          spdlog::error(ErrCode::Value::FuncSigMismatch);
          spdlog::error("    host value names no readable end: handle {}"sv,
                        End.HandleIdx);
          return Unexpect(ErrCode::Value::FuncSigMismatch);
        }
        End.Stream = HostRoot.removeHostStreamHandle(End.HandleIdx);
        End.HandleIdx = 0;
        return {};
      });
}

// Read bytes as the reader. See
// "include/executor/component/executor.h".
Expect<Runtime::Instance::Component::StreamInstance::CopyResult>
ComponentExecutor::readStream(Runtime::Component::CallingFrame &Frame,
                              uint32_t HandleIdx, std::vector<uint8_t> &Out,
                              uint32_t Max) {
  EXPECTED_TRY(auto *Stream,
               getHostStream(
                   Frame, HandleIdx,
                   Runtime::Instance::Component::StreamInstance::Role::Reader));
  Runtime::Instance::Component::StreamInstance &S = *Stream;
  auto &Buffer =
      S.getBuffer(Runtime::Instance::Component::StreamInstance::Role::Reader);
  // The bytes of an earlier read stay: only what a copy moved is given out.
  Buffer.HostBytes.resize(Max);
  Buffer.HostVals.clear();
  loadHostBuffer(S, Runtime::Instance::Component::StreamInstance::Role::Reader,
                 Max);
  EXPECTED_TRY(auto Outcome,
               copyHostBuffer(
                   Frame, HandleIdx, S,
                   Runtime::Instance::Component::StreamInstance::Role::Reader));
  Out.assign(Buffer.HostBytes.begin(),
             Buffer.HostBytes.begin() + Outcome.second);
  return Outcome.first;
}

// Read values as the reader. See
// "include/executor/component/executor.h".
Expect<Runtime::Instance::Component::StreamInstance::CopyResult>
ComponentExecutor::readStream(Runtime::Component::CallingFrame &Frame,
                              uint32_t HandleIdx,
                              std::vector<ComponentValVariant> &Out,
                              uint32_t Max) {
  EXPECTED_TRY(auto *Stream,
               getHostStream(
                   Frame, HandleIdx,
                   Runtime::Instance::Component::StreamInstance::Role::Reader));
  Runtime::Instance::Component::StreamInstance &S = *Stream;
  auto &Buffer =
      S.getBuffer(Runtime::Instance::Component::StreamInstance::Role::Reader);
  Buffer.HostVals.assign(Max, ComponentValVariant{});
  Buffer.HostBytes.clear();
  loadHostBuffer(S, Runtime::Instance::Component::StreamInstance::Role::Reader,
                 Max);
  EXPECTED_TRY(auto Outcome,
               copyHostBuffer(
                   Frame, HandleIdx, S,
                   Runtime::Instance::Component::StreamInstance::Role::Reader));
  Out.assign(Buffer.HostVals.begin(), Buffer.HostVals.begin() + Outcome.second);
  for (auto &Val : Out) {
    EXPECTED_TRY(lowerHostValue(*Frame.getInstance()->getRoot(), Val));
  }
  return Outcome.first;
}

// Drop a handle the host holds. See
// "include/executor/component/executor.h".
void ComponentExecutor::dropStreamHandle(
    Runtime::Instance::ComponentInstance &Host, uint32_t HandleIdx) {
  auto *Root = Host.getRoot();
  const auto *Slot = Root->findHostStreamHandle(HandleIdx);
  if (Slot == nullptr) {
    return;
  }
  const auto Role = Slot->Role;
  auto *S = Root->removeHostStreamHandle(HandleIdx);
  auto *Peer = S->getPeer(Role);
  S->onDrop(Role);
  // A peer that a copy body runs learns of the drop at once, in the entry
  // that runs its store; outside one, or while it aborts, at the next turn.
  const auto PeerRole =
      Runtime::Instance::Component::StreamInstance::getPeerRole(Role);
  const auto *Entry = Root->EntryRoot;
  if (Entry != nullptr && !Entry->Aborting && Peer != nullptr &&
      Peer->hasCopyBody(PeerRole) &&
      Peer->getHolder(PeerRole)->getRoot()->EntryRoot == Entry) {
    static_cast<void>(runCopyBody(*Peer, PeerRole));
  }
}

// Drop a handle after a last value. See
// "include/executor/component/executor.h".
Expect<void>
ComponentExecutor::dropStreamHandle(Runtime::Instance::ComponentInstance &Host,
                                    uint32_t HandleIdx,
                                    ComponentValVariant Last) {
  auto *Root = Host.getRoot();
  const auto *Slot = Root->findHostStreamHandle(HandleIdx);
  if (Slot == nullptr ||
      Slot->Role !=
          Runtime::Instance::Component::StreamInstance::Role::Writer) {
    spdlog::error(ErrCode::Value::ComponentUnknownHandle);
    spdlog::error("    unknown host stream handle {}"sv, HandleIdx);
    return Unexpect(ErrCode::Value::ComponentUnknownHandle);
  }
  Runtime::Instance::Component::StreamInstance &S = *Slot->Stream;
  assuming(Root->EntryRoot != nullptr && !S.isCopying(Slot->Role));
  if (S.getElemType().has_value() && S.getElemTypeInst() != nullptr) {
    EXPECTED_TRY(checkHostValue(*S.getElemTypeInst(), *S.getElemType(), Last));
  }
  EXPECTED_TRY(liftHostValue(*Root, Last));
  auto &Buffer =
      S.getBuffer(Runtime::Instance::Component::StreamInstance::Role::Writer);
  Buffer.HostVals.clear();
  Buffer.HostVals.push_back(std::move(Last));
  Buffer.HostBytes.clear();
  loadHostBuffer(S, Runtime::Instance::Component::StreamInstance::Role::Writer,
                 1);
  // The end leaves the table: it goes by itself once the value is taken. A
  // reader that waits takes it now, and a failure of its buffer is its own.
  Root->removeHostStreamHandle(HandleIdx);
  const auto *Reader =
      S.getPeer(Runtime::Instance::Component::StreamInstance::Role::Writer);
  const auto *Waiter =
      Reader != nullptr &&
              Reader->isPending(
                  Runtime::Instance::Component::StreamInstance::Role::Reader)
          ? Reader->getHolder(
                Runtime::Instance::Component::StreamInstance::Role::Reader)
          : nullptr;
  auto Res = startStreamCopy(
      S, Runtime::Instance::Component::StreamInstance::Role::Writer);
  S.onDetach(Runtime::Instance::Component::StreamInstance::Role::Writer);
  if (!Res && Waiter != nullptr) {
    setTrap(Res.error(), *Waiter);
    return {};
  }
  return Res;
}

// Hand a host end to a copy body. See
// "include/executor/component/executor.h".
Expect<void> ComponentExecutor::setCopyBody(
    Runtime::Instance::ComponentInstance &Host, uint32_t HandleIdx,
    Runtime::Instance::Component::StreamInstance::CopyBody Body) {
  auto *Root = Host.getRoot();
  const auto *Slot = Root->findHostStreamHandle(HandleIdx);
  if (Slot == nullptr) {
    spdlog::error(ErrCode::Value::ComponentUnknownHandle);
    spdlog::error("    unknown host stream handle {}"sv, HandleIdx);
    return Unexpect(ErrCode::Value::ComponentUnknownHandle);
  }
  Runtime::Instance::Component::StreamInstance &S = *Slot->Stream;
  const auto Role = Slot->Role;
  assuming(!S.isCopying(Role));
  // The end leaves the table for the host ends of the root.
  Root->removeHostStreamHandle(HandleIdx);
  Host.addHostEnd(S, Role);
  S.setCopyBody(Role, std::move(Body));
  // A peer that waits already, or went, is answered now; outside an entry,
  // at the next turn of the store of the host.
  const auto PeerRole =
      Runtime::Instance::Component::StreamInstance::getPeerRole(Role);
  const auto *Peer = S.getPeer(Role);
  if (Peer == nullptr || Peer->isPending(PeerRole)) {
    if (Root->EntryRoot == nullptr || Root->EntryRoot->Aborting) {
      S.getBuffer(Role).Deadline = std::chrono::steady_clock::now();
      return {};
    }
    // A failure of the buffer of the waiting peer is its own.
    const auto *Waiter = Peer != nullptr ? Peer->getHolder(PeerRole) : nullptr;
    if (auto Res = runCopyBody(S, Role); !Res) {
      setTrap(Res.error(), Waiter != nullptr ? *Waiter : Host);
    }
  } else if (Peer->hasCopyBody(PeerRole)) {
    // A copy body runs the other end too: the writer loads at the next turn.
    const bool IsWriter =
        Role == Runtime::Instance::Component::StreamInstance::Role::Writer;
    (IsWriter ? S.getBuffer(Role) : S.getPeer(Role)->getBuffer(PeerRole))
        .Deadline = std::chrono::steady_clock::now();
  }
  return {};
}

// Ask the copy body of a host end. See
// "include/executor/component/executor.h".
Expect<void> ComponentExecutor::runCopyBody(
    Runtime::Instance::Component::StreamInstance &S,
    Runtime::Instance::Component::StreamInstance::Role Role) {
  const bool IsWriter =
      Role == Runtime::Instance::Component::StreamInstance::Role::Writer;
  const auto PeerRole =
      Runtime::Instance::Component::StreamInstance::getPeerRole(Role);
  auto &Buffer = S.getBuffer(Role);
  auto *Host = S.getHolder(Role);
  Buffer.Interests.clear();
  Buffer.Deadline.reset();
  // A host of a store that trapped runs no more.
  if (Host->getRoot()->isPoisoned()) {
    return {};
  }
  // What the peer took of the last copy of a writer end is settled first:
  // the rest waits again.
  while (IsWriter && S.isCopying(Role) && S.hasEvent(Role)) {
    EXPECTED_TRY(collectHostEnd(S));
  }
  auto *Peer = S.getPeer(Role);
  const bool IsPeerGone = Peer == nullptr;
  // A peer that is there asks only while its copy waits; a reader that a
  // copy body runs takes what a writer end has at any time.
  const bool IsPiped = IsWriter && !IsPeerGone && Peer->hasCopyBody(PeerRole);
  if (!IsPeerGone &&
      (S.isCopying(Role) || (!Peer->isPending(PeerRole) && !IsPiped))) {
    return {};
  }
  // The bytes a writer offers are shown before they move; other elements
  // move at once. A failure of this part is one of the peer's buffer.
  bool IsByte = false;
  if (S.getElemType().has_value()) {
    if (S.getElemType()->isPrimValType()) {
      IsByte = S.getElemType()->getPrimValType() == PrimValType::U8;
    } else if (S.getElemTypeInst() != nullptr) {
      EXPECTED_TRY(IsByte, isByteType(*S.getElemTypeInst(), *S.getElemType()));
    }
  }
  Buffer.HostBytes.clear();
  Buffer.HostVals.clear();
  loadHostBuffer(S, Role, 0);
  uint32_t Offered = 0;
  if (!IsPeerGone) {
    auto &Theirs = Peer->getBuffer(PeerRole);
    if (IsPiped) {
      Buffer.Length = S.isFuture() ? 1 : CopyBodyChunkSize;
    } else if (IsWriter) {
      Buffer.Length = Theirs.getRemaining();
    } else if (IsByte) {
      Offered = std::min(Theirs.getRemaining(), CopyBodyChunkSize);
      EXPECTED_TRY(moveElements(Theirs, Buffer, Offered));
      Buffer.Length = Offered;
    } else if (Theirs.getRemaining() > 0) {
      loadHostBuffer(S, Role,
                     std::min(Theirs.getRemaining(), CopyBodyChunkSize));
      Buffer.HostVals.assign(Buffer.Length, ComponentValVariant{});
      EXPECTED_TRY(startStreamCopy(S, Role));
      Offered = S.onCollect(Role).second;
      Buffer.HostVals.resize(Offered);
      for (auto &Val : Buffer.HostVals) {
        EXPECTED_TRY(lowerHostValue(*Host->getRoot(), Val));
      }
      Buffer.Length = Offered;
    }
  }

  // The body is out of its end while it runs, so nothing asks it twice. Its
  // failure, and a value it gives that does not fit, latch on its store.
  auto Body = S.takeCopyBody(Role);
  const auto Alive = Body(*this, Buffer, IsPeerGone);
  bool IsOver = IsPeerGone || !Alive || !*Alive;
  Expect<void> Fitting;
  if (!Alive) {
    Fitting = Unexpect(Alive);
  }
  for (auto &Val : Buffer.HostVals) {
    if (Fitting && IsWriter && !IsPeerGone && S.getElemType().has_value() &&
        S.getElemTypeInst() != nullptr) {
      Fitting = checkHostValue(*S.getElemTypeInst(), *S.getElemType(), Val);
    }
    if (Fitting && IsWriter && !IsPeerGone) {
      Fitting = liftHostValue(*Host->getRoot(), Val);
    }
  }
  if (!Fitting) {
    setTrap(Fitting.error(), *Host);
    IsOver = true;
  }
  // What the body moved reaches the peer, and a failure there is one of the
  // peer's buffer; an end whose peer starts no copy names its next turn here.
  const bool IsWaiting =
      !Buffer.Interests.empty() || Buffer.Deadline.has_value();
  Expect<void> Moved;
  if (Fitting && !IsPeerGone && IsWriter) {
    const uint32_t Count = static_cast<uint32_t>(
        IsByte ? Buffer.HostBytes.size() : Buffer.HostVals.size());
    if (Count > 0) {
      loadHostBuffer(S, Role, Count);
      Moved = startStreamCopy(S, Role);
      while (Moved && S.isCopying(Role) && S.hasEvent(Role)) {
        Moved = collectHostEnd(S);
      }
      // The reader took it all: the writer loads again at the next turn.
      if (IsPiped && !IsOver && !IsWaiting && !S.isCopying(Role)) {
        Buffer.Deadline = std::chrono::steady_clock::now();
      }
    } else if (!IsOver && !IsPiped && !IsWaiting && Buffer.Length == 0) {
      // The reader only asked whether elements are there, and they are.
      S.onReady(Role);
    }
  } else if (Fitting && !IsPeerGone) {
    // The writer may have gone while the body ran: nothing leaves it then.
    const uint32_t Taken = IsByte && S.getPeer(Role) != nullptr
                               ? std::min(Buffer.Progress, Offered)
                               : 0;
    if (Taken > 0) {
      // What the body took leaves the writer.
      loadHostBuffer(S, Role, Taken);
      S.onCopy(Role);
      S.onMove(Role, Taken);
      S.onCollect(Role);
    } else if (!IsOver && !IsWaiting && Offered == 0) {
      // The writer only asked whether elements are taken, and they are.
      S.onReady(Role);
    }
    // A writer end a copy body runs settles its copy at the next turn; of
    // another one that still waits, this end asks for the rest.
    auto *Writer = S.getPeer(Role);
    if (Writer != nullptr && (Taken > 0 || (!IsByte && Offered > 0))) {
      if (Writer->hasCopyBody(PeerRole)) {
        Writer->getBuffer(PeerRole).Deadline = std::chrono::steady_clock::now();
      } else if (!IsOver && !IsWaiting && Writer->isPending(PeerRole)) {
        Buffer.Deadline = std::chrono::steady_clock::now();
      }
    }
  }
  // The one value of a future ends its end. An end whose peer went while
  // the elements moved stays: its body is told at the next turn.
  IsOver = IsOver || (S.isDone(Role) && !S.isDoneByDrop(Role));
  if (!IsOver) {
    S.setCopyBody(Role, std::move(Body));
    return Moved;
  }
  // The end is over: what it still holds waits for a reader, and the end
  // goes after it.
  Host->removeHostEnd(S, Role);
  if (IsWriter && S.isPending(Role)) {
    S.onDetach(Role);
  } else {
    S.onDrop(Role);
  }
  return Moved;
}

// A copy started against a host end. See
// "include/executor/component/executor.h".
Expect<void> ComponentExecutor::runPeerCopyBody(
    Runtime::Instance::Component::StreamInstance &S,
    Runtime::Instance::Component::StreamInstance::Role Role) {
  const auto PeerRole =
      Runtime::Instance::Component::StreamInstance::getPeerRole(Role);
  auto *Peer = S.getPeer(Role);
  if (Peer == nullptr || !Peer->hasCopyBody(PeerRole)) {
    return {};
  }
  // Only the entry that runs the store of the host asks its copy bodies:
  // another one, or none, leaves the copy to the next turn of that store.
  const auto *Holder = S.getHolder(Role);
  const auto *Entry =
      Holder != nullptr ? Holder->getRoot()->EntryRoot : nullptr;
  if (Entry == nullptr || Entry->Aborting ||
      Peer->getHolder(PeerRole)->getRoot()->EntryRoot != Entry) {
    Peer->getBuffer(PeerRole).Deadline = std::chrono::steady_clock::now();
    return {};
  }
  if (S.isPending(Role)) {
    return runCopyBody(*Peer, PeerRole);
  }
  return {};
}

// Collect the copy of a host end. See
// "include/executor/component/executor.h".
Expect<void> ComponentExecutor::collectHostEnd(
    Runtime::Instance::Component::StreamInstance &S) {
  const auto Role = Runtime::Instance::Component::StreamInstance::Role::Writer;
  auto &Buffer = S.getBuffer(Role);
  const uint32_t Left = Buffer.getRemaining();
  const uint32_t Base = Buffer.HostBase + Buffer.Progress;
  const auto Outcome = S.onCollect(Role).first;
  if (Left == 0 || S.isDone(Role) ||
      Outcome !=
          Runtime::Instance::Component::StreamInstance::CopyResult::Completed) {
    return {};
  }
  loadHostBuffer(S, Role, Left);
  Buffer.HostBase = Base;
  return startStreamCopy(S, Role);
}

// Load host storage for a copy. See "include/executor/component/executor.h".
void ComponentExecutor::loadHostBuffer(
    Runtime::Instance::Component::StreamInstance &S,
    Runtime::Instance::Component::StreamInstance::Role Role,
    uint32_t Length) noexcept {
  auto &Buffer = S.getBuffer(Role);
  Buffer.Opts = Runtime::Component::CanonOptions{};
  Buffer.ElemType = S.getElemType();
  Buffer.ElemTypeInst = S.getElemTypeInst();
  Buffer.Ptr = 0;
  Buffer.Length = Length;
  Buffer.Progress = 0;
  Buffer.IsHost = true;
  Buffer.HostBase = 0;
}

// One copy on a host role. See "include/executor/component/executor.h".
Expect<std::pair<Runtime::Instance::Component::StreamInstance::CopyResult,
                 uint32_t>>
ComponentExecutor::copyHostBuffer(
    Runtime::Component::CallingFrame &Frame, uint32_t HandleIdx,
    Runtime::Instance::Component::StreamInstance &S,
    Runtime::Instance::Component::StreamInstance::Role Role) {
  EXPECTED_TRY(startStreamCopy(S, Role));
  if (!S.hasEvent(Role)) {
    auto Res = Frame.waitUntil([&S, Role]() { return S.hasEvent(Role); });
    if (!S.hasEvent(Role)) {
      // Cancelled or aborted before the peer arrived: the copy withdraws.
      S.onCancel(Role);
    }
    if (!Res) {
      // The task is over, so the end it copied on goes with it.
      S.onCollect(Role);
      dropStreamHandle(Frame, HandleIdx);
      return Unexpect(Res);
    }
  }
  const auto [Outcome, Moved] = S.onCollect(Role);
  return std::make_pair(Outcome, Moved);
}

} // namespace Executor
} // namespace WasmEdge
