# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

wasmedge_add_test(wasmedgeVMTests
  SOURCES
  ThreadTest.cpp
  VMTest.cpp
  LIBRARIES
  std::filesystem
  wasmedgeVM
)

if(WASMEDGE_USE_LLVM)
  target_link_libraries(wasmedgeVMTests
    PRIVATE
    wasmedgeLLVM
  )
endif()
