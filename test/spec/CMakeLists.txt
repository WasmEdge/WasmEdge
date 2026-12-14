# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

include(FetchContent)

wasmedge_setup_simdjson()

message(STATUS "Downloading the WASM spec test suite")
FetchContent_Declare(
  wasmedge_unit_test
  GIT_REPOSITORY https://github.com/WasmEdge/wasmedge-spectest
  GIT_TAG        ff63b5a3a419a505c38a0a88e538d2e4372f59f7  # wasm-core-20261202
)
FetchContent_MakeAvailable(wasmedge_unit_test)
message(STATUS "Downloading the WASM spec test suite -- done")

function(wasmedge_copy_spec_testsuite proposal)
  message(STATUS "Copying test suite to ${CMAKE_CURRENT_BINARY_DIR}/testSuites/${proposal}")
  file(COPY
    ${wasmedge_unit_test_SOURCE_DIR}/${proposal}
    DESTINATION
    ${CMAKE_CURRENT_BINARY_DIR}/testSuites
  )
  message(STATUS "Copying test suite to ${CMAKE_CURRENT_BINARY_DIR}/testSuites/${proposal} -- done")
endfunction()

set(WASMEDGE_SPECTEST_FOLDERS
  "wasm-1.0"
  "wasm-2.0"
  "wasm-3.0"
  "wasm-3.0-bulk-memory"
  "wasm-3.0-exceptions"
  "wasm-3.0-gc"
  "wasm-3.0-memory64"
  "wasm-3.0-multi-memory"
  "wasm-3.0-relaxed-simd"
  "wasm-3.0-simd"
  "threads"
  "wide-arithmetic"
  "component-model-async"
  "component-model-binary"
  "component-model-linking"
  "component-model-resources"
  "component-model-validation"
  "component-model-values"
)

foreach(PROPOSAL ${WASMEDGE_SPECTEST_FOLDERS})
  wasmedge_copy_spec_testsuite(${PROPOSAL})
endforeach()

set(WASMEDGE_TESTSPEC_SOURCES
  spectest.cpp
  json_parser.cpp
)
if(WASMEDGE_BUILD_WAT)
  list(APPEND WASMEDGE_TESTSPEC_SOURCES wast_parser.cpp)
endif()

wasmedge_add_library(wasmedgeTestSpec
  ${WASMEDGE_TESTSPEC_SOURCES}
)

target_link_libraries(wasmedgeTestSpec
  PRIVATE
  simdjson::simdjson
  wasmedgeLoader
  PUBLIC
  std::filesystem
  wasmedgeCommon
  ${GTEST_BOTH_LIBRARIES}
)

# The WAST runner and the tests of the WAT loader need wasmedgeWat. A test
# that links wasmedgeTestSpec gets the WASMEDGE_BUILD_WAT macro with it.
if(WASMEDGE_BUILD_WAT)
  target_link_libraries(wasmedgeTestSpec
    PUBLIC
    wasmedgeWat
  )
endif()

wasmedge_add_library(wasmedgeTestSpecVM
  vmcontext.cpp
)

target_link_libraries(wasmedgeTestSpecVM
  PUBLIC
  wasmedgeTestSpec
  wasmedgeVM
)

set(WASMEDGE_SPEC_INTERPRETER_SOURCES
  SpecInterpreterTest.cpp
)
if(WASMEDGE_BUILD_WAT)
  list(APPEND WASMEDGE_SPEC_INTERPRETER_SOURCES SpecWastTest.cpp)
endif()

wasmedge_add_executable(wasmedgeSpecInterpreterTests
  ${WASMEDGE_SPEC_INTERPRETER_SOURCES}
)

add_test(wasmedgeSpecInterpreterTests wasmedgeSpecInterpreterTests)

target_link_libraries(wasmedgeSpecInterpreterTests
  PRIVATE
  wasmedgeTestSpecVM
  wasmedgeVM
)

if(WASMEDGE_USE_LLVM)
  wasmedge_add_executable(wasmedgeSpecAOTTests
    SpecAOTTest.cpp
  )

  add_test(wasmedgeSpecAOTTests wasmedgeSpecAOTTests)

  target_link_libraries(wasmedgeSpecAOTTests
    PRIVATE
    wasmedgeTestSpecVM
    wasmedgeVM
  )

  wasmedge_add_executable(wasmedgeSpecJITTests
    SpecJITTest.cpp
  )

  add_test(wasmedgeSpecJITTests wasmedgeSpecJITTests)

  target_link_libraries(wasmedgeSpecJITTests
    PRIVATE
    wasmedgeTestSpecVM
    wasmedgeVM
  )
endif()

if(WASMEDGE_BUILD_SHARED_LIB)
  wasmedge_add_library(wasmedgeTestSpecAPI
    apicontext.cpp
    hostfunc_c.c
  )

  if(WIN32)
    target_link_libraries(wasmedgeTestSpecAPI
      PUBLIC
      wasmedgeCAPI
    )

    target_compile_definitions(wasmedgeTestSpecAPI
      PUBLIC
      WASMEDGE_COMPILE_LIBRARY
    )
  else()
    target_link_libraries(wasmedgeTestSpecAPI
      PUBLIC
      wasmedge_shared
    )
  endif()

  target_link_libraries(wasmedgeTestSpecAPI
    PUBLIC
    wasmedgeTestSpec
  )

  wasmedge_add_executable(wasmedgeSpecAPIVMTests
    SpecAPIVMTest.cpp
  )

  add_test(wasmedgeSpecAPIVMTests wasmedgeSpecAPIVMTests)

  target_link_libraries(wasmedgeSpecAPIVMTests
    PRIVATE
    wasmedgeTestSpecAPI
  )

  wasmedge_add_executable(wasmedgeSpecAPIStepsTests
    SpecAPIStepsTest.cpp
  )

  add_test(wasmedgeSpecAPIStepsTests wasmedgeSpecAPIStepsTests)

  target_link_libraries(wasmedgeSpecAPIStepsTests
    PRIVATE
    wasmedgeTestSpecAPI
  )

  if(WASMEDGE_USE_LLVM)
    wasmedge_add_executable(wasmedgeSpecAPIAOTTests
      SpecAPIAOTTest.cpp
    )

    add_test(wasmedgeSpecAPIAOTTests wasmedgeSpecAPIAOTTests)

    target_link_libraries(wasmedgeSpecAPIAOTTests
      PRIVATE
      wasmedgeTestSpecAPI
    )

    set_tests_properties(wasmedgeSpecAOTTests wasmedgeSpecAPIAOTTests
      PROPERTIES
      RESOURCE_LOCK wasmedgeSpecTestSuites
    )
  endif()
endif()
