# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

include_guard()

include(FetchContent)

# Function for preparing the MLX library.
function(wasmedge_setup_mlx_target target)
  wasmedge_setup_simdjson()
  if(NOT TARGET mlx)
    find_package(MLX 0.32.5 CONFIG QUIET)
    if(MLX_FOUND)
      message(STATUS "Found MLX: ${MLX_INCLUDE_DIRS}")
    else()
      message(STATUS "Downloading MLX source")
      FetchContent_Declare(
        mlx
        GIT_REPOSITORY https://github.com/ml-explore/mlx.git
        GIT_TAG        cfc675e9e59cb6ee29a647cf8fe87ef844eff879  # v0.32.5
        GIT_SHALLOW    FALSE
      )
      set(MLX_BUILD_GGUF ON)
      set(MLX_BUILD_TESTS OFF)
      set(MLX_BUILD_EXAMPLES OFF)
      set(BUILD_SHARED_LIBS OFF)
      FetchContent_GetProperties(fmt)
      if(NOT fmt_POPULATED AND fmt_DIR)
        set(USE_SYSTEM_FMT ON)
      endif()
      FetchContent_MakeAvailable(mlx)
      message(STATUS "Downloading MLX source -- done")
    endif()
  endif()

  if(NOT TARGET tokenizers_cpp)
    # setup tokenizers
    message(STATUS "Downloading tokenizers source")
    FetchContent_Declare(
      tokenizers
      GIT_REPOSITORY https://github.com/mlc-ai/tokenizers-cpp.git
      GIT_TAG c586c52f93f7b060753bd2388eb96a105cb7374d
      GIT_SHALLOW FALSE
    )
    FetchContent_MakeAvailable(tokenizers)
    message(STATUS "Downloading tokenizers source -- done")
    set_property(TARGET tokenizers_cpp PROPERTY POSITION_INDEPENDENT_CODE ON)
  endif()

  find_package(ZLIB REQUIRED)

  find_program(FFMPEG_EXECUTABLE ffmpeg)

  target_include_directories(${target}
    SYSTEM PRIVATE
    ${CMAKE_SOURCE_DIR}/plugins/wasi_nn/MLX
    $<TARGET_PROPERTY:simdjson::simdjson,INTERFACE_INCLUDE_DIRECTORIES>
    $<TARGET_PROPERTY:mlx,INTERFACE_INCLUDE_DIRECTORIES>
    $<TARGET_PROPERTY:tokenizers_cpp,INTERFACE_INCLUDE_DIRECTORIES>
  )
  target_compile_features(${target} PRIVATE cxx_std_20)

  # Only the plugin library needs to fully link the dependency.
  if(WASMEDGE_WASINNDEPS_${target}_PLUGINLIB)
    target_compile_options(${target} PRIVATE -Wno-unused-parameter)
    target_link_libraries(${target}
      PRIVATE
      tokenizers_cpp
      mlx
      simdjson::simdjson
      ZLIB::ZLIB
    )
  endif()
endfunction()
