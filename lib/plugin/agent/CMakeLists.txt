# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

wasmedge_setup_simdjson()
find_package(OpenSSL 1.1.1 REQUIRED)

wasmedge_add_library(wasmedgeAgent
  command.cpp
  core/anthropic.cpp
  core/chat.cpp
  core/freeform.cpp
  core/http.cpp
  core/json.cpp
  core/jsonread.cpp
  core/models.cpp
  core/net.cpp
  core/openai.cpp
  core/openaishared.cpp
  core/provider.cpp
  core/responses.cpp
  core/session.cpp
  core/text.cpp
  driver/engine.cpp
  driver/gueststreams.cpp
  driver/printer.cpp
  driver/runner.cpp
  driver/stopsignals.cpp
  host/framewait.cpp
  host/host.cpp
  host/instances.cpp
  options/options.cpp
  serve/httprequest.cpp
  serve/httpserver.cpp
  serve/response.cpp
  serve/runrequest.cpp
  serve/service.cpp
  tools/catalog.cpp
  tools/docs.cpp
  tools/registry.cpp
  tools/store.cpp
  wit/shape.cpp
  wit/types.cpp
  wit/witjson.cpp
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
  wasmedgeVM
  simdjson::simdjson
)

target_link_libraries(wasmedgeAgent
  PRIVATE
  OpenSSL::Crypto
)
