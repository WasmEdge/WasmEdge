# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

wasmedge_add_library(wasmedgeWast
  parser.cpp
)

target_link_libraries(wasmedgeWast
  PUBLIC
  wasmedgeWat
  std::filesystem
)
