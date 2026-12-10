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
  encodeTool.cpp
  objdumpTool.cpp
  stripTool.cpp
  wastTool.cpp
  wast2jsonTool.cpp
  wast2watTool.cpp
  instantiateTool.cpp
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

if(WASMEDGE_BUILD_WAT)
  target_link_libraries(wasmedgeDriver
    PRIVATE
    wasmedgeWast
  )
endif()

if(WASMEDGE_USE_LLVM)
  target_compile_definitions(wasmedgeDriver
    PRIVATE
    -DWASMEDGE_USE_LLVM
  )
endif()
