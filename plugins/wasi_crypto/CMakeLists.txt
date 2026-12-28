# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

set(OPENSSL_USE_STATIC_LIBS OFF)
if(UNIX)
  list(REMOVE_ITEM CMAKE_FIND_LIBRARY_SUFFIXES "${CMAKE_STATIC_LIBRARY_SUFFIX}")
endif()
find_package(OpenSSL 3.5 MODULE REQUIRED COMPONENTS Crypto)
if(NOT OPENSSL_VERSION VERSION_LESS 3.6)
  message(FATAL_ERROR
    "wasi_crypto requires OpenSSL 3.5, but found ${OPENSSL_VERSION} in ${OPENSSL_INCLUDE_DIR}. "
    "Set OPENSSL_ROOT_DIR to an OpenSSL 3.5 installation.")
endif()

if(WIN32)
  function(wasmedge_check_crypto_import config)
    include(CheckCSourceCompiles)
    set(CMAKE_TRY_COMPILE_CONFIGURATION "${config}")
    set(CMAKE_TRY_COMPILE_TARGET_TYPE EXECUTABLE)
    set(CMAKE_REQUIRED_LIBRARIES OpenSSL::Crypto)
    unset(WASMEDGE_HAS_CRYPTO_IMPORT CACHE)
    check_c_source_compiles("
      __declspec(dllimport) unsigned long OpenSSL_version_num(void);
      int main(void) { return OpenSSL_version_num() == 0; }
    " WASMEDGE_HAS_CRYPTO_IMPORT)
    if(NOT WASMEDGE_HAS_CRYPTO_IMPORT)
      message(FATAL_ERROR "wasi_crypto requires the OpenSSL DLL import library (${config})")
    endif()
  endfunction()
  if(CMAKE_CONFIGURATION_TYPES)
    foreach(config IN LISTS CMAKE_CONFIGURATION_TYPES)
      wasmedge_check_crypto_import("${config}")
    endforeach()
  else()
    wasmedge_check_crypto_import("${CMAKE_BUILD_TYPE}")
  endif()
else()
  get_target_property(crypto_type OpenSSL::Crypto TYPE)
  get_target_property(crypto_library OpenSSL::Crypto IMPORTED_LOCATION)
  if(crypto_type STREQUAL "STATIC_LIBRARY" OR crypto_library MATCHES "[.]a$")
    message(FATAL_ERROR
      "wasi_crypto requires shared libcrypto, but OpenSSL::Crypto selects ${crypto_library}. "
      "Clear the cached OPENSSL_CRYPTO_LIBRARY or point it to the shared library.")
  endif()
endif()

wasmedge_add_library(wasmedgePluginWasiCrypto
  SHARED
  ctx.cpp
  asymmetric_common/ctx.cpp
  asymmetric_common/func.cpp
  asymmetric_common/keypair.cpp
  asymmetric_common/module.cpp
  asymmetric_common/publickey.cpp
  asymmetric_common/secretkey.cpp
  common/array_output.cpp
  common/ctx.cpp
  common/func.cpp
  common/module.cpp
  common/options.cpp
  kx/ctx.cpp
  kx/dh/ecdsa.cpp
  kx/dh/x25519.cpp
  kx/kem/mlkem.cpp
  kx/func.cpp
  kx/kx.cpp
  kx/module.cpp
  kx/options.cpp
  signatures/ctx.cpp
  signatures/ecdsa.cpp
  signatures/eddsa.cpp
  signatures/func.cpp
  signatures/module.cpp
  signatures/options.cpp
  signatures/rsa.cpp
  signatures/signatures.cpp
  signatures/signstate.cpp
  signatures/verificationstate.cpp
  symmetric/aeads.cpp
  symmetric/ctx.cpp
  symmetric/func.cpp
  symmetric/hash.cpp
  symmetric/kdf.cpp
  symmetric/key.cpp
  symmetric/mac.cpp
  symmetric/module.cpp
  symmetric/options.cpp
  symmetric/state.cpp
  symmetric/tag.cpp
  utils/evp_wrapper.cpp
  utils/hostfunction.cpp
)

target_compile_options(wasmedgePluginWasiCrypto
  PUBLIC
  -DWASMEDGE_PLUGIN
  -DOPENSSL_API_COMPAT=0x10100000L
)

target_include_directories(wasmedgePluginWasiCrypto
  PUBLIC
  $<TARGET_PROPERTY:wasmedgePlugin,INCLUDE_DIRECTORIES>
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${PROJECT_SOURCE_DIR}/thirdparty
)

target_include_directories(wasmedgePluginWasiCrypto SYSTEM BEFORE PUBLIC
  "${OPENSSL_INCLUDE_DIR}"
)

target_link_libraries(wasmedgePluginWasiCrypto
  PUBLIC
  OpenSSL::Crypto
)
if(WASMEDGE_LINK_PLUGINS_STATIC)
  target_link_libraries(wasmedgePluginWasiCrypto
    PRIVATE
    wasmedgeCAPI
  )
else()
  target_link_libraries(wasmedgePluginWasiCrypto
    PRIVATE
    wasmedge_shared
  )
endif()

install(
  TARGETS wasmedgePluginWasiCrypto
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/wasmedge
  COMPONENT WasmEdge
)
