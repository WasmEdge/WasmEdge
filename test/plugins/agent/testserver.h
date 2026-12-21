// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include <arpa/inet.h>
#include <netinet/in.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace Agent {
namespace AgentTest {

// Made with this command, on one line:
// openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes
//   -keyout key.pem -out cert.pem -not_before 20000101000000Z
//   -not_after 21000101000000Z -subj "/CN=127.0.0.1"
//   -addext "subjectAltName=IP:127.0.0.1"
inline constexpr std::string_view TestCertPem =
    "-----BEGIN CERTIFICATE-----\n"
    "MIIBkDCCATagAwIBAgIUCIEzTUuKWFz6ooPPw87CeflhY44wCgYIKoZIzj0EAwIw\n"
    "FDESMBAGA1UEAwwJMTI3LjAuMC4xMCAXDTAwMDEwMTAwMDAwMFoYDzIxMDAwMTAx\n"
    "MDAwMDAwWjAUMRIwEAYDVQQDDAkxMjcuMC4wLjEwWTATBgcqhkjOPQIBBggqhkjO\n"
    "PQMBBwNCAASqSwI4tqo3GEa0O+4PGoZyiya4r+ZBZQUOxp4v2aZDLPKbSo9yzP5v\n"
    "L35m5FiJI1Cmz0cub1gqqwhLVDX/m3Vdo2QwYjAdBgNVHQ4EFgQUSIQnCsJQa3iT\n"
    "0vPVpOC/QpmNHb4wHwYDVR0jBBgwFoAUSIQnCsJQa3iT0vPVpOC/QpmNHb4wDwYD\n"
    "VR0TAQH/BAUwAwEB/zAPBgNVHREECDAGhwR/AAABMAoGCCqGSM49BAMCA0gAMEUC\n"
    "IHQcXa+RuWg1MoR3P6OriEbeMc1SedGsmXh51eUpLpy4AiEAxAXiL8bgVQUuLHI7\n"
    "yXCj5p7ClkFOm9FW8l8N9Plpp+M=\n"
    "-----END CERTIFICATE-----\n";
inline constexpr std::string_view TestKeyPem =
    "-----BEGIN PRIVATE KEY-----\n"
    "MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQgGAnGQiS1WwGr8wDy\n"
    "g1ZLPkOQSz5zBxFOdruCdOB3mYShRANCAASqSwI4tqo3GEa0O+4PGoZyiya4r+ZB\n"
    "ZQUOxp4v2aZDLPKbSo9yzP5vL35m5FiJI1Cmz0cub1gqqwhLVDX/m3Vd\n"
    "-----END PRIVATE KEY-----\n";

/// One step of a scripted connection.
struct ServerStep {
  enum class Kind : uint8_t { Send, Sleep, Close };
  Kind Case = Kind::Send;
  std::string Bytes;
  std::chrono::milliseconds Time{0};

  static ServerStep send(std::string Bytes) {
    return {Kind::Send, std::move(Bytes), std::chrono::milliseconds(0)};
  }
  static ServerStep sleep(std::chrono::milliseconds Time) {
    return {Kind::Sleep, {}, Time};
  }
  static ServerStep close() {
    return {Kind::Close, {}, std::chrono::milliseconds(0)};
  }
};

struct SeenRequest {
  std::string Head;
  std::string Body;
};

/// What the server reads before its steps, and the steps.
struct ServerScript {
  enum class Read : uint8_t { Request, Head, Nothing };
  Read Mode = Read::Request;
  std::vector<ServerStep> Steps;
  /// Gives the steps for a request in place of Steps.
  std::function<std::vector<ServerStep>(const SeenRequest &)> Answer = {};
  /// The connections served one after another with these steps.
  size_t Connections = 1;
};

/// A server on 127.0.0.1 that serves one scripted connection per expect. A
/// failed send ends the connection.
class TestServer {
public:
  explicit TestServer(bool Tls = false) {
    Listener = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in Addr{};
    Addr.sin_family = AF_INET;
    Addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    Addr.sin_port = 0;
    socklen_t Len = sizeof(Addr);
    if (Listener < 0 ||
        ::bind(Listener, reinterpret_cast<sockaddr *>(&Addr), sizeof(Addr)) !=
            0 ||
        ::listen(Listener, 8) != 0 ||
        ::getsockname(Listener, reinterpret_cast<sockaddr *>(&Addr), &Len) !=
            0) {
      std::abort();
    }
    Port = ntohs(Addr.sin_port);
    if (Tls) {
      Ctx = SSL_CTX_new(TLS_server_method());
      BIO *CertIn = BIO_new_mem_buf(TestCertPem.data(),
                                    static_cast<int>(TestCertPem.size()));
      BIO *KeyIn = BIO_new_mem_buf(TestKeyPem.data(),
                                   static_cast<int>(TestKeyPem.size()));
      X509 *Cert = PEM_read_bio_X509(CertIn, nullptr, nullptr, nullptr);
      EVP_PKEY *Key = PEM_read_bio_PrivateKey(KeyIn, nullptr, nullptr, nullptr);
      if (Ctx == nullptr || Cert == nullptr || Key == nullptr ||
          SSL_CTX_use_certificate(Ctx, Cert) != 1 ||
          SSL_CTX_use_PrivateKey(Ctx, Key) != 1) {
        std::abort();
      }
      X509_free(Cert);
      EVP_PKEY_free(Key);
      BIO_free(CertIn);
      BIO_free(KeyIn);
    }
  }

