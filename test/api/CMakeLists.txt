# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

file(COPY
  ${CMAKE_CURRENT_SOURCE_DIR}/apiTestData
  DESTINATION
  ${CMAKE_CURRENT_BINARY_DIR}
)

wasmedge_add_test(wasmedgeAPITests
  SOURCES
  APIExecutorRegressionTest.cpp
  APIInterruptTest.cpp
  APIUnitTest.cpp
  LIBRARIES
  std::filesystem
  wasmedge_shared
)

if(WASMEDGE_BUILD_PLUGINS)
  target_compile_definitions(wasmedgeAPITests
    PRIVATE
    WASMEDGE_BUILD_PLUGINS
  )
endif()

target_include_directories(wasmedgeAPITests
  PRIVATE
  ${PROJECT_SOURCE_DIR}/include
)

wasmedge_add_test(wasmedgeAPIWasmCTests
  SOURCES
  APIWasmCExampleTest.cpp
  APIWasmCRegressionTest.cpp
  APIWasmCUnitTest.cpp
  LIBRARIES
  wasmedge_shared
)

target_include_directories(wasmedgeAPIWasmCTests
  PUBLIC
  ${PROJECT_SOURCE_DIR}/thirdparty/wasm
  PRIVATE
  ${PROJECT_SOURCE_DIR}/include
)

if(WASMEDGE_USE_LLVM)
  wasmedge_add_test(wasmedgeAPIAOTTests
    SOURCES
    APIAOTNestedVMTest.cpp
    LIBRARIES
    wasmedge_shared
  )
endif()
