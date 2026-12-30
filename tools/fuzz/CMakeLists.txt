# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

wasmedge_add_executable(wasmedge-fuzztool
  tool.cpp
)

wasmedge_add_executable(wasmedge-fuzzpo
  po.cpp
)

wasmedge_add_executable(wasmedge-fuzzcomponent
  component.cpp
)

if(DEFINED LIB_FUZZING_ENGINE)
  target_link_libraries(wasmedge-fuzztool
    PRIVATE
    ${LIB_FUZZING_ENGINE}
  )
  target_link_libraries(wasmedge-fuzzpo
    PRIVATE
    ${LIB_FUZZING_ENGINE}
  )
  target_link_libraries(wasmedge-fuzzcomponent
    PRIVATE
    ${LIB_FUZZING_ENGINE}
  )
endif()

wasmedge_link_tool(wasmedge-fuzztool)
wasmedge_link_tool(wasmedge-fuzzpo)
wasmedge_link_tool(wasmedge-fuzzcomponent)

if(WASMEDGE_BUILD_WAT)
  wasmedge_add_executable(wasmedge-fuzzwat
    wat.cpp
  )
  if(DEFINED LIB_FUZZING_ENGINE)
    target_link_libraries(wasmedge-fuzzwat
      PRIVATE
      ${LIB_FUZZING_ENGINE}
    )
  endif()
  wasmedge_link_tool(wasmedge-fuzzwat)
endif()
