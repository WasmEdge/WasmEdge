// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "helper.h"

#include <openssl/opensslv.h>

#if OPENSSL_VERSION_NUMBER >= 0x30500000L
#include "mlkem_kat.h"
#endif

namespace WasmEdge {
namespace Host {
namespace WasiCrypto {
using namespace std::literals;

TEST_F(WasiCryptoTest, KxDh) {

  auto KxDhTest = [this](std::string_view Alg, const std::vector<uint8_t> &Pk1,
                         const std::vector<uint8_t> &Sk1,
                         const std::vector<uint8_t> &Pk2,
                         const std::vector<uint8_t> &Sk2,
                         const std::vector<uint8_t> &SharedSecret) {
    SCOPED_TRACE(Alg);
    WASI_CRYPTO_EXPECT_SUCCESS(
        Pk1Handle, publickeyImport(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE, Alg, Pk1,
                                   __WASI_PUBLICKEY_ENCODING_RAW));
    WASI_CRYPTO_EXPECT_SUCCESS(
        Sk1Handle, secretkeyImport(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE, Alg, Sk1,
                                   __WASI_SECRETKEY_ENCODING_RAW));
    WASI_CRYPTO_EXPECT_SUCCESS(
        Pk2Handle, publickeyImport(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE, Alg, Pk2,
                                   __WASI_PUBLICKEY_ENCODING_RAW));
    WASI_CRYPTO_EXPECT_SUCCESS(
        Sk2Handle, secretkeyImport(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE, Alg, Sk2,
                                   __WASI_SECRETKEY_ENCODING_RAW));

    WASI_CRYPTO_EXPECT_SUCCESS(SharedKey1Handle, kxDh(Pk1Handle, Sk2Handle));

    WASI_CRYPTO_EXPECT_SUCCESS(SharedKey1Size,
                               arrayOutputLen(SharedKey1Handle));
    EXPECT_EQ(SharedKey1Size, 32);
    std::vector<uint8_t> SharedKey1(32);

    WASI_CRYPTO_EXPECT_SUCCESS(SharedKey1PullSize,
                               arrayOutputPull(SharedKey1Handle, SharedKey1));
    EXPECT_EQ(SharedKey1PullSize, 32);
    EXPECT_EQ(SharedKey1, SharedSecret);

    WASI_CRYPTO_EXPECT_SUCCESS(SharedKey2Handle, kxDh(Pk2Handle, Sk1Handle));

    WASI_CRYPTO_EXPECT_SUCCESS(SharedKey2Size,
                               arrayOutputLen(SharedKey2Handle));
    EXPECT_EQ(SharedKey2Size, 32);
    std::vector<uint8_t> SharedKey2(32);
    WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(SharedKey2Handle, SharedKey2));
    EXPECT_EQ(SharedKey2, SharedSecret);

    /// It's only supported in OpenSSL 3.0.
    /// See: https://github.com/openssl/openssl/issues/7616
    WASI_CRYPTO_EXPECT_FAILURE(kxEncapsulate(Pk1Handle),
                               __WASI_CRYPTO_ERRNO_NOT_IMPLEMENTED);
    WASI_CRYPTO_EXPECT_FAILURE(kxDecapsulate(Sk1Handle, {}),
                               __WASI_CRYPTO_ERRNO_NOT_IMPLEMENTED);
    WASI_CRYPTO_EXPECT_TRUE(publickeyClose(Pk1Handle));
    WASI_CRYPTO_EXPECT_TRUE(secretkeyClose(Sk2Handle));

    WASI_CRYPTO_EXPECT_TRUE(publickeyClose(Pk2Handle));
    WASI_CRYPTO_EXPECT_TRUE(secretkeyClose(Sk1Handle));
  };

  // From: https://datatracker.ietf.org/doc/html/rfc7748#section-6.1
  KxDhTest(
      "X25519"sv,
      "8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a"_u8v,
      "77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a"_u8v,
      "de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f"_u8v,
      "5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb"_u8v,
      "4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742"_u8v);

  auto NewKxDhTest = [this](std::string_view Alg) {
    SCOPED_TRACE(Alg);

    WASI_CRYPTO_EXPECT_SUCCESS(
        Kp1Handle,
        keypairGenerate(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE, Alg, std::nullopt));
    WASI_CRYPTO_EXPECT_SUCCESS(
        Kp2Handle,
        keypairGenerate(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE, Alg, std::nullopt));

    WASI_CRYPTO_EXPECT_SUCCESS(Pk1Handle, keypairPublickey(Kp1Handle));
    WASI_CRYPTO_EXPECT_SUCCESS(Sk1Handle, keypairSecretkey(Kp1Handle));
    WASI_CRYPTO_EXPECT_SUCCESS(Pk2Handle, keypairPublickey(Kp2Handle));
    WASI_CRYPTO_EXPECT_SUCCESS(Sk2Handle, keypairSecretkey(Kp2Handle));

    WASI_CRYPTO_EXPECT_SUCCESS(SharedKey1Handle, kxDh(Pk1Handle, Sk2Handle));

    WASI_CRYPTO_EXPECT_SUCCESS(SharedKey1Size,
                               arrayOutputLen(SharedKey1Handle));
    EXPECT_EQ(SharedKey1Size, 32);
    std::vector<uint8_t> SharedKey1(32);

    WASI_CRYPTO_EXPECT_SUCCESS(SharedKey1PullSize,
                               arrayOutputPull(SharedKey1Handle, SharedKey1));
    EXPECT_EQ(SharedKey1PullSize, 32);

    WASI_CRYPTO_EXPECT_SUCCESS(SharedKey2Handle, kxDh(Pk2Handle, Sk1Handle));

    WASI_CRYPTO_EXPECT_SUCCESS(SharedKey2Size,
                               arrayOutputLen(SharedKey2Handle));
    EXPECT_EQ(SharedKey2Size, 32);
    std::vector<uint8_t> SharedKey2(32);
    WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(SharedKey2Handle, SharedKey2));

    EXPECT_EQ(SharedKey1, SharedKey2);

    /// It's only supported in OpenSSL 3.0.
    /// See: https://github.com/openssl/openssl/issues/7616
    WASI_CRYPTO_EXPECT_FAILURE(kxEncapsulate(Pk1Handle),
                               __WASI_CRYPTO_ERRNO_NOT_IMPLEMENTED);
    WASI_CRYPTO_EXPECT_FAILURE(kxDecapsulate(Sk1Handle, {}),
                               __WASI_CRYPTO_ERRNO_NOT_IMPLEMENTED);
    WASI_CRYPTO_EXPECT_TRUE(publickeyClose(Pk1Handle));
    WASI_CRYPTO_EXPECT_TRUE(secretkeyClose(Sk2Handle));

