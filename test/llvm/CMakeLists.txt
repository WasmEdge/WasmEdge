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
  AOTVersionTest.cpp
  CodeGenTest.cpp
  DebugInfoReaderTest.cpp
  DebugInfoRunTest.cpp
  DebugInfoTypesTest.cpp
  FaultTest.cpp
  LazyJITTest.cpp
  LinkerGraphTest.cpp
  LinkerObjectReaderTest.cpp
  LinkerRelocationTest.cpp
  LinkerTest.cpp
  LinkerUnwindTest.cpp
  LLVMInterruptTest.cpp
  LLVMReferenceTest.cpp
  LLVMRegressionTest.cpp
  LegacyArtifactTest.cpp
  MixCallTest.cpp
  NativeWriterELFTest.cpp
  NativeWriterMachOTest.cpp
  NativeWriterPETest.cpp
  NativeWriterTest.cpp
  NativeWriterUniversalWasmTest.cpp
  RuntimeLibcallsTest.cpp
  sigactionwrap.cpp
)

if(WASMEDGE_USE_LLD)
  # The native linker does not write debug info.
  target_sources(wasmedgeLLVMTests PRIVATE DebugInfoAOTTest.cpp)
endif()

add_test(wasmedgeLLVMTests wasmedgeLLVMTests)

add_test(NAME wasmedgeLLVMStaticZstdTarget
  COMMAND ${CMAKE_COMMAND}
    -DWASMEDGE_SOURCE_DIR=${PROJECT_SOURCE_DIR}
    -P ${CMAKE_CURRENT_SOURCE_DIR}/StaticZstdTargetTest.cmake)

target_link_libraries(wasmedgeLLVMTests
  PRIVATE
  std::filesystem
  ${GTEST_BOTH_LIBRARIES}
  wasmedgeVM
)

if(NOT WASMEDGE_LINK_LLVM_STATIC)
  find_package(LLVM REQUIRED HINTS "${LLVM_DIR}")

  if(LLVM_LINK_LLVM_DYLIB AND TARGET LLVM)
    set(WASMEDGE_LLVM_TEST_TARGET_LIBS LLVM)
  else()
    set(WASMEDGE_LLVM_TEST_TARGET_COMPONENTS)
    foreach(LLVM_TARGET IN LISTS LLVM_TARGETS_TO_BUILD)
      if(LLVM${LLVM_TARGET}CodeGen IN_LIST LLVM_AVAILABLE_LIBS)
        list(APPEND WASMEDGE_LLVM_TEST_TARGET_COMPONENTS
          ${LLVM_TARGET}CodeGen)
      elseif(LLVM${LLVM_TARGET} IN_LIST LLVM_AVAILABLE_LIBS)
        list(APPEND WASMEDGE_LLVM_TEST_TARGET_COMPONENTS ${LLVM_TARGET})
      endif()
      foreach(LLVM_TARGET_COMPONENT IN ITEMS AsmParser Desc Info Utils)
        if(LLVM${LLVM_TARGET}${LLVM_TARGET_COMPONENT} IN_LIST LLVM_AVAILABLE_LIBS)
          list(APPEND WASMEDGE_LLVM_TEST_TARGET_COMPONENTS
            ${LLVM_TARGET}${LLVM_TARGET_COMPONENT})
        endif()
      endforeach()
    endforeach()
    if(NOT LLVMMCJIT IN_LIST LLVM_AVAILABLE_LIBS)
      message(FATAL_ERROR "wasmedgeLLVMTests needs the LLVM MCJIT component")
    endif()
    list(APPEND WASMEDGE_LLVM_TEST_TARGET_COMPONENTS MCJIT)
    llvm_map_components_to_libnames(WASMEDGE_LLVM_TEST_TARGET_LIBS
      ${WASMEDGE_LLVM_TEST_TARGET_COMPONENTS})
  endif()
  target_link_libraries(wasmedgeLLVMTests PRIVATE
    ${WASMEDGE_LLVM_TEST_TARGET_LIBS}
  )
  if(NOT LLVM_ENABLE_RTTI)
    if(MSVC)
      target_compile_options(wasmedgeLLVMTests PRIVATE /GR-)
    else()
      target_compile_options(wasmedgeLLVMTests PRIVATE -fno-rtti)
    endif()
  endif()
endif()

