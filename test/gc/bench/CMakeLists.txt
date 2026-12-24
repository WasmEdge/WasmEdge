# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

wasmedge_add_executable(wasmedgeGCBench
  GCBench.cpp
)

set_target_properties(wasmedgeGCBench PROPERTIES EXCLUDE_FROM_ALL ON)

target_compile_definitions(wasmedgeGCBench
  PRIVATE
  GC_BENCH_HEAD
  GC_BENCH_INTERNAL
)

target_link_libraries(wasmedgeGCBench
  PRIVATE
  wasmedgeCAPI
  wasmedgeVM
)
