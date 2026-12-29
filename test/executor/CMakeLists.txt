# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

wasmedge_add_test(wasmedgeExecutorTests
  SOURCES
  CoredumpTest.cpp
  ExecutorInterruptTest.cpp
  ExecutorRegressionTest.cpp
  PluginImportTest.cpp
  LIBRARIES
  std::filesystem
  wasmedgeVM
)
