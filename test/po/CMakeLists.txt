# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

wasmedge_add_test(wasmedgePOTests
  SOURCES
  HelpTest.cpp
  OptionTest.cpp
  SubcommandTest.cpp
  LIBRARIES
  wasmedgePO
)

target_include_directories(wasmedgePOTests
  PRIVATE
  ${PROJECT_SOURCE_DIR}/include
)
