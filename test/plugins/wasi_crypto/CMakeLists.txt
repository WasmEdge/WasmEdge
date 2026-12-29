# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

wasmedge_add_test(wasmedgeWasiCryptoTests
  SOURCES
  WasiCryptoAeadsTest.cpp
  WasiCryptoAsymmetricTest.cpp
  WasiCryptoCommonTest.cpp
  WasiCryptoHashTest.cpp
  WasiCryptoKdfTest.cpp
  WasiCryptoKxTest.cpp
  WasiCryptoMacTest.cpp
  WasiCryptoSignaturesTest.cpp
  helper.cpp
  LIBRARIES
  wasmedgePluginWasiCrypto
)

add_dependencies(wasmedgeWasiCryptoTests wasmedgePluginWasiCrypto)

target_compile_options(wasmedgeWasiCryptoTests PUBLIC -DOPENSSL_API_COMPAT=0x10100000L)

target_include_directories(
  wasmedgeWasiCryptoTests PUBLIC
  $<TARGET_PROPERTY:wasmedgePlugin,INCLUDE_DIRECTORIES>
  $<TARGET_PROPERTY:wasmedgePluginWasiCrypto,INCLUDE_DIRECTORIES>
)

# Link to the WasmEdge library
wasmedge_link_plugin(wasmedgeWasiCryptoTests)