  ~TestServer() {
    {
      std::lock_guard<std::mutex> Lock(Mutex);
      Stop = true;
    }
    Wake.notify_all();
    if (Worker.joinable()) {
      Worker.join();
    }
    ::close(Listener);
    if (Ctx != nullptr) {
      SSL_CTX_free(Ctx);
    }
  }

  TestServer(const TestServer &) = delete;
  TestServer &operator=(const TestServer &) = delete;

  uint16_t port() const noexcept { return Port; }

  /// Serve the next connection with Script, after the ones before it.
  void expect(ServerScript Script) {
    if (Worker.joinable()) {
      Worker.join();
    }
    Worker = std::thread([this, Script = std::move(Script)]() {
      for (size_t I = 0; I < Script.Connections && !stopping(); ++I) {
        serve(Script);
      }
    });
  }

  /// The requests of the connections served so far.
  std::vector<SeenRequest> requests() {
    if (Worker.joinable()) {
      Worker.join();
    }
    std::lock_guard<std::mutex> Lock(Mutex);
    return Seen;
  }

  /// The requests that arrived so far; does not wait for the script to end.
  std::vector<SeenRequest> arrived() {
    std::lock_guard<std::mutex> Lock(Mutex);
    return Seen;
  }

  /// Waits until a client waits for its connection; for Answer. False once the
  /// server stops.
  bool waitConnection() { return waitReadable(Listener); }

  /// Whether a request has arrived; does not wait for the script to end.
  bool received() {
    std::lock_guard<std::mutex> Lock(Mutex);
    return !Seen.empty();
  }

private:
  struct Peer {
    int Fd = -1;
    SSL *Ssl = nullptr;
    BIO *In = nullptr;
    BIO *Out = nullptr;
  };

  bool stopping() {
    std::lock_guard<std::mutex> Lock(Mutex);
    return Stop;
  }

  // Wait until Fd is readable; false once the server stops.
  bool waitReadable(int Fd) {
    while (!stopping()) {
      pollfd Entry{Fd, POLLIN, 0};
      if (::poll(&Entry, 1, 20) > 0) {
        return true;
      }
    }
    return false;
  }

  static int sendFlags() noexcept {
#ifdef MSG_NOSIGNAL
    return MSG_NOSIGNAL;
#else
    return 0;
#endif
  }

  static bool sendRaw(int Fd, std::string_view Data) {
    while (!Data.empty()) {
      const ssize_t N = ::send(Fd, Data.data(), Data.size(), sendFlags());
      if (N <= 0) {
        return false;
      }
      Data.remove_prefix(static_cast<size_t>(N));
    }
    return true;
  }

  // Receive raw bytes; 0 at the end or on an error.
  size_t recvRaw(int Fd, char *Buffer, size_t Size) {
    if (!waitReadable(Fd)) {
      return 0;
    }
    const ssize_t N = ::recv(Fd, Buffer, Size, 0);
    return N > 0 ? static_cast<size_t>(N) : 0;
  }

  // Send what the session wrote.
  static bool flushTls(Peer &P) {
    std::array<char, 16384> Buffer;
    while (true) {
      const int N =
          BIO_read(P.Out, Buffer.data(), static_cast<int>(Buffer.size()));
      if (N <= 0) {
        return true;
      }
      if (!sendRaw(P.Fd,
                   std::string_view(Buffer.data(), static_cast<size_t>(N)))) {
        return false;
      }
    }
  }

  // Run one session operation, feeding it from the socket.
  template <typename Op> int runTls(Peer &P, Op &&Do) {
    while (true) {
      const int Ret = Do();
      const bool Flushed = flushTls(P);
      if (Ret > 0) {
        return Flushed ? Ret : -1;
      }
      if (!Flushed || SSL_get_error(P.Ssl, Ret) != SSL_ERROR_WANT_READ) {
        return -1;
      }
      std::array<char, 16384> Buffer;
      const size_t N = recvRaw(P.Fd, Buffer.data(), Buffer.size());
      if (N == 0) {
        return -1;
      }
      BIO_write(P.In, Buffer.data(), static_cast<int>(N));
    }
  }

