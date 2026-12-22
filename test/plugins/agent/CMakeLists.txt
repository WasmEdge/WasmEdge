# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

find_package(OpenSSL 1.1.1 REQUIRED)

wasmedge_add_executable(wasmedgeAgentTests
  AgentAnthropicTest.cpp
  AgentChatTest.cpp
  AgentCommandTest.cpp
  AgentHostTest.cpp
  AgentHttpTest.cpp
  AgentJsonTest.cpp
  AgentModelsTest.cpp
  AgentOpenAITest.cpp
  AgentOptionsTest.cpp
  AgentPrinterTest.cpp
  AgentResponsesTest.cpp
  AgentRunTest.cpp
  AgentSessionTest.cpp
  AgentToolsTest.cpp
  AgentWitJsonTest.cpp
  AgentWitTest.cpp
  fixtures.cpp
)

target_link_libraries(wasmedgeAgentTests
  PRIVATE
  wasmedgeAgent
  wasmedgeLoader
  wasmedgeWat
  OpenSSL::SSL
  ${GTEST_BOTH_LIBRARIES}
)

# The tests meet TLS where the shared library has it.
target_sources(wasmedgeAgentTests
  PRIVATE
  $<TARGET_OBJECTS:wasmedgeHostModuleWasiTLS>
)

add_test(wasmedgeAgentTests wasmedgeAgentTests)
