// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/host/wasi/p2/io.h - wasi:io host -------------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the host component instances of `wasi:io@0.2.12`.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/component_valtype.h"
#include "common/component_variant.h"
#include "common/errcode.h"
#include "common/expected.h"
#include "common/span.h"
#include "host/wasi/environ.h"
#include "host/wasi/vinode.h"
#include "runtime/component/callingframe.h"
#include "runtime/component/hostfunc.h"
#include "runtime/component/wit.h"
#include "runtime/instance/component/component.h"
#include "runtime/instance/component/resource.h"
#include "system/poll.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace Host {
namespace WasiComponent {

enum class HttpErrorKind : uint32_t;

} // namespace WasiComponent

namespace WasiP2 {

/// `error`: the errno of a failed operation and its text.
struct IoError {
  __wasi_errno_t Errno = __WASI_ERRNO_SUCCESS;
  std::string Message;
  /// The stream is one of a file or a standard stream: its errors are those
  /// of the filesystem.
  bool IsFile = false;
  /// The case of the `error-code` of `wasi:http` a body failed with, and the
  /// number that case carries.
  std::optional<WasiComponent::HttpErrorKind> HttpKind = std::nullopt;
  std::optional<uint64_t> HttpNumber = std::nullopt;
};

/// `stream-error` as the guest sees it: the error resource of
/// `last-operation-failed`, none for `closed`.
struct StreamErrorVal {
  bool isClosed() const noexcept { return !ErrorRep.has_value(); }

  std::optional<uint64_t> ErrorRep;
};

/// The result of a stream operation: the error is none once the stream is
/// closed.
template <typename T> using StreamResult = Expected<T, std::optional<IoError>>;

/// The result of a stream function as the guest sees it.
template <typename T> using IoResult = Expected<T, StreamErrorVal>;

/// Something a pollable waits on.
class PollSource {
public:
  virtual ~PollSource() = default;
  /// Whether the operation would not block now.
  virtual bool isReady() noexcept = 0;
  /// Add what wakes a wait on it: a deadline into Until or a handle to Entries.
  virtual void
  addInterest(std::optional<std::chrono::steady_clock::time_point> &Until,
              std::vector<PollEntry> &Entries) noexcept = 0;
  /// Whether a wait on it hands the stack over once before it looks.
  virtual bool takeYield() noexcept { return false; }
};

/// `input-stream`
class InputStream : public PollSource {
public:
  /// Read up to Len bytes without blocking; empty when nothing is there yet.
  virtual StreamResult<std::vector<uint8_t>> read(uint64_t Len) noexcept = 0;
  /// End the stream: it reads no more.
  virtual void close() noexcept {}
};

/// `output-stream`
class OutputStream : public PollSource {
public:
  /// Bytes that may be written now.
  virtual StreamResult<uint64_t> checkWrite() noexcept = 0;
  /// Write all of Data.
  virtual StreamResult<Runtime::Component::WitUnit>
  write(Span<const uint8_t> Data) noexcept = 0;
  /// Start to send what the stream holds.
  virtual StreamResult<Runtime::Component::WitUnit> flush() noexcept = 0;
  /// Send the bytes a write left behind as far as the destination takes them
  /// now; true while some remain.
  virtual bool drain() noexcept { return false; }
  /// End the stream: it takes no more, and what it holds is still written.
  virtual void close() noexcept {}
};

/// The state behind `wasi:io@0.2.12`, shared by the other 0.2 interfaces.
class IoHost {
public:
  IoHost(WASI::Environ &HostEnv) noexcept;
  /// What the dropped streams still hold gets a bounded time to leave.
  ~IoHost() noexcept;

  WASI::Environ &getEnv() noexcept { return Env; }
  Runtime::Component::ResourceTable<IoError> &getErrors() noexcept {
    return Errors;
  }
  Runtime::Component::ResourceTable<PollSource> &getPollables() noexcept {
    return Pollables;
  }
  Runtime::Component::ResourceTable<InputStream> &getInputs() noexcept {
    return Inputs;
  }
  Runtime::Component::ResourceTable<OutputStream> &getOutputs() noexcept {
    return Outputs;
  }

