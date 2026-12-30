# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

find_package(ZLIB REQUIRED)

set(ZLIB_COMPAT ON)

wasmedge_add_library(wasmedgePluginWasmEdgeZlib
  SHARED
  zlibenv.cpp
  zlibfunc.cpp
  zlibmodule.cpp
)

target_compile_options(wasmedgePluginWasmEdgeZlib
  PUBLIC
  -DWASMEDGE_PLUGIN
)

target_include_directories(wasmedgePluginWasmEdgeZlib
  PUBLIC
  $<TARGET_PROPERTY:wasmedgePlugin,INCLUDE_DIRECTORIES>
  ${CMAKE_CURRENT_SOURCE_DIR}
)

wasmedge_link_plugin(wasmedgePluginWasmEdgeZlib)
target_link_libraries(wasmedgePluginWasmEdgeZlib
  PRIVATE
  z
)

install(
  TARGETS wasmedgePluginWasmEdgeZlib
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/wasmedge
  COMPONENT WasmEdge
)
