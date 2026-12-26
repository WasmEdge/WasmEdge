# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

if(APPLE)
  set(WASMEDGE_WASI_SRCS clock-macos.cpp environ-macos.cpp inode-macos.cpp macos.mm)
elseif(WIN32)
  set(WASMEDGE_WASI_SRCS clock-win.cpp environ-win.cpp inode-win.cpp)
else()
  set(WASMEDGE_WASI_SRCS clock-linux.cpp environ-linux.cpp inode-linux.cpp)
endif()

wasmedge_add_library(wasmedgeHostModuleWasi
  environ.cpp
  vinode.cpp
  wasifunc.cpp
  wasimodule.cpp
  component/cli.cpp
  component/clocks.cpp
  component/connection.cpp
  component/filesystem.cpp
  component/hosts.cpp
  component/http.cpp
  component/node.cpp
  component/random.cpp
  component/sockets.cpp
  p3/p3_clocks.cpp
  p3/p3_random.cpp
  p3/p3_cli.cpp
  p3/p3_filesystem.cpp
  p3/p3_sockets.cpp
  p3/p3_http.cpp
  p2/p2_io.cpp
  p2/p2_clocks.cpp
  p2/p2_random.cpp
  p2/p2_cli.cpp
  p2/p2_filesystem.cpp
  p2/p2_sockets.cpp
  p2/p2_http.cpp
  ${WASMEDGE_WASI_SRCS}
)

target_include_directories(wasmedgeHostModuleWasi
  PUBLIC
  ${PROJECT_SOURCE_DIR}/thirdparty
)

target_link_libraries(wasmedgeHostModuleWasi
  PUBLIC
  Threads::Threads
  wasmedgeSystem
  wasmedgeExecutor
)

if(NOT APPLE AND NOT WIN32 AND NOT ANDROID)
  target_link_libraries(wasmedgeHostModuleWasi
    PUBLIC
    rt
  )
endif()

# TLS loads the OpenSSL of the system at run time, in the shared library only:
# this object is the loader, and a binary without it has no TLS.
if(WASMEDGE_BUILD_SHARED_LIB AND NOT WIN32)
  wasmedge_add_library(wasmedgeHostModuleWasiTLS OBJECT
    component/openssl.cpp
  )

  target_link_libraries(wasmedgeHostModuleWasiTLS
    PRIVATE
    wasmedgeCommon
  )
endif()

if(WIN32)
  target_link_libraries(wasmedgeHostModuleWasi
    PRIVATE
    ktmw32
    ntdll
    wsock32
    ws2_32
    pathcch
    shlwapi
  )
endif()