  /// The two `wasi:io` streams over a connected socket node.
  std::tuple<Runtime::Component::Own<InputStream>,
             Runtime::Component::Own<OutputStream>>
  newSocketStreams(const std::shared_ptr<WASI::VINode> &Node) noexcept;
  /// Drop the input stream Rep.
  void removeInput(uint64_t Rep) noexcept;
  /// Drop the output stream Rep; the bytes it still holds stay to be sent.
  void removeOutput(uint64_t Rep) noexcept;
  /// Count a stream or a socket that went: the parked waits look again.
  void countDrop() noexcept { Drops += 1; }
  /// End the output stream Rep, also one that was dropped with bytes to
  /// send; false when the host holds no such stream.
  bool closeOutput(uint64_t Rep) noexcept;
  /// Drain the output streams that hold bytes, and forget the drained ones.
  void drainOutputs() noexcept;

  /// Park until at least one source is ready: the indices of the ready ones.
  Expect<std::vector<uint32_t>> poll(Runtime::Component::CallingFrame &Frame,
                                     Span<PollSource *const> Sources) noexcept;
  /// Read up to Len bytes of the input stream Rep. Waiting is the frame of a
  /// blocking form, which waits for one byte or the end; null for another.
  Expect<StreamResult<std::vector<uint8_t>>>
  read(Runtime::Component::CallingFrame *Waiting, uint64_t Rep,
       uint64_t Len) noexcept;
  /// Write Data to the output stream Rep within its permit, trapping beyond
  /// it; the blocking form takes 4096 bytes and waits for permit and flush.
  Expect<StreamResult<Runtime::Component::WitUnit>>
  write(Runtime::Component::CallingFrame *Waiting, uint64_t Rep,
        Span<const uint8_t> Data) noexcept;
  /// Write Len zeroes to the output stream Rep as `write` does.
  Expect<StreamResult<Runtime::Component::WitUnit>>
  writeZeroes(Runtime::Component::CallingFrame *Waiting, uint64_t Rep,
              uint64_t Len) noexcept;
  /// Flush the output stream Rep; the blocking form waits until the stream
  /// takes writes again.
  Expect<StreamResult<Runtime::Component::WitUnit>>
  flush(Runtime::Component::CallingFrame *Waiting, uint64_t Rep) noexcept;
  /// Move up to Len bytes from the input stream SrcRep to the output stream
  /// Rep; the blocking form waits for both first.
  Expect<StreamResult<uint64_t>>
  splice(Runtime::Component::CallingFrame *Waiting, uint64_t Rep,
         uint64_t SrcRep, uint64_t Len) noexcept;
  /// The guest-facing form of a stream error, minting the error resource.
  StreamErrorVal newErrorValue(std::optional<IoError> &&Error) noexcept;
  /// The guest-facing form of a stream result.
  template <typename T>
  IoResult<T> newIoResult(StreamResult<T> &&Res) noexcept {
    if (!Res) {
      return Unexpected<StreamErrorVal>(newErrorValue(std::move(Res.error())));
    }
    return std::move(*Res);
  }

  /// \name The resource types once the instances defined them.
  /// @{
  const Runtime::Instance::Component::ResourceTypeInstance *ErrorType = nullptr;
  const Runtime::Instance::Component::ResourceTypeInstance *PollableType =
      nullptr;
  const Runtime::Instance::Component::ResourceTypeInstance *InputType = nullptr;
  const Runtime::Instance::Component::ResourceTypeInstance *OutputType =
      nullptr;
  /// @}

private:
  WASI::Environ &Env;
  Runtime::Component::ResourceTable<IoError> Errors;
  Runtime::Component::ResourceTable<PollSource> Pollables;
  Runtime::Component::ResourceTable<InputStream> Inputs;
  Runtime::Component::ResourceTable<OutputStream> Outputs;
  /// The output streams a write left bytes in: every wait of the host goes on
  /// with them, also with the ones the guest dropped meanwhile.
  std::vector<uint64_t> PendingOutputs;
  std::vector<std::pair<uint64_t, std::unique_ptr<OutputStream>>>
      DroppedOutputs;
  /// The streams and sockets that went; a parked wait wakes on a change.
  uint64_t Drops = 0;
};

/// A pollable that is ready from a monotonic-clock deadline on; 0 is always.
class DeadlineSource : public PollSource {
public:
  DeadlineSource(uint64_t Deadline) noexcept;
  bool isReady() noexcept override;
  void addInterest(std::optional<std::chrono::steady_clock::time_point> &Until,
                   std::vector<PollEntry> &Entries) noexcept override;
  bool takeYield() noexcept override {
    return std::exchange(IsYielding, false);
  }

private:
  uint64_t Deadline;
  /// The deadline had passed when the pollable was made: its first wait
  /// lets the tasks of the host run, as a guest polling with no timeout needs.
  bool IsYielding;
};

/// A pollable over a stream of the io tables, ready once the stream is gone.
class StreamReadySource : public PollSource {
public:
  StreamReadySource(IoHost &HostIo, uint64_t Rep, bool IsOutput) noexcept
      : Io(HostIo), StreamRep(Rep), IsOutput(IsOutput) {}
  bool isReady() noexcept override;
  void addInterest(std::optional<std::chrono::steady_clock::time_point> &Until,
                   std::vector<PollEntry> &Entries) noexcept override;

private:
  /// The stream the pollable names, null when it was dropped.
  PollSource *getStream() const noexcept;

