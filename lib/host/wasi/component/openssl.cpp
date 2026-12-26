// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "openssl.h"

#include "common/spdlog.h"

#include <optional>
#include <string>
#include <type_traits>
#include <vector>

#if WASMEDGE_OS_MACOS
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <system_error>
#include <utility>
#endif

#include <dlfcn.h>

using namespace std::literals;

namespace WasmEdge {
namespace Host {
namespace WasiComponent {

namespace {

// Where an OpenSSL of 1.1.1 or later has its libssl, the newest first.
std::vector<std::string> getLibraryNames() {
#if WASMEDGE_OS_MACOS
  // Homebrew with its kegs, a build from the sources, MacPorts. Never the
  // libssl of macOS itself: loading it ends the process.
  std::vector<std::string> Names;
  for (const std::string &Major : {"4"s, "3"s, "1.1"s}) {
    const std::string Leaf = "/lib/libssl."s + Major + ".dylib"s;
    const std::string Line = "openssl@"s + Major;
    for (const std::string &Prefix : {"/opt/homebrew"s, "/usr/local"s}) {
      Names.push_back(Prefix + Leaf);
      // A keg is opt/openssl@3 or opt/openssl@3.6: a link to a directory that
      // has the version for its name.
      std::vector<std::pair<std::vector<uint64_t>, std::string>> Kegs;
      std::error_code EC;
      for (std::filesystem::directory_iterator It(Prefix + "/opt"s, EC), End;
           !EC && It != End; It.increment(EC)) {
        const std::string Keg = It->path().filename().string();
        if ((Keg != Line && Keg.rfind(Line + "."s, 0) != 0) ||
            Keg.find_first_not_of("0123456789."sv, Line.size()) !=
                std::string::npos) {
          continue;
        }
        std::error_code LinkEC;
        std::string Text = std::filesystem::read_symlink(It->path(), LinkEC)
                               .filename()
                               .string();
        if (LinkEC) {
          Text = Keg;
        }
        std::vector<uint64_t> Version;
        bool IsInNumber = false;
        for (const char C : Text) {
          if (C < '0' || C > '9') {
            IsInNumber = false;
          } else if (IsInNumber) {
            Version.back() =
                Version.back() * 10 + static_cast<uint64_t>(C - '0');
          } else {
            Version.push_back(static_cast<uint64_t>(C - '0'));
            IsInNumber = true;
          }
        }
        Kegs.emplace_back(std::move(Version), It->path().string());
      }
      std::sort(Kegs.begin(), Kegs.end(), std::greater<>());
      for (const auto &Keg : Kegs) {
        Names.push_back(Keg.second + Leaf);
      }
    }
    Names.push_back("/opt/local/lib/openssl-"s + Major + "/libssl."s + Major +
                    ".dylib"s);
  }
  return Names;
#else
  return {"libssl.so.4", "libssl.so.3", "libssl.so.1.1"};
#endif
}

} // namespace

const OpenSSL *getOpenSSL() noexcept {
  static const std::optional<OpenSSL> Lib =
      []() noexcept -> std::optional<OpenSSL> {
    for (const std::string &Name : getLibraryNames()) {
      // A loaded library stays: OpenSSL is not made to be unloaded.
      void *Handle = ::dlopen(Name.c_str(), RTLD_NOW | RTLD_LOCAL);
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
