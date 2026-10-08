# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

find_package(LLVM REQUIRED HINTS "${LLVM_CMAKE_PATH}" "${LLVM_DIR}")
list(APPEND CMAKE_MODULE_PATH "${LLVM_CMAKE_DIR}")
include(LLVMConfig)
include(AddLLVM)

find_package(LLD HINTS "${LLD_CMAKE_PATH}" "${LLD_DIR}" "${LLVM_LIBRARY_DIR}/cmake/lld")
if(LLD_FOUND)
  list(APPEND CMAKE_MODULE_PATH "${LLD_CMAKE_DIR}")
endif()

set(LLVM_INCLUDE_DIR "${LLVM_INCLUDE_DIR}" PARENT_SCOPE)
set(LLD_INCLUDE_DIRS "${LLD_INCLUDE_DIRS}" PARENT_SCOPE)

set(WASMEDGE_LLVM_SOURCES
  compiler.cpp
  compiler/context.cpp
  compiler/function_compiler.cpp
  compiler/memoryInstr.cpp
  compiler/numericInstr.cpp
  compiler/refInstr.cpp
  compiler/threadInstr.cpp
  compiler/vectorInstr.cpp
  codegen.cpp
  data.cpp
  debuginfo/dwarf_die.cpp
  debuginfo/dwarf_reader.cpp
  debuginfo/function_debug_info.cpp
  debuginfo/module_debug_info.cpp
  debuginfo/type_translator.cpp
  jit.cpp
  jit_debug.cpp
  lazyjit.cpp
  llvm.cpp
)

if(WASMEDGE_LINK_LLVM_STATIC)
  wasmedge_add_library(wasmedgeLLVM
    ${WASMEDGE_LLVM_SOURCES}
  )

  target_link_libraries(wasmedgeLLVM
    PUBLIC
    wasmedgeCommon
    wasmedgeLoaderFileMgr
    wasmedgeSystem
    std::filesystem
    ${WASMEDGE_LLVM_LINK_STATIC_COMPONENTS}
    ${WASMEDGE_LLVM_LINK_SHARED_COMPONENTS}
  )

  # An LLVM without RTTI has no type information for base classes.
  if(NOT LLVM_ENABLE_RTTI AND NOT MSVC)
    target_compile_options(wasmedgeLLVM
      PRIVATE
      -fno-rtti
    )
  endif()
else()
  if(APPLE)
    list(APPEND LLD_LIBS lldMachO)
  elseif(WIN32)
    list(APPEND LLD_LIBS lldCOFF)
    set(EXTRA_COMPONENTS DebugInfoPDB LibDriver WindowsManifest)
  else()
    list(APPEND LLD_LIBS lldELF)
  endif()

  list(APPEND LLD_LIBS lldCommon)
  if(LLVM_VERSION_MAJOR LESS_EQUAL 13)
    list(APPEND LLD_LIBS lldDriver)
  endif()

  wasmedge_llvm_components(WASMEDGE_LLVM_COMPONENTS)

  # Command line warning D9025 : overriding '/EHs' with '/EHs-'
  # prevent LLVM from adding /EHs-c-.
  if(WIN32)
    set(LLVM_REQUIRES_EH ON)
  endif()

  llvm_add_library(wasmedgeLLVM
    ${WASMEDGE_LLVM_SOURCES}
    LINK_LIBS
    wasmedgeCommon
    wasmedgeLoaderFileMgr
    wasmedgeSystem
    ${LLD_LIBS}
    std::filesystem
    ${CMAKE_THREAD_LIBS_INIT}
    LINK_COMPONENTS
    ${WASMEDGE_LLVM_COMPONENTS}
    ${EXTRA_COMPONENTS}
  )
  if(LLVM_VERSION_MAJOR LESS 10)
    target_link_libraries(wasmedgeLLVM
      PRIVATE
      wasmedgeCommon
      wasmedgeLoaderFileMgr
      wasmedgeSystem
    )
  endif()
endif()

wasmedge_setup_target(wasmedgeLLVM)

if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
  # LLVM DWARF headers convert a ptrdiff_t to std::optional<uint32_t>.
  set(WASMEDGE_LLVM_DEBUGINFO_SOURCES ${WASMEDGE_LLVM_SOURCES})
  list(FILTER WASMEDGE_LLVM_DEBUGINFO_SOURCES INCLUDE REGEX "^debuginfo/")
  set_source_files_properties(${WASMEDGE_LLVM_DEBUGINFO_SOURCES}
    PROPERTIES COMPILE_OPTIONS /wd4244)
endif()

target_include_directories(wasmedgeLLVM
  PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}
)

target_include_directories(wasmedgeLLVM
  SYSTEM
  PRIVATE
  ${LLVM_INCLUDE_DIR}
  ${LLD_INCLUDE_DIRS}
)

target_include_directories(wasmedgeLLVM
  PUBLIC
  ${PROJECT_BINARY_DIR}/include
)

include(CheckCXXSourceCompiles)
set(CMAKE_REQUIRED_LINK_OPTIONS "-Wl,-lc,--exclude-libs=libc.a")
check_cxx_source_compiles("int main(){}" SUPPORT_EXCLUDE_LIBS)

if(SUPPORT_EXCLUDE_LIBS)
  file(GLOB LLD_ALL_LIBS ${LLVM_LIBRARY_DIR}/liblld*.a)
  list(TRANSFORM LLD_ALL_LIBS REPLACE "^.*/" "")
  string(JOIN : LLD_ALL_LIBS_COLON ${LLD_ALL_LIBS})
  if(NOT LLD_ALL_LIBS_COLON STREQUAL "")
    target_link_options(wasmedgeLLVM
      PUBLIC
      "SHELL:-Wl,--exclude-libs=${LLD_ALL_LIBS_COLON}"
    )
  endif()
endif()
