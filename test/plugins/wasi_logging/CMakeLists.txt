# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

wasmedge_add_test(wasmedgeWasiLoggingTests
  SOURCES
  WasiLoggingTest.cpp
  LIBRARIES
  wasmedgeCAPI
)

add_dependencies(wasmedgeWasiLoggingTests
  wasmedgePluginWasiLogging
)

target_include_directories(wasmedgeWasiLoggingTests
  PUBLIC
  $<TARGET_PROPERTY:wasmedgePlugin,INCLUDE_DIRECTORIES>
  $<TARGET_PROPERTY:wasmedgePluginWasiLogging,INCLUDE_DIRECTORIES>
)
