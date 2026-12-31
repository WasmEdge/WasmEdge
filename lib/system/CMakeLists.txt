# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

wasmedge_add_library(wasmedgeSystem
  allocator.cpp
  coderange.cpp
  dispatch.cpp
  fault.cpp
  mmap.cpp
  path.cpp
  poll.cpp
  refheap.cpp
  sharedstate.cpp
  stacktrace.cpp
  thread.cpp
  typetable.cpp
  ${PROJECT_SOURCE_DIR}/lib/gc/gcallocator.cpp
  ${PROJECT_SOURCE_DIR}/lib/gc/controller.cpp
  ${PROJECT_SOURCE_DIR}/lib/gc/gcescape.cpp
  ${PROJECT_SOURCE_DIR}/lib/gc/gctable.cpp
  ${PROJECT_SOURCE_DIR}/lib/gc/moduleregistry.cpp
)

target_include_directories(wasmedgeSystem
  PUBLIC
  ${CMAKE_CURRENT_BINARY_DIR}
)

target_link_libraries(wasmedgeSystem
  PUBLIC
  Threads::Threads
  ${CMAKE_DL_LIBS}
  wasmedgeCommon
)

if(WASMEDGE_REFHEAP_FORCE_CHUNK_MODE)
  target_compile_definitions(wasmedgeSystem
    PRIVATE
    WASMEDGE_REFHEAP_FORCE_CHUNK_MODE
  )
endif()

if(WASMEDGE_GC_STAGE1_UNRELEASABLE)
  target_compile_definitions(wasmedgeSystem
    PRIVATE
    WASMEDGE_GC_STAGE1_UNRELEASABLE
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
