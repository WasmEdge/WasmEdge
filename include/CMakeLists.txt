# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

string(REGEX MATCH "^([0-9]+)[.]([0-9]+)[.]([0-9]+)*"
    WASMEDGE_VERSION_STRING
    "${CPACK_PACKAGE_VERSION}"
)
string(REPLACE "." ";" WASMEDGE_VERSION_LIST ${WASMEDGE_VERSION_STRING})
list(GET WASMEDGE_VERSION_LIST 0 WASMEDGE_VERSION_MAJOR)
list(GET WASMEDGE_VERSION_LIST 1 WASMEDGE_VERSION_MINOR)
list(GET WASMEDGE_VERSION_LIST 2 WASMEDGE_VERSION_PATCH)
set(WASMEDGE_API_VERSION "7")

# Check the MMAP and PWD exists.
include(CheckCXXSymbolExists)
check_cxx_symbol_exists(mmap sys/mman.h HAVE_MMAP)
if(NOT WIN32 AND NOT HAVE_MMAP)
  message(FATAL_ERROR "The reference heap needs mmap or the Windows virtual memory API.")
endif()
include(CheckIncludeFileCXX)
CHECK_INCLUDE_FILE_CXX(pwd.h HAVE_PWD_H)

set(WASMEDGE_CAPI_HEADERS
  ${CMAKE_CURRENT_BINARY_DIR}/api/wasmedge/version.h
)
foreach(HEADER
    int128.h
    wasmedge.h
    wasmedge_ast.h
    wasmedge_basic.h
    wasmedge_compiler.h
    wasmedge_configure.h
    wasmedge_context.h
    wasmedge_deprecated.h
    wasmedge_execution.h
    wasmedge_experimental.h
    wasmedge_instance.h
    wasmedge_plugin.h
    wasmedge_tools.h
    wasmedge_value.h
    wasmedge_vm.h)
  configure_file(api/wasmedge/${HEADER} api/wasmedge/${HEADER} COPYONLY)
  list(APPEND WASMEDGE_CAPI_HEADERS
    ${CMAKE_CURRENT_SOURCE_DIR}/api/wasmedge/${HEADER}
  )
endforeach()
foreach(HEADER enum.inc enum_configure.h enum_errcode.h enum_types.h)
  configure_file(common/${HEADER} api/wasmedge/${HEADER} COPYONLY)
  list(APPEND WASMEDGE_CAPI_HEADERS
    ${CMAKE_CURRENT_BINARY_DIR}/api/wasmedge/${HEADER}
  )
endforeach()
set(WASMEDGE_CAPI_HEADERS ${WASMEDGE_CAPI_HEADERS} PARENT_SCOPE)
configure_file(api/wasmedge/version.h.in api/wasmedge/version.h)
# The plug-in install directory, relative to the directory of the WasmEdge
# library. The library is installed in the binary directory on Windows.
if(WIN32)
  set(WASMEDGE_LIB_INSTALL_DIR ${CMAKE_INSTALL_FULL_BINDIR})
else()
  set(WASMEDGE_LIB_INSTALL_DIR ${CMAKE_INSTALL_FULL_LIBDIR})
endif()
file(RELATIVE_PATH WASMEDGE_PLUGIN_INSTALL_DIR ${WASMEDGE_LIB_INSTALL_DIR}
  ${CMAKE_INSTALL_FULL_LIBDIR}/wasmedge
)
configure_file(common/config.h.in common/config.h)
configure_file(common/version.h.in common/version.h)
unset(WASMEDGE_VERSION_STRING)
unset(WASMEDGE_VERSION_LIST)
unset(WASMEDGE_VERSION_MAJOR)
unset(WASMEDGE_VERSION_MINOR)
unset(WASMEDGE_VERSION_PATCH)
unset(WASMEDGE_API_VERSION)