  IoHost &Io;
  uint64_t StreamRep;
  bool IsOutput;
};

/// What an input stream reads from.
enum class InputKind : uint8_t { File, Fd, Socket };

/// An input stream over a preview-1 node.
class NodeInputStream : public InputStream {
public:
  NodeInputStream(std::shared_ptr<WASI::VINode> Node, InputKind Kind,
                  uint64_t Offset = 0) noexcept
      : Node(std::move(Node)), Kind(Kind), Position(Offset),
        IsEnded(this->Node == nullptr) {}
  bool isReady() noexcept override;
  void addInterest(std::optional<std::chrono::steady_clock::time_point> &Until,
                   std::vector<PollEntry> &Entries) noexcept override;
  StreamResult<std::vector<uint8_t>> read(uint64_t Len) noexcept override;
  void close() noexcept override { IsEnded = true; }

private:
  /// Read up to Len bytes from the node once.
  StreamResult<std::vector<uint8_t>> readNow(uint64_t Len) noexcept;

  std::shared_ptr<WASI::VINode> Node;
  InputKind Kind;
  uint64_t Position;
  /// A stream over no node is at its end.
  bool IsEnded;
};

/// What an output stream writes to.
enum class OutputKind : uint8_t { File, Append, Fd, Socket };

/// An output stream over a preview-1 node.
class NodeOutputStream : public OutputStream {
public:
  NodeOutputStream(std::shared_ptr<WASI::VINode> Node, OutputKind Kind,
                   uint64_t Offset = 0) noexcept
      : Node(std::move(Node)), Kind(Kind), Position(Offset),
        IsEnded(this->Node == nullptr) {}
  bool isReady() noexcept override;
  void addInterest(std::optional<std::chrono::steady_clock::time_point> &Until,
                   std::vector<PollEntry> &Entries) noexcept override;
  StreamResult<uint64_t> checkWrite() noexcept override;
  StreamResult<Runtime::Component::WitUnit>
  write(Span<const uint8_t> Data) noexcept override;
  StreamResult<Runtime::Component::WitUnit> flush() noexcept override;
  bool drain() noexcept override;
  void close() noexcept override;

private:
  /// Write Data to the node once, without blocking: the bytes it took.
  WASI::WasiExpect<__wasi_size_t> writeNow(Span<const uint8_t> Data) noexcept;
  /// Write the bytes the node did not take yet; false when the stream ended.
  bool writePending() noexcept;

  std::shared_ptr<WASI::VINode> Node;
  OutputKind Kind;
  uint64_t Position;
  /// A stream over no node is at its end.
  bool IsEnded;
  /// Closed with bytes still to write: a socket sends its FIN after them.
  bool IsClosing = false;
  /// What the node did not take of the last write.
  std::vector<uint8_t> Pending;
  /// The error that ended the stream, reported once.
  std::optional<IoError> Failure;
};

} // namespace WasiP2
} // namespace Host

namespace Runtime {
namespace Component {

template <> struct Wit<Host::WasiP2::StreamErrorVal> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return WitVariant::type(
        Mint,
        {{"last-operation-failed", Wit<Own<Host::WasiP2::IoError>>::type(Mint)},
         {"closed", std::nullopt}});
  }
  static Host::WasiP2::StreamErrorVal from(const ComponentValVariant &Val) {
    const auto &Variant = WitVariant::value(Val);
    Host::WasiP2::StreamErrorVal Error;
    if (Variant.Case == 0 && Variant.Payload) {
      Error.ErrorRep =
          Wit<Own<Host::WasiP2::IoError>>::from(*Variant.Payload).Rep;
    }
    return Error;
  }
  static ComponentValVariant
  into(Host::WasiP2::StreamErrorVal &&Error) noexcept {
    if (!Error.ErrorRep) {
      return WitVariant::into(1);
    }
    return WitVariant::into(0,
                            Wit<Own<Host::WasiP2::IoError>>::into(
                                Own<Host::WasiP2::IoError>{*Error.ErrorRep}));
  }
};

} // namespace Component
} // namespace Runtime

