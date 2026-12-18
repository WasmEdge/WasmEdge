# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

wasmedge_add_executable(wasmedgeAOTTests
  AOTBlake3Test.cpp
  AOTCacheTest.cpp
)

add_test(wasmedgeAOTTests wasmedgeAOTTests)

target_link_libraries(wasmedgeAOTTests
  PRIVATE
  ${GTEST_BOTH_LIBRARIES}
  wasmedgeAOT
)

file(COPY
  ${CMAKE_CURRENT_SOURCE_DIR}/mixcallTestData
  DESTINATION
  ${CMAKE_CURRENT_BINARY_DIR}
)

wasmedge_add_executable(wasmedgeLLVMTests
  DebugInfoAOTTest.cpp
  DebugInfoReaderTest.cpp
  DebugInfoRunTest.cpp
  DebugInfoTypesTest.cpp
  LazyJITTest.cpp
  LLVMInterruptTest.cpp
  LLVMRegressionTest.cpp
  MixCallTest.cpp
)

add_test(wasmedgeLLVMTests wasmedgeLLVMTests)

target_link_libraries(wasmedgeLLVMTests
  PRIVATE
  std::filesystem
  ${GTEST_BOTH_LIBRARIES}
  wasmedgeVM
)

target_include_directories(wasmedgeLLVMTests
  PRIVATE
  ${PROJECT_SOURCE_DIR}/lib/llvm
)

target_compile_definitions(wasmedgeLLVMTests
  PRIVATE
  WASMEDGE_DEBUGINFO_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/debuginfo"
)

find_package(LLVM REQUIRED HINTS "${LLVM_CMAKE_PATH}" "${LLVM_DIR}")
set(WASMEDGE_DEBUGINFO_TEST_OPTIONS)
if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
  # LLVM DWARF headers convert a ptrdiff_t to std::optional<uint32_t>.
  list(APPEND WASMEDGE_DEBUGINFO_TEST_OPTIONS /wd4244)
endif()
if(NOT LLVM_ENABLE_RTTI AND NOT MSVC)
  list(APPEND WASMEDGE_DEBUGINFO_TEST_OPTIONS -fno-rtti)
endif()
if(WASMEDGE_DEBUGINFO_TEST_OPTIONS)
  set_source_files_properties(
    DebugInfoReaderTest.cpp
    DebugInfoTypesTest.cpp
    DebugInfoAOTTest.cpp
    DebugInfoRunTest.cpp
    PROPERTIES COMPILE_OPTIONS "${WASMEDGE_DEBUGINFO_TEST_OPTIONS}")
endif()
target_include_directories(wasmedgeLLVMTests
  SYSTEM
  PRIVATE
  ${LLVM_INCLUDE_DIRS}
)

find_package(Python3 3.7 COMPONENTS Interpreter)
if(Python3_FOUND AND CMAKE_SYSTEM_NAME MATCHES "^(Linux|Darwin|Windows)$"
   AND TARGET wasmedge AND TARGET wasmedgec)
  set(WASMEDGE_DEBUGGERS lldb)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    list(PREPEND WASMEDGE_DEBUGGERS gdb)
  endif()
  function(wasmedge_add_debugger_test DEBUGGER MODE OPT)
    string(TOUPPER "${DEBUGGER}_${MODE}" SUFFIX)
    if(NOT OPT STREQUAL "default")
      string(TOUPPER "${SUFFIX}_O${OPT}" SUFFIX)
    endif()
    set(TEST_NAME wasmedgeDebugInfo${SUFFIX})
    add_test(NAME ${TEST_NAME}
      COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/debuginfo/run_debugger_test.py
        --debugger ${DEBUGGER} --mode ${MODE} --opt ${OPT}
        --wasmedge $<TARGET_FILE:wasmedge>
        --wasmedgec $<TARGET_FILE:wasmedgec>
        --fixtures ${CMAKE_CURRENT_SOURCE_DIR}/debuginfo
        --helpers ${PROJECT_SOURCE_DIR}/utils/debug
    )
    set_tests_properties(${TEST_NAME} PROPERTIES SKIP_RETURN_CODE 77
      TIMEOUT 1800)
  endfunction()
  set(WASMEDGE_DEBUGGER_MODES aot jit lazyjit)
  if(CMAKE_SYSTEM_NAME STREQUAL "Windows" OR
     (CMAKE_SYSTEM_NAME STREQUAL "Darwin" AND LLVM_VERSION_MAJOR LESS 15))
    set(WASMEDGE_DEBUGGER_MODES aot)
  endif()
  foreach(DEBUGGER ${WASMEDGE_DEBUGGERS})
    foreach(MODE ${WASMEDGE_DEBUGGER_MODES})
      wasmedge_add_debugger_test(${DEBUGGER} ${MODE} default)
    endforeach()
    wasmedge_add_debugger_test(${DEBUGGER} aot g)
    if("jit" IN_LIST WASMEDGE_DEBUGGER_MODES)
      wasmedge_add_debugger_test(${DEBUGGER} jit 0)
    endif()
  endforeach()
endif()
