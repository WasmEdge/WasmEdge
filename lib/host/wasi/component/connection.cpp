// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "host/wasi/component/connection.h"

#include "common/defines.h"

#include <array>
#include <utility>

#if !WASMEDGE_OS_WINDOWS
#include "openssl.h"

#include <vector>
#endif

namespace WasmEdge {
namespace Host {
namespace WasiComponent {

#if !WASMEDGE_OS_WINDOWS

// The shared library has the lookup that loads OpenSSL; any other binary gets
// this one, and no TLS.
[[gnu::weak]] const OpenSSL *getOpenSSL() noexcept { return nullptr; }

// The session works on memory: the bytes it reads and writes travel through
// the socket of the connection.
struct Connection::Tls {
  explicit Tls(const OpenSSL &L) noexcept : Lib(L) {}
  ~Tls() noexcept {
    Lib.SSL_free(Ssl);
    Lib.SSL_CTX_free(Ctx);
  }
  const OpenSSL &Lib;
  SSL_CTX_ *Ctx = nullptr;
  SSL_ *Ssl = nullptr;
  /// The bytes of the peer, and the bytes for it; the session owns both.
  BIO_ *In = nullptr;
  BIO_ *Out = nullptr;
  /// The bytes the socket did not take yet.
  std::vector<uint8_t> Outbox;
  bool PeerEnded = false;
};

bool Connection::hasTls() noexcept { return getOpenSSL() != nullptr; }

bool Connection::startTls(const std::string &ServerName) noexcept {
  const OpenSSL *Lib = getOpenSSL();
  if (Lib == nullptr) {
    return false;
  }
  auto New = std::make_unique<Tls>(*Lib);
  New->Ctx = Lib->SSL_CTX_new(Lib->TLS_client_method());
  if (New->Ctx == nullptr) {
    return false;
  }
  // The server shows a certificate the trusted roots of the system vouch for.
  Lib->SSL_CTX_ctrl(New->Ctx, SSL_CTRL_SET_MIN_PROTO_VERSION_, TLS1_2_VERSION_,
                    nullptr);
  Lib->SSL_CTX_set_verify(New->Ctx, SSL_VERIFY_PEER_, nullptr);
  Lib->SSL_CTX_set_default_verify_paths(New->Ctx);
  New->Ssl = Lib->SSL_new(New->Ctx);
  BIO_ *In = Lib->BIO_new(Lib->BIO_s_mem());
  BIO_ *Out = Lib->BIO_new(Lib->BIO_s_mem());
  if (New->Ssl == nullptr || In == nullptr || Out == nullptr) {
    Lib->BIO_free(In);
    Lib->BIO_free(Out);
    return false;
  }
  Lib->SSL_set_bio(New->Ssl, In, Out);
  New->In = In;
  New->Out = Out;
  Lib->SSL_set_connect_state(New->Ssl);
  Lib->SSL_ctrl(New->Ssl, SSL_CTRL_MODE_,
                SSL_MODE_ENABLE_PARTIAL_WRITE_ |
                    SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER_,
                nullptr);
  // The certificate names the address, or the host the hello asks for.
  if (Lib->X509_VERIFY_PARAM_set1_ip_asc(Lib->SSL_get0_param(New->Ssl),
                                         ServerName.c_str()) != 1 &&
      (Lib->SSL_set1_host(New->Ssl, ServerName.c_str()) != 1 ||
       Lib->SSL_ctrl(New->Ssl, SSL_CTRL_SET_TLSEXT_HOSTNAME_,
                     TLSEXT_NAMETYPE_host_name_,
                     const_cast<char *>(ServerName.c_str())) != 1)) {
    return false;
  }
  Session = std::move(New);
  return true;
}

WASI::WasiExpect<void> Connection::flush() noexcept {
  std::array<uint8_t, 16384> Buffer;
  while (true) {
    const int Count = Session->Lib.BIO_read(Session->Out, Buffer.data(),
                                            static_cast<int>(Buffer.size()));
    if (Count <= 0) {
      break;
    }
    Session->Outbox.insert(Session->Outbox.end(), Buffer.begin(),
                           Buffer.begin() + Count);
  }
  size_t Done = 0;
  WASI::WasiExpect<void> Res;
  while (Done < Session->Outbox.size()) {
    std::array<Span<const uint8_t>, 1> IOVs{
        Span<const uint8_t>(Session->Outbox).subspan(Done)};
    __wasi_size_t Sent = 0;
    Res = Node->sockSend(IOVs, static_cast<__wasi_siflags_t>(0), Sent);
    if (Res && Sent == 0) {
      Res = WASI::WasiUnexpect(__WASI_ERRNO_PIPE);
    }
    if (!Res) {
      WantsWrite = true;
      break;
    }
    Done += Sent;
  }
  Session->Outbox.erase(Session->Outbox.begin(),
                        Session->Outbox.begin() +
                            static_cast<std::ptrdiff_t>(Done));
  return Res;
}

WASI::WasiExpect<void> Connection::fill() noexcept {
  std::array<uint8_t, 16384> Buffer;
  std::array<Span<uint8_t>, 1> IOVs{Span<uint8_t>(Buffer)};
  __wasi_size_t Count = 0;
  __wasi_roflags_t RoFlags = static_cast<__wasi_roflags_t>(0);
  WantsWrite = false;
  EXPECTED_TRY(
      Node->sockRecv(IOVs, static_cast<__wasi_riflags_t>(0), Count, RoFlags));
  if (Count == 0) {
    // The session reads the end instead of waiting for more.
    Session->PeerEnded = true;
    Session->Lib.BIO_ctrl(Session->In, BIO_C_SET_BUF_MEM_EOF_RETURN_, 0,
                          nullptr);
  } else {
    Session->Lib.BIO_write(Session->In, Buffer.data(), static_cast<int>(Count));
  }
  return {};
}

template <typename Op>
WASI::WasiExpect<__wasi_size_t> Connection::run(Op &&Do) noexcept {
  const OpenSSL &Lib = Session->Lib;
  while (true) {
    EXPECTED_TRY(flush());
    Lib.ERR_clear_error();
    size_t Count = 0;
    const int Ret = Do(Count);
    if (Ret > 0) {
      // What the socket does not take now goes out with the next transfer.
      static_cast<void>(flush());
      return static_cast<__wasi_size_t>(Count);
    }
    switch (Lib.SSL_get_error(Session->Ssl, Ret)) {
    case SSL_ERROR_WANT_READ_:
      EXPECTED_TRY(flush());
      if (Session->PeerEnded) {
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
    const unsigned long Code = Lib.ERR_peek_error();
    const int From =
        static_cast<int>((Code >> (Lib.HasOldErrors ? 24 : 23)) & 0xFF);
    const int Reason =
        static_cast<int>(Code & (Lib.HasOldErrors ? 0xFFFUL : 0x7FFFFFUL));
    if (Lib.SSL_get_verify_result(Session->Ssl) != X509_V_OK_) {
      Failure = TlsFailure{TlsFailure::Certificate, 0};
    } else if (From == ERR_LIB_SSL_ && Reason > SSL_AD_REASON_OFFSET_ &&
               Reason <= SSL_AD_REASON_OFFSET_ + 255) {
      Failure =
          TlsFailure{TlsFailure::Alert,
                     static_cast<uint8_t>(Reason - SSL_AD_REASON_OFFSET_)};
    } else if (Session->PeerEnded) {
      return WASI::WasiUnexpect(__WASI_ERRNO_CONNRESET);
    } else {
      Failure = TlsFailure{TlsFailure::Protocol, 0};
    }
    return WASI::WasiUnexpect(__WASI_ERRNO_PROTO);
  }
}

WASI::WasiExpect<void> Connection::handshake() noexcept {
  if (!Session) {
    return {};
  }
  EXPECTED_TRY(run([this](size_t &) noexcept {
    return Session->Lib.SSL_do_handshake(Session->Ssl);
  }));
  return {};
}

#else

struct Connection::Tls {};

bool Connection::hasTls() noexcept { return false; }

bool Connection::startTls(const std::string &) noexcept { return false; }

WASI::WasiExpect<void> Connection::handshake() noexcept { return {}; }

#endif

Connection::Connection(std::shared_ptr<WASI::VINode> N) noexcept
    : Node(std::move(N)) {}

Connection::~Connection() noexcept = default;

void Connection::close() noexcept {
  Session.reset();
  Node.reset();
}

WASI::WasiExpect<__wasi_size_t>
Connection::recv(Span<uint8_t> Buffer) noexcept {
  if (!Node) {
    return WASI::WasiUnexpect(__WASI_ERRNO_BADF);
  }
#if !WASMEDGE_OS_WINDOWS
  if (Session) {
    return run([this, Buffer](size_t &Count) noexcept {
      return Session->Lib.SSL_read_ex(Session->Ssl, Buffer.data(),
                                      Buffer.size(), &Count);
    });
  }
#endif
  std::array<Span<uint8_t>, 1> IOVs{Buffer};
  __wasi_size_t Count = 0;
  __wasi_roflags_t RoFlags = static_cast<__wasi_roflags_t>(0);
  WantsWrite = false;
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
  if (Session) {
    return run([this, Data](size_t &Count) noexcept {
      return Session->Lib.SSL_write_ex(Session->Ssl, Data.data(), Data.size(),
                                       &Count);
    });
  }
#endif
  std::array<Span<const uint8_t>, 1> IOVs{Data};
  __wasi_size_t Sent = 0;
  WantsWrite = true;
  EXPECTED_TRY(Node->sockSend(IOVs, static_cast<__wasi_siflags_t>(0), Sent));
  return Sent;
}

} // namespace WasiComponent
} // namespace Host
} // namespace WasmEdge
