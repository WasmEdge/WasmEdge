// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "host/wasi/component/connection.h"

#include "common/defines.h"
#include "host/wasi/component/node.h"

#include <array>
#include <utility>

#if !WASMEDGE_OS_WINDOWS
#include "openssl.h"
#endif

namespace WasmEdge {
namespace Host {
namespace WasiComponent {

#if !WASMEDGE_OS_WINDOWS

namespace {

// The context every session of the process comes from, made for the first
// one with the trusted roots of the system; null when Lib cannot make it.
SSL_CTX_ *getClientContext(const OpenSSL &Lib) noexcept {
  static SSL_CTX_ *const Context = [&Lib]() noexcept {
    SSL_CTX_ *New = Lib.SSL_CTX_new(Lib.TLS_client_method());
    if (New != nullptr) {
      Lib.SSL_CTX_ctrl(New, SSL_CTRL_SET_MIN_PROTO_VERSION_, TLS1_2_VERSION_,
                       nullptr);
      Lib.SSL_CTX_set_verify(New, SSL_VERIFY_PEER_, nullptr);
      Lib.SSL_CTX_set_default_verify_paths(New);
    }
    return New;
  }();
  return Context;
}

} // namespace

// The shared library has the lookup that loads OpenSSL; any other binary gets
// this one, and no TLS.
[[gnu::weak]] const OpenSSL *getOpenSSL() noexcept { return nullptr; }

bool Connection::hasTls() noexcept { return getOpenSSL() != nullptr; }

bool Connection::startTls(const std::string &ServerName) noexcept {
  const OpenSSL *Loaded = getOpenSSL();
  if (Loaded == nullptr) {
    return false;
  }
  SSL_CTX_ *Context = getClientContext(*Loaded);
  if (Context == nullptr) {
    return false;
  }
  SSL_ *NewSsl = Loaded->SSL_new(Context);
  BIO_ *NewIn = Loaded->BIO_new(Loaded->BIO_s_mem());
  BIO_ *NewOut = Loaded->BIO_new(Loaded->BIO_s_mem());
  if (NewSsl == nullptr || NewIn == nullptr || NewOut == nullptr) {
    Loaded->BIO_free(NewIn);
    Loaded->BIO_free(NewOut);
    Loaded->SSL_free(NewSsl);
    return false;
  }
  // The session works on memory: its bytes travel through the socket.
  Loaded->SSL_set_bio(NewSsl, NewIn, NewOut);
  Loaded->SSL_set_connect_state(NewSsl);
  Loaded->SSL_ctrl(NewSsl, SSL_CTRL_MODE_,
                   SSL_MODE_ENABLE_PARTIAL_WRITE_ |
                       SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER_,
                   nullptr);
  // The certificate names the address, or the host the hello asks for.
  if (Loaded->X509_VERIFY_PARAM_set1_ip_asc(Loaded->SSL_get0_param(NewSsl),
                                            ServerName.c_str()) != 1 &&
      (Loaded->SSL_set1_host(NewSsl, ServerName.c_str()) != 1 ||
       Loaded->SSL_ctrl(NewSsl, SSL_CTRL_SET_TLSEXT_HOSTNAME_,
                        TLSEXT_NAMETYPE_host_name_,
                        const_cast<char *>(ServerName.c_str())) != 1)) {
    Loaded->SSL_free(NewSsl);
    return false;
  }
  Lib = Loaded;
  Ssl = NewSsl;
  In = NewIn;
  Out = NewOut;
  return true;
}

WASI::WasiExpect<void> Connection::flush() noexcept {
  std::array<uint8_t, 16384> Buffer;
  while (true) {
    const int Count =
        Lib->BIO_read(Out, Buffer.data(), static_cast<int>(Buffer.size()));
    if (Count <= 0) {
      break;
    }
    Outbox.insert(Outbox.end(), Buffer.begin(), Buffer.begin() + Count);
  }
  size_t Done = 0;
  WASI::WasiExpect<void> Res;
  while (Done < Outbox.size()) {
    std::array<Span<const uint8_t>, 1> IOVs{
        Span<const uint8_t>(Outbox).subspan(Done)};
    __wasi_size_t Sent = 0;
    Res = Node->sockSend(IOVs, static_cast<__wasi_siflags_t>(0), Sent);
    if (Res && Sent == 0) {
      Res = WASI::WasiUnexpect(__WASI_ERRNO_PIPE);
    }
    if (!Res) {
      IsWriteWanted = true;
      break;
    }
    Done += Sent;
  }
  Outbox.erase(Outbox.begin(),
               Outbox.begin() + static_cast<std::ptrdiff_t>(Done));
  return Res;
}

WASI::WasiExpect<void> Connection::fill() noexcept {
  std::array<uint8_t, 16384> Buffer;
  std::array<Span<uint8_t>, 1> IOVs{Span<uint8_t>(Buffer)};
  __wasi_size_t Count = 0;
  __wasi_roflags_t RoFlags = static_cast<__wasi_roflags_t>(0);
  IsWriteWanted = false;
  EXPECTED_TRY(
      Node->sockRecv(IOVs, static_cast<__wasi_riflags_t>(0), Count, RoFlags));
  if (Count == 0) {
    // The session reads the end instead of waiting for more.
    HasPeerEnded = true;
    Lib->BIO_ctrl(In, BIO_C_SET_BUF_MEM_EOF_RETURN_, 0, nullptr);
  } else {
    Lib->BIO_write(In, Buffer.data(), static_cast<int>(Count));
  }
  return {};
}

template <typename T>
WASI::WasiExpect<__wasi_size_t> Connection::run(T &&Operation,
                                                bool IsRead) noexcept {
  while (true) {
    if (auto Res = flush(); !Res && !IsRead) {
      return WASI::WasiUnexpect(Res.error());
    }
    Lib->ERR_clear_error();
    size_t Count = 0;
    const int Ret = Operation(Count);
    if (Ret > 0) {
      // What the socket does not take now goes out with the next transfer.
      static_cast<void>(flush());
      return static_cast<__wasi_size_t>(Count);
    }
    switch (Lib->SSL_get_error(Ssl, Ret)) {
    case SSL_ERROR_WANT_READ_:
      if (auto Res = flush(); !Res && !IsRead) {
        return WASI::WasiUnexpect(Res.error());
      }
      if (HasPeerEnded) {
        return WASI::WasiUnexpect(__WASI_ERRNO_CONNRESET);
      }
      EXPECTED_TRY(fill());
      continue;
    case SSL_ERROR_WANT_WRITE_:
      continue;
    case SSL_ERROR_ZERO_RETURN_:
      return static_cast<__wasi_size_t>(0);
    case SSL_ERROR_SYSCALL_:
      // The peer left without closing the session.
      return WASI::WasiUnexpect(__WASI_ERRNO_CONNRESET);
    default:
      break;
    }
    const unsigned long Code = Lib->ERR_peek_error();
    const int From =
        static_cast<int>((Code >> (Lib->HasOldErrors ? 24 : 23)) & 0xFF);
    const int Reason =
        static_cast<int>(Code & (Lib->HasOldErrors ? 0xFFFUL : 0x7FFFFFUL));
    if (Lib->SSL_get_verify_result(Ssl) != X509_V_OK_) {
      IsCertificateRefused = true;
    } else if (From == ERR_LIB_SSL_ && Reason > SSL_AD_REASON_OFFSET_ &&
               Reason <= SSL_AD_REASON_OFFSET_ + 255) {
      TlsAlert = static_cast<uint8_t>(Reason - SSL_AD_REASON_OFFSET_);
    } else if (HasPeerEnded) {
      return WASI::WasiUnexpect(__WASI_ERRNO_CONNRESET);
    }
    return WASI::WasiUnexpect(__WASI_ERRNO_PROTO);
  }
}

WASI::WasiExpect<void> Connection::handshake() noexcept {
  if (Ssl == nullptr) {
    return {};
  }
  EXPECTED_TRY(run(
      [this](size_t &) noexcept { return Lib->SSL_do_handshake(Ssl); }, false));
  return {};
}

#else

bool Connection::hasTls() noexcept { return false; }

bool Connection::startTls(const std::string &) noexcept { return false; }

WASI::WasiExpect<void> Connection::handshake() noexcept { return {}; }

#endif

Connection::Connection(std::shared_ptr<WASI::VINode> SocketNode) noexcept
    : Node(std::move(SocketNode)) {}

Connection::~Connection() noexcept { close(); }

void Connection::close() noexcept {
#if !WASMEDGE_OS_WINDOWS
  if (Ssl != nullptr) {
    Lib->SSL_free(Ssl);
  }
#endif
  Lib = nullptr;
  Ssl = nullptr;
  In = nullptr;
  Out = nullptr;
  Outbox.clear();
  HasPeerEnded = false;
  Node.reset();
}

WASI::WasiExpect<__wasi_size_t>
Connection::recv(Span<uint8_t> Buffer) noexcept {
  if (!Node) {
    return WASI::WasiUnexpect(__WASI_ERRNO_BADF);
  }
#if !WASMEDGE_OS_WINDOWS
  if (Ssl != nullptr) {
    return run(
        [this, Buffer](size_t &Count) noexcept {
          return Lib->SSL_read_ex(Ssl, Buffer.data(), Buffer.size(), &Count);
        },
        true);
  }
#endif
  std::array<Span<uint8_t>, 1> IOVs{Buffer};
  __wasi_size_t Count = 0;
  __wasi_roflags_t RoFlags = static_cast<__wasi_roflags_t>(0);
  IsWriteWanted = false;
  EXPECTED_TRY(
      Node->sockRecv(IOVs, static_cast<__wasi_riflags_t>(0), Count, RoFlags));
  return Count;
}

WASI::WasiExpect<__wasi_size_t>
Connection::send(Span<const uint8_t> Data) noexcept {
  if (!Node) {
    return WASI::WasiUnexpect(__WASI_ERRNO_BADF);
  }
#if !WASMEDGE_OS_WINDOWS
  if (Ssl != nullptr) {
    return run(
        [this, Data](size_t &Count) noexcept {
          return Lib->SSL_write_ex(Ssl, Data.data(), Data.size(), &Count);
        },
        false);
  }
#endif
  std::array<Span<const uint8_t>, 1> IOVs{Data};
  __wasi_size_t Sent = 0;
  IsWriteWanted = true;
  EXPECTED_TRY(Node->sockSend(IOVs, static_cast<__wasi_siflags_t>(0), Sent));
  return Sent;
}

Expect<void>
connWait(Runtime::Component::CallingFrame &Frame, const Connection &Conn,
         std::optional<std::chrono::steady_clock::time_point> Until,
         std::function<bool()> Stop) noexcept {
  auto Handle = Conn.getNode().getNativeHandler();
  if (!Handle) {
    return {};
  }
  std::vector<PollEntry> Entries{
      PollEntry{*Handle, Conn.isWriteWanted(), false}};
  // The bytes the socket did not take go on while the session waits to read.
  if (!Conn.isWriteWanted() && Conn.hasOutput()) {
    Entries.push_back(PollEntry{*Handle, true, false});
  }
  return Frame.waitAny(std::move(Stop), Until, std::move(Entries));
}

Expect<WASI::WasiExpect<__wasi_size_t>>
connRecv(Runtime::Component::CallingFrame &Frame, Connection &Conn,
         Span<uint8_t> Buffer,
         std::optional<std::chrono::steady_clock::time_point> Until,
         const std::function<bool()> &Stop) noexcept {
  while (true) {
    auto Res = Conn.recv(Buffer);
    if (Res || !isPending(Res.error())) {
      return Expect<WASI::WasiExpect<__wasi_size_t>>(std::in_place,
                                                     std::move(Res));
    }
    if (Until && std::chrono::steady_clock::now() >= *Until) {
      return Expect<WASI::WasiExpect<__wasi_size_t>>(
          std::in_place, WASI::WasiExpect<__wasi_size_t>(
                             WASI::WasiUnexpect(__WASI_ERRNO_TIMEDOUT)));
    }
    EXPECTED_TRY(connWait(Frame, Conn, Until, Stop));
    if (Frame.isCancelled() || (Stop && Stop())) {
      return Expect<WASI::WasiExpect<__wasi_size_t>>(
          std::in_place, WASI::WasiExpect<__wasi_size_t>(
                             WASI::WasiUnexpect(__WASI_ERRNO_CANCELED)));
    }
  }
}

Expect<WASI::WasiExpect<void>>
connSend(Runtime::Component::CallingFrame &Frame, Connection &Conn,
         Span<const uint8_t> Data,
         std::optional<std::chrono::steady_clock::time_point> Until,
         const std::function<bool()> &Stop) noexcept {
  auto Fail = [](__wasi_errno_t Errno) {
    return Expect<WASI::WasiExpect<void>>(
        std::in_place, WASI::WasiExpect<void>(WASI::WasiUnexpect(Errno)));
  };
  while (!Data.empty()) {
    auto Sent = Conn.send(Data);
    if (Sent) {
      if (*Sent == 0) {
        return Fail(__WASI_ERRNO_PIPE);
      }
      Data = Data.subspan(*Sent);
      continue;
    }
    if (!isPending(Sent.error())) {
      return Fail(Sent.error());
    }
    if (Until && std::chrono::steady_clock::now() >= *Until) {
      return Fail(__WASI_ERRNO_TIMEDOUT);
    }
    EXPECTED_TRY(connWait(Frame, Conn, Until, Stop));
    if (Frame.isCancelled() || (Stop && Stop())) {
      return Fail(__WASI_ERRNO_CANCELED);
    }
  }
  return Expect<WASI::WasiExpect<void>>(std::in_place,
                                        WASI::WasiExpect<void>{});
}

Expect<WASI::WasiExpect<__wasi_size_t>>
connSend(Runtime::Component::CallingFrame &Frame, Connection &Conn,
         Span<const uint8_t> Data, std::string &Input,
         std::optional<std::chrono::steady_clock::time_point> Until,
         const std::function<bool()> &Stop) noexcept {
  auto Fail = [](__wasi_errno_t Errno) {
    return Expect<WASI::WasiExpect<__wasi_size_t>>(
        std::in_place,
        WASI::WasiExpect<__wasi_size_t>(WASI::WasiUnexpect(Errno)));
  };
  std::array<uint8_t, 4096> Buffer;
  __wasi_size_t Done = 0;
  // A peer that sent its last byte wakes the wait no more.
  bool IsReceiving = true;
  while (Done < Data.size()) {
    auto Sent = Conn.send(Data.subspan(Done));
    if (Sent) {
      if (*Sent == 0) {
        return Fail(__WASI_ERRNO_PIPE);
      }
      Done += *Sent;
      continue;
    }
    if (!isPending(Sent.error())) {
      return Fail(Sent.error());
    }
    if (Until && std::chrono::steady_clock::now() >= *Until) {
      return Fail(__WASI_ERRNO_TIMEDOUT);
    }
    auto Handle = Conn.getNode().getNativeHandler();
    if (!Handle) {
      return Fail(Handle.error());
    }
    std::vector<PollEntry> Entries{
        PollEntry{*Handle, Conn.isWriteWanted(), false}};
    if (IsReceiving && Conn.isWriteWanted()) {
      Entries.push_back(PollEntry{*Handle, false, false});
    }
    EXPECTED_TRY(Frame.waitAny(Stop, Until, std::move(Entries)));
    if (Frame.isCancelled() || (Stop && Stop())) {
      return Fail(__WASI_ERRNO_CANCELED);
    }
    if (IsReceiving) {
      auto Got = Conn.recv(Buffer);
      if (Got && *Got > 0) {
        Input.append(reinterpret_cast<const char *>(Buffer.data()), *Got);
        break;
      }
      IsReceiving = !Got && isPending(Got.error());
    }
  }
  return Expect<WASI::WasiExpect<__wasi_size_t>>(
      std::in_place, WASI::WasiExpect<__wasi_size_t>(Done));
}

Expect<WASI::WasiExpect<void>>
connHandshake(Runtime::Component::CallingFrame &Frame, Connection &Conn,
              std::chrono::steady_clock::time_point Until,
              const std::function<bool()> &Stop) noexcept {
  while (true) {
    auto Res = Conn.handshake();
    if (Res || !isPending(Res.error())) {
      return Expect<WASI::WasiExpect<void>>(std::in_place, std::move(Res));
    }
    if (std::chrono::steady_clock::now() >= Until) {
      return Expect<WASI::WasiExpect<void>>(
          std::in_place,
          WASI::WasiExpect<void>(WASI::WasiUnexpect(__WASI_ERRNO_TIMEDOUT)));
    }
    EXPECTED_TRY(connWait(Frame, Conn, Until, Stop));
    if (Frame.isCancelled() || (Stop && Stop())) {
      return Expect<WASI::WasiExpect<void>>(
          std::in_place,
          WASI::WasiExpect<void>(WASI::WasiUnexpect(__WASI_ERRNO_CANCELED)));
    }
  }
}

} // namespace WasiComponent
} // namespace Host
} // namespace WasmEdge
