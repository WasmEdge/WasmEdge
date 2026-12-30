# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

wasmedge_add_test(wasmedgeZlibTests
  SOURCES
  WasmEdgeZlibTest.cpp
)

add_dependencies(wasmedgeZlibTests
  wasmedgePluginWasmEdgeZlib
)

target_include_directories(wasmedgeZlibTests
  PUBLIC
  $<TARGET_PROPERTY:wasmedgePlugin,INCLUDE_DIRECTORIES>
  $<TARGET_PROPERTY:wasmedgePluginWasmEdgeZlib,INCLUDE_DIRECTORIES>
)
# Link to the WasmEdge library
wasmedge_link_plugin(wasmedgeZlibTests)
