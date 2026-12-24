# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

# The test plugin module in C API
enable_language(C)

wasmedge_add_library(wasmedgePluginTestModuleC
  SHARED
  testplugin.c
  )

set_target_properties(wasmedgePluginTestModuleC PROPERTIES
  C_STANDARD 11
)

# remove cxx_standard for msvc
set_property(TARGET wasmedgePluginTestModuleC PROPERTY
  CXX_STANDARD
)

target_compile_options(wasmedgePluginTestModuleC
  PUBLIC
  -DWASMEDGE_PLUGIN
)

# The test plugin module in C++ API
wasmedge_add_library(wasmedgePluginTestModuleCPP
  SHARED
  testplugin.cpp
)

target_compile_options(wasmedgePluginTestModuleCPP
  PUBLIC
  -DWASMEDGE_PLUGIN
)

target_include_directories(wasmedgePluginTestModuleCPP
  PUBLIC
  $<TARGET_PROPERTY:wasmedgePlugin,INCLUDE_DIRECTORIES>
  ${CMAKE_CURRENT_SOURCE_DIR}
)

# The test plugin component in C++ API. It links to the shared library alone,
# as a plug-in built outside of this tree does. A link to the target also brings
# the static libraries, and these hide a symbol that the shared library lacks.
wasmedge_add_library(wasmedgePluginTestComponentCPP
  SHARED
  testcomponent.cpp
)

target_compile_options(wasmedgePluginTestComponentCPP
  PUBLIC
  -DWASMEDGE_PLUGIN
)

target_compile_definitions(wasmedgePluginTestComponentCPP
  PRIVATE
  $<TARGET_PROPERTY:wasmedgePlugin,COMPILE_DEFINITIONS>
)

target_include_directories(wasmedgePluginTestComponentCPP
  PUBLIC
  $<TARGET_PROPERTY:wasmedgePlugin,INCLUDE_DIRECTORIES>
)

# Clang does not link the runtime of a sanitizer to a shared library.
if(CMAKE_SYSTEM_NAME MATCHES "Linux" AND
    NOT WASMEDGE_ENABLE_UB_SANITIZER AND
    NOT CMAKE_CXX_FLAGS MATCHES "-fsanitize")
  target_link_options(wasmedgePluginTestComponentCPP
    PRIVATE
    "-Wl,-z,defs"
  )
endif()

# A library that takes the include directories of another target, but does not
# link it, gets no system mark for the headers of the dependencies.
function(wasmedge_mark_plugin_dependencies target)
  foreach(dependency IN ITEMS spdlog::spdlog fmt::fmt)
    if(TARGET ${dependency})
      target_include_directories(${target}
        SYSTEM PRIVATE
        $<TARGET_PROPERTY:${dependency},INTERFACE_INCLUDE_DIRECTORIES>
      )
    endif()
  endforeach()
endfunction()

wasmedge_mark_plugin_dependencies(wasmedgePluginTestComponentCPP)

# A library with its own static copy of the runtime. It exports only what the
# tests call, so its other symbols bind to this copy.
function(wasmedge_add_runtime_copy target)
  wasmedge_add_library(${target}
    SHARED
    runtimecopy.cpp
  )
  target_link_libraries(${target}
    PRIVATE
    wasmedgeExecutor
    wasmedgeValidator
  )
  if(CMAKE_SYSTEM_NAME MATCHES "Linux|Android")
    set_target_properties(${target} PROPERTIES
      LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/runtimecopy.lds"
    )
    target_link_options(${target}
      PRIVATE
      "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/runtimecopy.lds"
    )
  elseif(CMAKE_SYSTEM_NAME MATCHES "Darwin")
    target_link_options(${target}
      PRIVATE
      "-Wl,-exported_symbol,_getRuntimeCopyOps"
      "-Wl,-exported_symbol,_wasmedge_refheap_attach"
    )
  endif()
endfunction()

wasmedge_add_runtime_copy(wasmedgePluginRuntimeCopy)

