# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

find_package(GTest QUIET)
if(GTest_FOUND)
  set(GTEST_BOTH_LIBRARIES "${GTEST_BOTH_LIBRARIES};Threads::Threads")
  wasmedge_mark_system_includes(GTest::gtest)
  wasmedge_mark_system_includes(GTest::gtest_main)
else()
  FetchContent_Declare(
    GTest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG 063de7e9578f82b369302001269680b4b1553359  # v1.18.0
    GIT_SHALLOW TRUE
  )
  set(BUILD_GMOCK OFF CACHE BOOL "Builds the googlemock subproject" FORCE)
  set(INSTALL_GTEST OFF CACHE BOOL "Enable installation of googletest. (Projects embedding googletest may want to turn this OFF.)" FORCE)
  # clang-cl maps -Wall to -Weverything, so googletest and the WasmEdge test
  # sources it is linked into surface warnings no other compiler enables. Every
  # other compiler builds them cleanly under WASMEDGE_CFLAGS, so this is scoped to
  # clang-cl only. These stay -Wno-error (visible but non-fatal) rather than fully
  # silenced, and the list is trimmed to the warnings that actually fire.
  if(WIN32 AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    add_compile_options(
      ${WASMEDGE_CFLAGS}
      -Wno-error=character-conversion
      -Wno-error=missing-variable-declarations
      -Wno-error=nrvo
      -Wno-error=suggest-override
      -Wno-error=unused-member-function
    )
  endif()
  FetchContent_MakeAvailable(GTest)
  wasmedge_mark_system_includes(gtest)
  wasmedge_mark_system_includes(gtest_main)
  wasmedge_suppress_shadow_warnings(gtest gtest_main)
  set(GTEST_BOTH_LIBRARIES "gtest_main")
endif()

# Add a test executable that links GoogleTest and the libraries, and register
# it as a test.
function(wasmedge_add_test target)
  cmake_parse_arguments(ARG "" "WORKING_DIRECTORY" "SOURCES;LIBRARIES" ${ARGN})
  wasmedge_add_executable(${target} ${ARG_SOURCES})
  target_link_libraries(${target}
    PRIVATE
    ${GTEST_BOTH_LIBRARIES}
    ${ARG_LIBRARIES}
  )
  wasmedge_link_prelinked(${target} wasmedgeVM)
  if(ARG_WORKING_DIRECTORY)
    add_test(NAME ${target}
      COMMAND ${target}
      WORKING_DIRECTORY ${ARG_WORKING_DIRECTORY}
    )
  else()
    add_test(${target} ${target})
  endif()
endfunction()

set(WASMEDGE_UNIT_TEST_DIRS
  common
  component
  executor
  host/wasi
  loader
  po
  runtime
  validator
  vm
)
if(WASMEDGE_USE_LLVM)
  list(APPEND WASMEDGE_UNIT_TEST_DIRS llvm)
endif()
if(WASMEDGE_BUILD_WAT)
  list(APPEND WASMEDGE_UNIT_TEST_DIRS wat)
endif()
if(WASMEDGE_BUILD_SHARED_LIB)
  list(APPEND WASMEDGE_UNIT_TEST_DIRS api driver)
endif()
foreach(Dir ${WASMEDGE_UNIT_TEST_DIRS})
  add_subdirectory(${Dir})
  set_property(DIRECTORY ${Dir} PROPERTY LABELS unit)
endforeach()
add_subdirectory(spec)
set_property(DIRECTORY spec PROPERTY LABELS spec)
if(WASMEDGE_BUILD_PLUGINS)
  add_subdirectory(plugins)
endif()

if(WASMEDGE_BUILD_COVERAGE)
  include(ProcessorCount)
  ProcessorCount(PROCESSOR_COUNT)
  if(PROCESSOR_COUNT EQUAL 0)
    set(PROCESSOR_COUNT 1)
  endif()
  set(GCOVR_ADDITIONAL_ARGS
    --gcov-ignore-parse-errors negative_hits.warn_once_per_file
    --exclude-throw-branches
  )
  setup_target_for_coverage_gcovr_html(
    NAME coverage
    EXECUTABLE ctest -j ${PROCESSOR_COUNT} --output-on-failure
    DEPENDENCIES wasmedge
    BASE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
    EXCLUDE
    "${PROJECT_SOURCE_DIR}/thirdparty/*"
    "${PROJECT_SOURCE_DIR}/test/*"
    "${FETCHCONTENT_BASE_DIR}/*"
  )
  setup_target_for_coverage_gcovr_xml(
    NAME codecov
    EXECUTABLE ctest -j ${PROCESSOR_COUNT} --output-on-failure
    DEPENDENCIES wasmedge
    EXCLUDE
    "${PROJECT_SOURCE_DIR}/thirdparty/*"
    "${PROJECT_SOURCE_DIR}/test/*"
    "${FETCHCONTENT_BASE_DIR}/*"
  )
endif()
