// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "host/wasi/component/connection.h"

#include <array>
#include <utility>

#ifdef WASMEDGE_USE_OPENSSL
#include <vector>

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#endif

namespace WasmEdge {
namespace Host {
namespace WasiComponent {

#ifdef WASMEDGE_USE_OPENSSL

// The session works on memory: the bytes it reads and writes travel through
// the socket of the connection.
struct Connection::Tls {
  ~Tls() noexcept {
    SSL_free(Ssl);
    SSL_CTX_free(Ctx);
  }
  SSL_CTX *Ctx = nullptr;
  SSL *Ssl = nullptr;
  /// The bytes of the peer, and the bytes for it; the session owns both.
  BIO *In = nullptr;
  BIO *Out = nullptr;
  /// The bytes the socket did not take yet.
  std::vector<uint8_t> Outbox;
  bool PeerEnded = false;
};

bool Connection::hasTls() noexcept { return true; }

bool Connection::startTls(const std::string &ServerName) noexcept {
  auto New = std::make_unique<Tls>();
  New->Ctx = SSL_CTX_new(TLS_client_method());
  if (New->Ctx == nullptr) {
    return false;
  }
  // The server shows a certificate the trusted roots of the system vouch for.
  SSL_CTX_set_min_proto_version(New->Ctx, TLS1_2_VERSION);
  SSL_CTX_set_verify(New->Ctx, SSL_VERIFY_PEER, nullptr);
  SSL_CTX_set_default_verify_paths(New->Ctx);
  New->Ssl = SSL_new(New->Ctx);
  BIO *In = BIO_new(BIO_s_mem());
  BIO *Out = BIO_new(BIO_s_mem());
  if (New->Ssl == nullptr || In == nullptr || Out == nullptr) {
    BIO_free(In);
    BIO_free(Out);
    return false;
  }
  SSL_set_bio(New->Ssl, In, Out);
  New->In = In;
  New->Out = Out;
  SSL_set_connect_state(New->Ssl);
  SSL_set_mode(New->Ssl, SSL_MODE_ENABLE_PARTIAL_WRITE |
                             SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
  // The certificate names the address, or the host the hello asks for.
  if (X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(New->Ssl),
                                    ServerName.c_str()) != 1 &&
      (SSL_set1_host(New->Ssl, ServerName.c_str()) != 1 ||
       SSL_set_tlsext_host_name(New->Ssl, ServerName.c_str()) != 1)) {
    return false;
  }
  Session = std::move(New);
  return true;
}

WASI::WasiExpect<void> Connection::flush() noexcept {
  std::array<uint8_t, 16384> Buffer;
  while (true) {
    const int Count =
        BIO_read(Session->Out, Buffer.data(), static_cast<int>(Buffer.size()));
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
    BIO_set_mem_eof_return(Session->In, 0);
  } else {
    BIO_write(Session->In, Buffer.data(), static_cast<int>(Count));
  }
  return {};
}

template <typename Op>
WASI::WasiExpect<__wasi_size_t> Connection::run(Op &&Do) noexcept {
  while (true) {
    EXPECTED_TRY(flush());
    ERR_clear_error();
    size_t Count = 0;
    const int Ret = Do(Count);
    if (Ret > 0) {
      // What the socket does not take now goes out with the next transfer.
      static_cast<void>(flush());
      return static_cast<__wasi_size_t>(Count);
    }
    switch (SSL_get_error(Session->Ssl, Ret)) {
    case SSL_ERROR_WANT_READ:
      EXPECTED_TRY(flush());
      if (Session->PeerEnded) {
        return WASI::WasiUnexpect(__WASI_ERRNO_CONNRESET);
      }
      EXPECTED_TRY(fill());
      continue;
    case SSL_ERROR_WANT_WRITE:
      continue;
    case SSL_ERROR_ZERO_RETURN:
      return 0;
    case SSL_ERROR_SYSCALL:
      // The peer left without closing the session.
      return WASI::WasiUnexpect(__WASI_ERRNO_CONNRESET);
    default:
      break;
    }
    const unsigned long Code = ERR_peek_error();
    const int Reason = ERR_GET_REASON(Code);
    if (SSL_get_verify_result(Session->Ssl) != X509_V_OK) {
      Failure = TlsFailure{TlsFailure::Certificate, 0};
    } else if (ERR_GET_LIB(Code) == ERR_LIB_SSL &&
               Reason > SSL_AD_REASON_OFFSET &&
               Reason <= SSL_AD_REASON_OFFSET + 255) {
      Failure = TlsFailure{TlsFailure::Alert,
                           static_cast<uint8_t>(Reason - SSL_AD_REASON_OFFSET)};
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
  EXPECTED_TRY(run(
      [this](size_t &) noexcept { return SSL_do_handshake(Session->Ssl); }));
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

WASI::WasiExpect<__wasi_size_t>
Connection::recv(Span<uint8_t> Buffer) noexcept {
#ifdef WASMEDGE_USE_OPENSSL
  if (Session) {
    return run([this, Buffer](size_t &Count) noexcept {
      return SSL_read_ex(Session->Ssl, Buffer.data(), Buffer.size(), &Count);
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
#ifdef WASMEDGE_USE_OPENSSL
  if (Session) {
    return run([this, Data](size_t &Count) noexcept {
      return SSL_write_ex(Session->Ssl, Data.data(), Data.size(), &Count);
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
