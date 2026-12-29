# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

wasmedge_add_test(wasmedgeRuntimeTests
  SOURCES
  MemInstanceTest.cpp
  ModuleInstanceTest.cpp
  ReferenceTest.cpp
  RefHeapTest.cpp
  RefLifetimeTest.cpp
  TableInstanceTest.cpp
  TypeTableTest.cpp
  LIBRARIES
  wasmedgeVM
  Threads::Threads
)
