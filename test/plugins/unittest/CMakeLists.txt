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

# The test executable for C API
wasmedge_add_test(wasmedgePluginCTests
  SOURCES
  PluginCTest.cpp
)

target_include_directories(wasmedgePluginCTests
  PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}
  $<TARGET_PROPERTY:wasmedgePlugin,INCLUDE_DIRECTORIES>
)

# The test executable for C++ API
wasmedge_add_test(wasmedgePluginCPPTests
  SOURCES
  PluginCPPTest.cpp
  PluginResourceTableTest.cpp
)

target_include_directories(wasmedgePluginCPPTests
  PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}
  $<TARGET_PROPERTY:wasmedgePlugin,INCLUDE_DIRECTORIES>
)

# Link to the WasmEdge library
wasmedge_link_plugin(wasmedgePluginTestModuleC)
wasmedge_link_plugin(wasmedgePluginTestModuleCPP)
wasmedge_link_plugin(wasmedgePluginCTests)
wasmedge_link_plugin(wasmedgePluginCPPTests)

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