    WASI_CRYPTO_EXPECT_TRUE(publickeyClose(Pk2Handle));
    WASI_CRYPTO_EXPECT_TRUE(secretkeyClose(Sk1Handle));
  };
  NewKxDhTest("P256-SHA256"sv);
  NewKxDhTest("P384-SHA384"sv);

  // Mismatched KX key types must be rejected as incompatible keys.
  const std::vector<uint8_t> X25519Sk1Raw =
      "77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a"_u8v;
  WASI_CRYPTO_EXPECT_SUCCESS(X25519SkHandle,
                             secretkeyImport(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE,
                                             "X25519"sv, X25519Sk1Raw,
                                             __WASI_SECRETKEY_ENCODING_RAW));
  WASI_CRYPTO_EXPECT_SUCCESS(P256KpHandle,
                             keypairGenerate(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE,
                                             "P256-SHA256"sv, std::nullopt));
  WASI_CRYPTO_EXPECT_SUCCESS(P256PkHandle, keypairPublickey(P256KpHandle));
  WASI_CRYPTO_EXPECT_FAILURE(kxDh(P256PkHandle, X25519SkHandle),
                             __WASI_CRYPTO_ERRNO_INCOMPATIBLE_KEYS);
  WASI_CRYPTO_EXPECT_TRUE(publickeyClose(P256PkHandle));
  WASI_CRYPTO_EXPECT_TRUE(keypairClose(P256KpHandle));

  // A low-order peer key makes the derivation fail.
  WASI_CRYPTO_EXPECT_SUCCESS(
      LowOrderPkHandle,
      publickeyImport(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE, "X25519"sv,
                      std::vector<uint8_t>(32), __WASI_PUBLICKEY_ENCODING_RAW));
  WASI_CRYPTO_EXPECT_FAILURE(kxDh(LowOrderPkHandle, X25519SkHandle),
                             __WASI_CRYPTO_ERRNO_INVALID_KEY);
  WASI_CRYPTO_EXPECT_TRUE(publickeyClose(LowOrderPkHandle));
  WASI_CRYPTO_EXPECT_TRUE(secretkeyClose(X25519SkHandle));
}

TEST_F(WasiCryptoTest, KxX25519KeypairFromPkAndSk) {
  auto ExportRaw = [this](__wasi_publickey_t Handle) {
    WASI_CRYPTO_EXPECT_SUCCESS(
        OutputHandle, publickeyExport(Handle, __WASI_PUBLICKEY_ENCODING_RAW));
    WASI_CRYPTO_EXPECT_SUCCESS(Len, arrayOutputLen(OutputHandle));
    EXPECT_EQ(Len, 32);
    std::vector<uint8_t> Raw(32);
    WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(OutputHandle, Raw));
    return Raw;
  };

  auto ExportRawSk = [this](__wasi_secretkey_t Handle) {
    WASI_CRYPTO_EXPECT_SUCCESS(
        OutputHandle, secretkeyExport(Handle, __WASI_SECRETKEY_ENCODING_RAW));
    WASI_CRYPTO_EXPECT_SUCCESS(Len, arrayOutputLen(OutputHandle));
    EXPECT_EQ(Len, 32);
    std::vector<uint8_t> Raw(32);
    WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(OutputHandle, Raw));
    return Raw;
  };

  WASI_CRYPTO_EXPECT_SUCCESS(KpHandle,
                             keypairGenerate(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE,
                                             "X25519"sv, std::nullopt));
  WASI_CRYPTO_EXPECT_SUCCESS(PkHandle, keypairPublickey(KpHandle));
  WASI_CRYPTO_EXPECT_SUCCESS(SkHandle, keypairSecretkey(KpHandle));

  const auto Pk = ExportRaw(PkHandle);
  const auto Sk = ExportRawSk(SkHandle);

  WASI_CRYPTO_EXPECT_SUCCESS(ImportedPkHandle,
                             publickeyImport(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE,
                                             "X25519"sv, Pk,
                                             __WASI_PUBLICKEY_ENCODING_RAW));
  WASI_CRYPTO_EXPECT_SUCCESS(ImportedSkHandle,
                             secretkeyImport(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE,
                                             "X25519"sv, Sk,
                                             __WASI_SECRETKEY_ENCODING_RAW));

  // Test reconstruction using an imported private-only secret key.
  WASI_CRYPTO_EXPECT_SUCCESS(
      JoinedHandle, keypairFromPkAndSk(ImportedPkHandle, ImportedSkHandle));
  WASI_CRYPTO_EXPECT_SUCCESS(JoinedPkHandle, keypairPublickey(JoinedHandle));
  EXPECT_EQ(ExportRaw(JoinedPkHandle), Pk);

  // Verify that the reconstructed keypair can perform Diffie-Hellman key
  // exchange.
  WASI_CRYPTO_EXPECT_SUCCESS(PeerKpHandle,
                             keypairGenerate(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE,
                                             "X25519"sv, std::nullopt));
  WASI_CRYPTO_EXPECT_SUCCESS(PeerPkHandle, keypairPublickey(PeerKpHandle));
  WASI_CRYPTO_EXPECT_SUCCESS(PeerSkHandle, keypairSecretkey(PeerKpHandle));

  WASI_CRYPTO_EXPECT_SUCCESS(JoinedSkHandle, keypairSecretkey(JoinedHandle));
  WASI_CRYPTO_EXPECT_SUCCESS(Secret1Handle, kxDh(PeerPkHandle, JoinedSkHandle));
  WASI_CRYPTO_EXPECT_SUCCESS(Secret2Handle, kxDh(JoinedPkHandle, PeerSkHandle));

  WASI_CRYPTO_EXPECT_SUCCESS(Secret1Size, arrayOutputLen(Secret1Handle));
  EXPECT_EQ(Secret1Size, 32);
  std::vector<uint8_t> Secret1(32);
  WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(Secret1Handle, Secret1));

  WASI_CRYPTO_EXPECT_SUCCESS(Secret2Size, arrayOutputLen(Secret2Handle));
  EXPECT_EQ(Secret2Size, 32);
  std::vector<uint8_t> Secret2(32);
  WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(Secret2Handle, Secret2));

  EXPECT_EQ(Secret1, Secret2);

  WASI_CRYPTO_EXPECT_TRUE(secretkeyClose(JoinedSkHandle));
  WASI_CRYPTO_EXPECT_TRUE(secretkeyClose(PeerSkHandle));
  WASI_CRYPTO_EXPECT_TRUE(publickeyClose(PeerPkHandle));
  WASI_CRYPTO_EXPECT_TRUE(keypairClose(PeerKpHandle));

  // Also test reconstruction using the secret key handle from keypairSecretkey.
  WASI_CRYPTO_EXPECT_SUCCESS(JoinedFromOrigHandle,
                             keypairFromPkAndSk(ImportedPkHandle, SkHandle));
  WASI_CRYPTO_EXPECT_TRUE(keypairClose(JoinedFromOrigHandle));

  // Verify that mismatched keys are rejected with INCOMPATIBLE_KEYS.
  WASI_CRYPTO_EXPECT_SUCCESS(OtherKpHandle,
                             keypairGenerate(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE,
                                             "X25519"sv, std::nullopt));
  WASI_CRYPTO_EXPECT_SUCCESS(OtherPkHandle, keypairPublickey(OtherKpHandle));
  WASI_CRYPTO_EXPECT_FAILURE(
      keypairFromPkAndSk(OtherPkHandle, ImportedSkHandle),
      __WASI_CRYPTO_ERRNO_INCOMPATIBLE_KEYS);

  WASI_CRYPTO_EXPECT_TRUE(publickeyClose(OtherPkHandle));
  WASI_CRYPTO_EXPECT_TRUE(keypairClose(OtherKpHandle));
  WASI_CRYPTO_EXPECT_TRUE(publickeyClose(JoinedPkHandle));
  WASI_CRYPTO_EXPECT_TRUE(keypairClose(JoinedHandle));
  WASI_CRYPTO_EXPECT_TRUE(secretkeyClose(ImportedSkHandle));
  WASI_CRYPTO_EXPECT_TRUE(publickeyClose(ImportedPkHandle));
  WASI_CRYPTO_EXPECT_TRUE(secretkeyClose(SkHandle));
  WASI_CRYPTO_EXPECT_TRUE(publickeyClose(PkHandle));
  WASI_CRYPTO_EXPECT_TRUE(keypairClose(KpHandle));
}

