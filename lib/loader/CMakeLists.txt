# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

wasmedge_add_library(wasmedgeLoaderFileMgr
  filemgr.cpp
  shared_library.cpp
  aot_section.cpp
)

target_link_libraries(wasmedgeLoaderFileMgr
  PUBLIC
  wasmedgeCommon
  wasmedgeSystem
  std::filesystem
)

if(NOT WIN32)
  target_link_libraries(wasmedgeLoaderFileMgr
    PUBLIC
    dl
  )
endif()

wasmedge_add_library(wasmedgeLoader
  ast/component/component.cpp
  ast/component/component_section.cpp
  ast/component/component_instance.cpp
  ast/component/component_sort.cpp
  ast/component/component_alias.cpp
  ast/component/component_canonical.cpp
  ast/component/component_start.cpp
  ast/component/component_type.cpp
  ast/component/component_import.cpp
  ast/component/component_export.cpp
  ast/component/component_value.cpp
  ast/component/component_declarator.cpp
  ast/component/component_descriptor.cpp
  ast/component/component_valtype.cpp
  ast/module.cpp
  ast/section.cpp
  ast/description.cpp
  ast/segment.cpp
  ast/type.cpp
  ast/expression.cpp
  ast/instruction.cpp
  serialize/serial_description.cpp
  serialize/serial_expression.cpp
  serialize/serial_instruction.cpp
  serialize/serial_module.cpp
  serialize/serial_section.cpp
  serialize/serial_segment.cpp
  serialize/serial_type.cpp
  print/print_description.cpp
  print/print_expression.cpp
  print/print_fold.cpp
  print/print_instruction.cpp
  print/print_module.cpp
  print/print_section.cpp
  print/print_segment.cpp
  print/print_type.cpp
  loader.cpp
)

target_link_libraries(wasmedgeLoader
  PUBLIC
  wasmedgeCommon
  wasmedgeLoaderFileMgr
  std::filesystem
)

if(WASMEDGE_BUILD_WAT)
  target_link_libraries(wasmedgeLoader
    PUBLIC
    wasmedgeWat
  )
endif()
