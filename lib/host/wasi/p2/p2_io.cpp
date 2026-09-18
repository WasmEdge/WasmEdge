// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/defines.h"
#include "host/wasi/component/clocks.h"
#include "host/wasi/component/node.h"
#include "host/wasi/p2/io.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <climits>
#include <memory>
#include <string>
#include <utility>

namespace WasmEdge {
namespace Host {
namespace WasiP2 {

namespace {

constexpr uint64_t MaxChunk = 65536;
// The most a blocking write takes in one call.
constexpr uint64_t MaxBlockingWrite = 4096;

StreamError failed(__wasi_errno_t Errno, bool IsFile) noexcept {
  if (Errno == __WASI_ERRNO_PIPE || Errno == __WASI_ERRNO_CONNRESET) {
    return StreamError{true, {}};
  }
  return StreamError{false,
                     IoError{Errno, "errno " + std::to_string(Errno), IsFile}};
}

} // namespace

bool DeadlineSource::ready() noexcept {
  return WasiComponent::readClock(__WASI_CLOCKID_MONOTONIC).value_or(0) >=
         Deadline;
}

void DeadlineSource::addInterest(
    std::optional<std::chrono::steady_clock::time_point> &Until,
    std::vector<PollEntry> &) noexcept {
  const uint64_t Now =
      WasiComponent::readClock(__WASI_CLOCKID_MONOTONIC).value_or(0);
  const auto Wake =
      WasiComponent::getSteadyDeadline(Deadline > Now ? Deadline - Now : 0);
  Until = Until.has_value() ? std::min(*Until, Wake) : Wake;
}

PollSource *StreamReadySource::getStream() const noexcept {
  if (Output) {
    return Host.outputs().get(StreamRep);
  }
  return Host.inputs().get(StreamRep);
}

bool StreamReadySource::ready() noexcept {
  PollSource *Stream = getStream();
  return Stream == nullptr || Stream->ready();
}

void StreamReadySource::addInterest(
    std::optional<std::chrono::steady_clock::time_point> &Until,
    std::vector<PollEntry> &Entries) noexcept {
  if (PollSource *Stream = getStream()) {
    Stream->addInterest(Until, Entries);
  }
}

bool NodeReadySource::ready() noexcept {
  return Write ? Host.writable(*Node) : Host.readable(*Node);
}

void NodeReadySource::addInterest(
    std::optional<std::chrono::steady_clock::time_point> &,
    std::vector<PollEntry> &Entries) noexcept {
  if (auto Handle = Node->getNativeHandler()) {
    Entries.push_back(PollEntry{*Handle, Write, false});
  }
}

bool NodeInputStream::ready() noexcept {
  if (Ended || Kind == Mode::File) {
    return true;
  }
  return Host.readable(*Node);
}

void NodeInputStream::addInterest(
    std::optional<std::chrono::steady_clock::time_point> &,
    std::vector<PollEntry> &Entries) noexcept {
  if (Ended || Kind == Mode::File) {
    return;
  }
  if (auto Handle = Node->getNativeHandler()) {
    Entries.push_back(PollEntry{*Handle, false, false});
  }
}

StreamResult<std::vector<uint8_t>>
NodeInputStream::readNow(uint64_t Len) noexcept {
  std::vector<uint8_t> Buffer(static_cast<size_t>(std::min(Len, MaxChunk)));
  if (Buffer.empty()) {
    return Buffer;
  }
  std::array<Span<uint8_t>, 1> IOVs{Span<uint8_t>(Buffer)};
  __wasi_size_t Count = 0;
  WASI::WasiExpect<void> Res;
  switch (Kind) {
  case Mode::File:
    Res = Node->fdPread(IOVs, Position, Count);
    break;
  case Mode::Fd:
    Res = Node->fdRead(IOVs, Count);
    break;
  case Mode::Socket: {
    __wasi_roflags_t RoFlags = static_cast<__wasi_roflags_t>(0);
    Res =
        Node->sockRecv(IOVs, static_cast<__wasi_riflags_t>(0), Count, RoFlags);
    break;
  }
  }
  if (!Res) {
    if (WasiComponent::isPending(Res.error())) {
      return std::vector<uint8_t>();
    }
    Ended = true;
    return Unexpected<StreamError>(failed(Res.error(), Kind != Mode::Socket));
  }
  if (Count == 0) {
    Ended = true;
    return Unexpected<StreamError>(StreamError{true, {}});
  }
  Position += Count;
  Buffer.resize(Count);
  return Buffer;
}

StreamResult<std::vector<uint8_t>>
NodeInputStream::read(uint64_t Len) noexcept {
  if (Ended) {
    return Unexpected<StreamError>(StreamError{true, {}});
  }
  if (!ready()) {
    return std::vector<uint8_t>();
  }
  return readNow(Len);
}

NodeOutputStream::NodeOutputStream(IoHost &H, std::shared_ptr<WASI::VINode> N,
                                   Mode M, uint64_t Offset) noexcept
    : Host(H), Node(std::move(N)), Kind(M), Position(Offset),
      Ended(Node == nullptr) {}

WASI::WasiExpect<__wasi_size_t>
NodeOutputStream::writeNow(Span<const uint8_t> Data) noexcept {
  // A socket is written to once it is writable.
  if (Kind == Mode::Socket && !Host.writable(*Node)) {
    return WASI::WasiUnexpect(__WASI_ERRNO_AGAIN);
  }
  std::array<Span<const uint8_t>, 1> IOVs{Data};
  __wasi_size_t Written = 0;
  switch (Kind) {
  case Mode::File:
    EXPECTED_TRY(Node->fdPwrite(IOVs, Position, Written));
    break;
  case Mode::Append: {
    __wasi_filesize_t End = 0;
    EXPECTED_TRY(Node->fdSeek(0, __WASI_WHENCE_END, End));
    EXPECTED_TRY(Node->fdPwrite(IOVs, End, Written));
    break;
  }
  case Mode::Fd:
    // A standard stream takes all of it, so nothing waits for a later flush.
    EXPECTED_TRY(WasiComponent::writeAll(*Node, Data));
    Written = static_cast<__wasi_size_t>(Data.size());
    break;
  case Mode::Socket:
    EXPECTED_TRY(
        Node->sockSend(IOVs, static_cast<__wasi_siflags_t>(0), Written));
    break;
  }
  return Written;
}

bool NodeOutputStream::writePending() noexcept {
  size_t Done = 0;
  while (!Ended && Done < Pending.size()) {
    auto Written = writeNow(Span<const uint8_t>(Pending).subspan(Done));
    if (!Written) {
      if (WasiComponent::isPending(Written.error())) {
        break;
      }
      // The bytes left over are lost: that is a failure, not a close.
      Ended = true;
      Failure =
          IoError{Written.error(), "errno " + std::to_string(Written.error())};
    } else if (*Written == 0) {
      Ended = true;
      Failure = IoError{__WASI_ERRNO_PIPE, "closed before the flush"};
    } else {
      Position += *Written;
      Done += *Written;
    }
  }
  Pending.erase(Pending.begin(),
                Pending.begin() + static_cast<std::ptrdiff_t>(Done));
  // A closed stream ends once nothing is left to write.
  if (Closing && !Ended && Pending.empty()) {
    Ended = true;
    if (Kind == Mode::Socket) {
      Node->sockShutdown(__WASI_SDFLAGS_WR);
    }
  }
  return !Ended;
}

void NodeOutputStream::close() noexcept {
  Closing = true;
  writePending();
}

StreamError NodeOutputStream::getEndError() noexcept {
  if (!Failure) {
    return StreamError{true, {}};
  }
  StreamError Error{false, std::move(*Failure)};
  Failure.reset();
  return Error;
}

bool NodeOutputStream::ready() noexcept {
  if (Ended || Closing || Kind != Mode::Socket) {
    return true;
  }
  if (!writePending()) {
    return true;
  }
  return Pending.size() < MaxChunk;
}

bool NodeOutputStream::hasPending() noexcept {
  return writePending() && !Pending.empty();
}

void NodeOutputStream::addInterest(
    std::optional<std::chrono::steady_clock::time_point> &,
    std::vector<PollEntry> &Entries) noexcept {
  if (Ended || Kind != Mode::Socket) {
    return;
  }
  if (auto Handle = Node->getNativeHandler()) {
    Entries.push_back(PollEntry{*Handle, true, false});
  }
}

StreamResult<uint64_t> NodeOutputStream::checkWrite() noexcept {
  if (!writePending() || Closing) {
    return Unexpected<StreamError>(getEndError());
  }
  // The permit is the room left for bytes the node does not take at once.
  return MaxChunk - std::min<uint64_t>(Pending.size(), MaxChunk);
}

StreamResult<Runtime::Component::WitUnit>
NodeOutputStream::write(Span<const uint8_t> Data) noexcept {
  if (Ended || Closing) {
    return Unexpected<StreamError>(getEndError());
  }
  // What the node does not take now goes out once it is ready again.
  while (Pending.empty() && !Data.empty()) {
    auto Written = writeNow(Data);
    if (!Written) {
      if (WasiComponent::isPending(Written.error())) {
        break;
      }
      Ended = true;
      return Unexpected<StreamError>(
          failed(Written.error(), Kind != Mode::Socket));
    }
    if (*Written == 0) {
      Ended = true;
      return Unexpected<StreamError>(StreamError{true, {}});
    }
    Position += *Written;
    Data = Data.subspan(*Written);
  }
  Pending.insert(Pending.end(), Data.begin(), Data.end());
  return Runtime::Component::WitUnit{};
}

StreamResult<Runtime::Component::WitUnit> NodeOutputStream::flush() noexcept {
  if (!writePending()) {
    return Unexpected<StreamError>(getEndError());
  }
  return Runtime::Component::WitUnit{};
}

IoHost::IoHost(WasiComponent::Env &E) noexcept : Env(E) {}

Expect<std::vector<uint32_t>>
IoHost::poll(Runtime::Component::CallingFrame &Frame,
             Span<PollSource *const> Sources) noexcept {
  std::vector<uint32_t> Ready;
  while (true) {
    for (uint32_t I = 0; I < Sources.size(); ++I) {
      if (Sources[I] == nullptr || Sources[I]->ready()) {
        Ready.push_back(I);
      }
    }
    if (!Ready.empty()) {
      return Ready;
    }
    std::optional<std::chrono::steady_clock::time_point> Until;
    std::vector<PollEntry> Entries;
    for (PollSource *Source : Sources) {
      Source->addInterest(Until, Entries);
    }
    // A source with no handle and no deadline turns ready through a task.
    EXPECTED_TRY(Frame.waitAny(
        [Sources]() {
          return std::any_of(
              Sources.begin(), Sources.end(),
              [](PollSource *Source) { return Source->ready(); });
        },
        Until, std::move(Entries)));
    if (Frame.isCancelled()) {
      return Ready;
    }
  }
}

Expect<StreamResult<Runtime::Component::WitUnit>>
IoHost::write(Runtime::Component::CallingFrame &Frame, uint64_t Rep,
              Span<const uint8_t> Data, bool Blocking) noexcept {
  OutputStream *Stream = Outputs.get(Rep);
  if (Stream == nullptr) {
    return StreamResult<Runtime::Component::WitUnit>(
        Unexpected<StreamError>(StreamError{true, {}}));
  }
  if (Blocking && Data.size() > MaxBlockingWrite) {
    return Unexpect(ErrCode::Value::HostFuncError);
  }
  PollSource *Source = Stream;
  do {
    if (Blocking) {
      EXPECTED_TRY(poll(Frame, Span<PollSource *const>(&Source, 1)));
      if (Frame.isCancelled()) {
        return StreamResult<Runtime::Component::WitUnit>(
            Unexpected<StreamError>(StreamError{true, {}}));
      }
    }
    auto Permit = Stream->checkWrite();
    if (!Permit) {
      return StreamResult<Runtime::Component::WitUnit>(
          Unexpected<StreamError>(std::move(Permit.error())));
    }
    if (!Blocking && Data.size() > *Permit) {
      return Unexpect(ErrCode::Value::HostFuncError);
    }
    const auto Count =
        static_cast<size_t>(std::min<uint64_t>(*Permit, Data.size()));
    if (auto Res = Stream->write(Data.subspan(0, Count)); !Res) {
      return Res;
    }
    Data = Data.subspan(Count);
  } while (!Data.empty());
  if (Blocking) {
    return flush(Frame, Rep, true);
  }
  // Nobody may touch the stream again: a task writes out what is pending.
  if (!Stream->Flushing && Stream->hasPending()) {
    Stream->Flushing = true;
    Frame.spawn([this, Rep](Runtime::Component::CallingFrame &Spawned) {
      return runFlush(Spawned, Rep);
    });
  }
  return StreamResult<Runtime::Component::WitUnit>(
      Runtime::Component::WitUnit{});
}

Expect<StreamResult<Runtime::Component::WitUnit>>
IoHost::flush(Runtime::Component::CallingFrame &Frame, uint64_t Rep,
              bool Blocking) noexcept {
  OutputStream *Stream = Outputs.get(Rep);
  if (Stream == nullptr) {
    return StreamResult<Runtime::Component::WitUnit>(
        Unexpected<StreamError>(StreamError{true, {}}));
  }
  if (auto Res = Stream->flush(); !Res || !Blocking) {
    return Res;
  }
  while (Stream->hasPending()) {
    std::optional<std::chrono::steady_clock::time_point> Until;
    std::vector<PollEntry> Entries;
    Stream->addInterest(Until, Entries);
    EXPECTED_TRY(Frame.waitAny([Stream]() { return !Stream->hasPending(); },
                               Until, std::move(Entries)));
    if (Frame.isCancelled()) {
      break;
    }
  }
  // A stream that closed after it took everything flushed it.
  if (auto Permit = Stream->checkWrite(); !Permit && !Permit.error().Closed) {
    return StreamResult<Runtime::Component::WitUnit>(
        Unexpected<StreamError>(std::move(Permit.error())));
  }
  return StreamResult<Runtime::Component::WitUnit>(
      Runtime::Component::WitUnit{});
}

Expect<void> IoHost::runFlush(Runtime::Component::CallingFrame &Frame,
                              uint64_t Rep) noexcept {
  while (true) {
    // The stream may be dropped while the task parks.
    OutputStream *Stream = Outputs.get(Rep);
    if (Stream == nullptr) {
      return {};
    }
    if (!Stream->hasPending()) {
      Stream->Flushing = false;
      return {};
    }
    std::optional<std::chrono::steady_clock::time_point> Until;
    std::vector<PollEntry> Entries;
    Stream->addInterest(Until, Entries);
    EXPECTED_TRY(Frame.waitAny(nullptr, Until, std::move(Entries)));
    if (Frame.isCancelled()) {
      return {};
    }
  }
}

bool IoHost::readable(WASI::VINode &Node) noexcept {
  return WasiComponent::isReady(Node, false);
}

bool IoHost::writable(WASI::VINode &Node) noexcept {
  return WasiComponent::isReady(Node, true);
}

StreamErrorVal IoHost::errorValue(StreamError &&E) noexcept {
  if (E.Closed) {
    return StreamErrorVal{true, 0};
  }
  return StreamErrorVal{
      false, Errors.add(std::make_unique<IoError>(std::move(E.Error)))};
}

Expect<std::string> ErrorToDebugString::body(Runtime::Component::CallingFrame &,
                                             ErrorBorrow Self) {
  auto Err = Host.errors().get(Self.Rep);
  return Err ? Err->Message : std::string("unknown error");
}

Expect<bool> PollableReady::body(Runtime::Component::CallingFrame &,
                                 PollableBorrow Self) {
  auto Source = Host.pollables().get(Self.Rep);
  return !Source || Source->ready();
}

Expect<void> PollableBlock::body(Runtime::Component::CallingFrame &Frame,
                                 PollableBorrow Self) {
  PollSource *Source = Host.pollables().get(Self.Rep);
  EXPECTED_TRY(Host.poll(Frame, Span<PollSource *const>(&Source, 1)));
  return {};
}

Expect<std::vector<uint32_t>>
Poll::body(Runtime::Component::CallingFrame &Frame,
           std::vector<PollableBorrow> In) {
  if (In.empty()) {
    return Unexpect(ErrCode::Value::HostFuncError);
  }
  std::vector<PollSource *> Sources;
  Sources.reserve(In.size());
  for (const auto &Pollable : In) {
    Sources.push_back(Host.pollables().get(Pollable.Rep));
  }
  return Host.poll(Frame, Sources);
}

Expect<IoResult<std::vector<uint8_t>>>
InputRead::body(Runtime::Component::CallingFrame &Frame, InputBorrow Self,
                uint64_t Len) {
  auto Stream = Host.inputs().get(Self.Rep);
  if (!Stream) {
    return IoResult<std::vector<uint8_t>>(
        Unexpected<StreamErrorVal>(StreamErrorVal{true, 0}));
  }
  if (Blocking) {
    PollSource *Source = Stream;
    EXPECTED_TRY(Host.poll(Frame, Span<PollSource *const>(&Source, 1)));
  }
  auto Res = Stream->read(Len);
  if (!Res) {
    return IoResult<std::vector<uint8_t>>(
        Unexpected<StreamErrorVal>(Host.errorValue(std::move(Res.error()))));
  }
  return IoResult<std::vector<uint8_t>>(std::move(*Res));
}

Expect<IoResult<uint64_t>>
InputSkip::body(Runtime::Component::CallingFrame &Frame, InputBorrow Self,
                uint64_t Len) {
  auto Stream = Host.inputs().get(Self.Rep);
  if (!Stream) {
    return IoResult<uint64_t>(
        Unexpected<StreamErrorVal>(StreamErrorVal{true, 0}));
  }
  if (Blocking) {
    PollSource *Source = Stream;
    EXPECTED_TRY(Host.poll(Frame, Span<PollSource *const>(&Source, 1)));
  }
  auto Res = Stream->read(Len);
  if (!Res) {
    return IoResult<uint64_t>(
        Unexpected<StreamErrorVal>(Host.errorValue(std::move(Res.error()))));
  }
  return IoResult<uint64_t>(static_cast<uint64_t>(Res->size()));
}

Expect<Runtime::Component::Own<PollSource>>
InputSubscribe::body(Runtime::Component::CallingFrame &, InputBorrow Self) {
  return Runtime::Component::Own<PollSource>{Host.pollables().add(
      std::make_unique<StreamReadySource>(Host, Self.Rep, false))};
}

Expect<IoResult<uint64_t>>
OutputCheckWrite::body(Runtime::Component::CallingFrame &, OutputBorrow Self) {
  auto Stream = Host.outputs().get(Self.Rep);
  if (!Stream) {
    return IoResult<uint64_t>(
        Unexpected<StreamErrorVal>(StreamErrorVal{true, 0}));
  }
  auto Res = Stream->checkWrite();
  if (!Res) {
    return IoResult<uint64_t>(
        Unexpected<StreamErrorVal>(Host.errorValue(std::move(Res.error()))));
  }
  return IoResult<uint64_t>(*Res);
}

Expect<IoResult<Runtime::Component::WitUnit>>
OutputWrite::body(Runtime::Component::CallingFrame &Frame, OutputBorrow Self,
                  std::vector<uint8_t> Contents) {
  EXPECTED_TRY(auto Res, Host.write(Frame, Self.Rep, Contents, Blocking));
  if (!Res) {
    return IoResult<Runtime::Component::WitUnit>(
        Unexpected<StreamErrorVal>(Host.errorValue(std::move(Res.error()))));
  }
  return IoResult<Runtime::Component::WitUnit>(Runtime::Component::WitUnit{});
}

Expect<IoResult<Runtime::Component::WitUnit>>
OutputFlush::body(Runtime::Component::CallingFrame &Frame, OutputBorrow Self) {
  EXPECTED_TRY(auto Res, Host.flush(Frame, Self.Rep, Blocking));
  if (!Res) {
    return IoResult<Runtime::Component::WitUnit>(
        Unexpected<StreamErrorVal>(Host.errorValue(std::move(Res.error()))));
  }
  return IoResult<Runtime::Component::WitUnit>(Runtime::Component::WitUnit{});
}

Expect<Runtime::Component::Own<PollSource>>
OutputSubscribe::body(Runtime::Component::CallingFrame &, OutputBorrow Self) {
  return Runtime::Component::Own<PollSource>{Host.pollables().add(
      std::make_unique<StreamReadySource>(Host, Self.Rep, true))};
}

Expect<IoResult<Runtime::Component::WitUnit>>
OutputWriteZeroes::body(Runtime::Component::CallingFrame &Frame,
                        OutputBorrow Self, uint64_t Len) {
  auto Stream = Host.outputs().get(Self.Rep);
  if (!Stream) {
    return IoResult<Runtime::Component::WitUnit>(
        Unexpected<StreamErrorVal>(StreamErrorVal{true, 0}));
  }
  // The permit bounds the zeroes before they are made.
  uint64_t Limit = MaxBlockingWrite;
  if (!Blocking) {
    auto Permit = Stream->checkWrite();
    if (!Permit) {
      return IoResult<Runtime::Component::WitUnit>(Unexpected<StreamErrorVal>(
          Host.errorValue(std::move(Permit.error()))));
    }
    Limit = *Permit;
  }
  if (Len > Limit) {
    return Unexpect(ErrCode::Value::HostFuncError);
  }
  const std::vector<uint8_t> Zeroes(static_cast<size_t>(Len), 0);
  EXPECTED_TRY(auto Res, Host.write(Frame, Self.Rep, Zeroes, Blocking));
  if (!Res) {
    return IoResult<Runtime::Component::WitUnit>(
        Unexpected<StreamErrorVal>(Host.errorValue(std::move(Res.error()))));
  }
  return IoResult<Runtime::Component::WitUnit>(Runtime::Component::WitUnit{});
}

Expect<IoResult<uint64_t>>
OutputSplice::body(Runtime::Component::CallingFrame &Frame, OutputBorrow Self,
                   InputBorrow Src, uint64_t Len) {
  auto Out = Host.outputs().get(Self.Rep);
  auto In = Host.inputs().get(Src.Rep);
  if (!Out || !In) {
    return IoResult<uint64_t>(
        Unexpected<StreamErrorVal>(StreamErrorVal{true, 0}));
  }
  if (Blocking) {
    PollSource *Sink = Out;
    EXPECTED_TRY(Host.poll(Frame, Span<PollSource *const>(&Sink, 1)));
    PollSource *Source = In;
    EXPECTED_TRY(Host.poll(Frame, Span<PollSource *const>(&Source, 1)));
  }
  auto Permit = Out->checkWrite();
  if (!Permit) {
    return IoResult<uint64_t>(
        Unexpected<StreamErrorVal>(Host.errorValue(std::move(Permit.error()))));
  }
  auto Data = In->read(std::min(Len, *Permit));
  if (!Data) {
    return IoResult<uint64_t>(
        Unexpected<StreamErrorVal>(Host.errorValue(std::move(Data.error()))));
  }
  EXPECTED_TRY(auto Res, Host.write(Frame, Self.Rep, *Data, false));
  if (!Res) {
    return IoResult<uint64_t>(
        Unexpected<StreamErrorVal>(Host.errorValue(std::move(Res.error()))));
  }
  return IoResult<uint64_t>(static_cast<uint64_t>(Data->size()));
}

IoErrorInstance::IoErrorInstance(IoHost &Host)
    : ComponentInstance("wasi:io/error@0.2.12") {
  const uint32_t Idx = addHostResourceType<IoError>(
      [&Host](uint64_t Rep) { Host.errors().remove(Rep); });
  exportType("error", Idx);
  Host.ErrorType = *getTypeResource(Idx);
  addHostFunc("[method]error.to-debug-string",
              std::make_unique<ErrorToDebugString>(Host));
}

PollInstance::PollInstance(IoHost &Host)
    : ComponentInstance("wasi:io/poll@0.2.12") {
  const uint32_t Idx = addHostResourceType<PollSource>(
      [&Host](uint64_t Rep) { Host.pollables().remove(Rep); });
  exportType("pollable", Idx);
  Host.PollableType = *getTypeResource(Idx);
  addHostFunc("[method]pollable.ready", std::make_unique<PollableReady>(Host));
  addHostFunc("[method]pollable.block", std::make_unique<PollableBlock>(Host));
  addHostFunc("poll", std::make_unique<Poll>(Host));
}

StreamsInstance::StreamsInstance(IoHost &Host)
    : ComponentInstance("wasi:io/streams@0.2.12") {
  exportType("error", addSharedResourceType<IoError>(Host.ErrorType));
  exportType("pollable", addSharedResourceType<PollSource>(Host.PollableType));
  const uint32_t InputIdx = addHostResourceType<InputStream>(
      [&Host](uint64_t Rep) { Host.inputs().remove(Rep); });
  exportType("input-stream", InputIdx);
  Host.InputType = *getTypeResource(InputIdx);
  const uint32_t OutputIdx = addHostResourceType<OutputStream>(
      [&Host](uint64_t Rep) { Host.outputs().remove(Rep); });
  exportType("output-stream", OutputIdx);
  Host.OutputType = *getTypeResource(OutputIdx);
  exportType("stream-error",
             Runtime::Component::Wit<StreamErrorVal>::type(getTypeMinter())
                 .getTypeIndex());
  addHostFunc("[method]input-stream.read",
              std::make_unique<InputRead>(Host, false));
  addHostFunc("[method]input-stream.blocking-read",
              std::make_unique<InputRead>(Host, true));
  addHostFunc("[method]input-stream.skip",
              std::make_unique<InputSkip>(Host, false));
  addHostFunc("[method]input-stream.blocking-skip",
              std::make_unique<InputSkip>(Host, true));
  addHostFunc("[method]input-stream.subscribe",
              std::make_unique<InputSubscribe>(Host));
  addHostFunc("[method]output-stream.check-write",
              std::make_unique<OutputCheckWrite>(Host));
  addHostFunc("[method]output-stream.write",
              std::make_unique<OutputWrite>(Host, false));
  addHostFunc("[method]output-stream.blocking-write-and-flush",
              std::make_unique<OutputWrite>(Host, true));
  addHostFunc("[method]output-stream.flush",
              std::make_unique<OutputFlush>(Host, false));
  addHostFunc("[method]output-stream.blocking-flush",
              std::make_unique<OutputFlush>(Host, true));
  addHostFunc("[method]output-stream.subscribe",
              std::make_unique<OutputSubscribe>(Host));
  addHostFunc("[method]output-stream.write-zeroes",
              std::make_unique<OutputWriteZeroes>(Host, false));
  addHostFunc("[method]output-stream.blocking-write-zeroes-and-flush",
              std::make_unique<OutputWriteZeroes>(Host, true));
  addHostFunc("[method]output-stream.splice",
              std::make_unique<OutputSplice>(Host, false));
  addHostFunc("[method]output-stream.blocking-splice",
              std::make_unique<OutputSplice>(Host, true));
}

std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newIoInstances(IoHost &Host) {
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>> Out;
  Out.push_back(std::make_unique<IoErrorInstance>(Host));
  Out.push_back(std::make_unique<PollInstance>(Host));
  Out.push_back(std::make_unique<StreamsInstance>(Host));
  return Out;
}

std::tuple<Runtime::Component::Own<InputStream>,
           Runtime::Component::Own<OutputStream>>
IoHost::socketStreams(const std::shared_ptr<WASI::VINode> &Node) noexcept {
  auto In = std::make_unique<NodeInputStream>(*this, Node,
                                              NodeInputStream::Mode::Socket);
  auto Out = std::make_unique<NodeOutputStream>(*this, Node,
                                                NodeOutputStream::Mode::Socket);
  return {Runtime::Component::Own<InputStream>{inputs().add(std::move(In))},
          Runtime::Component::Own<OutputStream>{outputs().add(std::move(Out))}};
}

Runtime::Component::Own<PollSource>
IoHost::readySource(const std::shared_ptr<WASI::VINode> &Node, bool Active,
                    bool Write) noexcept {
  std::unique_ptr<PollSource> Source;
  if (Active) {
    Source = std::make_unique<NodeReadySource>(*this, Node, Write);
  } else {
    Source = std::make_unique<AlwaysReady>();
  }
  return Runtime::Component::Own<PollSource>{
      pollables().add(std::move(Source))};
}

} // namespace WasiP2
} // namespace Host
} // namespace WasmEdge
