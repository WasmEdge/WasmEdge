// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/wasmedge_configure.h - WasmEdge C API --------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains functions for configuration and statistics settings
/// in WasmEdge C API.
///
//===----------------------------------------------------------------------===//

#ifndef WASMEDGE_C_API_CONFIGURE_H
#define WASMEDGE_C_API_CONFIGURE_H

#include "wasmedge/wasmedge_ast.h"
#include "wasmedge/wasmedge_basic.h"

#ifdef __cplusplus
extern "C" {
#endif

// >>>>>>>> WasmEdge configure functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

/// Creation of the WasmEdge_ConfigureContext.
///
/// The caller owns the object and should call `WasmEdge_ConfigureDelete` to
/// destroy it.
///
/// \returns pointer to the context, NULL if failed.
WASMEDGE_CAPI_EXPORT extern WasmEdge_ConfigureContext *
WasmEdge_ConfigureCreate(void) WASMEDGE_CAPI_NOEXCEPT;

/// Add a proposal setting to the WasmEdge_ConfigureContext.
///
/// To turn on a specific WASM proposal in the VM, loader, or compiler contexts,
/// etc., set the proposal value in the WasmEdge_ConfigureContext and create the
/// VM, loader, or compiler contexts, etc. with this context.
///
/// ```c
/// WasmEdge_ConfigureContext *Conf = WasmEdge_ConfigureCreate();
/// WasmEdge_ConfigureAddProposal(Conf, WasmEdge_Proposal_BulkMemoryOperations);
/// WasmEdge_ConfigureAddProposal(Conf, WasmEdge_Proposal_ReferenceTypes);
/// WasmEdge_ConfigureAddProposal(Conf, WasmEdge_Proposal_SIMD);
/// WasmEdge_VMContext *VM = WasmEdge_VMCreate(Conf, NULL);
/// ```
///
/// Some proposals depend on other proposals:
///
///   1. ReferenceTypes depends on BulkMemoryOperations.
///   2. FunctionReferences depends on ReferenceTypes.
///   3. GC depends on FunctionReferences.
///   4. ExceptionHandling depends on ReferenceTypes.
///   5. RelaxSIMD depends on SIMD.
///
/// Adding a proposal also adds the proposals it depends on, directly or
/// indirectly, with a warning logged for each of them.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to add the proposal value.
/// \param Prop the proposal value.
WASMEDGE_CAPI_EXPORT extern void WasmEdge_ConfigureAddProposal(
    WasmEdge_ConfigureContext *Cxt,
    const enum WasmEdge_Proposal Prop) WASMEDGE_CAPI_NOEXCEPT;

/// Remove a proposal setting in the WasmEdge_ConfigureContext.
///
/// Removing a proposal also removes the proposals depending on it, directly or
/// indirectly, with a warning logged for each of them. The dependencies are
/// listed in `WasmEdge_ConfigureAddProposal`.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to remove the proposal.
/// \param Prop the proposal value.
WASMEDGE_CAPI_EXPORT extern void WasmEdge_ConfigureRemoveProposal(
    WasmEdge_ConfigureContext *Cxt,
    const enum WasmEdge_Proposal Prop) WASMEDGE_CAPI_NOEXCEPT;

/// Check if a proposal setting exists in the WasmEdge_ConfigureContext or not.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to check the proposal value.
/// \param Prop the proposal value.
///
/// \returns true if the proposal setting exists, false if not.
WASMEDGE_CAPI_EXPORT extern bool WasmEdge_ConfigureHasProposal(
    const WasmEdge_ConfigureContext *Cxt,
    const enum WasmEdge_Proposal Prop) WASMEDGE_CAPI_NOEXCEPT;

/// Set the WASM standard in the WasmEdge_ConfigureContext.
///
/// When setting the WASM standard, the proposal settings in this
/// WasmEdge_ConfigureContext will be overridden.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to check the proposal value.
/// \param Std the standard value.
WASMEDGE_CAPI_EXPORT extern void WasmEdge_ConfigureSetWASMStandard(
    WasmEdge_ConfigureContext *Cxt,
    const enum WasmEdge_Standard Std) WASMEDGE_CAPI_NOEXCEPT;

/// Add a built-in host registration setting to the WasmEdge_ConfigureContext.
///
/// For turning on the Wasi support in `WasmEdge_VMContext`, you can set the
/// built-in host registration value into the `WasmEdge_ConfigureContext` and
/// create VM with this context.
///
/// ```c
/// WasmEdge_ConfigureContext *Conf = WasmEdge_ConfigureCreate();
/// WasmEdge_ConfigureAddHostRegistration(Conf, WasmEdge_HostRegistration_Wasi);
/// WasmEdge_VMContext *VM = WasmEdge_VMCreate(Conf, NULL);
/// ```
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to add built-in host registration.
/// \param Host the built-in host registration value.
WASMEDGE_CAPI_EXPORT extern void WasmEdge_ConfigureAddHostRegistration(
    WasmEdge_ConfigureContext *Cxt,
    const enum WasmEdge_HostRegistration Host) WASMEDGE_CAPI_NOEXCEPT;

/// Remove a built-in host registration setting in the
/// WasmEdge_ConfigureContext.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to remove the host
/// pre-registration.
/// \param Host the built-in host registration value.
WASMEDGE_CAPI_EXPORT extern void WasmEdge_ConfigureRemoveHostRegistration(
    WasmEdge_ConfigureContext *Cxt,
    const enum WasmEdge_HostRegistration Host) WASMEDGE_CAPI_NOEXCEPT;

/// Check if a built-in host registration setting exists in the
/// WasmEdge_ConfigureContext or not.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to check the host pre-registration.
/// \param Host the built-in host registration value.
///
/// \returns true if the built-in host registration setting exists, false if
/// not.
WASMEDGE_CAPI_EXPORT extern bool WasmEdge_ConfigureHasHostRegistration(
    const WasmEdge_ConfigureContext *Cxt,
    const enum WasmEdge_HostRegistration Host) WASMEDGE_CAPI_NOEXCEPT;

/// Add a forbidden plugin into the WasmEdge_ConfigureContext.
///
/// A VM created with this configuration does not create the modules of the
/// forbidden plugins.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to add the forbidden plugin.
/// \param Name the plugin name WasmEdge_String.
WASMEDGE_CAPI_EXPORT extern void WasmEdge_ConfigureAddForbiddenPlugin(
    WasmEdge_ConfigureContext *Cxt,
    const WasmEdge_String Name) WASMEDGE_CAPI_NOEXCEPT;

/// Remove a forbidden plugin in the WasmEdge_ConfigureContext.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to remove the forbidden plugin.
/// \param Name the plugin name WasmEdge_String.
WASMEDGE_CAPI_EXPORT extern void WasmEdge_ConfigureRemoveForbiddenPlugin(
    WasmEdge_ConfigureContext *Cxt,
    const WasmEdge_String Name) WASMEDGE_CAPI_NOEXCEPT;

/// Check if a plugin is forbidden in the WasmEdge_ConfigureContext or not.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to check the forbidden plugin.
/// \param Name the plugin name WasmEdge_String.
///
/// \returns true if the plugin is forbidden, false if not.
WASMEDGE_CAPI_EXPORT extern bool WasmEdge_ConfigureHasForbiddenPlugin(
    const WasmEdge_ConfigureContext *Cxt,
    const WasmEdge_String Name) WASMEDGE_CAPI_NOEXCEPT;

/// Set a flag in the WasmEdge_ConfigureContext.
///
/// The flags are the boolean settings in `enum WasmEdge_ConfigureFlag`, which
/// are all off by default. A flag out of the enumeration is ignored.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to set the flag.
/// \param Flag the flag value.
/// \param IsEnable the boolean value to turn the flag on or off.
WASMEDGE_CAPI_EXPORT extern void
WasmEdge_ConfigureSetFlag(WasmEdge_ConfigureContext *Cxt,
                          const enum WasmEdge_ConfigureFlag Flag,
                          const bool IsEnable) WASMEDGE_CAPI_NOEXCEPT;

/// Get a flag in the WasmEdge_ConfigureContext.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to get the flag.
/// \param Flag the flag value.
///
/// \returns true if the flag is on, false if it is off or out of the
/// enumeration.
WASMEDGE_CAPI_EXPORT extern bool WasmEdge_ConfigureGetFlag(
    const WasmEdge_ConfigureContext *Cxt,
    const enum WasmEdge_ConfigureFlag Flag) WASMEDGE_CAPI_NOEXCEPT;

/// Set a limit in the WasmEdge_ConfigureContext.
///
/// The limits are the numeric settings in `enum WasmEdge_ConfigureLimit`: the
/// limits of a module, of an instance, and of an execution. What goes over a
/// limit fails, and UINT64_MAX is no limit. A limit out of the enumeration is
/// ignored.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to set the limit.
/// \param Limit the limit to set.
/// \param Value the value of the limit.
WASMEDGE_CAPI_EXPORT extern void
WasmEdge_ConfigureSetLimit(WasmEdge_ConfigureContext *Cxt,
                           const enum WasmEdge_ConfigureLimit Limit,
                           const uint64_t Value) WASMEDGE_CAPI_NOEXCEPT;

/// Get a limit in the WasmEdge_ConfigureContext.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to get the limit.
/// \param Limit the limit to get.
///
/// \returns the value of the limit, 0 if the limit is out of the enumeration.
WASMEDGE_CAPI_EXPORT extern uint64_t WasmEdge_ConfigureGetLimit(
    const WasmEdge_ConfigureContext *Cxt,
    const enum WasmEdge_ConfigureLimit Limit) WASMEDGE_CAPI_NOEXCEPT;

/// Set the run mode for module execution.
///
/// Selects the engine used to execute a WebAssembly module: interpreter
/// (default), JIT, or AOT. Only `WasmEdge_RunMode_AOT` will load AOT custom
/// sections from universal WASM, or `dlopen` shared-library WASM artifacts;
/// in the other modes, AOT data is ignored, and shared-library inputs are
/// rejected.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to set the run mode.
/// \param Mode the WasmEdge_RunMode value.
WASMEDGE_CAPI_EXPORT extern void WasmEdge_ConfigureSetRunMode(
    WasmEdge_ConfigureContext *Cxt,
    const enum WasmEdge_RunMode Mode) WASMEDGE_CAPI_NOEXCEPT;

/// Get the run mode setting.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to query.
///
/// \returns the configured WasmEdge_RunMode (interpreter when Cxt is NULL).
WASMEDGE_CAPI_EXPORT extern enum WasmEdge_RunMode WasmEdge_ConfigureGetRunMode(
    const WasmEdge_ConfigureContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// Set the path of the coredump file.
///
/// The default is an empty path, which writes `coredump.<time>` into the
/// working directory.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to set the coredump path.
/// \param Path the NULL-terminated string of the coredump file path. NULL or
/// an empty string selects the default.
WASMEDGE_CAPI_EXPORT extern void
WasmEdge_ConfigureSetCoredumpPath(WasmEdge_ConfigureContext *Cxt,
                                  const char *Path) WASMEDGE_CAPI_NOEXCEPT;

/// Get the path of the coredump file.
///
/// The path is copied into the buffer without a terminating NULL character
/// when it is as long as the buffer or longer.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to get the coredump path.
/// \param [out] Buf the buffer to fill the path. It can be NULL.
/// \param Len the buffer length.
///
/// \returns the length of the path.
WASMEDGE_CAPI_EXPORT extern uint32_t
WasmEdge_ConfigureGetCoredumpPath(const WasmEdge_ConfigureContext *Cxt,
                                  char *Buf,
                                  const uint32_t Len) WASMEDGE_CAPI_NOEXCEPT;

/// Set the optimization level of the AOT compiler.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to set the optimization level.
/// \param Level the AOT compiler optimization level.
WASMEDGE_CAPI_EXPORT extern void WasmEdge_ConfigureCompilerSetOptimizationLevel(
    WasmEdge_ConfigureContext *Cxt,
    const enum WasmEdge_CompilerOptimizationLevel Level) WASMEDGE_CAPI_NOEXCEPT;

/// Get the optimization level of the AOT compiler.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to get the optimization level.
///
/// \returns the AOT compiler optimization level.
WASMEDGE_CAPI_EXPORT extern enum WasmEdge_CompilerOptimizationLevel
WasmEdge_ConfigureCompilerGetOptimizationLevel(
    const WasmEdge_ConfigureContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// Set the output binary format of the AOT compiler.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to set the output binary format.
/// \param Format the AOT compiler output binary format.
WASMEDGE_CAPI_EXPORT extern void WasmEdge_ConfigureCompilerSetOutputFormat(
    WasmEdge_ConfigureContext *Cxt,
    const enum WasmEdge_CompilerOutputFormat Format) WASMEDGE_CAPI_NOEXCEPT;

/// Get the output binary format of the AOT compiler.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to get the output binary format.
///
/// \returns the AOT compiler output binary format.
WASMEDGE_CAPI_EXPORT extern enum WasmEdge_CompilerOutputFormat
WasmEdge_ConfigureCompilerGetOutputFormat(const WasmEdge_ConfigureContext *Cxt)
    WASMEDGE_CAPI_NOEXCEPT;

/// Deletion of the WasmEdge_ConfigureContext.
///
/// After calling this function, the context will be destroyed and should
/// __NOT__ be used.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to destroy.
WASMEDGE_CAPI_EXPORT extern void
WasmEdge_ConfigureDelete(WasmEdge_ConfigureContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

// <<<<<<<< WasmEdge configure functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge statistics functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

/// Creation of the WasmEdge_StatisticsContext.
///
/// The caller owns the object and should call `WasmEdge_StatisticsDelete` to
/// destroy it.
///
/// \returns pointer to context, NULL if failed.
WASMEDGE_CAPI_EXPORT extern WasmEdge_StatisticsContext *
WasmEdge_StatisticsCreate(void) WASMEDGE_CAPI_NOEXCEPT;

/// Get the instruction count in execution.
///
/// \param Cxt the WasmEdge_StatisticsContext to get data.
///
/// \returns the instruction count in total execution.
WASMEDGE_CAPI_EXPORT extern uint64_t WasmEdge_StatisticsGetInstrCount(
    const WasmEdge_StatisticsContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// Get the instruction count per second in execution.
///
/// \param Cxt the WasmEdge_StatisticsContext to get data.
///
/// \returns the instruction count per second.
WASMEDGE_CAPI_EXPORT extern double WasmEdge_StatisticsGetInstrPerSecond(
    const WasmEdge_StatisticsContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// Get the total cost in execution.
///
/// \param Cxt the WasmEdge_StatisticsContext to get data.
///
/// \returns the total cost.
WASMEDGE_CAPI_EXPORT extern uint64_t WasmEdge_StatisticsGetTotalCost(
    const WasmEdge_StatisticsContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// Set the costs of instructions.
///
/// \param Cxt the WasmEdge_StatisticsContext to set the cost table.
/// \param CostArr the cost table array.
/// \param Len the length of the cost table array.
WASMEDGE_CAPI_EXPORT extern void
WasmEdge_StatisticsSetCostTable(WasmEdge_StatisticsContext *Cxt,
                                uint64_t *CostArr,
                                const uint32_t Len) WASMEDGE_CAPI_NOEXCEPT;

/// Set the cost limit in execution.
///
/// The WASM execution will be aborted if the instruction costs exceeded the
/// limit and the ErrCode::Value::CostLimitExceeded will be returned.
///
/// \param Cxt the WasmEdge_StatisticsContext to set the cost table.
/// \param Limit the cost limit.
WASMEDGE_CAPI_EXPORT extern void
WasmEdge_StatisticsSetCostLimit(WasmEdge_StatisticsContext *Cxt,
                                const uint64_t Limit) WASMEDGE_CAPI_NOEXCEPT;

/// Clear all data in the WasmEdge_StatisticsContext.
///
/// \param Cxt the WasmEdge_StatisticsContext to clear.
WASMEDGE_CAPI_EXPORT extern void WasmEdge_StatisticsClear(
    WasmEdge_StatisticsContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// Deletion of the WasmEdge_StatisticsContext.
///
/// After calling this function, the context will be destroyed and should
/// __NOT__ be used.
///
/// \param Cxt the WasmEdge_StatisticsContext to destroy.
WASMEDGE_CAPI_EXPORT extern void WasmEdge_StatisticsDelete(
    WasmEdge_StatisticsContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

// <<<<<<<< WasmEdge statistics functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

#ifdef __cplusplus
} /// extern "C"
#endif

#endif /// WASMEDGE_C_API_CONFIGURE_H
