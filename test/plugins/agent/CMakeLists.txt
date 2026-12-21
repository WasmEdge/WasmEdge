# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

wasmedge_add_executable(wasmedgeAgentTests
  AgentCommandTest.cpp
  AgentHttpTest.cpp
  AgentJsonTest.cpp
  AgentOptionsTest.cpp
  AgentSessionTest.cpp
)

target_link_libraries(wasmedgeAgentTests
  PRIVATE
  wasmedgeAgent
  ${GTEST_BOTH_LIBRARIES}
)

add_test(wasmedgeAgentTests wasmedgeAgentTests)
