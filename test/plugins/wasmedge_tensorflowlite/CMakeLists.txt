# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

wasmedge_add_test(wasmedgeTensorflowLiteTests
  SOURCES
  WasmEdgeTensorflowLiteTest.cpp
)

add_dependencies(wasmedgeTensorflowLiteTests
  wasmedgePluginWasmEdgeTensorflowLite
)

include(TensorflowDeps)
wasmedge_setup_tflite_target(wasmedgeTensorflowLiteTests)

target_include_directories(wasmedgeTensorflowLiteTests
  PUBLIC
  $<TARGET_PROPERTY:wasmedgePlugin,INCLUDE_DIRECTORIES>
  $<TARGET_PROPERTY:wasmedgePluginWasmEdgeTensorflowLite,INCLUDE_DIRECTORIES>
)
# Link to the WasmEdge library
wasmedge_link_plugin(wasmedgeTensorflowLiteTests)
