# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

wasmedge_add_executable(wasmedgeRuntimeTests
  EscapeTest.cpp
  MemInstanceTest.cpp
  ModuleInstanceTest.cpp
  ReferenceTest.cpp
  RefHeapTest.cpp
  RefLifetimeTest.cpp
  StoreManagerTest.cpp
  TableInstanceTest.cpp
  TypeTableTest.cpp
)

add_test(wasmedgeRuntimeTests wasmedgeRuntimeTests)

target_link_libraries(wasmedgeRuntimeTests
  PRIVATE
  ${GTEST_BOTH_LIBRARIES}
  wasmedgeVM
  Threads::Threads
)