#if OPENSSL_VERSION_NUMBER >= 0x30500000L
TEST_F(WasiCryptoTest, KxMlKemKeypairGenerate) {
  auto MlKemGenerateTest = [this](std::string_view Alg, size_t PkSize) {
    SCOPED_TRACE(Alg);

    auto ExportPk = [this, PkSize](std::string_view InnerAlg) {
      WASI_CRYPTO_EXPECT_SUCCESS(
          KpHandle, keypairGenerate(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE,
                                    InnerAlg, std::nullopt));
      WASI_CRYPTO_EXPECT_SUCCESS(PkHandle, keypairPublickey(KpHandle));
      WASI_CRYPTO_EXPECT_SUCCESS(
          OutputHandle,
          publickeyExport(PkHandle, __WASI_PUBLICKEY_ENCODING_RAW));
      WASI_CRYPTO_EXPECT_SUCCESS(PkLen, arrayOutputLen(OutputHandle));
      EXPECT_EQ(PkLen, PkSize);

      std::vector<uint8_t> Pk(PkSize);
      WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(OutputHandle, Pk));

      WASI_CRYPTO_EXPECT_FAILURE(
          publickeyExport(PkHandle, __WASI_PUBLICKEY_ENCODING_PEM),
          __WASI_CRYPTO_ERRNO_UNSUPPORTED_ENCODING);

      WASI_CRYPTO_EXPECT_TRUE(publickeyClose(PkHandle));
      WASI_CRYPTO_EXPECT_TRUE(keypairClose(KpHandle));
      return Pk;
    };

    const auto Pk1 = ExportPk(Alg);
    const auto Pk2 = ExportPk(Alg);

    EXPECT_EQ(Pk1.size(), PkSize);
    EXPECT_NE(Pk1, std::vector<uint8_t>(PkSize, 0));
    EXPECT_NE(Pk1, Pk2);
  };
  MlKemGenerateTest("ML-KEM-512"sv, 800);
  MlKemGenerateTest("ML-KEM-768"sv, 1184);
  MlKemGenerateTest("ML-KEM-1024"sv, 1568);
}

TEST_F(WasiCryptoTest, KxMlKemKeyAccessors) {
  auto MlKemAccessorTest = [this](std::string_view Alg, size_t PkSize) {
    SCOPED_TRACE(Alg);

    WASI_CRYPTO_EXPECT_SUCCESS(
        KpHandle,
        keypairGenerate(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE, Alg, std::nullopt));

    WASI_CRYPTO_EXPECT_SUCCESS(PkHandle, keypairPublickey(KpHandle));
    WASI_CRYPTO_EXPECT_SUCCESS(SkHandle, keypairSecretkey(KpHandle));

    WASI_CRYPTO_EXPECT_SUCCESS(DerivedPkHandle,
                               publickeyFromSecretkey(SkHandle));

    auto ExportRaw = [this, PkSize](__wasi_publickey_t Handle) {
      WASI_CRYPTO_EXPECT_SUCCESS(
          OutputHandle, publickeyExport(Handle, __WASI_PUBLICKEY_ENCODING_RAW));
      WASI_CRYPTO_EXPECT_SUCCESS(Len, arrayOutputLen(OutputHandle));
      EXPECT_EQ(Len, PkSize);
      std::vector<uint8_t> Raw(PkSize);
      WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(OutputHandle, Raw));
      return Raw;
    };

    // The decapsulation key embeds the encapsulation key, so the public key
    // derived from the secret key must equal the one from the keypair.
    EXPECT_EQ(ExportRaw(PkHandle), ExportRaw(DerivedPkHandle));

    WASI_CRYPTO_EXPECT_TRUE(publickeyClose(DerivedPkHandle));
    WASI_CRYPTO_EXPECT_TRUE(secretkeyClose(SkHandle));
    WASI_CRYPTO_EXPECT_TRUE(publickeyClose(PkHandle));
    WASI_CRYPTO_EXPECT_TRUE(keypairClose(KpHandle));
  };
  MlKemAccessorTest("ML-KEM-512"sv, 800);
  MlKemAccessorTest("ML-KEM-768"sv, 1184);
  MlKemAccessorTest("ML-KEM-1024"sv, 1568);
}

