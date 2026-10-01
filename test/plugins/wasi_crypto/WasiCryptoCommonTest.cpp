// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/func.h"
#include "helper.h"
#include "utils/evp_wrapper.h"
#include "utils/secret_vec.h"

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
