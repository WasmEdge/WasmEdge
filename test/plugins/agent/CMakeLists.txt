# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

find_package(OpenSSL 1.1.1 REQUIRED)

wasmedge_add_executable(wasmedgeAgentTests
  AgentAnthropicTest.cpp
  AgentChatTest.cpp
  AgentCommandTest.cpp
  AgentHttpTest.cpp
  AgentJsonTest.cpp
  AgentModelsTest.cpp
  AgentOpenAITest.cpp
  AgentOptionsTest.cpp
  AgentResponsesTest.cpp
  AgentSessionTest.cpp
  AgentWitTest.cpp
)

target_link_libraries(wasmedgeAgentTests
  PRIVATE
  wasmedgeAgent
  OpenSSL::SSL
  ${GTEST_BOTH_LIBRARIES}
)

# The tests meet TLS where the shared library has it.
target_sources(wasmedgeAgentTests
  PRIVATE
  $<TARGET_OBJECTS:wasmedgeHostModuleWasiTLS>
)

add_test(wasmedgeAgentTests wasmedgeAgentTests)
