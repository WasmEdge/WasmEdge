# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

wasmedge_add_executable(wasmedgeHostWasiTests
  LinuxTest.cpp
  MacOSTest.cpp
  WasiNetworkPolicyTest.cpp
  WasiP2CliTest.cpp
  WasiP2FilesystemTest.cpp
  WasiP2HttpTest.cpp
  WasiP2IoTest.cpp
  WasiP2SocketsTest.cpp
  WasiP3CliTest.cpp
  WasiP3ClocksTest.cpp
  WasiP3FilesystemTest.cpp
  WasiP3HttpTest.cpp
  WasiP3RandomTest.cpp
  WasiP3SocketsTest.cpp
  WasiSocketTest.cpp
  WasiTest.cpp
)

add_test(wasmedgeHostWasiTests wasmedgeHostWasiTests)

target_link_libraries(wasmedgeHostWasiTests
  PRIVATE
  ${GTEST_BOTH_LIBRARIES}
  wasmedgeHostModuleWasi
  wasmedgeExecutor
  wasmedgeLoader
)

if(WIN32)
  target_link_libraries(wasmedgeHostWasiTests
    PRIVATE
    wsock32
    ws2_32
  )
endif()

# The tests meet TLS where the shared library has it.
if(TARGET wasmedgeHostModuleWasiTLS)
  target_sources(wasmedgeHostWasiTests
    PRIVATE
    $<TARGET_OBJECTS:wasmedgeHostModuleWasiTLS>
  )
endif()

# The TLS server of the tests needs OpenSSL at build time: where it is not
# found, the cases with that server are left out.
if(NOT WIN32)
  find_package(OpenSSL 1.1.1 QUIET)
  if(OPENSSL_FOUND)
    target_compile_definitions(wasmedgeHostWasiTests
      PRIVATE
      WASMEDGE_TEST_OPENSSL
    )
    target_link_libraries(wasmedgeHostWasiTests
      PRIVATE
      OpenSSL::SSL
    )
  endif()
endif()

if(WASMEDGE_BUILD_COVERAGE)
  add_test(
    NAME wasi-test
    COMMAND bash -c "[ -e \"$HOME/.cargo/env\" ] && . \"$HOME/.cargo/env\"; \"${PROJECT_SOURCE_DIR}\"/utils/wasi-test/run-wasi-test.sh \"${PROJECT_BINARY_DIR}/tools/wasmedge\""
  )
endif()
