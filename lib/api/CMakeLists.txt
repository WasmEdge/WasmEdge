# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

find_package(spdlog QUIET)
add_definitions(-DWASMEDGE_COMPILE_LIBRARY)
if(WASMEDGE_USE_LLVM)
  add_definitions(-DWASMEDGE_USE_LLVM)
endif()
if(WASMEDGE_BUILD_WASI_NN_RPC)
  add_definitions(-DWASMEDGE_BUILD_WASI_NN_RPC)
endif()

if(CMAKE_GENERATOR STREQUAL "Xcode")
  set(CMAKE_AR_NAME libtool)
  set(WASMEDGE_STATIC_LIB_TOOL xcrun libtool)
else()
  get_filename_component(CMAKE_AR_NAME "${CMAKE_AR}" NAME)
  set(WASMEDGE_STATIC_LIB_TOOL "${CMAKE_AR}")
endif()

# Helper function to construct commands and dependencies.
function(wasmedge_add_static_lib_component_command target)
  if(APPLE)
    if(CMAKE_AR_NAME STREQUAL "ar")
      list(APPEND CMDS
        COMMAND ${CMAKE_COMMAND} -E make_directory objs/${target}
        COMMAND ${CMAKE_AR} -x $<TARGET_FILE:${target}>
        COMMAND ${CMAKE_AR} -t $<TARGET_FILE:${target}> | xargs -I '{}' mv '{}' objs/${target}
      )
      set(WASMEDGE_STATIC_LIB_AR_CMDS ${WASMEDGE_STATIC_LIB_AR_CMDS} ${CMDS} PARENT_SCOPE)
    elseif(CMAKE_AR_NAME STREQUAL "libtool")
      # Apple libtool accepts a shared library as an archive member.
      get_target_property(target_type ${target} TYPE)
      if(target_type STREQUAL "SHARED_LIBRARY")
        message(FATAL_ERROR "WASMEDGE_BUILD_STATIC_LIB needs a static archive, but the ${target} target is a shared library.")
      endif()
      set(WASMEDGE_STATIC_LIB_LIBTOOL_FILES ${WASMEDGE_STATIC_LIB_LIBTOOL_FILES} $<TARGET_FILE:${target}> PARENT_SCOPE)
    endif()
  else()
    list(APPEND CMDS
      COMMAND ${CMAKE_COMMAND} -E make_directory objs/${target}
      COMMAND ${CMAKE_COMMAND} -E chdir objs/${target} ${CMAKE_AR} -x $<TARGET_FILE:${target}>
    )
    set(WASMEDGE_STATIC_LIB_AR_CMDS ${WASMEDGE_STATIC_LIB_AR_CMDS} ${CMDS} PARENT_SCOPE)
  endif()
  set(WASMEDGE_STATIC_LIB_DEPS ${WASMEDGE_STATIC_LIB_DEPS} ${target} PARENT_SCOPE)
endfunction()

# Helper function to construct commands for packaging LLVM and dependency libraries with paths.
function(wasmedge_add_libs_component_command target_path)
  if(TARGET ${target_path})
    set(archive_path $<TARGET_FILE:${target_path}>)
    string(REPLACE "::" "_" target_name ${target_path})
  else()
    set(archive_path ${target_path})
    get_filename_component(target_name ${target_path} NAME)
  endif()
  string(REGEX REPLACE "^lib" "" target_name ${target_name})
  string(REGEX REPLACE "\.a$" "" target_name ${target_name})
  if(APPLE)
    if(CMAKE_AR_NAME STREQUAL "ar")
      list(APPEND CMDS
        COMMAND ${CMAKE_COMMAND} -E make_directory objs/${target_name}
        COMMAND ${CMAKE_AR} -x ${archive_path}
        COMMAND ${CMAKE_AR} -t ${archive_path} | xargs -I '{}' mv '{}' objs/${target_name}
      )
      set(WASMEDGE_STATIC_LLVM_LIB_AR_CMDS ${WASMEDGE_STATIC_LLVM_LIB_AR_CMDS} ${CMDS} PARENT_SCOPE)
    elseif(CMAKE_AR_NAME STREQUAL "libtool")
      set(WASMEDGE_STATIC_LIB_LIBTOOL_FILES ${WASMEDGE_STATIC_LIB_LIBTOOL_FILES} ${archive_path} PARENT_SCOPE)
    endif()
  else()
    list(APPEND CMDS
      COMMAND ${CMAKE_COMMAND} -E make_directory objs/${target_name}
      COMMAND ${CMAKE_COMMAND} -E chdir objs/${target_name} ${CMAKE_AR} -x ${archive_path}
    )
    set(WASMEDGE_STATIC_LLVM_LIB_AR_CMDS ${WASMEDGE_STATIC_LLVM_LIB_AR_CMDS} ${CMDS} PARENT_SCOPE)
  endif()
