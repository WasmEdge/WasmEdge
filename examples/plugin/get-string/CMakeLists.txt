# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

add_library(GetString
  SHARED
  getstring.cpp
)

target_compile_options(GetString
  PUBLIC
  -DWASMEDGE_PLUGIN
)

target_include_directories(GetString
  PUBLIC
  $<TARGET_PROPERTY:wasmedgePlugin,INCLUDE_DIRECTORIES>
)

wasmedge_link_plugin(GetString)
