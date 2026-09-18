// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "common/defines.h"
#if WASMEDGE_OS_WINDOWS
#error
#endif

#include <cstddef>

namespace WasmEdge {
namespace Host {
namespace WasiComponent {

// The part of OpenSSL the sessions use, as the library declares it since
// 1.1.1. Its types are opaque.
struct BIO_;
struct BIO_METHOD_;
struct SSL_;
struct SSL_CTX_;
struct SSL_METHOD_;
struct X509_STORE_CTX_;
struct X509_VERIFY_PARAM_;

static inline constexpr const int BIO_C_SET_BUF_MEM_EOF_RETURN_ = 130;
static inline constexpr const int ERR_LIB_SSL_ = 20;
static inline constexpr const int SSL_AD_REASON_OFFSET_ = 1000;
static inline constexpr const int SSL_CTRL_MODE_ = 33;
static inline constexpr const int SSL_CTRL_SET_MIN_PROTO_VERSION_ = 123;
static inline constexpr const int SSL_CTRL_SET_TLSEXT_HOSTNAME_ = 55;
static inline constexpr const int SSL_ERROR_SYSCALL_ = 5;
static inline constexpr const int SSL_ERROR_WANT_READ_ = 2;
static inline constexpr const int SSL_ERROR_WANT_WRITE_ = 3;
static inline constexpr const int SSL_ERROR_ZERO_RETURN_ = 6;
static inline constexpr const long SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER_ = 2;
static inline constexpr const long SSL_MODE_ENABLE_PARTIAL_WRITE_ = 1;
static inline constexpr const int SSL_VERIFY_PEER_ = 1;
static inline constexpr const long TLS1_2_VERSION_ = 0x0303;
static inline constexpr const long TLSEXT_NAMETYPE_host_name_ = 0;
static inline constexpr const long X509_V_OK_ = 0;

/// The functions of the library, under the names they have there.
struct OpenSSL {
  long (*BIO_ctrl)(BIO_ *, int, long, void *) = nullptr;
  int (*BIO_free)(BIO_ *) = nullptr;
  BIO_ *(*BIO_new)(const BIO_METHOD_ *) = nullptr;
  int (*BIO_read)(BIO_ *, void *, int) = nullptr;
  const BIO_METHOD_ *(*BIO_s_mem)() = nullptr;
  int (*BIO_write)(BIO_ *, const void *, int) = nullptr;
  void (*ERR_clear_error)() = nullptr;
  unsigned long (*ERR_peek_error)() = nullptr;
  unsigned long (*OpenSSL_version_num)() = nullptr;
  long (*SSL_CTX_ctrl)(SSL_CTX_ *, int, long, void *) = nullptr;
  void (*SSL_CTX_free)(SSL_CTX_ *) = nullptr;
  SSL_CTX_ *(*SSL_CTX_new)(const SSL_METHOD_ *) = nullptr;
  int (*SSL_CTX_set_default_verify_paths)(SSL_CTX_ *) = nullptr;
  void (*SSL_CTX_set_verify)(SSL_CTX_ *, int,
                             int (*)(int, X509_STORE_CTX_ *)) = nullptr;
  long (*SSL_ctrl)(SSL_ *, int, long, void *) = nullptr;
  int (*SSL_do_handshake)(SSL_ *) = nullptr;
  void (*SSL_free)(SSL_ *) = nullptr;
  X509_VERIFY_PARAM_ *(*SSL_get0_param)(SSL_ *) = nullptr;
  int (*SSL_get_error)(const SSL_ *, int) = nullptr;
  long (*SSL_get_verify_result)(const SSL_ *) = nullptr;
  SSL_ *(*SSL_new)(SSL_CTX_ *) = nullptr;
  int (*SSL_read_ex)(SSL_ *, void *, size_t, size_t *) = nullptr;
  int (*SSL_set1_host)(SSL_ *, const char *) = nullptr;
  void (*SSL_set_bio)(SSL_ *, BIO_ *, BIO_ *) = nullptr;
  void (*SSL_set_connect_state)(SSL_ *) = nullptr;
  int (*SSL_write_ex)(SSL_ *, const void *, size_t, size_t *) = nullptr;
  const SSL_METHOD_ *(*TLS_client_method)() = nullptr;
  int (*X509_VERIFY_PARAM_set1_ip_asc)(X509_VERIFY_PARAM_ *,
                                       const char *) = nullptr;
  /// Whether an error code has the layout that OpenSSL 3 replaced.
  bool HasOldErrors = false;
};

/// The OpenSSL of the system, loaded at its first use; null when it has none,
/// and in a binary without the loader.
const OpenSSL *getOpenSSL() noexcept;

} // namespace WasiComponent
} // namespace Host
} // namespace WasmEdge