endfunction()

set(WASMEDGE_CAPI_HEADERS
  ${CMAKE_CURRENT_SOURCE_DIR}/../../include/api/wasmedge/wasmedge.h
  ${CMAKE_CURRENT_SOURCE_DIR}/../../include/api/wasmedge/wasmedge_ast.h
  ${CMAKE_CURRENT_SOURCE_DIR}/../../include/api/wasmedge/wasmedge_basic.h
  ${CMAKE_CURRENT_SOURCE_DIR}/../../include/api/wasmedge/wasmedge_compiler.h
  ${CMAKE_CURRENT_SOURCE_DIR}/../../include/api/wasmedge/wasmedge_configure.h
  ${CMAKE_CURRENT_SOURCE_DIR}/../../include/api/wasmedge/wasmedge_context.h
  ${CMAKE_CURRENT_SOURCE_DIR}/../../include/api/wasmedge/wasmedge_deprecated.h
  ${CMAKE_CURRENT_SOURCE_DIR}/../../include/api/wasmedge/wasmedge_execution.h
  ${CMAKE_CURRENT_SOURCE_DIR}/../../include/api/wasmedge/wasmedge_experimental.h
  ${CMAKE_CURRENT_SOURCE_DIR}/../../include/api/wasmedge/wasmedge_instance.h
  ${CMAKE_CURRENT_SOURCE_DIR}/../../include/api/wasmedge/wasmedge_plugin.h
  ${CMAKE_CURRENT_SOURCE_DIR}/../../include/api/wasmedge/wasmedge_tools.h
  ${CMAKE_CURRENT_SOURCE_DIR}/../../include/api/wasmedge/wasmedge_value.h
  ${CMAKE_CURRENT_SOURCE_DIR}/../../include/api/wasmedge/wasmedge_vm.h
  ${CMAKE_CURRENT_BINARY_DIR}/../../include/api/wasmedge/version.h
  ${CMAKE_CURRENT_BINARY_DIR}/../../include/api/wasmedge/enum.inc
  ${CMAKE_CURRENT_BINARY_DIR}/../../include/api/wasmedge/enum_configure.h
  ${CMAKE_CURRENT_BINARY_DIR}/../../include/api/wasmedge/enum_errcode.h
  ${CMAKE_CURRENT_BINARY_DIR}/../../include/api/wasmedge/enum_types.h
  ${CMAKE_CURRENT_SOURCE_DIR}/../../include/api/wasmedge/int128.h
)

# Object library of the C API wrapper.
wasmedge_add_library(wasmedgeCAPI OBJECT
  wasm_c.cpp
  wasmedge.cpp
)

# wasm.h leaves WASM_API_EXTERN empty on POSIX; under -fvisibility=hidden
# that hides every wasm::* C++ declaration. Override the macro to apply
# default visibility so wasm::* symbols are exported from libwasmedge.
if(NOT WIN32)
  target_compile_definitions(wasmedgeCAPI
    PRIVATE
    "WASM_API_EXTERN=__attribute__((visibility(\"default\")))"
  )
