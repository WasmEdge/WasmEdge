// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/func.h"
#include "helper.h"
#include "utils/evp_wrapper.h"
#include "utils/secret_vec.h"

#include "common/configure.h"
#include "common/defines.h"
#include "plugin/plugin.h"
#include "vm/vm.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <future>
#include <memory>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>

namespace {
template <typename T, typename M>
inline T *getHostFunc(const M &Mod, const char *Name) {
  if (Mod) {
    auto *FuncInst = Mod->findFuncExports(Name);
    if (FuncInst && FuncInst->isHostFunction()) {
      return dynamic_cast<T *>(&FuncInst->getHostFunc());
    }
  }
  return nullptr;
}
} // namespace

namespace WasmEdge {
namespace Host {
namespace WasiCrypto {
using namespace std::literals;

using WasiCryptoCommonTest = WasiCryptoTest;

TEST_F(WasiCryptoCommonTest, OpensslOk) {
  EXPECT_FALSE(opensslOk(-2));
  EXPECT_FALSE(opensslOk(-1));
  EXPECT_FALSE(opensslOk(0));
  EXPECT_TRUE(opensslOk(1));
  EXPECT_TRUE(opensslOk(2));
  EXPECT_FALSE(opensslOk(static_cast<const EVP_PKEY *>(nullptr)));
}

TEST_F(WasiCryptoCommonTest, StatePerModuleSet) {
  // Test which modules share their handles.
  //
  //   1.  A second load, while the first set exists. Each set has its own
  //       handles.
  //   2.  A load, a VM, and its cleanup, while a module exists that the host
  //       made.
  //   3.  Modules that the host made on two threads.
  //   4.  Two loads at the same time on two threads.

  // The handles that each set opens.
  struct Handles {
    __wasi_options_t Options;
    __wasi_symmetric_key_t Key;
    __wasi_keypair_t SignKp;
    __wasi_publickey_t KxPk;
    __wasi_secretkey_t KxSk;
  };
  const auto Open = [this] {
    WASI_CRYPTO_EXPECT_SUCCESS(Options,
                               optionsOpen(__WASI_ALGORITHM_TYPE_SYMMETRIC));
    WASI_CRYPTO_EXPECT_SUCCESS(Key, symmetricKeyGenerate("AES-256-GCM"sv, {}));
    WASI_CRYPTO_EXPECT_SUCCESS(
        SignKp,
        keypairGenerate(__WASI_ALGORITHM_TYPE_SIGNATURES, "Ed25519"sv, {}));
    WASI_CRYPTO_EXPECT_SUCCESS(
        KxKp,
        keypairGenerate(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE, "X25519"sv, {}));
    WASI_CRYPTO_EXPECT_SUCCESS(KxPk, keypairPublickey(KxKp));
    WASI_CRYPTO_EXPECT_SUCCESS(KxSk, keypairSecretkey(KxKp));
    return Handles{Options, Key, SignKp, KxPk, KxSk};
  };
  // Each module uses a handle of another one, so they share one state.
  const auto ExpectKnown = [this](const Handles &H) {
    WASI_CRYPTO_EXPECT_TRUE(symmetricKeyGenerate("AES-256-GCM"sv, H.Options));
    WASI_CRYPTO_EXPECT_SUCCESS(Raw, symmetricKeyExport(H.Key));
    WASI_CRYPTO_EXPECT_TRUE(arrayOutputLen(Raw));
    WASI_CRYPTO_EXPECT_TRUE(signatureStateOpen(H.SignKp));
    WASI_CRYPTO_EXPECT_SUCCESS(Shared, kxDh(H.KxPk, H.KxSk));
    WASI_CRYPTO_EXPECT_TRUE(arrayOutputLen(Shared));
  };
  const auto ExpectUnknown = [this](const Handles &H) {
    WASI_CRYPTO_EXPECT_FAILURE(optionsSetU64(H.Options, "ops_limit"sv, 0),
                               __WASI_CRYPTO_ERRNO_INVALID_HANDLE);
    WASI_CRYPTO_EXPECT_FAILURE(symmetricKeyExport(H.Key),
                               __WASI_CRYPTO_ERRNO_INVALID_HANDLE);
    WASI_CRYPTO_EXPECT_FAILURE(keypairPublickey(H.SignKp),
                               __WASI_CRYPTO_ERRNO_INVALID_HANDLE);
    WASI_CRYPTO_EXPECT_FAILURE(signatureStateOpen(H.SignKp),
                               __WASI_CRYPTO_ERRNO_INVALID_HANDLE);
    WASI_CRYPTO_EXPECT_FAILURE(kxDh(H.KxPk, H.KxSk),
                               __WASI_CRYPTO_ERRNO_INVALID_HANDLE);
  };

  // The fixture calls the modules in its members, so a set moves there.
  struct ModuleSet {
    std::unique_ptr<WasiCryptoAsymmetricCommonModule> AsymCommon;
    std::unique_ptr<WasiCryptoCommonModule> Common;
    std::unique_ptr<WasiCryptoKxModule> Kx;
    std::unique_ptr<WasiCryptoSignaturesModule> Sign;
    std::unique_ptr<WasiCryptoSymmetricModule> Symm;
  };
  const auto Swap = [this](ModuleSet &Set) {
    std::swap(WasiCryptoAsymCommonMod, Set.AsymCommon);
    std::swap(WasiCryptoCommonMod, Set.Common);
    std::swap(WasiCryptoKxMod, Set.Kx);
    std::swap(WasiCryptoSignMod, Set.Sign);
    std::swap(WasiCryptoSymmMod, Set.Symm);
  };
  // Drop the modules that the fixture made.
  const auto Drop = [&Swap] {
    ModuleSet Old;
    Swap(Old);
  };
  Drop();

  const auto Load = [this] {
    const Plugin::LoadScope Scope;
    createModules();
  };

  // 1.
  {
    Load();
    const auto First = Open();
    ExpectKnown(First);
    ModuleSet Other;
    Swap(Other);
    Load();
    ExpectUnknown(First);
    ExpectKnown(Open());
    Swap(Other);
    ExpectKnown(First);
    Drop();
  }

  // 2.
  {
    std::unique_ptr<WasiCryptoSymmetricModule> HostMade;
    createModule(HostMade, "wasi_crypto_symmetric");
    ASSERT_NE(HostMade, nullptr);
    Load();
    ExpectKnown(Open());
    Drop();

    VM::VM TestVM{Configure()};
    const auto Borrow = [&TestVM](auto &Target, std::string_view Name) {
      using T = typename std::decay_t<decltype(Target)>::element_type;
      Target.reset(
          dynamic_cast<T *>(const_cast<Runtime::Instance::ModuleInstance *>(
              TestVM.getStoreManager().findModule(Name))));
      ASSERT_NE(Target, nullptr);
    };
    // Call `Body` with the modules of the VM, which keeps them.
    const auto WithVM = [&](const auto &Body) {
      Borrow(WasiCryptoAsymCommonMod,
             "wasi_ephemeral_crypto_asymmetric_common");
      Borrow(WasiCryptoCommonMod, "wasi_ephemeral_crypto_common");
      Borrow(WasiCryptoKxMod, "wasi_ephemeral_crypto_kx");
      Borrow(WasiCryptoSignMod, "wasi_ephemeral_crypto_signatures");
      Borrow(WasiCryptoSymmMod, "wasi_ephemeral_crypto_symmetric");
      Body();
      static_cast<void>(WasiCryptoAsymCommonMod.release());
      static_cast<void>(WasiCryptoCommonMod.release());
      static_cast<void>(WasiCryptoKxMod.release());
      static_cast<void>(WasiCryptoSignMod.release());
      static_cast<void>(WasiCryptoSymmMod.release());
    };
    Handles First{};
    WithVM([&] {
      First = Open();
      ExpectKnown(First);
    });
    TestVM.cleanup();
    WithVM([&] {
      ExpectUnknown(First);
      ExpectKnown(Open());
    });
  }

  // 3.
  createModule(WasiCryptoAsymCommonMod, "wasi_crypto_asymmetric_common");
  createModule(WasiCryptoKxMod, "wasi_crypto_kx");
  createModule(WasiCryptoSymmMod, "wasi_crypto_symmetric");
  std::thread([this] {
    createModule(WasiCryptoCommonMod, "wasi_crypto_common");
    createModule(WasiCryptoSignMod, "wasi_crypto_signatures");
  }).join();
  ExpectKnown(Open());
  Drop();

  // 4.
  {
    // The threads take turns, one module at a time.
    constexpr std::chrono::seconds Limit{10};
    constexpr size_t Count = 5;
    std::array<std::array<std::promise<void>, Count>, 2> Done;
    const auto TakeTurns = [&](ModuleSet &Set, size_t Self) {
      const auto Turn = [&](size_t I, auto &Target, std::string_view Name) {
        // Thread 0 makes module I first, and waits for module I - 1 of
        // thread 1.
        if (Self == 1 || I > 0) {
          EXPECT_EQ(Done[1 - Self][Self == 1 ? I : I - 1].get_future().wait_for(
                        Limit),
                    std::future_status::ready);
        }
        createModule(Target, Name);
        Done[Self][I].set_value();
      };
      const Plugin::LoadScope Scope;
      Turn(0, Set.AsymCommon, "wasi_crypto_asymmetric_common");
      Turn(1, Set.Common, "wasi_crypto_common");
      Turn(2, Set.Kx, "wasi_crypto_kx");
      Turn(3, Set.Sign, "wasi_crypto_signatures");
      Turn(4, Set.Symm, "wasi_crypto_symmetric");
    };
    std::array<ModuleSet, 2> Sets;
    std::thread Other([&] { TakeTurns(Sets[1], 1); });
    TakeTurns(Sets[0], 0);
    Other.join();
    Swap(Sets[0]);
    const auto First = Open();
    ExpectKnown(First);
    Swap(Sets[0]);
    Swap(Sets[1]);
    ExpectUnknown(First);
    ExpectKnown(Open());
  }
}

TEST_F(WasiCryptoCommonTest, Options) {
  // Symmetric options.
  {
    // Open options.
    WASI_CRYPTO_EXPECT_SUCCESS(SymmetricOptionsHandle,
                               optionsOpen(__WASI_ALGORITHM_TYPE_SYMMETRIC));

    // Set options.
    WASI_CRYPTO_EXPECT_TRUE(
        optionsSet(SymmetricOptionsHandle, "context"sv, "foo"_u8));
    WASI_CRYPTO_EXPECT_TRUE(
        optionsSet(SymmetricOptionsHandle, "salt"sv, "foo"_u8));
    WASI_CRYPTO_EXPECT_TRUE(
        optionsSet(SymmetricOptionsHandle, "nonce"sv, "foo"_u8));
    WASI_CRYPTO_EXPECT_TRUE(
        optionsSetU64(SymmetricOptionsHandle, "memory_limit"sv, 0));
    WASI_CRYPTO_EXPECT_TRUE(
        optionsSetU64(SymmetricOptionsHandle, "ops_limit"sv, 0));
    WASI_CRYPTO_EXPECT_TRUE(
        optionsSetU64(SymmetricOptionsHandle, "parallelism"sv, 0));

    // Unsupported options.
    WASI_CRYPTO_EXPECT_FAILURE(
        optionsSet(SymmetricOptionsHandle, "foo"sv, "foo"_u8),
        __WASI_CRYPTO_ERRNO_UNSUPPORTED_OPTION);
    WASI_CRYPTO_EXPECT_FAILURE(
        optionsSetU64(SymmetricOptionsHandle, "foo"sv, 0),
        __WASI_CRYPTO_ERRNO_UNSUPPORTED_OPTION);

    writeDummyMemoryContent();
    writeString("foo"sv, 0);
    uint32_t NameSize = 3;
    auto *Func = getHostFunc<Common::OptionsSetGuestBuffer>(
        WasiCryptoCommonMod, "options_set_guest_buffer");
    ASSERT_NE(Func, nullptr);
    EXPECT_TRUE(Func->run(CallFrame,
                          std::initializer_list<WasmEdge::ValVariant>{
                              SymmetricOptionsHandle, 0, NameSize, 0, NameSize},
                          Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_CRYPTO_ERRNO_UNSUPPORTED_OPTION);

    WASI_CRYPTO_EXPECT_TRUE(optionsClose(SymmetricOptionsHandle));
  }

  // Signature options.
  {
    // Open options.
    WASI_CRYPTO_EXPECT_SUCCESS(SigOptionsHandle,
                               optionsOpen(__WASI_ALGORITHM_TYPE_SIGNATURES));

    // Unsupported options.
    WASI_CRYPTO_EXPECT_FAILURE(optionsSet(SigOptionsHandle, "foo"sv, "foo"_u8),
                               __WASI_CRYPTO_ERRNO_UNSUPPORTED_OPTION);

    WASI_CRYPTO_EXPECT_FAILURE(optionsSetU64(SigOptionsHandle, "foo"sv, 0),
                               __WASI_CRYPTO_ERRNO_UNSUPPORTED_OPTION);

    writeDummyMemoryContent();
    writeString("foo"sv, 0);
    uint32_t NameSize = 3;
    auto *Func = getHostFunc<Common::OptionsSetGuestBuffer>(
        WasiCryptoCommonMod, "options_set_guest_buffer");
    ASSERT_NE(Func, nullptr);
    EXPECT_TRUE(Func->run(CallFrame,
                          std::initializer_list<WasmEdge::ValVariant>{
                              SigOptionsHandle, 0, NameSize, 0, NameSize},
                          Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_CRYPTO_ERRNO_UNSUPPORTED_OPTION);

    // Close options.
    WASI_CRYPTO_EXPECT_TRUE(optionsClose(SigOptionsHandle));
  }

  // Key exchange options.
  {
    // Open options.
    WASI_CRYPTO_EXPECT_SUCCESS(KxOptionsHandle,
                               optionsOpen(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE));
    // Unsupported options.
    WASI_CRYPTO_EXPECT_FAILURE(optionsSet(KxOptionsHandle, "foo"sv, "foo"_u8),
                               __WASI_CRYPTO_ERRNO_UNSUPPORTED_OPTION);

    WASI_CRYPTO_EXPECT_FAILURE(optionsSetU64(KxOptionsHandle, "foo"sv, 0),
                               __WASI_CRYPTO_ERRNO_UNSUPPORTED_OPTION);

    writeDummyMemoryContent();
    writeString("foo"sv, 0);
    uint32_t NameSize = 3;
    auto *Func = getHostFunc<Common::OptionsSetGuestBuffer>(
        WasiCryptoCommonMod, "options_set_guest_buffer");
    ASSERT_NE(Func, nullptr);
    EXPECT_TRUE(Func->run(CallFrame,
                          std::initializer_list<WasmEdge::ValVariant>{
                              KxOptionsHandle, 0, NameSize, 0, NameSize},
                          Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_CRYPTO_ERRNO_UNSUPPORTED_OPTION);

    // Close options.
    WASI_CRYPTO_EXPECT_TRUE(optionsClose(KxOptionsHandle));
  }
}

TEST_F(WasiCryptoCommonTest, SecretsManager) {
  // Open secrets manager.
  WASI_CRYPTO_EXPECT_SUCCESS(SmHandle, secretsManagerOpen(std::nullopt));

  // Generate and store a key.
  std::string_view Alg = "HKDF-EXTRACT/SHA-256";
  WASI_CRYPTO_EXPECT_SUCCESS(KeyHandle,
                             symmetricKeyGenerate(Alg, std::nullopt));
  std::vector<uint8_t> KeyId(32);
  WASI_CRYPTO_EXPECT_TRUE(symmetricKeyStoreManaged(SmHandle, KeyHandle, KeyId));

  // Verify key ID and version.
  std::vector<uint8_t> OutId(32);
  WASI_CRYPTO_EXPECT_SUCCESS(IdRes, symmetricKeyId(KeyHandle, OutId));
  EXPECT_EQ(std::get<0>(IdRes), 32u);
  EXPECT_EQ(std::get<1>(IdRes), 0u);
  EXPECT_EQ(OutId, KeyId);

  // Replace the key.
  WASI_CRYPTO_EXPECT_SUCCESS(NewKeyHandle,
                             symmetricKeyGenerate(Alg, std::nullopt));
  WASI_CRYPTO_EXPECT_SUCCESS(
      NewVersion,
      symmetricKeyReplaceManaged(SmHandle, KeyHandle, NewKeyHandle));
  EXPECT_EQ(NewVersion, 1u);

  // Verify that the old key handle remains valid.
  WASI_CRYPTO_EXPECT_SUCCESS(OldIdRes, symmetricKeyId(KeyHandle, OutId));
  EXPECT_EQ(std::get<0>(OldIdRes), 32u);
  EXPECT_EQ(std::get<1>(OldIdRes), 0u);
  EXPECT_EQ(OutId, KeyId);

  // Verify new key ID and version.
  WASI_CRYPTO_EXPECT_SUCCESS(NewIdRes, symmetricKeyId(NewKeyHandle, OutId));
  EXPECT_EQ(std::get<0>(NewIdRes), 32u);
  EXPECT_EQ(std::get<1>(NewIdRes), 1u);
  EXPECT_EQ(OutId, KeyId);

  // Invalidate the key.
  WASI_CRYPTO_EXPECT_TRUE(secretsManagerInvalidate(SmHandle, KeyId, 0));
  WASI_CRYPTO_EXPECT_TRUE(secretsManagerInvalidate(SmHandle, KeyId, 1));

  // Test invalidate missing key.
  WASI_CRYPTO_EXPECT_FAILURE(
      secretsManagerInvalidate(SmHandle, "non-existent"_u8, 0),
      __WASI_CRYPTO_ERRNO_NOT_FOUND);

  // Close secrets manager.
  WASI_CRYPTO_EXPECT_TRUE(secretsManagerClose(SmHandle));

  // Test invalid handle after close.
  WASI_CRYPTO_EXPECT_FAILURE(secretsManagerInvalidate(SmHandle, KeyId, 0),
                             __WASI_CRYPTO_ERRNO_INVALID_HANDLE);

  WASI_CRYPTO_EXPECT_TRUE(symmetricKeyClose(KeyHandle));
  WASI_CRYPTO_EXPECT_TRUE(symmetricKeyClose(NewKeyHandle));

  // Test keypair managed replacement retains old handle.
  std::string_view KpAlg = "Ed25519";
  WASI_CRYPTO_EXPECT_SUCCESS(SmHandle2, secretsManagerOpen(std::nullopt));
  WASI_CRYPTO_EXPECT_SUCCESS(
      KpHandle,
      keypairGenerate(__WASI_ALGORITHM_TYPE_SIGNATURES, KpAlg, std::nullopt));
  std::vector<uint8_t> KpId(32);
  WASI_CRYPTO_EXPECT_TRUE(keypairStoreManaged(SmHandle2, KpHandle, KpId));

  WASI_CRYPTO_EXPECT_SUCCESS(
      NewKpHandle,
      keypairGenerate(__WASI_ALGORITHM_TYPE_SIGNATURES, KpAlg, std::nullopt));
  WASI_CRYPTO_EXPECT_SUCCESS(
      NewKpVersion, keypairReplaceManaged(SmHandle2, KpHandle, NewKpHandle));
  EXPECT_EQ(NewKpVersion, 1u);

  std::vector<uint8_t> OutKpId(32);
  WASI_CRYPTO_EXPECT_SUCCESS(OldKpIdRes, keypairId(KpHandle, OutKpId));
  EXPECT_EQ(std::get<0>(OldKpIdRes), 32u);
  EXPECT_EQ(std::get<1>(OldKpIdRes), 0u);
  EXPECT_EQ(OutKpId, KpId);

  WASI_CRYPTO_EXPECT_TRUE(keypairClose(KpHandle));
  WASI_CRYPTO_EXPECT_TRUE(keypairClose(NewKpHandle));
  WASI_CRYPTO_EXPECT_TRUE(secretsManagerClose(SmHandle2));
}

TEST_F(WasiCryptoCommonTest, ArrayOutputPullReportsCompletion) {
  WASI_CRYPTO_EXPECT_SUCCESS(
      KeyHandle, symmetricKeyGenerate("HMAC/SHA-256"sv, std::nullopt));
  WASI_CRYPTO_EXPECT_SUCCESS(OutputHandle, symmetricKeyExport(KeyHandle));
  WASI_CRYPTO_EXPECT_SUCCESS(KeySize, arrayOutputLen(OutputHandle));

  std::vector<uint8_t> Buf(KeySize);
  WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(OutputHandle, Buf));
  EXPECT_EQ(Buf.size(), KeySize);

  // Full read: handle must be closed once the whole payload is consumed.
  EXPECT_FALSE(arrayOutputPull(OutputHandle, Buf));

  // Partial read: pull half of a fresh export, then the remaining bytes.
  WASI_CRYPTO_EXPECT_SUCCESS(PartialHandle, symmetricKeyExport(KeyHandle));
  WASI_CRYPTO_EXPECT_SUCCESS(PartialSize, arrayOutputLen(PartialHandle));

  std::vector<uint8_t> FirstHalf(PartialSize / 2);
  std::vector<uint8_t> SecondHalf(PartialSize - FirstHalf.size());

  // Pull the first half: unread data remains, so the handle stays open.
  WASI_CRYPTO_EXPECT_SUCCESS(FirstRead,
                             arrayOutputPull(PartialHandle, FirstHalf));
  EXPECT_EQ(FirstRead, FirstHalf.size());

  // Pull the remaining half: the payload is now fully consumed.
  WASI_CRYPTO_EXPECT_SUCCESS(SecondRead,
                             arrayOutputPull(PartialHandle, SecondHalf));
  EXPECT_EQ(SecondRead, SecondHalf.size());

  // The concatenated output must match the original exported payload.
  FirstHalf.insert(FirstHalf.end(), SecondHalf.begin(), SecondHalf.end());
  EXPECT_EQ(FirstHalf, Buf);

  // Partial read: handle must close only after the final pull.
  WASI_CRYPTO_EXPECT_FAILURE(arrayOutputPull(PartialHandle, SecondHalf),
                             __WASI_CRYPTO_ERRNO_INVALID_HANDLE);

  WASI_CRYPTO_EXPECT_TRUE(symmetricKeyClose(KeyHandle));
}

TEST_F(WasiCryptoCommonTest, SecretVec) {
  // Test SecretVec.
  //
  //   1.  Move from vector.
  //   2.  Copy from lvalue vector.
  //   3.  Move assign wipes replaced buffer.
  //   4.  Copy assign replaces content.
  //   5.  Self assign keeps content.

  // Move from vector.
  {
    std::vector<uint8_t> Data(32, uint8_t{0xAB});
    const uint8_t *const Buffer = Data.data();

    SecretVec Secret(std::move(Data));

    EXPECT_EQ(Secret.data(), Buffer);
    EXPECT_EQ(Secret.size(), 32U);
  }

  // Copy from lvalue vector.
  {
    std::vector<uint8_t> Data(32, uint8_t{0xAB});
    const uint8_t *const Buffer = Data.data();

    SecretVec Secret(Data);

    EXPECT_EQ(Data.size(), 32U);
    EXPECT_EQ(Data.data(), Buffer);
    EXPECT_NE(Secret.data(), Buffer);
    EXPECT_TRUE(std::equal(Secret.begin(), Secret.end(), Data.begin()));
  }

  // Move assign wipes replaced buffer.
  {
    SecretVec Secret(std::vector<uint8_t>(32, uint8_t{0xAB}));
    SecretVec Other(std::vector<uint8_t>(64, uint8_t{0xCD}));
    const uint8_t *const Taken = Other.data();
    const uint8_t *const Replaced = Secret.data();

    Secret = std::move(Other);

    EXPECT_EQ(Secret.data(), Taken);
    EXPECT_EQ(Secret.size(), 64U);

    // The replaced buffer is handed to `Other`, where it stays a live vector of
    // the original size and its content can be read back.
    EXPECT_EQ(Other.data(), Replaced);
    ASSERT_EQ(Other.size(), 32U);
    EXPECT_TRUE(std::all_of(Other.begin(), Other.end(),
                            [](uint8_t Byte) { return Byte == 0; }));
  }

  // Copy assign replaces content.
  {
    SecretVec Secret(std::vector<uint8_t>(32, uint8_t{0xAB}));
    const SecretVec Other(std::vector<uint8_t>(8, uint8_t{0xCD}));

    Secret = Other;

    ASSERT_EQ(Secret.size(), 8U);
    EXPECT_TRUE(std::all_of(Secret.begin(), Secret.end(),
                            [](uint8_t Byte) { return Byte == 0xCD; }));
  }

  // Self assign keeps content.
  {
    SecretVec Secret(std::vector<uint8_t>(32, uint8_t{0xAB}));
    SecretVec &Alias = Secret;

    Secret = Alias;

    EXPECT_EQ(Secret.size(), 32U);
    EXPECT_TRUE(std::all_of(Secret.begin(), Secret.end(),
                            [](uint8_t Byte) { return Byte == 0xAB; }));
  }
}

} // namespace WasiCrypto
} // namespace Host
} // namespace WasmEdge
