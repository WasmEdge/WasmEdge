# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

wasmedge_add_library(wasmedgePluginWasmEdgeTensorflow
  SHARED
  tensorflow_env.cpp
  tensorflow_func.cpp
  tensorflow_module.cpp
)

target_compile_options(wasmedgePluginWasmEdgeTensorflow
  PUBLIC
  -DWASMEDGE_PLUGIN
)

target_include_directories(wasmedgePluginWasmEdgeTensorflow
  PUBLIC
  $<TARGET_PROPERTY:wasmedgePlugin,INCLUDE_DIRECTORIES>
  ${CMAKE_CURRENT_SOURCE_DIR}
)

wasmedge_link_plugin(wasmedgePluginWasmEdgeTensorflow)

include(TensorflowDeps)
wasmedge_setup_tf_target(wasmedgePluginWasmEdgeTensorflow)

install(
  TARGETS wasmedgePluginWasmEdgeTensorflow
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/wasmedge
  COMPONENT WasmEdge
)
