# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

wasmedge_add_test(wasmedgeWatTests
  SOURCES
  MaybeWATTest.cpp
  WatConverterTest.cpp
  LIBRARIES
  wasmedgeWat
)