TEST_F(WasiCryptoTest, KxMlKemKeypairFromPkAndSk) {
  auto MlKemToKeyPairTest = [this](std::string_view Alg, size_t PkSize) {
    SCOPED_TRACE(Alg);

    auto ExportRaw = [this, PkSize](__wasi_publickey_t Handle) {
      WASI_CRYPTO_EXPECT_SUCCESS(
          OutputHandle, publickeyExport(Handle, __WASI_PUBLICKEY_ENCODING_RAW));
      WASI_CRYPTO_EXPECT_SUCCESS(Len, arrayOutputLen(OutputHandle));
      EXPECT_EQ(Len, PkSize);
      std::vector<uint8_t> Raw(PkSize);
      WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(OutputHandle, Raw));
      return Raw;
    };

    WASI_CRYPTO_EXPECT_SUCCESS(
        KpHandle,
        keypairGenerate(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE, Alg, std::nullopt));
    WASI_CRYPTO_EXPECT_SUCCESS(PkHandle, keypairPublickey(KpHandle));
    WASI_CRYPTO_EXPECT_SUCCESS(SkHandle, keypairSecretkey(KpHandle));

    const auto Pk = ExportRaw(PkHandle);
    WASI_CRYPTO_EXPECT_SUCCESS(
        ImportedPkHandle,
        publickeyImport(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE, Alg, Pk,
                        __WASI_PUBLICKEY_ENCODING_RAW));
    WASI_CRYPTO_EXPECT_SUCCESS(JoinedHandle,
                               keypairFromPkAndSk(ImportedPkHandle, SkHandle));
    WASI_CRYPTO_EXPECT_SUCCESS(JoinedPkHandle, keypairPublickey(JoinedHandle));
    EXPECT_EQ(ExportRaw(JoinedPkHandle), Pk);

    WASI_CRYPTO_EXPECT_SUCCESS(
        OtherKpHandle,
        keypairGenerate(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE, Alg, std::nullopt));
    WASI_CRYPTO_EXPECT_SUCCESS(OtherPkHandle, keypairPublickey(OtherKpHandle));
    WASI_CRYPTO_EXPECT_FAILURE(keypairFromPkAndSk(OtherPkHandle, SkHandle),
                               __WASI_CRYPTO_ERRNO_INCOMPATIBLE_KEYS);

    WASI_CRYPTO_EXPECT_TRUE(publickeyClose(OtherPkHandle));
    WASI_CRYPTO_EXPECT_TRUE(keypairClose(OtherKpHandle));
    WASI_CRYPTO_EXPECT_TRUE(publickeyClose(JoinedPkHandle));
    WASI_CRYPTO_EXPECT_TRUE(keypairClose(JoinedHandle));
    WASI_CRYPTO_EXPECT_TRUE(publickeyClose(ImportedPkHandle));
    WASI_CRYPTO_EXPECT_TRUE(secretkeyClose(SkHandle));
    WASI_CRYPTO_EXPECT_TRUE(publickeyClose(PkHandle));
    WASI_CRYPTO_EXPECT_TRUE(keypairClose(KpHandle));
  };
  MlKemToKeyPairTest("ML-KEM-512"sv, 800);
  MlKemToKeyPairTest("ML-KEM-768"sv, 1184);
  MlKemToKeyPairTest("ML-KEM-1024"sv, 1568);
}

TEST_F(WasiCryptoTest, KxMlKemEncapsulate) {
  auto MlKemEncapsulateTest = [this](std::string_view Alg, size_t CtSize) {
    SCOPED_TRACE(Alg);
    constexpr size_t SecretSize = 32;

    WASI_CRYPTO_EXPECT_SUCCESS(
        KpHandle,
        keypairGenerate(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE, Alg, std::nullopt));
    WASI_CRYPTO_EXPECT_SUCCESS(PkHandle, keypairPublickey(KpHandle));

    auto Encapsulate = [this, CtSize, SecretSize, PkHandle]() {
      WASI_CRYPTO_EXPECT_SUCCESS(Handles, kxEncapsulate(PkHandle));
      const auto [SecretHandle, CiphertextHandle] = Handles;

      WASI_CRYPTO_EXPECT_SUCCESS(SecretLen, arrayOutputLen(SecretHandle));
      EXPECT_EQ(SecretLen, SecretSize);
      WASI_CRYPTO_EXPECT_SUCCESS(CiphertextLen,
                                 arrayOutputLen(CiphertextHandle));
      EXPECT_EQ(CiphertextLen, CtSize);

      std::vector<uint8_t> Secret(SecretSize);
      std::vector<uint8_t> Ciphertext(CtSize);
      WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(SecretHandle, Secret));
      WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(CiphertextHandle, Ciphertext));
      return std::make_pair(Secret, Ciphertext);
    };

    const auto [Secret1, Ciphertext1] = Encapsulate();
    const auto [Secret2, Ciphertext2] = Encapsulate();

    EXPECT_NE(Secret1, std::vector<uint8_t>(SecretSize, 0));
    EXPECT_NE(Ciphertext1, std::vector<uint8_t>(CtSize, 0));

    // Encapsulation draws fresh randomness, so the same public key must not
    // produce the same ciphertext or secret twice.
    EXPECT_NE(Secret1, Secret2);
    EXPECT_NE(Ciphertext1, Ciphertext2);

    WASI_CRYPTO_EXPECT_TRUE(publickeyClose(PkHandle));
    WASI_CRYPTO_EXPECT_TRUE(keypairClose(KpHandle));
  };
  MlKemEncapsulateTest("ML-KEM-512"sv, 768);
  MlKemEncapsulateTest("ML-KEM-768"sv, 1088);
  MlKemEncapsulateTest("ML-KEM-1024"sv, 1568);
}

