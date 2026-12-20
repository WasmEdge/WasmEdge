# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

wasmedge_add_library(wasmedgeSystem
  allocator.cpp
  fault.cpp
  mmap.cpp
  path.cpp
  poll.cpp
  refheap.cpp
  stacktrace.cpp
  typetable.cpp
  wake.cpp
)

target_include_directories(wasmedgeSystem
  PUBLIC
  ${CMAKE_CURRENT_BINARY_DIR}
)

target_link_libraries(wasmedgeSystem
  PUBLIC
  wasmedgeCommon
)

if(WASMEDGE_REFHEAP_FORCE_CHUNK_MODE)
  target_compile_definitions(wasmedgeSystem
    PRIVATE
    WASMEDGE_REFHEAP_FORCE_CHUNK_MODE
  )
endif()

if(WIN32)
  target_link_libraries(wasmedgeSystem
    PRIVATE
    dbghelp
    ws2_32
  )
else()
  target_link_libraries(wasmedgeSystem
    PRIVATE
    dl
  )
endif()
