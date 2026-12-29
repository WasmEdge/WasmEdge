# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

wasmedge_add_test(wasmedgeImageTests
  SOURCES
  WasmEdgeImageTest.cpp
)

add_dependencies(wasmedgeImageTests
  wasmedgePluginWasmEdgeImage
)

target_include_directories(wasmedgeImageTests
  PUBLIC
  $<TARGET_PROPERTY:wasmedgePlugin,INCLUDE_DIRECTORIES>
  $<TARGET_PROPERTY:wasmedgePluginWasmEdgeImage,INCLUDE_DIRECTORIES>
)
# Link to the WasmEdge library
wasmedge_link_plugin(wasmedgeImageTests)
