# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

wasmedge_add_executable(wasmedgeCommonTests
  BitTest.cpp
  ByteswapTest.cpp
  CodeRangeTest.cpp
  DenseEnumMapTest.cpp
  ErrInfoTest.cpp
  ExpectedAssignmentTest.cpp
  ExpectedBasesTest.cpp
  ExpectedConstexprTest.cpp
  ExpectedConstructorsTest.cpp
  ExpectedEmplaceTest.cpp
  ExpectedExtensionsTest.cpp
  ExpectedIssuesTest.cpp
  ExpectedNoexceptTest.cpp
  ExpectedObserversTest.cpp
  ExpectedRelopsTest.cpp
  ExpectedSwapTest.cpp
  HashTest.cpp
  Int128Test.cpp
  RoundevenTest.cpp
  SimdTest.cpp
  SpanTest.cpp
  SpareEnumMapTest.cpp
  SpdlogTest.cpp
  StatisticsTest.cpp
  UTF8Test.cpp
)

add_test(wasmedgeCommonTests wasmedgeCommonTests)

target_link_libraries(wasmedgeCommonTests
  PRIVATE
  ${GTEST_BOTH_LIBRARIES}
  wasmedgeCommon
  wasmedgeSystem
)

# The SIMD environment tests need the strict floating-point option and skip
# without it. Clang warns that the option overrides fast math, as intended.
# -Xclang resets inherited denormal modes. Clang-cl applies /clang: last.
if(MSVC AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  set(WASMEDGE_SIMD_TEST_STRICT_FP
    -Wno-overriding-option /fp:strict /clang:-ffp-model=strict
    /clang:-fdenormal-fp-math=ieee
    -Xclang -fdenormal-fp-math=ieee -Xclang -fdenormal-fp-math-f32=ieee
  )
  set(WASMEDGE_SIMD_TEST_WERROR /WX
    -Wno-error=unused-command-line-argument -Wno-error=unknown-warning-option
  )
elseif(MSVC)
  set(WASMEDGE_SIMD_TEST_STRICT_FP /fp:strict)
  set(WASMEDGE_SIMD_TEST_WERROR /WX)
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  set(WASMEDGE_SIMD_TEST_STRICT_FP -fno-fast-math -frounding-math)
  set(WASMEDGE_SIMD_TEST_WERROR -Werror)
elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  set(WASMEDGE_SIMD_TEST_STRICT_FP
    -Wno-overriding-option -ffp-model=strict -fdenormal-fp-math=ieee
    -Xclang -fdenormal-fp-math=ieee -Xclang -fdenormal-fp-math-f32=ieee
  )
  set(WASMEDGE_SIMD_TEST_WERROR -Werror
    -Wno-error=unused-command-line-argument -Wno-error=unknown-warning-option
  )
endif()

# Probes the strict option after the flags of Config, as the test uses it, in
# Debug, the one configuration that the probe project surely has.
function(wasmedge_simd_test_probe Config Result)
  string(TOUPPER "${Config}" Suffix)
  set(Source "
    #if defined(__FAST_MATH__) || defined(_M_FP_FAST)
    #error the compiler assumes fast math
    #elif defined(__FINITE_MATH_ONLY__) && __FINITE_MATH_ONLY__
    #error the compiler assumes that NaNs and infinities do not occur
    #elif defined(__NO_SIGNED_ZEROS__) || defined(__NO_TRAPPING_MATH__)
    #error the compiler assumes that signed zeros or exceptions do not occur
    #endif
    int probe() { return 0; }"
  )
  set(Inputs
    "${Source}" "${CMAKE_CXX_COMPILER}" "${CMAKE_CXX_COMPILER_VERSION}"
    "${CMAKE_CXX_COMPILER_TARGET}" "${CMAKE_SYSROOT}" "${CMAKE_OSX_SYSROOT}"
    "${CMAKE_OSX_ARCHITECTURES}" "${CMAKE_CXX_FLAGS}"
    "${CMAKE_CXX_FLAGS_${Suffix}}" "${WASMEDGE_SIMD_TEST_STRICT_FP}"
    "${WASMEDGE_SIMD_TEST_WERROR}"
  )
  string(MD5 Key "${Inputs}")
  set(Var WASMEDGE_SIMD_TEST_HAS_STRICT_FP_${Key})
  list(JOIN WASMEDGE_SIMD_TEST_STRICT_FP " " Strict)
  list(JOIN WASMEDGE_SIMD_TEST_WERROR " " Werror)
  set(CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_${Suffix}} ${Strict} ${Werror}")
  set(CMAKE_TRY_COMPILE_CONFIGURATION Debug)
  set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
  cmake_push_check_state(RESET)
  check_cxx_source_compiles("${Source}" ${Var})
  cmake_pop_check_state()
  set(${Result} "${${Var}}" PARENT_SCOPE)
endfunction()

if(WASMEDGE_SIMD_TEST_STRICT_FP)
  include(CheckCXXSourceCompiles)
  include(CMakePushCheckState)
  if(CMAKE_CONFIGURATION_TYPES)
    set(WASMEDGE_SIMD_TEST_CONFIGS ${CMAKE_CONFIGURATION_TYPES})
  elseif(CMAKE_BUILD_TYPE)
    set(WASMEDGE_SIMD_TEST_CONFIGS ${CMAKE_BUILD_TYPE})
  else()
    set(WASMEDGE_SIMD_TEST_CONFIGS None)
  endif()
  set(WASMEDGE_SIMD_TEST_FAILED_CONFIGS "")
  foreach(Config IN LISTS WASMEDGE_SIMD_TEST_CONFIGS)
    wasmedge_simd_test_probe("${Config}" Passed)
    if(NOT Passed)
      list(APPEND WASMEDGE_SIMD_TEST_FAILED_CONFIGS "${Config}")
    endif()
  endforeach()
  # Xcode rejects source properties that differ by configuration.
  if(NOT WASMEDGE_SIMD_TEST_FAILED_CONFIGS)
    set_source_files_properties(SimdTest.cpp
      PROPERTIES
      COMPILE_OPTIONS "${WASMEDGE_SIMD_TEST_STRICT_FP}"
      COMPILE_DEFINITIONS WASMEDGE_SIMD_TEST_STRICT_FP
    )
  else()
    list(JOIN WASMEDGE_SIMD_TEST_STRICT_FP " " WASMEDGE_SIMD_TEST_OPTION)
    string(JOIN ", " WASMEDGE_SIMD_TEST_FAILED_LIST
      ${WASMEDGE_SIMD_TEST_FAILED_CONFIGS}
    )
    message(STATUS
      "SIMD test: the strict floating-point probe for "
      "${WASMEDGE_SIMD_TEST_OPTION} failed in the configuration "
      "${WASMEDGE_SIMD_TEST_FAILED_LIST}, so the test skips its floating-point "
      "environment checks."
    )
  endif()
endif()
