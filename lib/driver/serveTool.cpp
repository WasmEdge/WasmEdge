// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "ast/component/component.h"
#include "common/configure.h"
#include "common/defines.h"
#include "common/errinfo.h"
#include "common/span.h"
#include "common/spdlog.h"
#include "driver/tool.h"
#include "host/wasi/component/connection.h"
#include "host/wasi/component/hosts.h"
#include "host/wasi/component/node.h"
#include "host/wasi/component/sockets.h"
#include "host/wasi/p2/http.h"
#include "host/wasi/p3/future.h"
#include "host/wasi/p3/http.h"
#include "loader/loader.h"
#include "runtime/component/wit.h"
#include "runtime/instance/component/stream.h"
#include "system/poll.h"
#include "vm/component_vm.h"
#include "vm/vm.h"

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#if WASMEDGE_OS_LINUX || WASMEDGE_OS_MACOS
#include <unistd.h>
#endif

using namespace std::literals;

namespace WasmEdge {
namespace Driver {

namespace {

// The time a client has to send the head of its request, and the time it may
// stay silent after that.
constexpr std::chrono::seconds ClientTimeout{30};
// The most a request head takes.
constexpr size_t MaxHeadSize = 65536;
// The most clients served at a time: each has a thread and a VM of its own.
constexpr size_t MaxWorkers = 16;
// The time before a worker tries again an accept the system refused.
constexpr std::chrono::seconds AcceptRetry{1};

#if WASMEDGE_OS_LINUX || WASMEDGE_OS_MACOS
// The pipe a stop signal writes to, -1 while no server waits for one.
std::atomic<int> StopPipe{-1};

void onStopSignal(int Signal) {
  const int SavedErrno = errno;
  // A second signal of its kind ends the process as it would without server.
  std::signal(Signal, SIG_DFL);
  if (const int Pipe = StopPipe; Pipe >= 0) {
    const char Byte = 0;
    const auto Written = ::write(Pipe, &Byte, 1);
    static_cast<void>(Written);
  }
  errno = SavedErrno;
}

// While it lives, an interrupt or a termination makes `Pipe[0]` readable;
// `Pipe[0]` stays -1 for a server beside the one that takes the signals.
struct StopSignalScope {
  StopSignalScope() noexcept {
    if (::pipe(Pipe) != 0) {
      Pipe[0] = -1;
      return;
    }
    int Unset = -1;
    if (!StopPipe.compare_exchange_strong(Unset, Pipe[1])) {
      ::close(Pipe[0]);
      ::close(Pipe[1]);
      Pipe[0] = -1;
      return;
    }
    SavedInterrupt = std::signal(SIGINT, onStopSignal);
    SavedTermination = std::signal(SIGTERM, onStopSignal);
  }
  ~StopSignalScope() noexcept {
    if (Pipe[0] < 0) {
      return;
    }
    std::signal(SIGINT, SavedInterrupt);
    std::signal(SIGTERM, SavedTermination);
    StopPipe = -1;
    ::close(Pipe[0]);
    ::close(Pipe[1]);
  }
  StopSignalScope(const StopSignalScope &) = delete;
  StopSignalScope &operator=(const StopSignalScope &) = delete;
  int Pipe[2] = {-1, -1};
  void (*SavedInterrupt)(int) = nullptr;
  void (*SavedTermination)(int) = nullptr;
};
#endif

// A non-blocking socket that listens on Address, a host and a port; Bound
// gets the address with the port the socket got.
std::shared_ptr<Host::WASI::VINode> listenOn(std::string_view Address,
                                             std::string &Bound) {
  const auto Colon = Address.rfind(':');
  uint32_t Port = 0;
  if (Colon == std::string_view::npos || Colon + 1 == Address.size()) {
    return nullptr;
  }
  for (char C : Address.substr(Colon + 1)) {
    if (C < '0' || C > '9' ||
        (Port = Port * 10 + static_cast<uint32_t>(C - '0')) > 65535) {
      return nullptr;
    }
  }
  const std::string HostName(Address.substr(0, Colon));
  auto Found = Host::WasiComponent::getHostAddresses(HostName);
  if (!Found || Found->empty()) {
    return nullptr;
  }
  Host::WasiComponent::IpSocketAddress Local;
  Local.Family = (*Found)[0].Family;
  Local.V4.Address = (*Found)[0].V4;
  Local.V4.Port = static_cast<uint16_t>(Port);
  Local.V6.Address = (*Found)[0].V6;
  Local.V6.Port = static_cast<uint16_t>(Port);
  auto Node = Host::WasiComponent::newSocket(Local.Family,
                                             __WASI_SOCK_TYPE_SOCK_STREAM);
  if (!Node || !Host::WasiComponent::bindTcp(**Node, Local) ||
      !(*Node)->sockListen(100)) {
    return nullptr;
  }
  __wasi_address_family_t Family;
  std::array<uint8_t, 16> Bytes;
  uint16_t Got = 0;
  if (!(*Node)->sockGetLocalAddr(&Family, Bytes, &Got)) {
    return nullptr;
  }
  Bound = HostName + ":" + std::to_string(Got);
  return std::move(*Node);
}

// Wait until Listener, when given, has a connection, a stop is asked or Until,
// when given, is over. True for a stop, which goes first.
bool waitConnection(
    const Host::WASI::VINode *Listener, const Host::WASI::VINode *Shutdown,
    std::optional<uint64_t> Stop,
    std::optional<std::chrono::steady_clock::time_point> Until) {
  std::vector<PollEntry> Entries;
  if (Shutdown != nullptr) {
    Entries.push_back(
        PollEntry{Shutdown->getNativeHandler().value_or(0), false, false});
  }
  if (Stop) {
    Entries.push_back(PollEntry{*Stop, false, false});
  }
  const size_t StopCount = Entries.size();
  if (Listener != nullptr) {
    Entries.push_back(
        PollEntry{Listener->getNativeHandler().value_or(0), false, false});
  }
  while (true) {
    Poll::wait(Entries, Until);
    for (size_t I = 0; I < Entries.size(); ++I) {
      if (Entries[I].Ready) {
        return I < StopCount;
      }
    }
    if (Until && std::chrono::steady_clock::now() >= *Until) {
      return false;
    }
  }
}

// Send all of Text over the non-blocking socket Node, holding the thread for
// as long as the client may stay silent.
void sendText(Host::WASI::VINode &Node, std::string_view Text) {
  const auto Until = std::chrono::steady_clock::now() + ClientTimeout;
  while (!Text.empty()) {
    std::array<Span<const uint8_t>, 1> IOVs{Span<const uint8_t>(
        reinterpret_cast<const uint8_t *>(Text.data()), Text.size())};
    __wasi_size_t Sent = 0;
    if (auto Res = Node.sockSend(IOVs, static_cast<__wasi_siflags_t>(0), Sent);
        !Res) {
      auto Handle = Node.getNativeHandler();
      if (!Host::WasiComponent::isPending(Res.error()) || !Handle ||
          std::chrono::steady_clock::now() >= Until) {
        return;
      }
      std::array<PollEntry, 1> Entry{PollEntry{*Handle, true, false}};
      Poll::wait(Entry, Until);
      continue;
    }
    if (Sent == 0) {
      return;
    }
    Text.remove_prefix(Sent);
  }
}

// The whole response a request gets that no handler answered.
std::string getErrorResponse(uint16_t StatusCode, std::string_view Reason) {
  const std::string Title = fmt::format("{} {}"sv, StatusCode, Reason);
  const std::string Page = fmt::format(
      "<!doctype html>\n<html>\n<head>\n    <title>{0}</title>\n</head>\n"
      "<body>\n    <center>\n        <h1>{0}</h1>\n        <hr>\n"
      "        wasmedge\n    </center>\n</body>\n</html>\n"sv,
      Title);
  return fmt::format("HTTP/1.1 {}\r\ncontent-type: text/html; charset=UTF-8\r\n"
                     "content-length: {}\r\nconnection: close\r\n\r\n{}"sv,
                     Title, Page.size(), Page);
}

// Receive the head of a request from Node into Head, and what arrived after
// it into Rest; false when none is whole: a late or a long one gets its answer.
bool receiveHead(Host::WASI::VINode &Node, std::string &Head,
                 std::string &Rest) {
  const auto Until = std::chrono::steady_clock::now() + ClientTimeout;
  std::array<uint8_t, 16384> Buffer;
  while (true) {
    std::array<Span<uint8_t>, 1> IOVs{Span<uint8_t>(Buffer)};
    __wasi_size_t Count = 0;
    __wasi_roflags_t RoFlags = static_cast<__wasi_roflags_t>(0);
    if (auto Res = Node.sockRecv(IOVs, static_cast<__wasi_riflags_t>(0), Count,
                                 RoFlags);
        !Res) {
      auto Handle = Node.getNativeHandler();
      if (!Host::WasiComponent::isPending(Res.error()) || !Handle) {
        return false;
      }
      if (std::chrono::steady_clock::now() >= Until) {
        sendText(Node, getErrorResponse(408, "Request Timeout"sv));
        return false;
      }
      std::array<PollEntry, 1> Entry{PollEntry{*Handle, false, false}};
      Poll::wait(Entry, Until);
      continue;
    }
    if (Count == 0) {
      return false;
    }
    const size_t From = Head.size() < 3 ? 0 : Head.size() - 3;
    Head.append(reinterpret_cast<const char *>(Buffer.data()), Count);
    if (const auto End = Head.find("\r\n\r\n", From);
        End != std::string::npos) {
      Rest = Head.substr(End + 4);
      Head.resize(End + 4);
      return true;
    }
    if (Head.size() > MaxHeadSize) {
      sendText(Node,
               getErrorResponse(431, "Request Header Fields Too Large"sv));
      return false;
    }
  }
}

// Send the rest of the response of the outparam at Rep once its handler
// returned, holding the thread; false when it set none or left it unfinished.
bool finishResponse(Host::WasiP2::HttpHost &Http, uint64_t Rep) {
  // The response fails by itself once its client took nothing for its time.
  while (!Http.sendResponse(Rep)) {
    const Host::WasiP2::ResponseOutparam *Param = Http.Outparams.get(Rep);
    auto Handle = Param->Conn->getNode().getNativeHandler();
    if (!Handle) {
      return false;
    }
    std::array<PollEntry, 1> Entry{PollEntry{*Handle, true, false}};
    Poll::wait(Entry, Param->Deadline);
  }
  // A handler that returned writes no more.
  const Host::WasiP2::ResponseOutparam *Param = Http.Outparams.get(Rep);
  return Param != nullptr && Param->Conn &&
         Param->Status == Host::WasiP2::ResponseOutparamState::Done;
}

// The copy body of the trailers of a 0.3 response: they end the outgoing
// body BodyRep, and the future ResultIdx tells the guest how the transmit went.
Runtime::Instance::Component::StreamInstance::CopyBody
newTrailersBody(Host::WasiComponent::WasiHosts &Hosts, uint64_t ParamRep,
                uint64_t BodyRep, uint32_t ResultIdx) {
  return [&Hosts, ParamRep, BodyRep,
          ResultIdx](Executor::ComponentExecutor &Exec,
                     Runtime::Instance::Component::StreamBuffer &Buffer,
                     bool IsPeerGone) -> Expect<bool> {
    Host::WasiP2::HttpHost &Http = Hosts.getHttpP2();
    Host::WasiP2::OutgoingBody *Body = Http.OutgoingBodies.get(BodyRep);
    Host::WasiComponent::HttpResult<Runtime::Component::WitUnit> Result{
        Runtime::Component::WitUnit{}};
    if (IsPeerGone || Buffer.HostVals.empty() || Body == nullptr) {
      Result = Unexpected<Host::WasiComponent::HttpError>(
          Host::WasiComponent::HttpErrorKind::ConnectionTerminated);
    } else if (auto Trailers = Runtime::Component::Wit<
                   Host::WasiComponent::HttpResult<std::optional<
                       Runtime::Component::Own<Host::WasiComponent::Fields>>>>::
                   from(Buffer.HostVals[0]);
               !Trailers) {
      Result = Unexpected<Host::WasiComponent::HttpError>(Trailers.error());
    } else if (Body->Length && Body->Written != *Body->Length) {
      // The contents ended short of the length the head declares.
      Host::WasiComponent::HttpError Short(
          Host::WasiComponent::HttpErrorKind::HttpResponseBodySize);
      Short.Number = Body->Written;
      Result = Unexpected<Host::WasiComponent::HttpError>(std::move(Short));
    } else {
      if (*Trailers) {
        if (auto Taken =
                Hosts.getHttpP3().FieldsTable.remove((*Trailers)->Rep)) {
          Body->Trailers = std::move(*Taken);
        }
      }
      Body->IsFinished = true;
    }
    // A body that did not reach its end is not whole.
    if (Body != nullptr) {
      Body->IsDropped = !Body->IsFinished;
      Http.sendResponse(ParamRep);
    }
    EXPECTED_TRY((Host::WasiP3::dropFutureHandle<
                  Host::WasiComponent::HttpResult<Runtime::Component::WitUnit>>(
        Exec, Hosts, ResultIdx, std::move(Result))));
    return false;
  };
}

// The copy body of the contents of a 0.3 response: what the guest writes
// joins the outgoing body BodyRep of the response of the outparam ParamRep.
Runtime::Instance::Component::StreamInstance::CopyBody
newContentsBody(Host::WasiComponent::WasiHosts &Hosts, uint64_t ParamRep,
                uint64_t BodyRep, uint32_t TrailersIdx, uint32_t ResultIdx) {
  return [&Hosts, ParamRep, BodyRep, TrailersIdx,
          ResultIdx](Executor::ComponentExecutor &Exec,
                     Runtime::Instance::Component::StreamBuffer &Buffer,
                     bool IsPeerGone) -> Expect<bool> {
    Host::WasiP2::HttpHost &Http = Hosts.getHttpP2();
    Host::WasiP2::OutgoingBody *Body = Http.OutgoingBodies.get(BodyRep);
    const Host::WasiP2::ResponseOutparam *Param = Http.Outparams.get(ParamRep);
    Host::WasiComponent::HttpError Failure(
        Host::WasiComponent::HttpErrorKind::ConnectionTerminated);
    if (Body != nullptr && Param != nullptr && IsPeerGone) {
      if (!Body->Length || Body->Written == *Body->Length) {
        // The contents are whole: the trailers end the body.
        EXPECTED_TRY(Exec.setCopyBody(
            Hosts, TrailersIdx,
            newTrailersBody(Hosts, ParamRep, BodyRep, ResultIdx)));
        return false;
      }
      Failure = Host::WasiComponent::HttpErrorKind::HttpResponseBodySize;
      Failure.Number = Body->Written;
    } else if (Body != nullptr && Param != nullptr) {
      // What the client did not take yet leaves before the guest writes on.
      if (!Http.sendResponse(ParamRep)) {
        if (auto Handle = Param->Conn->getNode().getNativeHandler()) {
          Buffer.Interests.push_back(
              PollEntry{*Handle, Param->Conn->isWriteWanted(), false});
        }
        Buffer.Deadline = Param->Deadline;
        return true;
      }
      const uint64_t Written = Body->Written + Buffer.HostBytes.size();
      if (Param->Status == Host::WasiP2::ResponseOutparamState::Body &&
          (!Body->Length || Written <= *Body->Length)) {
        Body->Data.assign(Buffer.HostBytes.begin(), Buffer.HostBytes.end());
        Body->Written = Written;
        Buffer.Progress = Buffer.Length;
        Http.sendResponse(ParamRep);
        return true;
      }
      if (Param->Status == Host::WasiP2::ResponseOutparamState::Body) {
        Failure = Host::WasiComponent::HttpErrorKind::HttpResponseBodySize;
        Failure.Number = Written;
      }
    }
    // Nobody takes the contents any more.
    if (Body != nullptr) {
      Body->IsDropped = true;
      Http.sendResponse(ParamRep);
    }
    Exec.dropStreamHandle(Hosts, TrailersIdx);
    EXPECTED_TRY((Host::WasiP3::dropFutureHandle<
                  Host::WasiComponent::HttpResult<Runtime::Component::WitUnit>>(
        Exec, Hosts, ResultIdx,
        Unexpected<Host::WasiComponent::HttpError>(std::move(Failure)))));
    return false;
  };
}

// Pass Incoming, a body the handler received, on as the outgoing body BodyRep
// of the response of the outparam ParamRep, holding the thread.
void relayBody(Host::WasiP2::HttpHost &Http, uint64_t ParamRep,
               uint64_t BodyRep, Host::WasiComponent::IncomingBody &Incoming) {
  Host::WasiP2::OutgoingBody *Body = Http.OutgoingBodies.get(BodyRep);
  const Host::WasiP2::ResponseOutparam *Param = Http.Outparams.get(ParamRep);
  auto Send = [&Http, Param, ParamRep]() {
    while (!Http.sendResponse(ParamRep)) {
      auto Handle = Param->Conn->getNode().getNativeHandler();
      if (!Handle) {
        return;
      }
      std::array<PollEntry, 1> Entry{PollEntry{*Handle, true, false}};
      Poll::wait(Entry, Param->Deadline);
    }
  };
  // The head leaves first, and the client takes a piece before the next one
  // is received: a response that does not go on takes no more of the body.
  Send();
  while (Param->Status == Host::WasiP2::ResponseOutparamState::Body) {
    if (!Incoming.receive()) {
      std::optional<std::chrono::steady_clock::time_point> Until;
      std::vector<PollEntry> Entries;
      Incoming.addInterest(Until, Entries);
      Poll::wait(Entries, Until);
      continue;
    }
    const uint64_t Count = Incoming.Data.size() - Incoming.Offset;
    if (Count == 0 || (Body->Length && Body->Written + Count > *Body->Length)) {
      Body->IsFinished = Count == 0 && !Incoming.Failure &&
                         (!Body->Length || Body->Written == *Body->Length);
      break;
    }
    Body->Data.assign(Incoming.Data.begin() +
                          static_cast<std::ptrdiff_t>(Incoming.Offset),
                      Incoming.Data.end());
    Body->Written += Count;
    Incoming.Offset = Incoming.Data.size();
    Send();
  }
  if (Body->IsFinished) {
    Body->Trailers = std::move(Incoming.Trailers);
  } else {
    Body->IsDropped = true;
  }
}

// Have the 0.3 handler HandleName answer the request at RequestRep through
// the outparam ParamRep, as its guest writes the body; false for a trap.
bool handleRequest(VM::ComponentVM &CompVM,
                   Host::WasiComponent::WasiHosts &Hosts,
                   const std::string &HandleName, uint64_t RequestRep,
                   uint64_t ParamRep) {
  const std::vector<ComponentValVariant> Args{
      makeComponentVal(OwnVal{RequestRep})};
  auto Handled = CompVM.execute(HandleName, Args);
  if (!Handled || Handled->size() != 1) {
    return false;
  }
  Host::WasiP2::HttpHost &Http = Hosts.getHttpP2();
  Host::WasiP2::ResponseOutparam *Param = Http.Outparams.get(ParamRep);
  const ComponentValVariant &Returned = (*Handled)[0].first;
  auto Reply = Runtime::Component::Wit<Host::WasiComponent::HttpResult<
      Runtime::Component::Own<Host::WasiP3::Response>>>::from(Returned);
  auto Response = Reply ? Hosts.getHttpP3().Responses.remove(Reply->Rep)
                        : std::unique_ptr<Host::WasiP3::Response>();
  if (!Response) {
    Param->Response = Unexpected<Host::WasiComponent::HttpError>(
        Reply ? Host::WasiComponent::HttpError() : Reply.error());
    return true;
  }
  auto Body = std::make_unique<Host::WasiP2::OutgoingBody>();
  Body->IsResponse = true;
  Body->ParamRep = ParamRep;
  if (auto Length = Response->Headers.getContentLength()) {
    Body->Length = *Length;
  }
  Host::WasiP2::OutgoingBody *Outgoing = Body.get();
  Host::WasiP2::OutgoingResponse Out;
  Out.StatusCode = Response->StatusCode;
  Out.Headers = std::move(Response->Headers);
  Out.BodyRep = Http.OutgoingBodies.add(std::move(Body));
  const uint64_t BodyRep = Out.BodyRep;
  Param->Response =
      Host::WasiComponent::HttpResult<Host::WasiP2::OutgoingResponse>(
          std::move(Out));

  Host::WasiP3::MessageBody &From = Response->Body;
  if (From.Incoming) {
    relayBody(Http, ParamRep, BodyRep, *From.Incoming);
    return true;
  }
  // The head of a response with contents leaves at once; one without waits
  // for its trailers, which tell an empty body from a chunked one.
  Expect<void> Set;
  if (From.ContentsIdx != 0) {
    Http.sendResponse(ParamRep);
    Set = CompVM.getExecutor().setCopyBody(
        Hosts, From.ContentsIdx,
        newContentsBody(Hosts, ParamRep, BodyRep, From.TrailersIdx,
                        From.ResultIdx));
  } else {
    Set = CompVM.getExecutor().setCopyBody(
        Hosts, From.TrailersIdx,
        newTrailersBody(Hosts, ParamRep, BodyRep, From.ResultIdx));
  }
  // The guest goes on until its body ended: one that traps or stalls first
  // leaves a body that is not whole.
  if (!Set || !CompVM.getExecutor().runTasks(
                  *CompVM.getActiveComponent(), [Outgoing, Param]() {
                    return Outgoing->IsFinished || Outgoing->IsDropped ||
                           Param->Status ==
                               Host::WasiP2::ResponseOutparamState::Failed;
                  })) {
    Outgoing->IsDropped = !Outgoing->IsFinished;
  }
  return true;
}

// Answer the client at Node with the handler HandleName of CompVM, one of
// WASI 0.3 when IsP3; IsFresh tells an instance that met no request yet.
void serveRequest(VM::ComponentVM &CompVM,
                  Host::WasiComponent::WasiHosts &Hosts,
                  const std::string &HandleName, bool IsP3,
                  const std::shared_ptr<Host::WASI::VINode> &Node,
                  bool &IsFresh) {
  std::string Head;
  std::string Rest;
  if (!receiveHead(*Node, Head, Rest)) {
    return;
  }
  bool IsWaiting = false;
  auto Request = Host::WasiComponent::decodeHttp11Request(Head, IsWaiting);
  if (!Request) {
    sendText(*Node, getErrorResponse(400, "Bad Request"sv));
    return;
  }
  if (IsWaiting) {
    sendText(*Node, "HTTP/1.1 100 Continue\r\n\r\n"sv);
  }
  // Every request meets an instance of its own.
  if (!IsFresh && !CompVM.instantiate()) {
    sendText(*Node, getErrorResponse(500, "Internal Server Error"sv));
    return;
  }
  IsFresh = false;

  // The body arrives over the connection as the handler reads it.
  Host::WasiComponent::IncomingBody &Body = *(*Request)->Body;
  Body.BetweenBytes =
      static_cast<uint64_t>(std::chrono::nanoseconds(ClientTimeout).count());
  Body.Deadline = std::chrono::steady_clock::now() + ClientTimeout;
  Body.decode(Span<const uint8_t>(
      reinterpret_cast<const uint8_t *>(Rest.data()), Rest.size()));
  const auto BodyConn = std::make_shared<Host::WasiComponent::Connection>(Node);
  if (Body.Status != Host::WasiComponent::IncomingBodyState::Ended &&
      !Body.Failure) {
    Body.Conn = BodyConn;
  }
  Host::WasiP2::HttpHost &Http = Hosts.getHttpP2();
  auto Param = std::make_unique<Host::WasiP2::ResponseOutparam>();
  Param->Conn = std::make_shared<Host::WasiComponent::Connection>(Node);
  Param->BetweenBytes = Body.BetweenBytes;
  Param->IsHead =
      (*Request)->ReqMethod.Kind == Host::WasiComponent::MethodKind::Head;
  Param->IsHttp10 = (*Request)->IsHttp10;
  const uint64_t ParamRep = Http.Outparams.add(std::move(Param));

  bool IsHandled = false;
  uint64_t RequestRep = 0;
  Host::WasiP3::HttpHost &Http3 = Hosts.getHttpP3();
  if (IsP3) {
    // A 0.3 handler returns the response its outparam would be set to.
    auto Handed = std::make_unique<Host::WasiP3::Request>();
    static_cast<Host::WasiComponent::RequestHead &>(*Handed) =
        std::move(static_cast<Host::WasiComponent::RequestHead &>(**Request));
    Handed->Body.Incoming = std::move((*Request)->Body);
    RequestRep = Http3.Requests.add(std::move(Handed));
    IsHandled = handleRequest(CompVM, Hosts, HandleName, RequestRep, ParamRep);
  } else {
    RequestRep = Http.IncomingRequests.add(std::move(*Request));
    const std::vector<ComponentValVariant> Args{
        makeComponentVal(OwnVal{RequestRep}),
        makeComponentVal(OwnVal{ParamRep})};
    IsHandled = static_cast<bool>(CompVM.execute(HandleName, Args));
  }
  const bool IsSent = finishResponse(Http, ParamRep);

  // A request nobody answered gets the answer of the server; an outparam
  // the handler let go without setting it is gone from the table.
  auto Outparam = Http.Outparams.remove(ParamRep);
  if (!IsSent && (!Outparam || Outparam->Status ==
                                   Host::WasiP2::ResponseOutparamState::Head)) {
    if (IsHandled && (!Outparam || !Outparam->Response)) {
      spdlog::error("The handler returned without setting a response."sv);
    } else if (IsHandled && !*Outparam->Response) {
      spdlog::error(
          "The handler answered with the error `{}`."sv,
          Runtime::Component::Wit<Host::WasiComponent::HttpError>::getLabel(
              Outparam->Response->error().Kind));
    }
    sendText(*Node, getErrorResponse(500, "Internal Server Error"sv));
  }
  if (Outparam && Outparam->Response && *Outparam->Response) {
    Http.OutgoingBodies.remove((**Outparam->Response).BodyRep);
  }
  if (IsP3) {
    Http3.Requests.remove(RequestRep);
  } else {
    Http.IncomingRequests.remove(RequestRep);
  }
  // A body the instance left behind must not keep the connection open.
  BodyConn->close();
}

// A VM with an instance of Comp, or of Code read from InputPath; null, with
// the error logged, when it cannot be served.
std::unique_ptr<VM::ComponentVM>
newServerVM(const struct DriverToolOptions &Opt, const Configure &Conf,
            const std::filesystem::path &InputPath, Span<const Byte> Code,
            std::unique_ptr<AST::Component::Component> Comp) {
  auto CompVM = std::make_unique<VM::ComponentVM>(Conf);
  if (!(Comp ? CompVM->loadWasm(std::move(Comp)) : CompVM->loadWasm(Code)) ||
      !CompVM->validate()) {
    return nullptr;
  }
  // The WASI environment is there before the linked components and the
  // component are instantiated, which may read it.
  if (getWasiHosts(*CompVM) == nullptr ||
      !initWasiHosts(Opt, *CompVM, InputPath, {}) ||
      !registerLinkedModules(Opt, *CompVM) || !CompVM->instantiate()) {
    return nullptr;
  }
  return CompVM;
}

// The export `handle` of the interface Prefix names, of any version of its
// line; empty when the component of CompVM has none.
std::string getHandleName(const VM::ComponentVM &CompVM,
                          std::string_view Prefix) {
  const std::string_view Suffix = "#handle"sv;
  for (const auto &Func : CompVM.getFunctionList()) {
    // The version is the canonical one, or one of its line in full.
    const std::string_view Name = Func.first;
    if (Name.size() >= Prefix.size() + Suffix.size() &&
        Name.substr(0, Prefix.size()) == Prefix &&
        (Name[Prefix.size()] == '.' || Name[Prefix.size()] == '#') &&
        Name.substr(Name.size() - Suffix.size()) == Suffix) {
      return Func.first;
    }
  }
  return {};
}

// Whether the export HandleName of CompVM has the type of `handle` of the
// WASI 0.3 handler the host offers, the type its result is read as.
bool hasHandlerType(VM::ComponentVM &CompVM, const std::string &HandleName) {
  const auto *Handle =
      CompVM.getActiveComponent()->findExportedFunction(HandleName);
  const auto *Handler = CompVM.getStoreManager().findInstance(
      std::string_view(HandleName).substr(0, HandleName.find('#')));
  const auto *Expected =
      Handler != nullptr ? Handler->findExportedFunction("handle"sv) : nullptr;
  if (Handle == nullptr || Expected == nullptr) {
    return false;
  }
  auto IsSame = CompVM.getExecutor().matchFuncType(
      *Expected->getTypeInstance(), Expected->getFuncType(), *Handle);
  return IsSame && *IsSame;
}

} // namespace

int ServeTool(struct DriverToolOptions &Opt) noexcept {
  std::ios::sync_with_stdio(false);

  // A server runs a component, whether or not the proposal was asked for.
  Configure Conf = createConfigure(Opt);
  Conf.addProposal(Proposal::Component);
  setMemoryPageLimit(Opt, Conf);
  setTableSizeLimit(Opt, Conf);
  Conf.addHostRegistration(HostRegistration::Wasi);
  const auto InputPath = getInputPath(Opt);
  if (!InputPath) {
    return EXIT_FAILURE;
  }

  // The file is read once: every worker starts from the same bytes.
  auto Code = Loader::Loader::loadFile(*InputPath);
  if (!Code) {
    return EXIT_FAILURE;
  }
  VM::VM Parser(Conf);
  auto Unit = Parser.getLoader().parseWasmUnit(*Code);
  if (!Unit) {
    spdlog::error(ErrInfo::InfoFile(*InputPath));
    return EXIT_FAILURE;
  }
  auto *CompAST =
      std::get_if<std::unique_ptr<AST::Component::Component>>(&*Unit);
  if (CompAST == nullptr) {
    spdlog::error("The serve command requires a component."sv);
    return EXIT_FAILURE;
  }
  // The component links, and exports the handler of its requests: `handle`
  // of `wasi:http/handler`, else of `wasi:http/incoming-handler`.
  auto FirstVM = newServerVM(Opt, Conf, *InputPath, *Code, std::move(*CompAST));
  if (!FirstVM) {
    return EXIT_FAILURE;
  }
  std::string HandleName = getHandleName(*FirstVM, "wasi:http/handler@0.3"sv);
  const bool IsP3 = !HandleName.empty();
  if (!IsP3) {
    HandleName = getHandleName(*FirstVM, "wasi:http/incoming-handler@0.2"sv);
  }
  if (HandleName.empty()) {
    spdlog::error("The component exports no `wasi:http/handler` of WASI 0.3 "
                  "and no `wasi:http/incoming-handler` of WASI 0.2."sv);
    return EXIT_FAILURE;
  }
  if (IsP3 && !hasHandlerType(*FirstVM, HandleName)) {
    spdlog::error("The export {} does not have the type of `handle` of "
                  "`wasi:http/handler`."sv,
                  HandleName);
    return EXIT_FAILURE;
  }

  const std::string &ServeAddr = Opt.ServeAddr.value();
  std::string Bound;
  std::vector<std::shared_ptr<Host::WASI::VINode>> Listeners;
  Listeners.push_back(listenOn(ServeAddr, Bound));
  if (!Listeners[0]) {
    spdlog::error("Cannot listen on {}."sv, ServeAddr);
    return EXIT_FAILURE;
  }
  if (!Opt.ShutdownAddr.value().empty()) {
    std::string Unused;
    Listeners.push_back(listenOn(Opt.ShutdownAddr.value(), Unused));
    if (!Listeners[1]) {
      spdlog::error("Cannot listen on {}."sv, Opt.ShutdownAddr.value());
      return EXIT_FAILURE;
    }
  }
  // A client that leaves early is an error of the write, not a signal; an
  // interrupt or a termination stops the server once its clients are served.
  const PipeSignalScope PipeSignal;
  std::optional<uint64_t> Stop;
#if WASMEDGE_OS_LINUX || WASMEDGE_OS_MACOS
  const StopSignalScope StopSignal;
  if (StopSignal.Pipe[0] >= 0) {
    Stop = static_cast<uint64_t>(StopSignal.Pipe[0]);
  }
#endif
  fmt::print(stderr, "Serving HTTP on http://{}/\n"sv, Bound);
  std::fflush(stderr);

  // A worker waits for a connection with a VM of its own and starts another
  // when none is left waiting; a stop wakes every waiting worker.
  const Host::WASI::VINode *Shutdown =
      Listeners.size() > 1 ? Listeners[1].get() : nullptr;
  std::mutex Mutex;
  std::vector<std::thread> Workers;
  size_t Started = 1;
  size_t Waiting = 1;
  bool IsStopping = false;
  std::function<void(std::unique_ptr<VM::ComponentVM>)> Work =
      [&](std::unique_ptr<VM::ComponentVM> CompVM) {
        if (!CompVM) {
          CompVM = newServerVM(Opt, Conf, *InputPath, *Code, nullptr);
        }
        bool IsFresh = true;
        bool IsRefused = false;
        std::optional<std::chrono::steady_clock::time_point> Retry;
        while (true) {
          // After a refused accept, the wait is for a stop or the retry time.
          if (!CompVM || waitConnection(Retry ? nullptr : Listeners[0].get(),
                                        Shutdown, Stop, Retry)) {
            std::unique_lock Lock(Mutex);
            Waiting -= 1;
            return;
          }
          Retry.reset();
          auto Accepted = Listeners[0]->sockAccept(__WASI_FDFLAGS_NONBLOCK);
          if (!Accepted) {
            // Out of descriptors or memory, the next try waits; a client
            // that left, or that another worker took, needs none.
            if (Accepted.error() == __WASI_ERRNO_MFILE ||
                Accepted.error() == __WASI_ERRNO_NFILE ||
                Accepted.error() == __WASI_ERRNO_NOBUFS ||
                Accepted.error() == __WASI_ERRNO_NOMEM) {
              if (!std::exchange(IsRefused, true)) {
                spdlog::error("The server cannot accept a connection."sv);
              }
              Retry = std::chrono::steady_clock::now() + AcceptRetry;
            }
            continue;
          }
          {
            std::unique_lock Lock(Mutex);
            Waiting -= 1;
            if (Waiting == 0 && Started < MaxWorkers && !IsStopping) {
              try {
                Workers.emplace_back(Work, nullptr);
                Started += 1;
                Waiting += 1;
              } catch (const std::system_error &) {
                // The clients wait for the workers that are there.
              }
            }
          }
          serveRequest(*CompVM, *getWasiHosts(*CompVM), HandleName, IsP3,
                       *Accepted, IsFresh);
          std::unique_lock Lock(Mutex);
          Waiting += 1;
        }
      };
  try {
    Workers.emplace_back(Work, std::move(FirstVM));
  } catch (const std::system_error &) {
    spdlog::error("The server cannot start a thread."sv);
    return EXIT_FAILURE;
  }
  // The workers may all be busy with clients: the main thread waits for the
  // stop, and without a source of it for the workers.
  if (Shutdown != nullptr || Stop) {
    while (!waitConnection(nullptr, Shutdown, Stop, std::nullopt)) {
    }
    std::unique_lock Lock(Mutex);
    IsStopping = true;
  }
  while (true) {
    std::thread Worker;
    {
      std::unique_lock Lock(Mutex);
      if (Workers.empty()) {
        break;
      }
      Worker = std::move(Workers.back());
      Workers.pop_back();
    }
    Worker.join();
  }
  return EXIT_SUCCESS;
}

} // namespace Driver
} // namespace WasmEdge