TEST_F(WasiCryptoTest, KxMlKemRoundTrip) {
  auto MlKemRoundTripTest = [this](std::string_view Alg, size_t CtSize) {
    SCOPED_TRACE(Alg);
    constexpr size_t SecretSize = 32;

    WASI_CRYPTO_EXPECT_SUCCESS(
        KpHandle,
        keypairGenerate(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE, Alg, std::nullopt));
    WASI_CRYPTO_EXPECT_SUCCESS(PkHandle, keypairPublickey(KpHandle));
    WASI_CRYPTO_EXPECT_SUCCESS(SkHandle, keypairSecretkey(KpHandle));

    WASI_CRYPTO_EXPECT_SUCCESS(Handles, kxEncapsulate(PkHandle));
    const auto [SecretHandle, CiphertextHandle] = Handles;

    std::vector<uint8_t> Secret(SecretSize);
    std::vector<uint8_t> Ciphertext(CtSize);
    WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(SecretHandle, Secret));
    WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(CiphertextHandle, Ciphertext));

    auto Decapsulate = [this, SkHandle,
                        SecretSize](Span<const uint8_t> EncapsulatedSecret) {
      WASI_CRYPTO_EXPECT_SUCCESS(OutputHandle,
                                 kxDecapsulate(SkHandle, EncapsulatedSecret));
      WASI_CRYPTO_EXPECT_SUCCESS(Len, arrayOutputLen(OutputHandle));
      EXPECT_EQ(Len, SecretSize);
      std::vector<uint8_t> Out(SecretSize);
      WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(OutputHandle, Out));
      return Out;
    };

    EXPECT_EQ(Decapsulate(Ciphertext), Secret);

    // FIPS 203 uses implicit rejection: decapsulating a corrupted ciphertext
    // succeeds and yields a pseudorandom secret instead of failing.
    std::vector<uint8_t> Corrupted = Ciphertext;
    Corrupted[0] ^= 0xff;
    EXPECT_NE(Decapsulate(Corrupted), Secret);

    // A wrong-length ciphertext is a real error, unlike a corrupted one.
    WASI_CRYPTO_EXPECT_FAILURE(
        kxDecapsulate(SkHandle,
                      Span<const uint8_t>(Ciphertext.data(), CtSize - 1)),
        __WASI_CRYPTO_ERRNO_INVALID_LENGTH);

    WASI_CRYPTO_EXPECT_TRUE(secretkeyClose(SkHandle));
    WASI_CRYPTO_EXPECT_TRUE(publickeyClose(PkHandle));
    WASI_CRYPTO_EXPECT_TRUE(keypairClose(KpHandle));
  };
  MlKemRoundTripTest("ML-KEM-512"sv, 768);
  MlKemRoundTripTest("ML-KEM-768"sv, 1088);
  MlKemRoundTripTest("ML-KEM-1024"sv, 1568);
}

TEST_F(WasiCryptoTest, KxMlKemPublickeyImport) {
  auto MlKemPkImportTest = [this](std::string_view Alg, size_t PkSize,
                                  size_t CtSize) {
    SCOPED_TRACE(Alg);
    constexpr size_t SecretSize = 32;

    WASI_CRYPTO_EXPECT_SUCCESS(
        KpHandle,
        keypairGenerate(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE, Alg, std::nullopt));
    WASI_CRYPTO_EXPECT_SUCCESS(PkHandle, keypairPublickey(KpHandle));
    WASI_CRYPTO_EXPECT_SUCCESS(SkHandle, keypairSecretkey(KpHandle));

    WASI_CRYPTO_EXPECT_SUCCESS(
        OutputHandle, publickeyExport(PkHandle, __WASI_PUBLICKEY_ENCODING_RAW));
    std::vector<uint8_t> Raw(PkSize);
    WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(OutputHandle, Raw));

    WASI_CRYPTO_EXPECT_SUCCESS(
        ImportedPkHandle,
        publickeyImport(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE, Alg, Raw,
                        __WASI_PUBLICKEY_ENCODING_RAW));

    WASI_CRYPTO_EXPECT_SUCCESS(
        ReexportHandle,
        publickeyExport(ImportedPkHandle, __WASI_PUBLICKEY_ENCODING_RAW));
    std::vector<uint8_t> Reexported(PkSize);
    WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(ReexportHandle, Reexported));
    EXPECT_EQ(Reexported, Raw);

    // The imported key must be functionally identical: encapsulating with it
    // has to produce a secret the original secret key can recover.
    WASI_CRYPTO_EXPECT_SUCCESS(Handles, kxEncapsulate(ImportedPkHandle));
    const auto [SecretHandle, CiphertextHandle] = Handles;
    std::vector<uint8_t> Secret(SecretSize);
    std::vector<uint8_t> Ciphertext(CtSize);
    WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(SecretHandle, Secret));
    WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(CiphertextHandle, Ciphertext));

    WASI_CRYPTO_EXPECT_SUCCESS(DecapsulatedHandle,
                               kxDecapsulate(SkHandle, Ciphertext));
    std::vector<uint8_t> Decapsulated(SecretSize);
    WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(DecapsulatedHandle, Decapsulated));
    EXPECT_EQ(Decapsulated, Secret);

    std::vector<uint8_t> Short(Raw.begin(), Raw.end() - 1);
    WASI_CRYPTO_EXPECT_FAILURE(
        publickeyImport(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE, Alg, Short,
                        __WASI_PUBLICKEY_ENCODING_RAW),
        __WASI_CRYPTO_ERRNO_INVALID_KEY);

    std::vector<uint8_t> Long = Raw;
    Long.push_back(0);
    WASI_CRYPTO_EXPECT_FAILURE(
        publickeyImport(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE, Alg, Long,
                        __WASI_PUBLICKEY_ENCODING_RAW),
        __WASI_CRYPTO_ERRNO_INVALID_KEY);

    WASI_CRYPTO_EXPECT_FAILURE(
        publickeyImport(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE, Alg, Raw,
                        __WASI_PUBLICKEY_ENCODING_PEM),
        __WASI_CRYPTO_ERRNO_UNSUPPORTED_ENCODING);

    WASI_CRYPTO_EXPECT_TRUE(publickeyClose(ImportedPkHandle));
    WASI_CRYPTO_EXPECT_TRUE(secretkeyClose(SkHandle));
    WASI_CRYPTO_EXPECT_TRUE(publickeyClose(PkHandle));
    WASI_CRYPTO_EXPECT_TRUE(keypairClose(KpHandle));
  };
  MlKemPkImportTest("ML-KEM-512"sv, 800, 768);
  MlKemPkImportTest("ML-KEM-768"sv, 1184, 1088);
  MlKemPkImportTest("ML-KEM-1024"sv, 1568, 1568);
}

