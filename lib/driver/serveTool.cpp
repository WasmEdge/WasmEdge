// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/configure.h"
#include "common/spdlog.h"
#include "driver/tool.h"
#include "host/wasi/component/connection.h"
#include "host/wasi/component/hosts.h"
#include "host/wasi/component/node.h"
#include "host/wasi/component/sockets.h"
#include "host/wasi/p2/http.h"
#include "system/poll.h"
#include "vm/component_vm.h"
#include "vm/vm.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

using namespace std::literals;

namespace WasmEdge {
namespace Driver {

namespace {

// The time a client has to send the head of its request, and the time it may
// stay silent after that: one client at a time is served.
constexpr std::chrono::seconds ClientTimeout{30};
// The most a request head takes.
constexpr size_t MaxHeadSize = 65536;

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

// Wait until one of the sockets has a connection: its index.
size_t
waitConnection(Span<const std::shared_ptr<Host::WASI::VINode>> Listeners) {
  std::vector<PollEntry> Entries;
  for (const auto &Listener : Listeners) {
    Entries.push_back(
        PollEntry{Listener->getNativeHandler().value_or(0), false, false});
  }
  while (true) {
    Poll::wait(Entries, std::nullopt);
    for (size_t I = 0; I < Entries.size(); ++I) {
      if (Entries[I].Ready) {
        return I;
      }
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

// Receive the head of a request from Node into Head, and what arrived after
// it into Rest; false for a client that sends no whole head in time.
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
      if (!Host::WasiComponent::isPending(Res.error()) || !Handle ||
          std::chrono::steady_clock::now() >= Until) {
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

} // namespace

int ServeTool(struct DriverToolOptions &Opt) noexcept {
  std::ios::sync_with_stdio(false);

  Configure Conf = createConfigure(Opt);
  setMemoryPageLimit(Opt, Conf);
  setTableSizeLimit(Opt, Conf);
  Conf.addHostRegistration(HostRegistration::Wasi);
  const auto InputPath = getInputPath(Opt);
  if (!InputPath) {
    return EXIT_FAILURE;
  }

  // A server runs a component: the handler of the requests it exports.
  VM::VM Parser(Conf);
  auto Unit = Parser.getLoader().parseWasmUnit(*InputPath);
  if (!Unit) {
    return EXIT_FAILURE;
  }
  auto *CompAST =
      std::get_if<std::unique_ptr<AST::Component::Component>>(&*Unit);
  if (CompAST == nullptr) {
    spdlog::error("The serve command requires a component."sv);
    return EXIT_FAILURE;
  }
  VM::ComponentVM CompVM(Conf);
  if (!registerLinkedModules(Opt, CompVM)) {
    return EXIT_FAILURE;
  }
  if (!CompVM.loadWasm(std::move(*CompAST)) || !CompVM.validate()) {
    return EXIT_FAILURE;
  }
  auto *Hosts = getWasiHosts(CompVM);
  if (Hosts == nullptr || !initWasiHosts(Opt, CompVM, *InputPath, {})) {
    return EXIT_FAILURE;
  }

  // The component links, and exports `handle` of `wasi:http/incoming-handler`.
  if (!CompVM.instantiate()) {
    return EXIT_FAILURE;
  }
  std::string HandleName;
  const std::string_view Prefix = "wasi:http/incoming-handler@0.2"sv;
  const std::string_view Suffix = "#handle"sv;
  for (const auto &Func : CompVM.getFunctionList()) {
    // The version is the canonical `0.2`, or one of its line in full.
    const std::string_view Name = Func.first;
    if (Name.size() >= Prefix.size() + Suffix.size() &&
        Name.substr(0, Prefix.size()) == Prefix &&
        (Name[Prefix.size()] == '.' || Name[Prefix.size()] == '#') &&
        Name.substr(Name.size() - Suffix.size()) == Suffix) {
      HandleName = Func.first;
    }
  }
  if (HandleName.empty()) {
    spdlog::error("The component exports no `wasi:http/incoming-handler` of "
                  "WASI 0.2."sv);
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
  fmt::print(stderr, "Serving HTTP on http://{}/\n"sv, Bound);
  std::fflush(stderr);

  // A client that leaves early is an error of the write, not a signal.
  const PipeSignalScope PipeSignal;

  Host::WasiP2::HttpHost &Http = Hosts->getHttpP2();
  bool IsFresh = true;
  while (true) {
    // A connection on the shutdown address ends the server.
    if (waitConnection(Listeners) != 0) {
      return EXIT_SUCCESS;
    }
    auto Accepted = Listeners[0]->sockAccept(__WASI_FDFLAGS_NONBLOCK);
    if (!Accepted) {
      continue;
    }
    const std::shared_ptr<Host::WASI::VINode> Node = std::move(*Accepted);
    std::string Head;
    std::string Rest;
    if (!receiveHead(*Node, Head, Rest)) {
      continue;
    }
    bool IsWaiting = false;
    auto Request = Host::WasiComponent::decodeHttp11Request(Head, IsWaiting);
    if (!Request) {
      sendText(*Node, getErrorResponse(400, "Bad Request"sv));
      continue;
    }
    if (IsWaiting) {
      sendText(*Node, "HTTP/1.1 100 Continue\r\n\r\n"sv);
    }
    // Every request meets an instance of its own.
    if (!IsFresh && !CompVM.instantiate()) {
      sendText(*Node, getErrorResponse(500, "Internal Server Error"sv));
      continue;
    }
    IsFresh = false;

    // The body arrives over the connection as the handler reads it.
    Host::WasiComponent::IncomingBody &Body = *(*Request)->Body;
    Body.BetweenBytes =
        static_cast<uint64_t>(std::chrono::nanoseconds(ClientTimeout).count());
    Body.Deadline = std::chrono::steady_clock::now() + ClientTimeout;
    Body.decode(Span<const uint8_t>(
        reinterpret_cast<const uint8_t *>(Rest.data()), Rest.size()));
    const auto BodyConn =
        std::make_shared<Host::WasiComponent::Connection>(Node);
    if (Body.Status != Host::WasiComponent::IncomingBodyState::Ended &&
        !Body.Failure) {
      Body.Conn = BodyConn;
    }
    auto Param = std::make_unique<Host::WasiP2::ResponseOutparam>();
    Param->Conn = std::make_shared<Host::WasiComponent::Connection>(Node);
    Param->BetweenBytes = Body.BetweenBytes;
    Param->IsHead =
        (*Request)->ReqMethod.Kind == Host::WasiComponent::MethodKind::Head;
    const uint64_t RequestRep = Http.IncomingRequests.add(std::move(*Request));
    const uint64_t ParamRep = Http.Outparams.add(std::move(Param));

    const std::vector<ComponentValVariant> Args{
        makeComponentVal(OwnVal{RequestRep}),
        makeComponentVal(OwnVal{ParamRep})};
    auto Handled = CompVM.execute(HandleName, Args);
    const bool IsSent = finishResponse(Http, ParamRep);

    // A request nobody answered gets the answer of the server; an outparam
    // the handler let go without setting it is gone from the table.
    auto Left = Http.Outparams.remove(ParamRep);
    if (!IsSent &&
        (!Left || Left->Status == Host::WasiP2::ResponseOutparamState::Head)) {
      if (Handled && (!Left || !Left->Response)) {
        spdlog::error("The handler returned without setting a response."sv);
      }
      sendText(*Node, getErrorResponse(500, "Internal Server Error"sv));
    }
    if (Left && Left->Response && *Left->Response) {
      Http.OutgoingBodies.remove((**Left->Response).BodyRep);
    }
    Http.IncomingRequests.remove(RequestRep);
    // A body the instance left behind must not keep the connection open.
    BodyConn->close();
  }
}

} // namespace Driver
} // namespace WasmEdge
