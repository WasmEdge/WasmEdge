# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

wasmedge_add_test(wasmedgeDriverTests
  SOURCES
  DriverToolTest.cpp
  LIBRARIES
  wasmedgeDriver
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

if(WASMEDGE_USE_LLVM)
  target_compile_definitions(wasmedgeDriverTests
    PRIVATE
    WASMEDGE_LLVM_VERSION_MAJOR=${LLVM_VERSION_MAJOR}
  )
endif()
