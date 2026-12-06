# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

include_guard()

include(FetchContent)

# Function for preparing the whisper dependency.
function(wasmedge_setup_whisper_target target)
  if(NOT TARGET whisper)
    # setup whisper
    FetchContent_Declare(
      whisper
      GIT_REPOSITORY https://github.com/ggml-org/whisper.cpp.git
      GIT_TAG        96ec4d9823e9d0211944172da35f9f29134af990  # v1.9.6
      GIT_SHALLOW    FALSE
    )
    set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
    set(BUILD_SHARED_LIBS OFF)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
    set(WHISPER_BUILD_IS_DEV OFF)
    set(GGML_OPENMP OFF)
    set(GGML_ACCELERATE OFF)
    set(GGML_BLAS OFF)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$"
       AND CMAKE_C_COMPILER_ID STREQUAL "GNU" AND NOT DEFINED GGML_NATIVE)
      set(GGML_NATIVE OFF)
    endif()
    if(APPLE AND CMAKE_SYSTEM_PROCESSOR STREQUAL "arm64" AND WASMEDGE_PLUGIN_WASI_NN_WHISPER_METAL)
      message(STATUS "WASI-NN Whisper backend: Enable GGML_METAL")
      set(GGML_METAL ON)
      set(GGML_METAL_EMBED_LIBRARY ON)
    else()
      message(STATUS "WASI-NN Whisper backend: Disable GGML_METAL")
      set(GGML_METAL OFF)
    endif()
    if(WASMEDGE_PLUGIN_WASI_NN_WHISPER_CUDA)
      message(STATUS "WASI-NN Whisper backend: Enable GGML_CUDA")
      set(GGML_CUDA ON)
    else()
      message(STATUS "WASI-NN Whisper backend: Disable GGML_CUDA")
      set(GGML_CUDA OFF)
    endif()
    FetchContent_MakeAvailable(whisper)
  endif()
  # Only the plugin library needs to fully link the dependency.
  if(WASMEDGE_WASINNDEPS_${target}_PLUGINLIB)
    FetchContent_Declare(
      dr_wav
      URL https://raw.githubusercontent.com/mackron/dr_libs/35b5c392cc15456736c440a68dbe073178bbffe0/dr_wav.h  # wav-0.14.6
      URL_HASH SHA256=fad60f1e360d6de726efc1b9a7985610c89c551719e3f110e8b992f0e1f308cd
      DOWNLOAD_NO_EXTRACT TRUE
    )
    FetchContent_MakeAvailable(dr_wav)
    target_include_directories(${target} SYSTEM PRIVATE ${dr_wav_SOURCE_DIR})
    wasmedge_setup_simdjson()
    target_link_libraries(${target}
      PRIVATE
      whisper
      simdjson::simdjson
    )
  endif()
endfunction()