  size_t recvSome(Peer &P, char *Buffer, size_t Size) {
    if (P.Ssl == nullptr) {
      return recvRaw(P.Fd, Buffer, Size);
    }
    const int N = runTls(
        P, [&]() { return SSL_read(P.Ssl, Buffer, static_cast<int>(Size)); });
    return N > 0 ? static_cast<size_t>(N) : 0;
  }

  bool sendAll(Peer &P, std::string_view Data) {
    if (P.Ssl == nullptr) {
      return sendRaw(P.Fd, Data);
    }
    return Data.empty() || runTls(P, [&]() {
                             return SSL_write(P.Ssl, Data.data(),
                                              static_cast<int>(Data.size()));
                           }) > 0;
  }

  static size_t contentLength(std::string_view Head) {
    std::string Lower(Head);
    std::transform(Lower.begin(), Lower.end(), Lower.begin(), [](char C) {
      return static_cast<char>(std::tolower(static_cast<unsigned char>(C)));
    });
    const size_t At = Lower.find("\r\ncontent-length:");
    if (At == std::string::npos) {
      return 0;
    }
    return static_cast<size_t>(
        std::strtoull(Lower.c_str() + At + 17, nullptr, 10));
  }

  void readRequest(Peer &P, ServerScript::Read Mode) {
    SeenRequest Request;
    std::string Data;
    std::array<char, 16384> Buffer;
    size_t End = std::string::npos;
    while ((End = Data.find("\r\n\r\n")) == std::string::npos) {
      const size_t N = recvSome(P, Buffer.data(), Buffer.size());
      if (N == 0) {
        break;
      }
      Data.append(Buffer.data(), N);
    }
    if (End != std::string::npos) {
      Request.Head = Data.substr(0, End + 4);
      if (Mode == ServerScript::Read::Request) {
        const size_t Length = contentLength(Request.Head);
        Request.Body = Data.substr(End + 4);
        while (Request.Body.size() < Length) {
          const size_t N = recvSome(P, Buffer.data(), Buffer.size());
          if (N == 0) {
            break;
          }
          Request.Body.append(Buffer.data(), N);
        }
      }
    } else {
      Request.Head = std::move(Data);
    }
    std::lock_guard<std::mutex> Lock(Mutex);
    Seen.push_back(std::move(Request));
  }

  void closePeer(Peer &P) {
    if (P.Ssl != nullptr) {
      SSL_free(P.Ssl);
      P.Ssl = nullptr;
    }
    if (P.Fd >= 0) {
      ::close(P.Fd);
      P.Fd = -1;
    }
  }

  void serve(const ServerScript &Script) {
    if (!waitReadable(Listener)) {
      return;
    }
    Peer P;
    P.Fd = ::accept(Listener, nullptr, nullptr);
    if (P.Fd < 0) {
      return;
    }
#ifdef SO_NOSIGPIPE
    const int On = 1;
    ::setsockopt(P.Fd, SOL_SOCKET, SO_NOSIGPIPE, &On, sizeof(On));
#endif
    if (Ctx != nullptr) {
      P.Ssl = SSL_new(Ctx);
      P.In = BIO_new(BIO_s_mem());
      P.Out = BIO_new(BIO_s_mem());
      SSL_set_bio(P.Ssl, P.In, P.Out);
      SSL_set_accept_state(P.Ssl);
      if (runTls(P, [&]() { return SSL_do_handshake(P.Ssl); }) <= 0) {
        ERR_clear_error();
        closePeer(P);
        return;
      }
    }
    if (Script.Mode != ServerScript::Read::Nothing) {
      readRequest(P, Script.Mode);
    }
    const auto Steps =
        Script.Answer ? Script.Answer(arrived().back()) : Script.Steps;
    for (const auto &Step : Steps) {
      if (P.Fd < 0 || stopping()) {
        break;
      }
      switch (Step.Case) {
      case ServerStep::Kind::Send:
        if (!sendAll(P, Step.Bytes)) {
          closePeer(P);
        }
        break;
      case ServerStep::Kind::Sleep: {
        std::unique_lock<std::mutex> Lock(Mutex);
        Wake.wait_for(Lock, Step.Time, [this]() { return Stop; });
        break;
      }
      case ServerStep::Kind::Close:
        closePeer(P);
        break;
      }
    }
    closePeer(P);
  }

  int Listener = -1;
  uint16_t Port = 0;
  SSL_CTX *Ctx = nullptr;
  std::thread Worker;
  std::mutex Mutex;
  std::condition_variable Wake;
  bool Stop = false;
  std::vector<SeenRequest> Seen;
};

} // namespace AgentTest
} // namespace Agent
} // namespace WasmEdge
