// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "openssl.h"

#include "common/spdlog.h"

#include <optional>
#include <type_traits>

#include <dlfcn.h>

using namespace std::literals;

namespace WasmEdge {
namespace Host {
namespace WasiComponent {

namespace {

// Where an OpenSSL of 1.1.1 or later has its libssl, the newest first.
#if WASMEDGE_OS_MACOS
// Homebrew, a build from the sources, MacPorts. Never the libssl of macOS
// itself: loading it ends the process.
static inline constexpr const char *const LibraryNames[] = {
    "/opt/homebrew/lib/libssl.4.dylib",
    "/opt/homebrew/opt/openssl@4/lib/libssl.4.dylib",
    "/usr/local/lib/libssl.4.dylib",
    "/usr/local/opt/openssl@4/lib/libssl.4.dylib",
    "/opt/local/lib/openssl-4/libssl.4.dylib",
    "/opt/homebrew/lib/libssl.3.dylib",
    "/opt/homebrew/opt/openssl@3/lib/libssl.3.dylib",
    "/usr/local/lib/libssl.3.dylib",
    "/usr/local/opt/openssl@3/lib/libssl.3.dylib",
    "/opt/local/lib/openssl-3/libssl.3.dylib",
    "/opt/homebrew/lib/libssl.1.1.dylib",
    "/opt/homebrew/opt/openssl@1.1/lib/libssl.1.1.dylib",
    "/usr/local/lib/libssl.1.1.dylib",
    "/usr/local/opt/openssl@1.1/lib/libssl.1.1.dylib",
    "/opt/local/lib/openssl-1.1/libssl.1.1.dylib"};
#else
static inline constexpr const char *const LibraryNames[] = {
    "libssl.so.4", "libssl.so.3", "libssl.so.1.1"};
#endif

} // namespace

const OpenSSL *getOpenSSL() noexcept {
  static const std::optional<OpenSSL> Lib =
      []() noexcept -> std::optional<OpenSSL> {
    for (const char *Name : LibraryNames) {
      // A loaded library stays: OpenSSL is not made to be unloaded.
      void *Handle = ::dlopen(Name, RTLD_NOW | RTLD_LOCAL);
      if (Handle == nullptr) {
        continue;
      }
      OpenSSL Api;
      const auto Get = [Handle](auto &Func, const char *Symbol) noexcept {
        Func = reinterpret_cast<std::remove_reference_t<decltype(Func)>>(
            ::dlsym(Handle, Symbol));
        return Func != nullptr;
      };
      if (Get(Api.BIO_ctrl, "BIO_ctrl") && Get(Api.BIO_free, "BIO_free") &&
          Get(Api.BIO_new, "BIO_new") && Get(Api.BIO_read, "BIO_read") &&
          Get(Api.BIO_s_mem, "BIO_s_mem") && Get(Api.BIO_write, "BIO_write") &&
          Get(Api.ERR_clear_error, "ERR_clear_error") &&
          Get(Api.ERR_peek_error, "ERR_peek_error") &&
          Get(Api.OpenSSL_version_num, "OpenSSL_version_num") &&
          Get(Api.SSL_CTX_ctrl, "SSL_CTX_ctrl") &&
          Get(Api.SSL_CTX_free, "SSL_CTX_free") &&
          Get(Api.SSL_CTX_new, "SSL_CTX_new") &&
          Get(Api.SSL_CTX_set_default_verify_paths,
              "SSL_CTX_set_default_verify_paths") &&
          Get(Api.SSL_CTX_set_verify, "SSL_CTX_set_verify") &&
          Get(Api.SSL_ctrl, "SSL_ctrl") &&
          Get(Api.SSL_do_handshake, "SSL_do_handshake") &&
          Get(Api.SSL_free, "SSL_free") &&
          Get(Api.SSL_get0_param, "SSL_get0_param") &&
          Get(Api.SSL_get_error, "SSL_get_error") &&
          Get(Api.SSL_get_verify_result, "SSL_get_verify_result") &&
          Get(Api.SSL_new, "SSL_new") && Get(Api.SSL_read_ex, "SSL_read_ex") &&
          Get(Api.SSL_set1_host, "SSL_set1_host") &&
          Get(Api.SSL_set_bio, "SSL_set_bio") &&
          Get(Api.SSL_set_connect_state, "SSL_set_connect_state") &&
          Get(Api.SSL_write_ex, "SSL_write_ex") &&
          Get(Api.TLS_client_method, "TLS_client_method") &&
          Get(Api.X509_VERIFY_PARAM_set1_ip_asc,
              "X509_VERIFY_PARAM_set1_ip_asc") &&
          Api.OpenSSL_version_num() >= 0x10101000UL) {
        Api.HasOldErrors = Api.OpenSSL_version_num() < 0x30000000UL;
        return Api;
      }
    }
    spdlog::error("TLS is not supported: OpenSSL 1.1.1 or later is needed, "
                  "and none was found on this system."sv);
    return std::nullopt;
  }();
  return Lib ? &*Lib : nullptr;
}

} // namespace WasiComponent
} // namespace Host
} // namespace WasmEdge