# The same library with its own static C++ runtime.
if(CMAKE_SYSTEM_NAME MATCHES "Linux")
  include(CheckCXXSourceCompiles)
  set(CMAKE_REQUIRED_LINK_OPTIONS -static-libstdc++)
  check_cxx_source_compiles("
    #include <string>
    #include <iostream>
    int main(int argc, char **argv) {
      std::cout << std::string(argv[argc - 1]);
      return 0;
    }" WASMEDGE_HAS_STATIC_LIBSTDCXX)
  unset(CMAKE_REQUIRED_LINK_OPTIONS)
endif()
if(WASMEDGE_HAS_STATIC_LIBSTDCXX)
  wasmedge_add_runtime_copy(wasmedgePluginRuntimeCopyStatic)
  target_link_options(wasmedgePluginRuntimeCopyStatic
    PRIVATE
    -static-libstdc++
  )
endif()

# The same library, built as a compiler without sized deallocation builds it.
include(CheckCXXCompilerFlag)
check_cxx_compiler_flag(-fno-sized-deallocation
  WASMEDGE_HAS_NO_SIZED_DEALLOCATION)
if(WASMEDGE_HAS_NO_SIZED_DEALLOCATION)
  wasmedge_add_runtime_copy(wasmedgePluginRuntimeCopyUnsized)
  target_compile_options(wasmedgePluginRuntimeCopyUnsized
    PRIVATE
    -fno-sized-deallocation
  )
endif()

# The plug-in of the loader tests. `LIBRARIES` are the libraries that it links
# before the shared library, and `HIDDEN` hides all other symbols of it.
function(wasmedge_add_loader_plugin target)
  cmake_parse_arguments(ARG "HIDDEN" "" "DEFINITIONS;LIBRARIES" ${ARGN})
  wasmedge_add_library(${target}
    SHARED
    loaderplugin.cpp
  )
  target_compile_definitions(${target}
    PRIVATE
    WASMEDGE_PLUGIN
    ${ARG_DEFINITIONS}
    $<TARGET_PROPERTY:wasmedgePlugin,COMPILE_DEFINITIONS>
  )
  target_include_directories(${target}
    PRIVATE
    $<TARGET_PROPERTY:wasmedgePlugin,INCLUDE_DIRECTORIES>
    ${PROJECT_BINARY_DIR}/include/api
  )
  wasmedge_mark_plugin_dependencies(${target})
  target_link_libraries(${target} PRIVATE ${ARG_LIBRARIES})
  if(WASMEDGE_LINK_PLUGINS_STATIC)
    target_link_libraries(${target} PRIVATE wasmedgeCAPI)
  else()
    target_link_libraries(${target}
      PRIVATE
      $<TARGET_LINKER_FILE:wasmedge_shared>
    )
    add_dependencies(${target} wasmedge_shared)
  endif()
  if(NOT ARG_HIDDEN)
    return()
  endif()
  if(CMAKE_SYSTEM_NAME MATCHES "Linux|Android")
    set_target_properties(${target} PROPERTIES
      LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/loaderplugin.lds"
    )
    # The tests keep copies of it in memory, so it has no debug information.
    target_link_options(${target}
      PRIVATE
      "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/loaderplugin.lds"
      "-Wl,-s"
    )
  elseif(CMAKE_SYSTEM_NAME MATCHES "Darwin")
    target_link_options(${target}
      PRIVATE
      "-Wl,-exported_symbol,_getLoaderPluginControl"
      "-Wl,-exported_symbol,_*GetDescriptor"
    )
    # Only a C++ plug-in has this hook, and the linker wants each symbol here.
    if(NOT "LOADER_PLUGIN_C" IN_LIST ARG_DEFINITIONS)
      target_link_options(${target}
        PRIVATE
        "-Wl,-exported_symbol,_wasmedge_plugin_refheap_attach"
      )
    endif()
  endif()
endfunction()

# A library that other test libraries depend on.
wasmedge_add_library(wasmedgePluginLoaderDecoy
  SHARED
  loaderdecoy.c
)
set_property(TARGET wasmedgePluginLoaderDecoy PROPERTY
  CXX_STANDARD
)

# It links the shared library, as an ordinary plug-in does.
wasmedge_add_loader_plugin(wasmedgePluginLoader)
wasmedge_add_loader_plugin(wasmedgePluginLoaderC
  HIDDEN
  DEFINITIONS LOADER_PLUGIN_C
)
# It has its own copy of the runtime. On other hosts than ELF ones, the decoy
# can take the place of the attach function of that copy.
set(WASMEDGE_LOADER_DECOY)
if(CMAKE_SYSTEM_NAME MATCHES "Linux|Android")
  set(WASMEDGE_LOADER_DECOY wasmedgePluginLoaderDecoy)
endif()
wasmedge_add_loader_plugin(wasmedgePluginLoaderCopy
  HIDDEN
  LIBRARIES ${WASMEDGE_LOADER_DECOY} wasmedgeSystem
)
wasmedge_add_loader_plugin(wasmedgePluginLoaderUsedCopy
  HIDDEN
  DEFINITIONS LOADER_PLUGIN_USES_RUNTIME
  LIBRARIES wasmedgeSystem
)
set(WASMEDGE_LOADER_PLUGINS
  wasmedgePluginLoader
  wasmedgePluginLoaderC
  wasmedgePluginLoaderCopy
  wasmedgePluginLoaderUsedCopy
)

# It finds a library next to it and nowhere else.
if(CMAKE_SYSTEM_NAME MATCHES "Linux|Darwin")
  wasmedge_add_loader_plugin(wasmedgePluginLoaderOrigin
    HIDDEN
    DEFINITIONS LOADER_PLUGIN_C
    LIBRARIES wasmedgePluginLoaderDecoy
  )
  set_target_properties(wasmedgePluginLoaderOrigin PROPERTIES
    SKIP_BUILD_RPATH ON
  )
  if(CMAKE_SYSTEM_NAME MATCHES "Linux")
    target_link_options(wasmedgePluginLoaderOrigin
      PRIVATE
      "-Wl,--no-as-needed"
      "-Wl,-rpath,\$ORIGIN/dependency"
    )
  else()
    target_link_options(wasmedgePluginLoaderOrigin
      PRIVATE
      "-Wl,-rpath,@loader_path/dependency"
    )
  endif()
  list(APPEND WASMEDGE_LOADER_PLUGINS wasmedgePluginLoaderOrigin)
endif()

# It has its own static C++ runtime.
if(WASMEDGE_HAS_STATIC_LIBSTDCXX)
  wasmedge_add_loader_plugin(wasmedgePluginLoaderStatic HIDDEN)
  target_link_options(wasmedgePluginLoaderStatic PRIVATE -static-libstdc++)
  list(APPEND WASMEDGE_LOADER_PLUGINS wasmedgePluginLoaderStatic)
elseif(MSVC)
  wasmedge_add_loader_plugin(wasmedgePluginLoaderStatic)
  set_target_properties(wasmedgePluginLoaderStatic PROPERTIES
    MSVC_RUNTIME_LIBRARY MultiThreaded
  )
  list(APPEND WASMEDGE_LOADER_PLUGINS wasmedgePluginLoaderStatic)
endif()

# The test executable for C API
wasmedge_add_executable(wasmedgePluginCTests
  PluginCTest.cpp
)

target_include_directories(wasmedgePluginCTests
  PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}
  $<TARGET_PROPERTY:wasmedgePlugin,INCLUDE_DIRECTORIES>
)