TEST_F(WasiCryptoTest, KxMlKemSecretkeyExport) {
  auto MlKemSkExportTest = [this](std::string_view Alg, size_t PkSize,
                                  size_t SkSize) {
    SCOPED_TRACE(Alg);

    WASI_CRYPTO_EXPECT_SUCCESS(
        KpHandle,
        keypairGenerate(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE, Alg, std::nullopt));
    WASI_CRYPTO_EXPECT_SUCCESS(PkHandle, keypairPublickey(KpHandle));
    WASI_CRYPTO_EXPECT_SUCCESS(SkHandle, keypairSecretkey(KpHandle));

    WASI_CRYPTO_EXPECT_SUCCESS(
        SkOutputHandle,
        secretkeyExport(SkHandle, __WASI_SECRETKEY_ENCODING_RAW));
    WASI_CRYPTO_EXPECT_SUCCESS(SkLen, arrayOutputLen(SkOutputHandle));
    EXPECT_EQ(SkLen, SkSize);
    std::vector<uint8_t> Sk(SkSize);
    WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(SkOutputHandle, Sk));
    EXPECT_NE(Sk, std::vector<uint8_t>(SkSize, 0));

    WASI_CRYPTO_EXPECT_SUCCESS(
        PkOutputHandle,
        publickeyExport(PkHandle, __WASI_PUBLICKEY_ENCODING_RAW));
    std::vector<uint8_t> Pk(PkSize);
    WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(PkOutputHandle, Pk));

    // FIPS 203 lays the decapsulation key out as dk_PKE || ek || H(ek) || z,
    // so the encapsulation key must appear verbatim at that offset. This
    // confirms the export really is the expanded dk.
    const size_t EkOffset = SkSize - PkSize - 64;
    EXPECT_EQ(std::vector<uint8_t>(Sk.begin() + EkOffset,
                                   Sk.begin() + EkOffset + PkSize),
              Pk);

    WASI_CRYPTO_EXPECT_FAILURE(
        secretkeyExport(SkHandle, __WASI_SECRETKEY_ENCODING_PEM),
        __WASI_CRYPTO_ERRNO_UNSUPPORTED_ENCODING);

    WASI_CRYPTO_EXPECT_TRUE(secretkeyClose(SkHandle));
    WASI_CRYPTO_EXPECT_TRUE(publickeyClose(PkHandle));
    WASI_CRYPTO_EXPECT_TRUE(keypairClose(KpHandle));
  };
  MlKemSkExportTest("ML-KEM-512"sv, 800, 1632);
  MlKemSkExportTest("ML-KEM-768"sv, 1184, 2400);
  MlKemSkExportTest("ML-KEM-1024"sv, 1568, 3168);
}

TEST_F(WasiCryptoTest, KxMlKemSecretkeyImport) {
  auto MlKemSkImportTest = [this](std::string_view Alg, size_t PkSize,
                                  size_t SkSize, size_t CtSize) {
    SCOPED_TRACE(Alg);
    constexpr size_t SecretSize = 32;

    auto ExportPk = [this, PkSize](__wasi_publickey_t Handle) {
      WASI_CRYPTO_EXPECT_SUCCESS(
          OutputHandle, publickeyExport(Handle, __WASI_PUBLICKEY_ENCODING_RAW));
      std::vector<uint8_t> Raw(PkSize);
      WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(OutputHandle, Raw));
      return Raw;
    };

    WASI_CRYPTO_EXPECT_SUCCESS(
        KpHandle,
        keypairGenerate(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE, Alg, std::nullopt));
    WASI_CRYPTO_EXPECT_SUCCESS(PkHandle, keypairPublickey(KpHandle));
    WASI_CRYPTO_EXPECT_SUCCESS(SkHandle, keypairSecretkey(KpHandle));

    const auto Pk = ExportPk(PkHandle);

    WASI_CRYPTO_EXPECT_SUCCESS(
        SkOutputHandle,
        secretkeyExport(SkHandle, __WASI_SECRETKEY_ENCODING_RAW));
    std::vector<uint8_t> Dk(SkSize);
    WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(SkOutputHandle, Dk));

    // Importing the expanded dk must yield a functionally identical key: it
    // derives the same public key and decapsulates for the original one.
    WASI_CRYPTO_EXPECT_SUCCESS(
        DkSkHandle, secretkeyImport(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE, Alg, Dk,
                                    __WASI_SECRETKEY_ENCODING_RAW));
    WASI_CRYPTO_EXPECT_SUCCESS(DkPkHandle, publickeyFromSecretkey(DkSkHandle));
    EXPECT_EQ(ExportPk(DkPkHandle), Pk);

    WASI_CRYPTO_EXPECT_SUCCESS(Handles, kxEncapsulate(PkHandle));
    const auto [SecretHandle, CiphertextHandle] = Handles;
    std::vector<uint8_t> Secret(SecretSize);
    std::vector<uint8_t> Ciphertext(CtSize);
    WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(SecretHandle, Secret));
    WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(CiphertextHandle, Ciphertext));

    WASI_CRYPTO_EXPECT_SUCCESS(DecapsulatedHandle,
                               kxDecapsulate(DkSkHandle, Ciphertext));
    std::vector<uint8_t> Decapsulated(SecretSize);
    WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(DecapsulatedHandle, Decapsulated));
    EXPECT_EQ(Decapsulated, Secret);

    // A 64-byte input is the FIPS 203 seed. Key generation from a seed is
    // deterministic, so the same seed must produce the same public key.
    const std::vector<uint8_t> Seed(64, 0xa5);
    auto ImportSeed = [this, Alg, &Seed]() {
      WASI_CRYPTO_EXPECT_SUCCESS(
          Handle, secretkeyImport(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE, Alg, Seed,
                                  __WASI_SECRETKEY_ENCODING_RAW));
      return Handle;
    };
    const auto SeedSk1 = ImportSeed();
    const auto SeedSk2 = ImportSeed();
    WASI_CRYPTO_EXPECT_SUCCESS(SeedPk1Handle, publickeyFromSecretkey(SeedSk1));
    WASI_CRYPTO_EXPECT_SUCCESS(SeedPk2Handle, publickeyFromSecretkey(SeedSk2));
    const auto SeedPk1 = ExportPk(SeedPk1Handle);
    EXPECT_EQ(SeedPk1, ExportPk(SeedPk2Handle));
    EXPECT_NE(SeedPk1, Pk);

    for (const size_t BadSize :
         {size_t{63}, size_t{65}, SkSize - 1, SkSize + 1}) {
      SCOPED_TRACE(BadSize);
      WASI_CRYPTO_EXPECT_FAILURE(
          secretkeyImport(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE, Alg,
                          std::vector<uint8_t>(BadSize, 0xa5),
                          __WASI_SECRETKEY_ENCODING_RAW),
          __WASI_CRYPTO_ERRNO_INVALID_KEY);
    }

    WASI_CRYPTO_EXPECT_FAILURE(
        secretkeyImport(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE, Alg, Dk,
                        __WASI_SECRETKEY_ENCODING_PEM),
        __WASI_CRYPTO_ERRNO_UNSUPPORTED_ENCODING);

    WASI_CRYPTO_EXPECT_TRUE(publickeyClose(SeedPk2Handle));
    WASI_CRYPTO_EXPECT_TRUE(publickeyClose(SeedPk1Handle));
    WASI_CRYPTO_EXPECT_TRUE(secretkeyClose(SeedSk2));
    WASI_CRYPTO_EXPECT_TRUE(secretkeyClose(SeedSk1));
    WASI_CRYPTO_EXPECT_TRUE(publickeyClose(DkPkHandle));
    WASI_CRYPTO_EXPECT_TRUE(secretkeyClose(DkSkHandle));
    WASI_CRYPTO_EXPECT_TRUE(secretkeyClose(SkHandle));
    WASI_CRYPTO_EXPECT_TRUE(publickeyClose(PkHandle));
    WASI_CRYPTO_EXPECT_TRUE(keypairClose(KpHandle));
  };
  MlKemSkImportTest("ML-KEM-512"sv, 800, 1632, 768);
  MlKemSkImportTest("ML-KEM-768"sv, 1184, 2400, 1088);
  MlKemSkImportTest("ML-KEM-1024"sv, 1568, 3168, 1568);
}

