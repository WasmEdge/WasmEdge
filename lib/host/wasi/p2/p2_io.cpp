// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/defines.h"
#include "common/spdlog.h"
#include "host/wasi/component/clocks.h"
#include "host/wasi/component/node.h"
#include "host/wasi/p2/io.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <climits>
#include <functional>
#include <memory>
#include <string>
#include <utility>

using namespace std::literals;

namespace WasmEdge {
namespace Host {
namespace WasiP2 {

namespace {

// Answer with Error; none is a closed stream.
template <typename T>
StreamResult<T> fail(std::optional<IoError> Error) noexcept {
  return StreamResult<T>(Unexpected<std::optional<IoError>>(std::move(Error)));
}

// The most one read or one write moves.
constexpr uint64_t MaxChunk = 65536;
// The most a blocking write takes in one call.
constexpr uint64_t MaxBlockingWrite = 4096;
// The time the bytes of dropped streams get to leave when the host goes.
constexpr std::chrono::seconds DropGrace{30};

// The error of a failed transfer; none for a closed pipe.
std::optional<IoError> getStreamError(__wasi_errno_t Errno,
                                      bool IsFile) noexcept {
  if (Errno == __WASI_ERRNO_PIPE) {
    return std::nullopt;
  }
  // A file that is not open for the direction is a bad descriptor.
  if (IsFile && Errno == __WASI_ERRNO_NOTCAPABLE) {
    Errno = __WASI_ERRNO_BADF;
  }
  return IoError{Errno, "errno " + std::to_string(Errno), IsFile};
}

} // namespace

IoHost::IoHost(WASI::Environ &HostEnv) noexcept : Env(HostEnv) {}

IoHost::~IoHost() noexcept {
  const auto Until = std::chrono::steady_clock::now() + DropGrace;
  while (true) {
    drainOutputs();
    std::optional<std::chrono::steady_clock::time_point> Deadline;
    std::vector<PollEntry> Entries;
    for (const auto &Dropped : DroppedOutputs) {
      Dropped.second->addInterest(Deadline, Entries);
    }
    if (Entries.empty() || std::chrono::steady_clock::now() >= Until) {
      return;
    }
    Poll::wait(Entries, Until);
  }
}

std::tuple<Runtime::Component::Own<InputStream>,
           Runtime::Component::Own<OutputStream>>
IoHost::newSocketStreams(const std::shared_ptr<WASI::VINode> &Node) noexcept {
  auto Input = std::make_unique<NodeInputStream>(Node, InputKind::Socket);
  auto Output = std::make_unique<NodeOutputStream>(Node, OutputKind::Socket);
  return {
      Runtime::Component::Own<InputStream>{Inputs.add(std::move(Input))},
      Runtime::Component::Own<OutputStream>{Outputs.add(std::move(Output))}};
}

void IoHost::removeInput(uint64_t Rep) noexcept {
  Inputs.remove(Rep);
  countDrop();
}

void IoHost::removeOutput(uint64_t Rep) noexcept {
  countDrop();
  // What the guest saw written is still sent: the waits of the host go on
  // with a stream that is not drained yet.
  if (auto Stream = Outputs.remove(Rep); Stream && Stream->drain()) {
    DroppedOutputs.emplace_back(Rep, std::move(Stream));
  }
}

bool IoHost::closeOutput(uint64_t Rep) noexcept {
  OutputStream *Stream = Outputs.get(Rep);
  for (const auto &Dropped : DroppedOutputs) {
    if (Dropped.first == Rep) {
      Stream = Dropped.second.get();
    }
  }
  if (Stream == nullptr) {
    return false;
  }
  Stream->close();
  return true;
}

void IoHost::drainOutputs() noexcept {
  PendingOutputs.erase(
      std::remove_if(PendingOutputs.begin(), PendingOutputs.end(),
                     [this](uint64_t Rep) {
                       OutputStream *Stream = Outputs.get(Rep);
                       return Stream == nullptr || !Stream->drain();
                     }),
      PendingOutputs.end());
  DroppedOutputs.erase(std::remove_if(DroppedOutputs.begin(),
                                      DroppedOutputs.end(),
                                      [](const auto &Dropped) {
                                        return !Dropped.second->drain();
                                      }),
                       DroppedOutputs.end());
}

Expect<std::vector<uint32_t>>
IoHost::poll(Runtime::Component::CallingFrame &Frame,
             Span<PollSource *const> Sources) noexcept {
  // A deadline that was due when it was made lets the host tasks run first.
  bool IsYielding = false;
  for (PollSource *Source : Sources) {
    IsYielding = (Source != nullptr && Source->takeYield()) || IsYielding;
  }
  if (IsYielding) {
    EXPECTED_TRY(Frame.waitAny(nullptr, std::nullopt, {}));
  }
  std::vector<uint32_t> Ready;
  while (true) {
    drainOutputs();
    for (uint32_t I = 0; I < Sources.size(); ++I) {
      if (Sources[I] == nullptr || Sources[I]->isReady()) {
        Ready.push_back(I);
      }
    }
    if (!Ready.empty()) {
      return Ready;
    }
    std::optional<std::chrono::steady_clock::time_point> Until;
    std::vector<PollEntry> Entries;
    // A source with no handle and no deadline turns ready through a task.
    std::vector<PollSource *> Silent;
    for (PollSource *Source : Sources) {
      const size_t NumEntries = Entries.size();
      const bool HasDeadline = Until.has_value();
      Source->addInterest(Until, Entries);
      if (Entries.size() == NumEntries && Until.has_value() == HasDeadline) {
        Silent.push_back(Source);
      }
    }
    // The streams that still hold bytes go on while the guest waits.
    for (const uint64_t Rep : PendingOutputs) {
      Outputs.get(Rep)->addInterest(Until, Entries);
    }
    for (const auto &Dropped : DroppedOutputs) {
      Dropped.second->addInterest(Until, Entries);
    }
    // A drop wakes the wait; the pollable of a source that went is ready.
    std::function<bool()> IsReady = [this, Seen = Drops,
                                     Waited = std::move(Silent)]() {
      return Drops != Seen ||
             std::any_of(Waited.begin(), Waited.end(),
                         [](PollSource *Source) { return Source->isReady(); });
    };
    EXPECTED_TRY(Frame.waitAny(std::move(IsReady), Until, std::move(Entries)));
  }
}

Expect<StreamResult<std::vector<uint8_t>>>
IoHost::read(Runtime::Component::CallingFrame *Waiting, uint64_t Rep,
             uint64_t Len) noexcept {
  InputStream *Stream = Inputs.get(Rep);
  if (Stream == nullptr) {
    return fail<std::vector<uint8_t>>(std::nullopt);
  }
  auto Res = Stream->read(Len);
  // A blocking read of some bytes waits until the stream has one, or ends.
  while (Waiting != nullptr && Len > 0 && Res && Res->empty()) {
    PollSource *Source = Stream;
    EXPECTED_TRY(poll(*Waiting, Span<PollSource *const>(&Source, 1)));
    Res = Stream->read(Len);
  }
  return Res;
}

Expect<StreamResult<Runtime::Component::WitUnit>>
IoHost::write(Runtime::Component::CallingFrame *Waiting, uint64_t Rep,
              Span<const uint8_t> Data) noexcept {
  OutputStream *Stream = Outputs.get(Rep);
  if (Stream == nullptr) {
    return fail<Runtime::Component::WitUnit>(std::nullopt);
  }
  if (Waiting != nullptr && Data.size() > MaxBlockingWrite) {
    spdlog::error(ErrCode::Value::HostFuncError);
    spdlog::error("    a blocking write takes at most {} bytes: {}"sv,
                  MaxBlockingWrite, Data.size());
    return Unexpect(ErrCode::Value::HostFuncError);
  }
  PollSource *Source = Stream;
  do {
    if (Waiting != nullptr) {
      EXPECTED_TRY(poll(*Waiting, Span<PollSource *const>(&Source, 1)));
    }
    auto Permit = Stream->checkWrite();
    if (!Permit) {
      return fail<Runtime::Component::WitUnit>(std::move(Permit.error()));
    }
    if (Waiting == nullptr && Data.size() > *Permit) {
      spdlog::error(ErrCode::Value::HostFuncError);
      spdlog::error("    a write of {} bytes over the permit of {}"sv,
                    Data.size(), *Permit);
      return Unexpect(ErrCode::Value::HostFuncError);
    }
    const auto Count =
        static_cast<size_t>(std::min<uint64_t>(*Permit, Data.size()));
    if (auto Res = Stream->write(Data.subspan(0, Count)); !Res) {
      return Res;
    }
    Data = Data.subspan(Count);
  } while (!Data.empty());
  if (Waiting != nullptr) {
    // A stream that closed while its bytes left says so at the next call.
    EXPECTED_TRY(auto Flushed, flush(Waiting, Rep));
    if (!Flushed && Flushed.error().has_value()) {
      return Flushed;
    }
    return StreamResult<Runtime::Component::WitUnit>(
        Runtime::Component::WitUnit{});
  }
  if (Stream->drain() && std::find(PendingOutputs.begin(), PendingOutputs.end(),
                                   Rep) == PendingOutputs.end()) {
    PendingOutputs.push_back(Rep);
  }
  return StreamResult<Runtime::Component::WitUnit>(
      Runtime::Component::WitUnit{});
}

Expect<StreamResult<Runtime::Component::WitUnit>>
IoHost::writeZeroes(Runtime::Component::CallingFrame *Waiting, uint64_t Rep,
                    uint64_t Len) noexcept {
  OutputStream *Stream = Outputs.get(Rep);
  if (Stream == nullptr) {
    return fail<Runtime::Component::WitUnit>(std::nullopt);
  }
  // The permit bounds the zeroes before they are made.
  uint64_t Limit = MaxBlockingWrite;
  if (Waiting == nullptr) {
    auto Permit = Stream->checkWrite();
    if (!Permit) {
      return fail<Runtime::Component::WitUnit>(std::move(Permit.error()));
    }
    Limit = *Permit;
  }
  if (Len > Limit) {
    spdlog::error(ErrCode::Value::HostFuncError);
    spdlog::error("    {} zeroes over the permit of {}"sv, Len, Limit);
    return Unexpect(ErrCode::Value::HostFuncError);
  }
  const std::vector<uint8_t> Zeroes(static_cast<size_t>(Len), 0);
  return write(Waiting, Rep, Zeroes);
}

Expect<StreamResult<Runtime::Component::WitUnit>>
IoHost::flush(Runtime::Component::CallingFrame *Waiting,
              uint64_t Rep) noexcept {
  OutputStream *Stream = Outputs.get(Rep);
  if (Stream == nullptr) {
    return fail<Runtime::Component::WitUnit>(std::nullopt);
  }
  if (auto Res = Stream->flush(); !Res || Waiting == nullptr) {
    return Res;
  }
  while (Stream->drain()) {
    std::optional<std::chrono::steady_clock::time_point> Until;
    std::vector<PollEntry> Entries;
    Stream->addInterest(Until, Entries);
    EXPECTED_TRY(Waiting->waitAny(nullptr, Until, std::move(Entries)));
  }
  // The flush is over once the stream takes writes again.
  PollSource *Source = Stream;
  EXPECTED_TRY(poll(*Waiting, Span<PollSource *const>(&Source, 1)));
  if (auto Permit = Stream->checkWrite(); !Permit) {
    return fail<Runtime::Component::WitUnit>(std::move(Permit.error()));
  }
  return StreamResult<Runtime::Component::WitUnit>(
      Runtime::Component::WitUnit{});
}

Expect<StreamResult<uint64_t>>
IoHost::splice(Runtime::Component::CallingFrame *Waiting, uint64_t Rep,
               uint64_t SrcRep, uint64_t Len) noexcept {
  OutputStream *Output = Outputs.get(Rep);
  InputStream *Input = Inputs.get(SrcRep);
  if (Output == nullptr || Input == nullptr) {
    return fail<uint64_t>(std::nullopt);
  }
  if (Waiting != nullptr) {
    PollSource *Sink = Output;
    EXPECTED_TRY(poll(*Waiting, Span<PollSource *const>(&Sink, 1)));
    PollSource *Source = Input;
    EXPECTED_TRY(poll(*Waiting, Span<PollSource *const>(&Source, 1)));
  }
  auto Permit = Output->checkWrite();
  if (!Permit) {
    return fail<uint64_t>(std::move(Permit.error()));
  }
  auto Data = Input->read(std::min(Len, *Permit));
  if (!Data) {
    return fail<uint64_t>(std::move(Data.error()));
  }
  EXPECTED_TRY(auto Res, write(nullptr, Rep, *Data));
  if (!Res) {
    return fail<uint64_t>(std::move(Res.error()));
  }
  return StreamResult<uint64_t>(static_cast<uint64_t>(Data->size()));
}

StreamErrorVal IoHost::newErrorValue(std::optional<IoError> &&Error) noexcept {
  if (!Error) {
    return StreamErrorVal{};
  }
  return StreamErrorVal{
      Errors.add(std::make_unique<IoError>(std::move(*Error)))};
}

DeadlineSource::DeadlineSource(uint64_t Deadline) noexcept
    : Deadline(Deadline),
      IsYielding(
          WasiComponent::getClockTime(__WASI_CLOCKID_MONOTONIC).value_or(0) >=
          Deadline) {}

bool DeadlineSource::isReady() noexcept {
  return WasiComponent::getClockTime(__WASI_CLOCKID_MONOTONIC).value_or(0) >=
         Deadline;
}

void DeadlineSource::addInterest(
    std::optional<std::chrono::steady_clock::time_point> &Until,
    std::vector<PollEntry> &) noexcept {
  const uint64_t Now =
      WasiComponent::getClockTime(__WASI_CLOCKID_MONOTONIC).value_or(0);
  const auto Wake =
      WasiComponent::getSteadyDeadline(Deadline > Now ? Deadline - Now : 0);
  Until = Until.has_value() ? std::min(*Until, Wake) : Wake;
}

bool StreamReadySource::isReady() noexcept {
  PollSource *Stream = getStream();
  return Stream == nullptr || Stream->isReady();
}

void StreamReadySource::addInterest(
    std::optional<std::chrono::steady_clock::time_point> &Until,
    std::vector<PollEntry> &Entries) noexcept {
  if (PollSource *Stream = getStream()) {
    Stream->addInterest(Until, Entries);
  }
}

PollSource *StreamReadySource::getStream() const noexcept {
  if (IsOutput) {
    return Io.getOutputs().get(StreamRep);
  }
  return Io.getInputs().get(StreamRep);
}

bool NodeInputStream::isReady() noexcept {
  if (IsEnded || Kind == InputKind::File) {
    return true;
  }
  return WasiComponent::isReady(*Node, false);
}

void NodeInputStream::addInterest(
    std::optional<std::chrono::steady_clock::time_point> &,
    std::vector<PollEntry> &Entries) noexcept {
  if (IsEnded || Kind == InputKind::File) {
    return;
  }
  if (auto Handle = Node->getNativeHandler()) {
    Entries.push_back(PollEntry{*Handle, false, false});
  }
}

StreamResult<std::vector<uint8_t>>
NodeInputStream::read(uint64_t Len) noexcept {
  if (IsEnded) {
    return Unexpected<std::optional<IoError>>(std::nullopt);
  }
  // A standard stream may block: it is read once it has something.
  if (Kind == InputKind::Fd && !isReady()) {
    return std::vector<uint8_t>();
  }
  return readNow(Len);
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
  case InputKind::File:
    Res = Node->fdPread(IOVs, Position, Count);
    break;
  case InputKind::Fd:
    Res = Node->fdRead(IOVs, Count);
    break;
  case InputKind::Socket: {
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
    IsEnded = true;
    return Unexpected<std::optional<IoError>>(
        getStreamError(Res.error(), Kind != InputKind::Socket));
  }
  if (Count == 0) {
    IsEnded = true;
    return Unexpected<std::optional<IoError>>(std::nullopt);
  }
  Position += Count;
  Buffer.resize(Count);
  return Buffer;
}

bool NodeOutputStream::isReady() noexcept {
  if (IsEnded || IsClosing || Kind != OutputKind::Socket) {
    return true;
  }
  return Pending.empty() && WasiComponent::isReady(*Node, true);
}

void NodeOutputStream::addInterest(
    std::optional<std::chrono::steady_clock::time_point> &,
    std::vector<PollEntry> &Entries) noexcept {
  if (IsEnded || Kind != OutputKind::Socket) {
    return;
  }
  if (auto Handle = Node->getNativeHandler()) {
    Entries.push_back(PollEntry{*Handle, true, false});
  }
}

StreamResult<uint64_t> NodeOutputStream::checkWrite() noexcept {
  if (!writePending() || IsClosing) {
    return Unexpected<std::optional<IoError>>(
        std::exchange(Failure, std::nullopt));
  }
  // Nothing is taken while the last write is on its way.
  return isReady() ? MaxChunk : UINT64_C(0);
}

StreamResult<Runtime::Component::WitUnit>
NodeOutputStream::write(Span<const uint8_t> Data) noexcept {
  if (IsEnded || IsClosing) {
    return Unexpected<std::optional<IoError>>(
        std::exchange(Failure, std::nullopt));
  }
  // What the node does not take now goes out once it is ready again.
  while (Pending.empty() && !Data.empty()) {
    auto Written = writeNow(Data);
    if (!Written) {
      if (WasiComponent::isPending(Written.error())) {
        break;
      }
      IsEnded = true;
      return Unexpected<std::optional<IoError>>(
          getStreamError(Written.error(), Kind != OutputKind::Socket));
    }
    if (*Written == 0) {
      IsEnded = true;
      return Unexpected<std::optional<IoError>>(std::nullopt);
    }
    Position += *Written;
    Data = Data.subspan(*Written);
  }
  Pending.insert(Pending.end(), Data.begin(), Data.end());
  return Runtime::Component::WitUnit{};
}

StreamResult<Runtime::Component::WitUnit> NodeOutputStream::flush() noexcept {
  if (!writePending()) {
    return Unexpected<std::optional<IoError>>(
        std::exchange(Failure, std::nullopt));
  }
  return Runtime::Component::WitUnit{};
}

bool NodeOutputStream::drain() noexcept {
  return writePending() && !Pending.empty();
}

void NodeOutputStream::close() noexcept {
  IsClosing = true;
  writePending();
}

WASI::WasiExpect<__wasi_size_t>
NodeOutputStream::writeNow(Span<const uint8_t> Data) noexcept {
  std::array<Span<const uint8_t>, 1> IOVs{Data};
  __wasi_size_t Written = 0;
  switch (Kind) {
  case OutputKind::File:
    EXPECTED_TRY(Node->fdPwrite(IOVs, Position, Written));
    break;
  case OutputKind::Append: {
    __wasi_filesize_t End = 0;
    EXPECTED_TRY(Node->fdSeek(0, __WASI_WHENCE_END, End));
    EXPECTED_TRY(Node->fdPwrite(IOVs, End, Written));
    break;
  }
  case OutputKind::Fd:
    // A standard stream takes all of it, so nothing waits for a later flush.
    EXPECTED_TRY(WasiComponent::writeAll(*Node, Data));
    Written = static_cast<__wasi_size_t>(Data.size());
    break;
  case OutputKind::Socket:
    EXPECTED_TRY(
        Node->sockSend(IOVs, static_cast<__wasi_siflags_t>(0), Written));
    break;
  }
  return Written;
}

bool NodeOutputStream::writePending() noexcept {
  size_t Done = 0;
  while (!IsEnded && Done < Pending.size()) {
    auto Written = writeNow(Span<const uint8_t>(Pending).subspan(Done));
    if (!Written) {
      if (WasiComponent::isPending(Written.error())) {
        break;
      }
      // A broken pipe closes the stream; another error fails it.
      IsEnded = true;
      Failure = getStreamError(Written.error(), Kind != OutputKind::Socket);
    } else if (*Written == 0) {
      IsEnded = true;
    } else {
      Position += *Written;
      Done += *Written;
    }
  }
  Pending.erase(Pending.begin(),
                Pending.begin() + static_cast<std::ptrdiff_t>(Done));
  // A closed stream ends once nothing is left to write.
  if (IsClosing && !IsEnded && Pending.empty()) {
    IsEnded = true;
    if (Kind == OutputKind::Socket) {
      Node->sockShutdown(__WASI_SDFLAGS_WR);
    }
  }
  return !IsEnded;
}

Expect<std::string>
ErrorToDebugString::body(const Runtime::Component::CallingFrame &,
                         Runtime::Component::Borrow<IoError> Self) {
  auto *Error = Io.getErrors().get(Self.Rep);
  return Error ? Error->Message : std::string("unknown error");
}

Expect<bool> PollableReady::body(const Runtime::Component::CallingFrame &,
                                 Runtime::Component::Borrow<PollSource> Self) {
  auto *Source = Io.getPollables().get(Self.Rep);
  // A guest that only asks, and never waits, still sees its writes go out.
  Io.drainOutputs();
  return !Source || Source->isReady();
}

Expect<void> PollableBlock::body(Runtime::Component::CallingFrame &Frame,
                                 Runtime::Component::Borrow<PollSource> Self) {
  PollSource *Source = Io.getPollables().get(Self.Rep);
  EXPECTED_TRY(Io.poll(Frame, Span<PollSource *const>(&Source, 1)));
  return {};
}

Expect<std::vector<uint32_t>>
PollPollables::body(Runtime::Component::CallingFrame &Frame,
                    std::vector<Runtime::Component::Borrow<PollSource>> In) {
  if (In.empty()) {
    spdlog::error(ErrCode::Value::HostFuncError);
    spdlog::error("    a poll of no pollable"sv);
    return Unexpect(ErrCode::Value::HostFuncError);
  }
  std::vector<PollSource *> Sources;
  Sources.reserve(In.size());
  for (const auto &Pollable : In) {
    Sources.push_back(Io.getPollables().get(Pollable.Rep));
  }
  return Io.poll(Frame, Sources);
}

Expect<IoResult<std::vector<uint8_t>>>
InputStreamRead::body(const Runtime::Component::CallingFrame &,
                      Runtime::Component::Borrow<InputStream> Self,
                      uint64_t Len) {
  EXPECTED_TRY(auto Res, Io.read(nullptr, Self.Rep, Len));
  return Io.newIoResult(std::move(Res));
}

Expect<IoResult<std::vector<uint8_t>>>
InputStreamBlockingRead::body(Runtime::Component::CallingFrame &Frame,
                              Runtime::Component::Borrow<InputStream> Self,
                              uint64_t Len) {
  EXPECTED_TRY(auto Res, Io.read(&Frame, Self.Rep, Len));
  return Io.newIoResult(std::move(Res));
}

Expect<IoResult<uint64_t>>
InputStreamSkip::body(const Runtime::Component::CallingFrame &,
                      Runtime::Component::Borrow<InputStream> Self,
                      uint64_t Len) {
  EXPECTED_TRY(auto Res, Io.read(nullptr, Self.Rep, Len));
  if (!Res) {
    return IoResult<uint64_t>(
        Unexpected<StreamErrorVal>(Io.newErrorValue(std::move(Res.error()))));
  }
  return IoResult<uint64_t>(static_cast<uint64_t>(Res->size()));
}

Expect<IoResult<uint64_t>>
InputStreamBlockingSkip::body(Runtime::Component::CallingFrame &Frame,
                              Runtime::Component::Borrow<InputStream> Self,
                              uint64_t Len) {
  EXPECTED_TRY(auto Res, Io.read(&Frame, Self.Rep, Len));
  if (!Res) {
    return IoResult<uint64_t>(
        Unexpected<StreamErrorVal>(Io.newErrorValue(std::move(Res.error()))));
  }
  return IoResult<uint64_t>(static_cast<uint64_t>(Res->size()));
}

Expect<Runtime::Component::Own<PollSource>>
InputStreamSubscribe::body(const Runtime::Component::CallingFrame &,
                           Runtime::Component::Borrow<InputStream> Self) {
  return Runtime::Component::Own<PollSource>{Io.getPollables().add(
      std::make_unique<StreamReadySource>(Io, Self.Rep, false))};
}

Expect<IoResult<uint64_t>>
OutputStreamCheckWrite::body(const Runtime::Component::CallingFrame &,
                             Runtime::Component::Borrow<OutputStream> Self) {
  auto *Stream = Io.getOutputs().get(Self.Rep);
  if (!Stream) {
    return IoResult<uint64_t>(Unexpected<StreamErrorVal>(StreamErrorVal{}));
  }
  return Io.newIoResult(Stream->checkWrite());
}

Expect<IoResult<Runtime::Component::WitUnit>>
OutputStreamWrite::body(const Runtime::Component::CallingFrame &,
                        Runtime::Component::Borrow<OutputStream> Self,
                        std::vector<uint8_t> Contents) {
  EXPECTED_TRY(auto Res, Io.write(nullptr, Self.Rep, Contents));
  return Io.newIoResult(std::move(Res));
}

Expect<IoResult<Runtime::Component::WitUnit>>
OutputStreamBlockingWriteAndFlush::body(
    Runtime::Component::CallingFrame &Frame,
    Runtime::Component::Borrow<OutputStream> Self,
    std::vector<uint8_t> Contents) {
  EXPECTED_TRY(auto Res, Io.write(&Frame, Self.Rep, Contents));
  return Io.newIoResult(std::move(Res));
}

Expect<IoResult<Runtime::Component::WitUnit>>
OutputStreamFlush::body(const Runtime::Component::CallingFrame &,
                        Runtime::Component::Borrow<OutputStream> Self) {
  EXPECTED_TRY(auto Res, Io.flush(nullptr, Self.Rep));
  return Io.newIoResult(std::move(Res));
}

Expect<IoResult<Runtime::Component::WitUnit>>
OutputStreamBlockingFlush::body(Runtime::Component::CallingFrame &Frame,
                                Runtime::Component::Borrow<OutputStream> Self) {
  EXPECTED_TRY(auto Res, Io.flush(&Frame, Self.Rep));
  return Io.newIoResult(std::move(Res));
}

Expect<Runtime::Component::Own<PollSource>>
OutputStreamSubscribe::body(const Runtime::Component::CallingFrame &,
                            Runtime::Component::Borrow<OutputStream> Self) {
  return Runtime::Component::Own<PollSource>{Io.getPollables().add(
      std::make_unique<StreamReadySource>(Io, Self.Rep, true))};
}

Expect<IoResult<Runtime::Component::WitUnit>>
OutputStreamWriteZeroes::body(const Runtime::Component::CallingFrame &,
                              Runtime::Component::Borrow<OutputStream> Self,
                              uint64_t Len) {
  EXPECTED_TRY(auto Res, Io.writeZeroes(nullptr, Self.Rep, Len));
  return Io.newIoResult(std::move(Res));
}

Expect<IoResult<Runtime::Component::WitUnit>>
OutputStreamBlockingWriteZeroesAndFlush::body(
    Runtime::Component::CallingFrame &Frame,
    Runtime::Component::Borrow<OutputStream> Self, uint64_t Len) {
  EXPECTED_TRY(auto Res, Io.writeZeroes(&Frame, Self.Rep, Len));
  return Io.newIoResult(std::move(Res));
}

Expect<IoResult<uint64_t>>
OutputStreamSplice::body(const Runtime::Component::CallingFrame &,
                         Runtime::Component::Borrow<OutputStream> Self,
                         Runtime::Component::Borrow<InputStream> Src,
                         uint64_t Len) {
  EXPECTED_TRY(auto Res, Io.splice(nullptr, Self.Rep, Src.Rep, Len));
  return Io.newIoResult(std::move(Res));
}

Expect<IoResult<uint64_t>>
OutputStreamBlockingSplice::body(Runtime::Component::CallingFrame &Frame,
                                 Runtime::Component::Borrow<OutputStream> Self,
                                 Runtime::Component::Borrow<InputStream> Src,
                                 uint64_t Len) {
  EXPECTED_TRY(auto Res, Io.splice(&Frame, Self.Rep, Src.Rep, Len));
  return Io.newIoResult(std::move(Res));
}

IoErrorInstance::IoErrorInstance(IoHost &HostIo)
    : ComponentInstance("wasi:io/error@0.2.12") {
  const uint32_t Idx = addHostResourceType<IoError>(
      [&HostIo](uint64_t Rep) { HostIo.getErrors().remove(Rep); });
  exportType("error", Idx);
  HostIo.ErrorType = *getTypeResource(Idx);
  addHostFunc("[method]error.to-debug-string",
              std::make_unique<ErrorToDebugString>(HostIo));
}

PollInstance::PollInstance(IoHost &HostIo)
    : ComponentInstance("wasi:io/poll@0.2.12") {
  const uint32_t Idx = addHostResourceType<PollSource>(
      [&HostIo](uint64_t Rep) { HostIo.getPollables().remove(Rep); });
  exportType("pollable", Idx);
  HostIo.PollableType = *getTypeResource(Idx);
  addHostFunc("[method]pollable.ready",
              std::make_unique<PollableReady>(HostIo));
  addHostFunc("[method]pollable.block",
              std::make_unique<PollableBlock>(HostIo));
  addHostFunc("poll", std::make_unique<PollPollables>(HostIo));
}

StreamsInstance::StreamsInstance(IoHost &HostIo)
    : ComponentInstance("wasi:io/streams@0.2.12") {
  exportType("error", addSharedResourceType<IoError>(HostIo.ErrorType));
  exportType("pollable",
             addSharedResourceType<PollSource>(HostIo.PollableType));
  const uint32_t InputIdx = addHostResourceType<InputStream>(
      [&HostIo](uint64_t Rep) { HostIo.removeInput(Rep); });
  exportType("input-stream", InputIdx);
  HostIo.InputType = *getTypeResource(InputIdx);
  const uint32_t OutputIdx = addHostResourceType<OutputStream>(
      [&HostIo](uint64_t Rep) { HostIo.removeOutput(Rep); });
  exportType("output-stream", OutputIdx);
  HostIo.OutputType = *getTypeResource(OutputIdx);
  exportType("stream-error",
             Runtime::Component::Wit<StreamErrorVal>::type(getTypeMinter())
                 .getTypeIndex());
  addHostFunc("[method]input-stream.read",
              std::make_unique<InputStreamRead>(HostIo));
  addHostFunc("[method]input-stream.blocking-read",
              std::make_unique<InputStreamBlockingRead>(HostIo));
  addHostFunc("[method]input-stream.skip",
              std::make_unique<InputStreamSkip>(HostIo));
  addHostFunc("[method]input-stream.blocking-skip",
              std::make_unique<InputStreamBlockingSkip>(HostIo));
  addHostFunc("[method]input-stream.subscribe",
              std::make_unique<InputStreamSubscribe>(HostIo));
  addHostFunc("[method]output-stream.check-write",
              std::make_unique<OutputStreamCheckWrite>(HostIo));
  addHostFunc("[method]output-stream.write",
              std::make_unique<OutputStreamWrite>(HostIo));
  addHostFunc("[method]output-stream.blocking-write-and-flush",
              std::make_unique<OutputStreamBlockingWriteAndFlush>(HostIo));
  addHostFunc("[method]output-stream.flush",
              std::make_unique<OutputStreamFlush>(HostIo));
  addHostFunc("[method]output-stream.blocking-flush",
              std::make_unique<OutputStreamBlockingFlush>(HostIo));
  addHostFunc("[method]output-stream.subscribe",
              std::make_unique<OutputStreamSubscribe>(HostIo));
  addHostFunc("[method]output-stream.write-zeroes",
              std::make_unique<OutputStreamWriteZeroes>(HostIo));
  addHostFunc(
      "[method]output-stream.blocking-write-zeroes-and-flush",
      std::make_unique<OutputStreamBlockingWriteZeroesAndFlush>(HostIo));
  addHostFunc("[method]output-stream.splice",
              std::make_unique<OutputStreamSplice>(HostIo));
  addHostFunc("[method]output-stream.blocking-splice",
              std::make_unique<OutputStreamBlockingSplice>(HostIo));
}

std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newIoInstances(IoHost &HostIo) {
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>> Out;
  Out.push_back(std::make_unique<IoErrorInstance>(HostIo));
  Out.push_back(std::make_unique<PollInstance>(HostIo));
  Out.push_back(std::make_unique<StreamsInstance>(HostIo));
  return Out;
}

} // namespace WasiP2
} // namespace Host
} // namespace WasmEdge