target_link_libraries(wasmedgePluginCTests
  PRIVATE
  ${GTEST_BOTH_LIBRARIES}
)

# The test executable for C++ API
wasmedge_add_executable(wasmedgePluginCPPTests
  PluginCPPTest.cpp
  PluginResourceTableTest.cpp
  RuntimeAttachTest.cpp
  ../../llvm/sigactionwrap.cpp
)

# The tests load these libraries by path.
set(WASMEDGE_TEST_PLUGINS
  wasmedgePluginTestModuleC
  wasmedgePluginTestModuleCPP
  wasmedgePluginTestComponentCPP
  ${WASMEDGE_LOADER_PLUGINS}
)
add_dependencies(wasmedgePluginCTests ${WASMEDGE_TEST_PLUGINS})
add_dependencies(wasmedgePluginCPPTests
  ${WASMEDGE_TEST_PLUGINS}
  wasmedgePluginRuntimeCopy
)
if(WASMEDGE_HAS_STATIC_LIBSTDCXX)
  add_dependencies(wasmedgePluginCPPTests wasmedgePluginRuntimeCopyStatic)
  target_compile_definitions(wasmedgePluginCPPTests
    PRIVATE
    WASMEDGE_TEST_STATIC_CXX_COPY
  )
endif()
if(WASMEDGE_HAS_NO_SIZED_DEALLOCATION)
  add_dependencies(wasmedgePluginCPPTests wasmedgePluginRuntimeCopyUnsized)
  target_compile_definitions(wasmedgePluginCPPTests
    PRIVATE
    WASMEDGE_TEST_UNSIZED_COPY
  )