TEST_F(WasiCryptoTest, KxMlKemKeypairExport) {
  auto MlKemKpExportTest = [this](std::string_view Alg, size_t PkSize,
                                  size_t SkSize) {
    SCOPED_TRACE(Alg);

    WASI_CRYPTO_EXPECT_SUCCESS(
        KpHandle,
        keypairGenerate(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE, Alg, std::nullopt));
    WASI_CRYPTO_EXPECT_SUCCESS(PkHandle, keypairPublickey(KpHandle));
    WASI_CRYPTO_EXPECT_SUCCESS(SkHandle, keypairSecretkey(KpHandle));

    WASI_CRYPTO_EXPECT_SUCCESS(
        KpOutputHandle, keypairExport(KpHandle, __WASI_KEYPAIR_ENCODING_RAW));
    WASI_CRYPTO_EXPECT_SUCCESS(KpLen, arrayOutputLen(KpOutputHandle));
    EXPECT_EQ(KpLen, PkSize + SkSize);
    std::vector<uint8_t> Kp(PkSize + SkSize);
    WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(KpOutputHandle, Kp));

    WASI_CRYPTO_EXPECT_SUCCESS(
        PkOutputHandle,
        publickeyExport(PkHandle, __WASI_PUBLICKEY_ENCODING_RAW));
    std::vector<uint8_t> Pk(PkSize);
    WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(PkOutputHandle, Pk));

    WASI_CRYPTO_EXPECT_SUCCESS(
        SkOutputHandle,
        secretkeyExport(SkHandle, __WASI_SECRETKEY_ENCODING_RAW));
    std::vector<uint8_t> Sk(SkSize);
    WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(SkOutputHandle, Sk));

    // The raw keypair is the encapsulation key followed by the decapsulation
    // key, so each half must equal the individually exported key.
    EXPECT_EQ(std::vector<uint8_t>(Kp.begin(), Kp.begin() + PkSize), Pk);
    EXPECT_EQ(std::vector<uint8_t>(Kp.begin() + PkSize, Kp.end()), Sk);

    WASI_CRYPTO_EXPECT_FAILURE(
        keypairExport(KpHandle, __WASI_KEYPAIR_ENCODING_PEM),
        __WASI_CRYPTO_ERRNO_UNSUPPORTED_ENCODING);

    WASI_CRYPTO_EXPECT_TRUE(secretkeyClose(SkHandle));
    WASI_CRYPTO_EXPECT_TRUE(publickeyClose(PkHandle));
    WASI_CRYPTO_EXPECT_TRUE(keypairClose(KpHandle));
  };
  MlKemKpExportTest("ML-KEM-512"sv, 800, 1632);
  MlKemKpExportTest("ML-KEM-768"sv, 1184, 2400);
  MlKemKpExportTest("ML-KEM-1024"sv, 1568, 3168);
}

