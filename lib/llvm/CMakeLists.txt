# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

find_package(LLVM REQUIRED HINTS "${LLVM_CMAKE_PATH}" "${LLVM_DIR}")
list(APPEND CMAKE_MODULE_PATH "${LLVM_CMAKE_DIR}")
include(LLVMConfig)
include(AddLLVM)

if(WASMEDGE_USE_LLD)
  find_package(LLD HINTS "${LLD_CMAKE_PATH}" "${LLD_DIR}" "${LLVM_LIBRARY_DIR}/cmake/lld")
  if(LLD_FOUND)
    if(DEFINED LLD_VERSION AND
        NOT LLD_VERSION_MAJOR EQUAL LLVM_VERSION_MAJOR)
      message(FATAL_ERROR
        "WASMEDGE_USE_LLD found LLD ${LLD_VERSION} for LLVM "
        "${LLVM_PACKAGE_VERSION}. Set LLD_DIR to the LLD package of the same "
        "LLVM release, or configure with -DWASMEDGE_USE_LLD=OFF to use the "
        "native linker.")
    endif()
    list(APPEND CMAKE_MODULE_PATH "${LLD_CMAKE_DIR}")
  elseif(NOT WASMEDGE_LINK_LLVM_STATIC)
    find_path(WASMEDGE_LLD_INCLUDE_DIR lld/Common/Driver.h HINTS "${LLVM_INCLUDE_DIR}")
    if(NOT WASMEDGE_LLD_INCLUDE_DIR)
      message(FATAL_ERROR
        "WASMEDGE_USE_LLD needs the LLD headers. Set LLD_DIR to the directory "
        "that holds LLDConfig.cmake, or configure with -DWASMEDGE_USE_LLD=OFF "
        "to use the native linker.")
    endif()
    set(LLD_INCLUDE_DIRS "${WASMEDGE_LLD_INCLUDE_DIR}")
  endif()
endif()

set(LLVM_INCLUDE_DIR "${LLVM_INCLUDE_DIR}" PARENT_SCOPE)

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
  runtime_libcalls.cpp
)

set(WASMEDGE_LLVM_LINKER_SOURCES
  linker/byte_io.cpp
  linker/elf_writer.cpp
  linker/compact_unwind.cpp
  linker/eh_frame.cpp
  linker/layout.cpp
  linker/link_graph.cpp
  linker/macho_writer.cpp
  linker/native_linker.cpp
  linker/pe_writer.cpp
  linker/object_reader.cpp
  linker/object_reader_coff.cpp
  linker/object_reader_elf.cpp
  linker/object_reader_macho.cpp
  linker/output_file.cpp
  linker/relocation.cpp
  linker/relocation_aarch64.cpp
  linker/relocation_arm.cpp
  linker/relocation_riscv.cpp
  linker/relocation_s390x.cpp
  linker/relocation_x86_64.cpp
  linker/thunks.cpp
  linker/universal_wasm_writer.cpp
  linker/writer.cpp
)

list(APPEND WASMEDGE_LLVM_SOURCES ${WASMEDGE_LLVM_LINKER_SOURCES})
if(WASMEDGE_USE_LLD)
  list(APPEND WASMEDGE_LLVM_SOURCES lld.cpp)
else()
  set(LLVM_OPTIONAL_SOURCES lld.cpp)
endif()

if(MSVC)
  set_source_files_properties(${WASMEDGE_LLVM_LINKER_SOURCES}
    PROPERTIES COMPILE_OPTIONS /EHsc)
else()
  # The package of LLVM adds -fno-exceptions. LTO can keep the templates of this
  # library for the whole program, and then no caller can catch std::bad_alloc.
  set_source_files_properties(${WASMEDGE_LLVM_SOURCES}
    PROPERTIES COMPILE_OPTIONS -fexceptions)
endif()

if(WASMEDGE_LINK_LLVM_STATIC)
  wasmedge_add_library(wasmedgeLLVM
    ${WASMEDGE_LLVM_SOURCES}
  )

  if(NOT LLVM_ENABLE_RTTI)
    if(MSVC)
      target_compile_options(wasmedgeLLVM PRIVATE /GR-)
    else()
      target_compile_options(wasmedgeLLVM PRIVATE -fno-rtti)
    endif()
  endif()

  target_link_libraries(wasmedgeLLVM
    PUBLIC
    wasmedgeCommon
    wasmedgeLoaderFileMgr
    wasmedgeSystem
    std::filesystem
    ${WASMEDGE_LLVM_LINK_STATIC_COMPONENTS}
    ${WASMEDGE_LLVM_LINK_SHARED_COMPONENTS}
  )
else()
  if(WIN32)
    set(EXTRA_COMPONENTS DebugInfoPDB LibDriver WindowsManifest)
  endif()

  if(WASMEDGE_USE_LLD)
    if(APPLE)
      list(APPEND LLD_LIBS lldMachO)
    elseif(WIN32)
      list(APPEND LLD_LIBS lldCOFF)
    else()
      list(APPEND LLD_LIBS lldELF)
    endif()
    list(APPEND LLD_LIBS lldCommon)
    if(LLVM_VERSION_MAJOR LESS_EQUAL 13)
      list(APPEND LLD_LIBS lldDriver)
    endif()
    if(NOT LLD_FOUND)
      set(WASMEDGE_LLD_LIBRARIES)
      foreach(WASMEDGE_LLD_NAME IN LISTS LLD_LIBS)
        find_library(WASMEDGE_LLD_${WASMEDGE_LLD_NAME}_LIBRARY ${WASMEDGE_LLD_NAME}
          HINTS "${LLVM_LIBRARY_DIR}")
        if(NOT WASMEDGE_LLD_${WASMEDGE_LLD_NAME}_LIBRARY)
          message(FATAL_ERROR
            "WASMEDGE_USE_LLD needs the ${WASMEDGE_LLD_NAME} library. Set LLD_DIR "
            "to the directory that holds LLDConfig.cmake, or configure with "
            "-DWASMEDGE_USE_LLD=OFF to use the native linker.")
        endif()
        list(APPEND WASMEDGE_LLD_LIBRARIES "${WASMEDGE_LLD_${WASMEDGE_LLD_NAME}_LIBRARY}")
      endforeach()
      set(LLD_LIBS ${WASMEDGE_LLD_LIBRARIES})
    endif()
    list(APPEND EXTRA_COMPONENTS linker lto option)
  endif()

  if(LLVM_VERSION_MAJOR GREATER_EQUAL 18)
    list(APPEND EXTRA_COMPONENTS orcdebugging)
  endif()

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
    binaryformat
    core
    debuginfodwarf
    native
    nativecodegen
    object
    passes
    support
    orcjit
    transformutils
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

if(WASMEDGE_USE_LLD)
  target_compile_definitions(wasmedgeLLVM PUBLIC WASMEDGE_USE_LLD)
endif()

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

if(WASMEDGE_USE_LLD)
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
endif()