endif()

target_include_directories(wasmedgePluginCPPTests
  PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}
  $<TARGET_PROPERTY:wasmedgePlugin,INCLUDE_DIRECTORIES>
)

target_link_libraries(wasmedgePluginCPPTests
  PRIVATE
  ${GTEST_BOTH_LIBRARIES}
  ${CMAKE_DL_LIBS}
)

# Link to the WasmEdge library
if(WASMEDGE_LINK_PLUGINS_STATIC)
  target_link_libraries(wasmedgePluginTestModuleC
    PRIVATE
    wasmedgeCAPI
  )
  target_link_libraries(wasmedgePluginTestModuleCPP
    PRIVATE
    wasmedgeCAPI
  )
  target_link_libraries(wasmedgePluginTestComponentCPP
    PRIVATE
    wasmedgeCAPI
  )
  target_link_libraries(wasmedgePluginCTests
    PRIVATE
    wasmedgeCAPI
  )
  target_link_libraries(wasmedgePluginCPPTests
    PRIVATE
    wasmedgeCAPI
  )
  # Each plug-in has its own copy of the runtime.
  target_compile_definitions(wasmedgePluginCTests
    PRIVATE
    WASMEDGE_TEST_STATIC_PLUGINS
  )
  target_compile_definitions(wasmedgePluginCPPTests
    PRIVATE
    WASMEDGE_TEST_STATIC_PLUGINS
  )
else()
  target_link_libraries(wasmedgePluginTestModuleC
    PRIVATE
    wasmedge_shared
  )
  target_link_libraries(wasmedgePluginTestModuleCPP
    PRIVATE
    wasmedge_shared
  )
  target_link_libraries(wasmedgePluginTestComponentCPP
    PRIVATE
    $<TARGET_LINKER_FILE:wasmedge_shared>
  )
  add_dependencies(wasmedgePluginTestComponentCPP wasmedge_shared)
  target_link_libraries(wasmedgePluginCTests
    PRIVATE
    wasmedge_shared
  )
  if(WIN32)
    # The tests use classes that wasmedge.dll does not export. So this program
    # has its own copy of the runtime, and the plug-ins attach to it.
    target_compile_definitions(wasmedgePluginCPPTests
      PRIVATE
      WASMEDGE_COMPILE_LIBRARY
    )
    target_link_libraries(wasmedgePluginCPPTests
      PRIVATE
      wasmedgeCAPI
    )
  else()
    target_link_libraries(wasmedgePluginCPPTests
      PRIVATE
      wasmedge_shared
    )
  endif()
endif()

# The directory of the WasmEdge library, for the default plug-in paths.
if(WASMEDGE_LINK_PLUGINS_STATIC)
  set(WASMEDGE_LIB_DIR $<TARGET_FILE_DIR:wasmedgePluginCTests>)
else()
  set(WASMEDGE_LIB_DIR $<TARGET_FILE_DIR:wasmedge_shared>)
endif()
target_compile_definitions(wasmedgePluginCTests
  PRIVATE
  WASMEDGE_LIB_DIR="${WASMEDGE_LIB_DIR}"
)

add_test(wasmedgePluginCTests wasmedgePluginCTests)
add_test(wasmedgePluginCPPTests wasmedgePluginCPPTests)

# The C tests scan the working directory, where the C++ tests make copies of
# plug-ins. They also install a plug-in next to the shared library for a short
# time, and the API tests scan that directory.
set_property(TEST wasmedgePluginCTests wasmedgePluginCPPTests
  PROPERTY RESOURCE_LOCK wasmedgePluginTestDirectories
)
