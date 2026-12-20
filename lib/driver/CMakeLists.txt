# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

set(SOURCES
  compilerTool.cpp
  runtimeTool.cpp
  fuzzTool.cpp
  fuzzPO.cpp
  fuzzWAT.cpp
  uniTool.cpp
  validateTool.cpp
  parseTool.cpp
  instantiateTool.cpp
  serveTool.cpp
  agentTool.cpp
  toolConfig.cpp
)

if(WASMEDGE_BUILD_WASI_NN_RPC)
  list(APPEND SOURCES wasiNNRPCServerTool.cpp)
endif()

wasmedge_add_library(wasmedgeDriver
  ${SOURCES}
)

if(WASMEDGE_BUILD_WASI_NN_RPC)
  target_link_libraries(wasmedgeDriver
    PRIVATE
    wasiNNRPC
  )
endif()

target_link_libraries(wasmedgeDriver
  PUBLIC
  wasmedgeVM
)

if(WASMEDGE_USE_LLVM)
  target_compile_definitions(wasmedgeDriver
    PRIVATE
    -DWASMEDGE_USE_LLVM
  )
endif()

if(WASMEDGE_BUILD_AGENT)
  target_link_libraries(wasmedgeDriver
    PRIVATE
    wasmedgeAgent
  )
  target_compile_definitions(wasmedgeDriver
    PUBLIC
    WASMEDGE_BUILD_AGENT
  )
endif()