namespace Host {
namespace WasiP2 {

/// The base of the host functions over the io state.
template <typename T>
class IoFunction : public Runtime::Component::HostFunction<T> {
public:
  IoFunction(IoHost &HostIo) noexcept : Io(HostIo) {}

protected:
  IoHost &Io;
};

/// `[method]error.to-debug-string: func() -> string`
class ErrorToDebugString : public IoFunction<ErrorToDebugString> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  ErrorToDebugString(IoHost &HostIo) noexcept : IoFunction(HostIo) {}
  Expect<std::string> body(const Runtime::Component::CallingFrame &Frame,
                           Runtime::Component::Borrow<IoError> Self);
};

/// `[method]pollable.ready: func() -> bool`
class PollableReady : public IoFunction<PollableReady> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  PollableReady(IoHost &HostIo) noexcept : IoFunction(HostIo) {}
  Expect<bool> body(const Runtime::Component::CallingFrame &Frame,
                    Runtime::Component::Borrow<PollSource> Self);
};

/// `[method]pollable.block: func()`
class PollableBlock : public IoFunction<PollableBlock> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  PollableBlock(IoHost &HostIo) noexcept : IoFunction(HostIo) {}
  Expect<void> body(Runtime::Component::CallingFrame &Frame,
                    Runtime::Component::Borrow<PollSource> Self);
};

/// `poll: func(in: list<borrow<pollable>>) -> list<u32>`
class PollPollables : public IoFunction<PollPollables> {
public:
  static constexpr const char *ParamNames[] = {"in"};
  PollPollables(IoHost &HostIo) noexcept : IoFunction(HostIo) {}
  Expect<std::vector<uint32_t>>
  body(Runtime::Component::CallingFrame &Frame,
       std::vector<Runtime::Component::Borrow<PollSource>> In);
};

/// `[method]input-stream.read`
class InputStreamRead : public IoFunction<InputStreamRead> {
public:
  static constexpr const char *ParamNames[] = {"self", "len"};
  InputStreamRead(IoHost &HostIo) noexcept : IoFunction(HostIo) {}
  Expect<IoResult<std::vector<uint8_t>>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<InputStream> Self, uint64_t Len);
};

/// `[method]input-stream.blocking-read`
class InputStreamBlockingRead : public IoFunction<InputStreamBlockingRead> {
public:
  static constexpr const char *ParamNames[] = {"self", "len"};
  InputStreamBlockingRead(IoHost &HostIo) noexcept : IoFunction(HostIo) {}
  Expect<IoResult<std::vector<uint8_t>>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<InputStream> Self, uint64_t Len);
};

/// `[method]input-stream.skip`
class InputStreamSkip : public IoFunction<InputStreamSkip> {
public:
  static constexpr const char *ParamNames[] = {"self", "len"};
  InputStreamSkip(IoHost &HostIo) noexcept : IoFunction(HostIo) {}
  Expect<IoResult<uint64_t>> body(const Runtime::Component::CallingFrame &Frame,
                                  Runtime::Component::Borrow<InputStream> Self,
                                  uint64_t Len);
};

/// `[method]input-stream.blocking-skip`
class InputStreamBlockingSkip : public IoFunction<InputStreamBlockingSkip> {
public:
  static constexpr const char *ParamNames[] = {"self", "len"};
  InputStreamBlockingSkip(IoHost &HostIo) noexcept : IoFunction(HostIo) {}
  Expect<IoResult<uint64_t>> body(Runtime::Component::CallingFrame &Frame,
                                  Runtime::Component::Borrow<InputStream> Self,
                                  uint64_t Len);
};

/// `[method]input-stream.subscribe`
class InputStreamSubscribe : public IoFunction<InputStreamSubscribe> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  InputStreamSubscribe(IoHost &HostIo) noexcept : IoFunction(HostIo) {}
  Expect<Runtime::Component::Own<PollSource>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<InputStream> Self);
};

/// `[method]output-stream.check-write`
class OutputStreamCheckWrite : public IoFunction<OutputStreamCheckWrite> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  OutputStreamCheckWrite(IoHost &HostIo) noexcept : IoFunction(HostIo) {}
  Expect<IoResult<uint64_t>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<OutputStream> Self);
};

