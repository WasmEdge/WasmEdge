# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

wasmedge_setup_simdjson()

wasmedge_add_test(wasmedgeComponentTests
  SOURCES
  ComponentRegressionTest.cpp
  ComponentLoaderTest.cpp
  ComponentValidatorTest.cpp
  ComponentCanonInvokeTest.cpp
  ComponentHostFunctionTest.cpp
  LIBRARIES
  wasmedgeVM
)

target_include_directories(wasmedgeComponentTests
  PRIVATE
  ${PROJECT_SOURCE_DIR}/include
)