endif()

target_link_libraries(wasmedgeCAPI
  PUBLIC
  wasmedgeVM
  wasmedgeDriver
)

# The C API can load WAT and WAST. The loader finds a text module and sends it
# to wasmedgeWat. Declare that dependency here, and do not depend on the
# loader to bring it. A consumer of the API libraries then gets wasmedgeWat and
# its tree-sitter object library, and it does not list them by hand.
if(WASMEDGE_BUILD_WAT)
  target_link_libraries(wasmedgeCAPI
    PUBLIC
    wasmedgeWat
  )
endif()

if(WASMEDGE_USE_LLVM)
  target_link_libraries(wasmedgeCAPI
    PUBLIC
    wasmedgeAOT
  )
endif()

target_include_directories(wasmedgeCAPI
  PUBLIC
  ${PROJECT_BINARY_DIR}/include/api
  ${PROJECT_SOURCE_DIR}/thirdparty/wasm
)

if(WASMEDGE_BUILD_SHARED_LIB)
  wasmedge_add_library(wasmedge_shared SHARED
    ${CMAKE_CURRENT_SOURCE_DIR}/../../include/api/wasmedge/wasmedge.h
  )

  if(CMAKE_GENERATOR STREQUAL "Xcode")
    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/shared_library.cpp"
      CONTENT "#include <wasmedge/wasmedge.h>\n"
    )
    target_sources(wasmedge_shared PRIVATE
      "${CMAKE_CURRENT_BINARY_DIR}/shared_library.cpp"
    )
  endif()

  set_target_properties(wasmedge_shared PROPERTIES
    PUBLIC_HEADER "${WASMEDGE_CAPI_HEADERS}"
    VERSION "${WASMEDGE_CAPI_VERSION}"
    SOVERSION "${WASMEDGE_CAPI_SOVERSION}"
    OUTPUT_NAME wasmedge
  )

  if(CMAKE_SYSTEM_NAME MATCHES "Linux|Android")
    set_target_properties(wasmedge_shared PROPERTIES
      LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/libwasmedge.lds"
    )
    target_link_options(wasmedge_shared
      PRIVATE
      "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/libwasmedge.lds"
    )

    # The 0.16 `@WASMEDGE_0.16` compat shims rely on the version script, so they
    # belong only to the shared library, not the static one (see wasmedge_compat.cpp).
    target_sources(wasmedge_shared
      PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/wasmedge_compat.cpp
    )
    # GCC LTO discards the shims together with their `.symver` aliases, so the
    # compat TU is always compiled to a regular object.
    set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/wasmedge_compat.cpp
      PROPERTIES COMPILE_OPTIONS "-fno-lto"
    )
  endif()

  target_link_libraries(wasmedge_shared
    PUBLIC
    wasmedgeCAPI
  )

  # The shared library speaks TLS, the static one does not.
  if(TARGET wasmedgeHostModuleWasiTLS)
    target_sources(wasmedge_shared
      PRIVATE
      $<TARGET_OBJECTS:wasmedgeHostModuleWasiTLS>
    )
  endif()

  target_include_directories(wasmedge_shared
    PUBLIC
    ${PROJECT_BINARY_DIR}/include/api
  )

  install(TARGETS wasmedge_shared
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/wasmedge
    ARCHIVE COMPONENT WasmEdge
    LIBRARY COMPONENT WasmEdge
    RUNTIME COMPONENT WasmEdge
  )
endif()

