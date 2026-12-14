# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

include_guard(GLOBAL)

function(wasmedge_devcontainer_file path sha256 out_var)
  set(ref e11cae9491b893303e4b95ac4d99b14fb933e501)
  set(cache "${CMAKE_BINARY_DIR}/_deps/devcontainer/${ref}")
  if(WASMEDGE_DEVCONTAINER_CACHE)
    get_filename_component(cache "${WASMEDGE_DEVCONTAINER_CACHE}" ABSOLUTE
                           BASE_DIR "${CMAKE_BINARY_DIR}")
  endif()
  set(dest "${cache}/${path}")
  if(EXISTS "${dest}")
    file(SHA256 "${dest}" actual)
    if(NOT actual STREQUAL sha256)
      message(FATAL_ERROR "SHA256 mismatch for cached devcontainer file: ${dest}")
    endif()
  elseif(FETCHCONTENT_FULLY_DISCONNECTED)
    message(FATAL_ERROR "Missing offline devcontainer file: ${dest}")
  else()
    file(DOWNLOAD
      "https://raw.githubusercontent.com/WasmEdge/devcontainer/${ref}/scripts/${path}"
      "${dest}.tmp" TLS_VERIFY ON EXPECTED_HASH "SHA256=${sha256}"
    )
    file(RENAME "${dest}.tmp" "${dest}")
  endif()
  set(${out_var} "${dest}" PARENT_SCOPE)
endfunction()
