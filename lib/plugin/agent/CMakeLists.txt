# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

wasmedge_setup_simdjson()

wasmedge_add_library(wasmedgeAgent
  command.cpp
  core/http.cpp
  core/json.cpp
  core/jsonread.cpp
  core/models.cpp
  core/net.cpp
  core/session.cpp
  options/options.cpp
)

target_include_directories(wasmedgeAgent
  PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(wasmedgeAgent
  PUBLIC
  wasmedgeCommon
  wasmedgePO
  wasmedgeHostModuleWasi
  simdjson::simdjson
)
