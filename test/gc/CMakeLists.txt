# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

wasmedge_add_executable(wasmedgeGCTests
  GCAllocatorTest.cpp
  GCCapabilityTest.cpp
  GCConcurrencyTest.cpp
  GCControllerTest.cpp
  GCHostRootsTest.cpp
  GCMain.cpp
  GCModuleNodeTest.cpp
  GCShadowTest.cpp
  GCTeardownTest.cpp
)

add_test(wasmedgeGCTests wasmedgeGCTests)

target_link_libraries(wasmedgeGCTests
  PRIVATE
  ${GTEST_BOTH_LIBRARIES}
  wasmedgeVM
)

if(TARGET wasmedgeCAPI)
  target_compile_definitions(wasmedgeGCTests
    PRIVATE
    GC_TEST_CAPI
  )
  target_link_libraries(wasmedgeGCTests
    PRIVATE
    wasmedgeCAPI
  )
  add_subdirectory(bench)
endif()
