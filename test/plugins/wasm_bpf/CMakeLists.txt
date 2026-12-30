# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

wasmedge_add_test(wasmedgeWasmBpfTests
  SOURCES
  WasmBpfSimpleMapTest.cpp
  WasmBpfSimpleRingbufTest.cpp
  WasmBpfTest.cpp
  LIBRARIES
  wasmedgePluginWasmBpf
  wasmedgeExecutor
)

add_subdirectory(assets)

add_dependencies(wasmedgeWasmBpfTests
  wasmedgePluginWasmBpf
  wasmBpfTestsAssets
)

target_include_directories(wasmedgeWasmBpfTests
  PUBLIC
  $<TARGET_PROPERTY:wasmedgePlugin,INCLUDE_DIRECTORIES>
  $<TARGET_PROPERTY:wasmedgePluginWasmBpf,INCLUDE_DIRECTORIES>
)
# Link to the WasmEdge library
wasmedge_link_plugin(wasmedgeWasmBpfTests)
