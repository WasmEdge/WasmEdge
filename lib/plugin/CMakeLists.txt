# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

add_subdirectory(wasi_logging)

if(WASMEDGE_BUILD_AGENT)
  add_subdirectory(agent)
endif()

wasmedge_add_library(wasmedgePlugin
  plugin.cpp
)

target_include_directories(wasmedgePlugin
  PRIVATE
  ${PROJECT_BINARY_DIR}/include/api
)

target_link_libraries(wasmedgePlugin
  PUBLIC
  # BUILTIN-PLUGIN: Temporarily add the wasi-logging plugin here until the new
  # plugin architecture is ready in 0.15.0.
  wasmedgePluginWasiLogging
  wasmedgeCommon
  wasmedgeLoaderFileMgr
  wasmedgePO
)
