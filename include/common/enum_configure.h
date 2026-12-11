// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/common/enum_configure.h - Configuration-related enums ----===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the definitions of configuration-related enumerations.
///
//===----------------------------------------------------------------------===//

#ifndef WASMEDGE_C_API_ENUM_CONFIGURE_H
#define WASMEDGE_C_API_ENUM_CONFIGURE_H

/// WASM Standard C enumeration.
enum WasmEdge_Standard {
#define UseStandard
#define Line(NAME) WasmEdge_Standard_##NAME,
#include "enum.inc"
#undef Line
#undef UseStandard
};

/// WASM Proposal C enumeration.
enum WasmEdge_Proposal {
#define UseProposal
#define Line(NAME, STRING) WasmEdge_Proposal_##NAME,
#include "enum.inc"
#undef Line
#undef UseProposal
};

/// Host Module Registration C enumeration.
enum WasmEdge_HostRegistration {
#define UseHostRegistration
#define Line(NAME) WasmEdge_HostRegistration_##NAME,
#include "enum.inc"
#undef Line
#undef UseHostRegistration
};

/// AOT compiler optimization level C enumeration.
enum WasmEdge_CompilerOptimizationLevel {
  // Disable as many optimizations as possible.
  WasmEdge_CompilerOptimizationLevel_O0 = 0,
  // Optimize quickly without destroying debuggability.
  WasmEdge_CompilerOptimizationLevel_O1,
  // Optimize for fast execution as much as possible without triggering
  // significant incremental compile time or code size growth.
  WasmEdge_CompilerOptimizationLevel_O2,
  // Optimize for fast execution as much as possible.
  WasmEdge_CompilerOptimizationLevel_O3,
  // Optimize for small code size as much as possible without triggering
  // significant incremental compile time or execution time slowdowns.
  WasmEdge_CompilerOptimizationLevel_Os,
  // Optimize for small code size as much as possible.
  WasmEdge_CompilerOptimizationLevel_Oz,
  // Like O1, but debug info keeps variables available.
  WasmEdge_CompilerOptimizationLevel_Og
};

/// AOT compiler output binary format C enumeration.
enum WasmEdge_CompilerOutputFormat {
  // Native dynamic library format.
  WasmEdge_CompilerOutputFormat_Native = 0,
  // WebAssembly with AOT compiled codes in custom sections.
  WasmEdge_CompilerOutputFormat_Wasm
};

/// Run mode C enumeration. Selects the engine used to execute a WebAssembly
/// module: interpreter (default), JIT, or AOT.
enum WasmEdge_RunMode {
#define UseRunMode
#define Line(NAME) WasmEdge_RunMode_##NAME,
#include "enum.inc"
#undef Line
#undef UseRunMode
};

/// Configuration flag C enumeration: the boolean settings, off by default.
enum WasmEdge_ConfigureFlag {
#define UseConfigureFlag
#define Line(NAME, VALUE) WasmEdge_ConfigureFlag_##NAME = VALUE,
#include "enum.inc"
#undef Line
#undef UseConfigureFlag
};

/// Configuration limit C enumeration: the numeric limits of a module, of an
/// instance, and of an execution.
enum WasmEdge_ConfigureLimit {
#define UseConfigureLimit
#define Line(NAME, VALUE) WasmEdge_ConfigureLimit_##NAME = VALUE,
#include "enum.inc"
#undef Line
#undef UseConfigureLimit
};

#endif // WASMEDGE_C_API_ENUM_CONFIGURE_H