/// `[method]output-stream.write`
class OutputStreamWrite : public IoFunction<OutputStreamWrite> {
public:
  static constexpr const char *ParamNames[] = {"self", "contents"};
  OutputStreamWrite(IoHost &HostIo) noexcept : IoFunction(HostIo) {}
  Expect<IoResult<Runtime::Component::WitUnit>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<OutputStream> Self,
       std::vector<uint8_t> Contents);
};

/// `[method]output-stream.blocking-write-and-flush`
class OutputStreamBlockingWriteAndFlush
    : public IoFunction<OutputStreamBlockingWriteAndFlush> {
public:
  static constexpr const char *ParamNames[] = {"self", "contents"};
  OutputStreamBlockingWriteAndFlush(IoHost &HostIo) noexcept
      : IoFunction(HostIo) {}
  Expect<IoResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<OutputStream> Self,
       std::vector<uint8_t> Contents);
};

/// `[method]output-stream.flush`
class OutputStreamFlush : public IoFunction<OutputStreamFlush> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  OutputStreamFlush(IoHost &HostIo) noexcept : IoFunction(HostIo) {}
  Expect<IoResult<Runtime::Component::WitUnit>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<OutputStream> Self);
};

/// `[method]output-stream.blocking-flush`
class OutputStreamBlockingFlush : public IoFunction<OutputStreamBlockingFlush> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  OutputStreamBlockingFlush(IoHost &HostIo) noexcept : IoFunction(HostIo) {}
  Expect<IoResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<OutputStream> Self);
};

/// `[method]output-stream.subscribe`
class OutputStreamSubscribe : public IoFunction<OutputStreamSubscribe> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  OutputStreamSubscribe(IoHost &HostIo) noexcept : IoFunction(HostIo) {}
  Expect<Runtime::Component::Own<PollSource>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<OutputStream> Self);
};

/// `[method]output-stream.write-zeroes`
class OutputStreamWriteZeroes : public IoFunction<OutputStreamWriteZeroes> {
public:
  static constexpr const char *ParamNames[] = {"self", "len"};
  OutputStreamWriteZeroes(IoHost &HostIo) noexcept : IoFunction(HostIo) {}
  Expect<IoResult<Runtime::Component::WitUnit>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<OutputStream> Self, uint64_t Len);
};

/// `[method]output-stream.blocking-write-zeroes-and-flush`
class OutputStreamBlockingWriteZeroesAndFlush
    : public IoFunction<OutputStreamBlockingWriteZeroesAndFlush> {
public:
  static constexpr const char *ParamNames[] = {"self", "len"};
  OutputStreamBlockingWriteZeroesAndFlush(IoHost &HostIo) noexcept
      : IoFunction(HostIo) {}
  Expect<IoResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<OutputStream> Self, uint64_t Len);
};

/// `[method]output-stream.splice`
class OutputStreamSplice : public IoFunction<OutputStreamSplice> {
public:
  static constexpr const char *ParamNames[] = {"self", "src", "len"};
  OutputStreamSplice(IoHost &HostIo) noexcept : IoFunction(HostIo) {}
  Expect<IoResult<uint64_t>> body(const Runtime::Component::CallingFrame &Frame,
                                  Runtime::Component::Borrow<OutputStream> Self,
                                  Runtime::Component::Borrow<InputStream> Src,
                                  uint64_t Len);
};

/// `[method]output-stream.blocking-splice`
class OutputStreamBlockingSplice
    : public IoFunction<OutputStreamBlockingSplice> {
public:
  static constexpr const char *ParamNames[] = {"self", "src", "len"};
  OutputStreamBlockingSplice(IoHost &HostIo) noexcept : IoFunction(HostIo) {}
  Expect<IoResult<uint64_t>> body(Runtime::Component::CallingFrame &Frame,
                                  Runtime::Component::Borrow<OutputStream> Self,
                                  Runtime::Component::Borrow<InputStream> Src,
                                  uint64_t Len);
};

/// `wasi:io/error@0.2.12`
class IoErrorInstance : public Runtime::Instance::ComponentInstance {
public:
  IoErrorInstance(IoHost &HostIo);
};

/// `wasi:io/poll@0.2.12`
class PollInstance : public Runtime::Instance::ComponentInstance {
public:
  PollInstance(IoHost &HostIo);
};

/// `wasi:io/streams@0.2.12`
class StreamsInstance : public Runtime::Instance::ComponentInstance {
public:
  StreamsInstance(IoHost &HostIo);
};

/// The three instances of `wasi:io@0.2.12`, in order.
std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newIoInstances(IoHost &HostIo);

} // namespace WasiP2
} // namespace Host
} // namespace WasmEdge