if(WASMEDGE_BUILD_STATIC_LIB)
  wasmedge_add_static_lib_component_command(fmt::fmt)
  wasmedge_add_static_lib_component_command(spdlog::spdlog)
  wasmedge_add_static_lib_component_command(wasmedgeSystem)
  wasmedge_add_static_lib_component_command(wasmedgeCommon)
  wasmedge_add_static_lib_component_command(wasmedgePO)
  wasmedge_add_static_lib_component_command(wasmedgeLoaderFileMgr)
  wasmedge_add_static_lib_component_command(wasmedgeLoader)
  if(WASMEDGE_BUILD_WAT)
    wasmedge_add_static_lib_component_command(wasmedgeWat)
  endif()
  wasmedge_add_static_lib_component_command(wasmedgeValidator)
  wasmedge_add_static_lib_component_command(wasmedgeExecutor)
  wasmedge_add_static_lib_component_command(wasmedgeHostModuleWasi)
  wasmedge_add_static_lib_component_command(wasmedgePlugin)
  # BUILTIN-PLUGIN: Temporarily add the wasi-logging plugin here until the new
  # plugin architecture is ready in the future.
  wasmedge_add_static_lib_component_command(wasmedgePluginWasiLogging)
  wasmedge_add_static_lib_component_command(wasmedgeVM)
  wasmedge_add_static_lib_component_command(wasmedgeDriver)
  if(WASMEDGE_BUILD_AGENT)
    wasmedge_add_static_lib_component_command(wasmedgeAgent)
  endif()

  if(WASMEDGE_USE_LLVM)
    foreach(LIB_NAME IN LISTS WASMEDGE_LLVM_LINK_STATIC_COMPONENTS)
      wasmedge_add_libs_component_command(${LIB_NAME})
    endforeach()
    wasmedge_add_static_lib_component_command(utilBlake3)
    wasmedge_add_static_lib_component_command(wasmedgeAOT)
    wasmedge_add_static_lib_component_command(wasmedgeLLVM)
  endif()

  if(CMAKE_AR_NAME STREQUAL "libtool")
    # Apple libtool only warns about a missing input. Let ls stop the build.
    add_custom_command(OUTPUT "libwasmedge.a"
      COMMAND ls ${WASMEDGE_STATIC_LIB_LIBTOOL_FILES} $<TARGET_OBJECTS:wasmedgeCAPI> > /dev/null
      COMMAND ${WASMEDGE_STATIC_LIB_TOOL} -static -o libwasmedge.a ${WASMEDGE_STATIC_LIB_LIBTOOL_FILES} $<TARGET_OBJECTS:wasmedgeCAPI>
      WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
      DEPENDS ${WASMEDGE_STATIC_LIB_DEPS} wasmedgeCAPI
      COMMAND_EXPAND_LISTS
    )
  else()
    add_custom_command(OUTPUT "libwasmedge.a"
      ${WASMEDGE_STATIC_LIB_AR_CMDS}
      ${WASMEDGE_STATIC_LLVM_LIB_AR_CMDS}
      COMMAND ${CMAKE_AR} -qcs libwasmedge.a $<TARGET_OBJECTS:wasmedgeCAPI> objs/*/*.o
      COMMAND ${CMAKE_COMMAND} -E remove_directory objs
      WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
      DEPENDS ${WASMEDGE_STATIC_LIB_DEPS} wasmedgeCAPI
      COMMAND_EXPAND_LISTS
    )
  endif()

  add_custom_target(wasmedge_static_target ALL DEPENDS "libwasmedge.a")
  add_library(wasmedge_static STATIC IMPORTED GLOBAL)
  add_dependencies(wasmedge_static wasmedge_static_target)

  set_target_properties(wasmedge_static
    PROPERTIES
    IMPORTED_LOCATION "${CMAKE_CURRENT_BINARY_DIR}/libwasmedge.a"
    INTERFACE_INCLUDE_DIRECTORIES ${PROJECT_BINARY_DIR}/include/api
  )

  install(FILES ${CMAKE_CURRENT_BINARY_DIR}/libwasmedge.a
    DESTINATION ${CMAKE_INSTALL_LIBDIR}
    COMPONENT WasmEdge
  )
endif()

if(WASMEDGE_BUILD_STATIC_LIB OR WASMEDGE_BUILD_SHARED_LIB)
  install(FILES ${WASMEDGE_CAPI_HEADERS}
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/wasmedge
    COMPONENT WasmEdge
  )
endif()
