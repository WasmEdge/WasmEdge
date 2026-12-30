# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

wasmedge_add_library(wasmedgeWast
  runner.cpp
  vmcontext.cpp
)

target_link_libraries(wasmedgeWast
  PUBLIC
  wasmedgeVM
  std::filesystem
)

# The script parser and the JSON writer use the WAT parser, so only a build
# with the WAT loader has them. The script runner also runs the scripts of
# the JSON test suites.
if(WASMEDGE_BUILD_WAT)
  target_sources(wasmedgeWast
    PRIVATE
    json.cpp
    parser.cpp
  )
  target_link_libraries(wasmedgeWast
    PUBLIC
    wasmedgeWat
  )
endif()