if(WASMEDGE_LINK_LLVM_STATIC)
  set(WASMEDGE_LLVM_MCJIT_LIBRARY
    "${LLVM_LIBRARY_DIR}/${CMAKE_STATIC_LIBRARY_PREFIX}LLVMMCJIT${CMAKE_STATIC_LIBRARY_SUFFIX}")
  if(NOT EXISTS "${WASMEDGE_LLVM_MCJIT_LIBRARY}")
    message(FATAL_ERROR "wasmedgeLLVMTests needs ${WASMEDGE_LLVM_MCJIT_LIBRARY}")
  endif()
  target_link_libraries(wasmedgeLLVMTests PRIVATE
    ${WASMEDGE_LLVM_MCJIT_LIBRARY})
endif()

target_include_directories(wasmedgeLLVMTests
  PRIVATE
  ${PROJECT_SOURCE_DIR}/lib/llvm
)

target_include_directories(wasmedgeLLVMTests
  SYSTEM
  PRIVATE
  $<TARGET_PROPERTY:wasmedgeLLVM,INCLUDE_DIRECTORIES>
)

if(MSVC)
  target_compile_options(wasmedgeLLVMTests PRIVATE /wd4244 /wd4267)
endif()

target_compile_definitions(wasmedgeLLVMTests
  PRIVATE
  WASMEDGE_DEBUGINFO_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/debuginfo"
)

find_package(LLVM REQUIRED HINTS "${LLVM_CMAKE_PATH}" "${LLVM_DIR}")
if(NOT LLVM_ENABLE_RTTI AND NOT MSVC)
  set_source_files_properties(
    DebugInfoReaderTest.cpp
    DebugInfoTypesTest.cpp
    DebugInfoAOTTest.cpp
    DebugInfoRunTest.cpp
    PROPERTIES COMPILE_OPTIONS -fno-rtti)
endif()

find_package(Python3 3.7 COMPONENTS Interpreter)
if(Python3_FOUND)
  add_test(NAME wasmedgeDebugInfoProbeTests
    COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/debuginfo/probe_test.py)
endif()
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
  foreach(DEBUGGER ${WASMEDGE_DEBUGGERS})
    if(WASMEDGE_USE_LLD)
      wasmedge_add_debugger_test(${DEBUGGER} aot default)
      wasmedge_add_debugger_test(${DEBUGGER} aot g)
    endif()
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Windows" AND
       NOT (CMAKE_SYSTEM_NAME STREQUAL "Darwin" AND LLVM_VERSION_MAJOR LESS 15))
      wasmedge_add_debugger_test(${DEBUGGER} jit default)
      wasmedge_add_debugger_test(${DEBUGGER} lazyjit default)
      wasmedge_add_debugger_test(${DEBUGGER} jit 0)
    endif()
  endforeach()
endif()

get_directory_property(WASMEDGE_TEST_LLVM_VERSION
  DIRECTORY ${PROJECT_SOURCE_DIR}/lib/llvm
  DEFINITION LLVM_VERSION_MAJOR
)
target_compile_definitions(wasmedgeLLVMTests
  PRIVATE
  WASMEDGE_TEST_LLVM_VERSION=${WASMEDGE_TEST_LLVM_VERSION}
  WASMEDGE_TEST_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures"
)

if(NOT WIN32)
  target_link_libraries(wasmedgeLLVMTests
    PRIVATE
    ${CMAKE_DL_LIBS}
  )
endif()

if(CMAKE_SYSTEM_NAME MATCHES "Linux")
  # A library with its own static copy of the runtime. It exports no symbol of
  # the runtime, so those bind to this copy.
  wasmedge_add_library(wasmedgeLLVMFaultCopy
    SHARED
    faultcopy.cpp
  )
  target_link_libraries(wasmedgeLLVMFaultCopy
    PRIVATE
    wasmedgeExecutor
    wasmedgeValidator
  )
  set_target_properties(wasmedgeLLVMFaultCopy PROPERTIES
    LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/faultcopy.lds"
  )
  target_link_options(wasmedgeLLVMFaultCopy
    PRIVATE
    "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/faultcopy.lds"
  )
  add_dependencies(wasmedgeLLVMTests wasmedgeLLVMFaultCopy)
  target_compile_definitions(wasmedgeLLVMTests
    PRIVATE
    WASMEDGE_TEST_FAULT_COPY="$<TARGET_FILE:wasmedgeLLVMFaultCopy>"
  )
endif()
