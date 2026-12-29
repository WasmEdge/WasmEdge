# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

wasmedge_add_test(wasmedgeValidatorTests
  SOURCES
  ValidatorRegressionTest.cpp
  LIBRARIES
  wasmedgeVM
)
