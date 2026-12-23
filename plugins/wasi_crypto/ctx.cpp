// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "ctx.h"
#include "asymmetric_common/module.h"
#include "common/module.h"
#include "kx/module.h"
#include "signatures/module.h"
#include "symmetric/module.h"

#include "common/spdlog.h"

#include <openssl/crypto.h>
#include <openssl/opensslv.h>

#if !defined(OPENSSL_VERSION_MAJOR) || OPENSSL_VERSION_MAJOR != 3 ||           \
    OPENSSL_VERSION_MINOR != 5
#error "wasi_crypto requires the OpenSSL 3.5 headers"
#endif

namespace WasmEdge {
namespace Host {

namespace {

template <typename T>
Runtime::Instance::ModuleInstance *
createModule(const Plugin::PluginModule::ModuleDescriptor *) noexcept {
  return new T(WasiCrypto::Context::getInstance());
}

Plugin::Plugin::PluginDescriptor Descriptor{
    .Name = "wasi_crypto",
    .Description = "",
    .APIVersion = Plugin::Plugin::CurrentAPIVersion,
    .Version = {0, 10, 1, 0},
    .ModuleCount = 5,
    .ModuleDescriptions =
        (Plugin::PluginModule::ModuleDescriptor[]){
            {
                .Name = "wasi_crypto_asymmetric_common",
                .Description = "",
                .Create = createModule<WasiCryptoAsymmetricCommonModule>,
            },
            {
                .Name = "wasi_crypto_common",
                .Description = "",
                .Create = createModule<WasiCryptoCommonModule>,
            },
            {
                .Name = "wasi_crypto_kx",
                .Description = "",
                .Create = createModule<WasiCryptoKxModule>,
            },
            {
                .Name = "wasi_crypto_signatures",
                .Description = "",
                .Create = createModule<WasiCryptoSignaturesModule>,
            },
            {
                .Name = "wasi_crypto_symmetric",
                .Description = "",
                .Create = createModule<WasiCryptoSymmetricModule>,
            },
        },
    .AddOptions = nullptr,
};

Plugin::Plugin::PluginDescriptor UnsupportedDescriptor{
    .Name = "wasi_crypto",
    .Description = "",
    .APIVersion = Plugin::Plugin::CurrentAPIVersion,
    .Version = {0, 10, 1, 0},
    .ModuleCount = 0,
    .ModuleDescriptions = nullptr,
    .AddOptions = nullptr,
};

} // namespace

extern "C" WASMEDGE_EXPORT const Plugin::Plugin::PluginDescriptor *
GetDescriptor();
extern "C" WASMEDGE_EXPORT const Plugin::Plugin::PluginDescriptor *
GetDescriptor() {
  using namespace std::literals;
  if (OpenSSL_version_num() < 0x30500000L) {
    spdlog::error(
        "wasi_crypto: OpenSSL 3.5 or later is required, but the loaded "
        "library is {}. The wasi_crypto modules are disabled."sv,
        OpenSSL_version(OPENSSL_VERSION));
    return &UnsupportedDescriptor;
  }
  return &Descriptor;
}

std::shared_mutex WasiCrypto::Context::Mutex;
std::map<uint64_t, std::weak_ptr<WasiCrypto::Context>>
    WasiCrypto::Context::Instances;

} // namespace Host
} // namespace WasmEdge
