# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

wasmedge_add_test(wasmedgeTensorflowTests
  SOURCES
  WasmEdgeTensorflowTest.cpp
)

add_dependencies(wasmedgeTensorflowTests
  wasmedgePluginWasmEdgeTensorflow
)

include(TensorflowDeps)
wasmedge_setup_tf_target(wasmedgeTensorflowTests)

target_include_directories(wasmedgeTensorflowTests
  PUBLIC
  $<TARGET_PROPERTY:wasmedgePlugin,INCLUDE_DIRECTORIES>
  $<TARGET_PROPERTY:wasmedgePluginWasmEdgeTensorflow,INCLUDE_DIRECTORIES>
)
# Link to the WasmEdge library
wasmedge_link_plugin(wasmedgeTensorflowTests)