TEST_F(WasiCryptoTest, KxMlKemKeypairImport) {
  auto MlKemKpImportTest = [this](std::string_view Alg, size_t PkSize,
                                  size_t SkSize, size_t CtSize) {
    SCOPED_TRACE(Alg);
    constexpr size_t SecretSize = 32;
    const size_t KpSize = PkSize + SkSize;

    auto ExportKp = [this, Alg, KpSize]() {
      WASI_CRYPTO_EXPECT_SUCCESS(
          KpHandle, keypairGenerate(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE, Alg,
                                    std::nullopt));
      WASI_CRYPTO_EXPECT_SUCCESS(
          OutputHandle, keypairExport(KpHandle, __WASI_KEYPAIR_ENCODING_RAW));
      std::vector<uint8_t> Raw(KpSize);
      WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(OutputHandle, Raw));
      WASI_CRYPTO_EXPECT_TRUE(keypairClose(KpHandle));
      return Raw;
    };

    const auto Raw = ExportKp();

    WASI_CRYPTO_EXPECT_SUCCESS(
        ImportedKpHandle, keypairImport(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE, Alg,
                                        Raw, __WASI_KEYPAIR_ENCODING_RAW));

    WASI_CRYPTO_EXPECT_SUCCESS(
        ReexportHandle,
        keypairExport(ImportedKpHandle, __WASI_KEYPAIR_ENCODING_RAW));
    std::vector<uint8_t> Reexported(KpSize);
    WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(ReexportHandle, Reexported));
    EXPECT_EQ(Reexported, Raw);

    // The imported keypair must be usable end to end.
    WASI_CRYPTO_EXPECT_SUCCESS(ImportedPkHandle,
                               keypairPublickey(ImportedKpHandle));
    WASI_CRYPTO_EXPECT_SUCCESS(ImportedSkHandle,
                               keypairSecretkey(ImportedKpHandle));
    WASI_CRYPTO_EXPECT_SUCCESS(Handles, kxEncapsulate(ImportedPkHandle));
    const auto [SecretHandle, CiphertextHandle] = Handles;
    std::vector<uint8_t> Secret(SecretSize);
    std::vector<uint8_t> Ciphertext(CtSize);
    WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(SecretHandle, Secret));
    WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(CiphertextHandle, Ciphertext));
    WASI_CRYPTO_EXPECT_SUCCESS(DecapsulatedHandle,
                               kxDecapsulate(ImportedSkHandle, Ciphertext));
    std::vector<uint8_t> Decapsulated(SecretSize);
    WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(DecapsulatedHandle, Decapsulated));
    EXPECT_EQ(Decapsulated, Secret);

    // Halves from different keypairs must be rejected rather than silently
    // trusting the decapsulation key.
    const auto Other = ExportKp();
    std::vector<uint8_t> Mismatched(Other.begin(), Other.begin() + PkSize);
    Mismatched.insert(Mismatched.end(), Raw.begin() + PkSize, Raw.end());
    WASI_CRYPTO_EXPECT_FAILURE(keypairImport(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE,
                                             Alg, Mismatched,
                                             __WASI_KEYPAIR_ENCODING_RAW),
                               __WASI_CRYPTO_ERRNO_INVALID_KEY);

    // Corrupting either half breaks the agreement between them.
    std::vector<uint8_t> BadEk = Raw;
    BadEk[0] ^= 0xff;
    WASI_CRYPTO_EXPECT_FAILURE(keypairImport(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE,
                                             Alg, BadEk,
                                             __WASI_KEYPAIR_ENCODING_RAW),
                               __WASI_CRYPTO_ERRNO_INVALID_KEY);

    std::vector<uint8_t> BadDk = Raw;
    BadDk[PkSize] ^= 0xff;
    WASI_CRYPTO_EXPECT_FAILURE(keypairImport(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE,
                                             Alg, BadDk,
                                             __WASI_KEYPAIR_ENCODING_RAW),
                               __WASI_CRYPTO_ERRNO_INVALID_KEY);

    for (const size_t BadSize : {KpSize - 1, KpSize + 1, SkSize}) {
      SCOPED_TRACE(BadSize);
      WASI_CRYPTO_EXPECT_FAILURE(
          keypairImport(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE, Alg,
                        std::vector<uint8_t>(BadSize, 0xa5),
                        __WASI_KEYPAIR_ENCODING_RAW),
          __WASI_CRYPTO_ERRNO_INVALID_KEY);
    }

    WASI_CRYPTO_EXPECT_FAILURE(keypairImport(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE,
                                             Alg, Raw,
                                             __WASI_KEYPAIR_ENCODING_PEM),
                               __WASI_CRYPTO_ERRNO_UNSUPPORTED_ENCODING);

    WASI_CRYPTO_EXPECT_TRUE(secretkeyClose(ImportedSkHandle));
    WASI_CRYPTO_EXPECT_TRUE(publickeyClose(ImportedPkHandle));
    WASI_CRYPTO_EXPECT_TRUE(keypairClose(ImportedKpHandle));
  };
  MlKemKpImportTest("ML-KEM-512"sv, 800, 1632, 768);
  MlKemKpImportTest("ML-KEM-768"sv, 1184, 2400, 1088);
  MlKemKpImportTest("ML-KEM-1024"sv, 1568, 3168, 1568);
}

TEST_F(WasiCryptoTest, KxMlKemKnownAnswerTests) {
  auto MlKemKatTest = [this](std::string_view Alg, const MlKemKat &Kat) {
    SCOPED_TRACE(Alg);
    const auto Seed = mlKemKatBytes(Kat.Seed);
    const auto ExpectedPk = mlKemKatBytes(Kat.PublicKey);
    const auto ExpectedSk = mlKemKatBytes(Kat.SecretKey);
    const auto Ciphertext = mlKemKatBytes(Kat.Ciphertext);
    const auto ExpectedSecret = mlKemKatBytes(Kat.Secret);

    // Key generation: the seed must expand to the expected encapsulation and
    // decapsulation keys.
    WASI_CRYPTO_EXPECT_SUCCESS(
        SkHandle, secretkeyImport(__WASI_ALGORITHM_TYPE_KEY_EXCHANGE, Alg, Seed,
                                  __WASI_SECRETKEY_ENCODING_RAW));

    WASI_CRYPTO_EXPECT_SUCCESS(PkHandle, publickeyFromSecretkey(SkHandle));
    WASI_CRYPTO_EXPECT_SUCCESS(
        PkOutputHandle,
        publickeyExport(PkHandle, __WASI_PUBLICKEY_ENCODING_RAW));
    std::vector<uint8_t> Pk(ExpectedPk.size());
    WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(PkOutputHandle, Pk));
    EXPECT_EQ(Pk, ExpectedPk);

    WASI_CRYPTO_EXPECT_SUCCESS(
        SkOutputHandle,
        secretkeyExport(SkHandle, __WASI_SECRETKEY_ENCODING_RAW));
    std::vector<uint8_t> Sk(ExpectedSk.size());
    WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(SkOutputHandle, Sk));
    EXPECT_EQ(Sk, ExpectedSk);

    // Decapsulation: the same key must recover the expected shared secret from
    // the vector's ciphertext.
    WASI_CRYPTO_EXPECT_SUCCESS(SecretHandle,
                               kxDecapsulate(SkHandle, Ciphertext));
    std::vector<uint8_t> Secret(ExpectedSecret.size());
    WASI_CRYPTO_EXPECT_TRUE(arrayOutputPull(SecretHandle, Secret));
    EXPECT_EQ(Secret, ExpectedSecret);

    WASI_CRYPTO_EXPECT_TRUE(publickeyClose(PkHandle));
    WASI_CRYPTO_EXPECT_TRUE(secretkeyClose(SkHandle));
  };
  MlKemKatTest("ML-KEM-512"sv, MlKem512Kat);
  MlKemKatTest("ML-KEM-768"sv, MlKem768Kat);
  MlKemKatTest("ML-KEM-1024"sv, MlKem1024Kat);
}
#endif

} // namespace WasiCrypto
} // namespace Host
} // namespace WasmEdge
