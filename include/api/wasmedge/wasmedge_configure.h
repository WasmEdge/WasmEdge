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

/// Set the experimental WebAssembly text format input flag.
///
/// When the flag is on, the loader accepts WAT text input in addition to a
/// binary module. This feature is experimental, and the default is off.
///
/// The loader finds the format from the first bytes. The input is text if it
/// starts with '(' after whitespace and ';;' comments, or if it holds only
/// whitespace and comments. Text with only whitespace and comments is an empty
/// module. An empty input is a binary module, so an empty text module needs at
/// least one whitespace character or one comment. A UTF-8 BOM before the text
/// counts only for the detection: the text format has no BOM, so the parser
/// rejects it. In a build without the WAT loader (`WASMEDGE_BUILD_WAT=OFF`),
/// the loader reads only the binary format. The flag is still kept, and
/// WasmEdge_ConfigureIsEnableWAT returns it.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to set.
/// \param IsEnable true to enable the text format input.
WASMEDGE_CAPI_EXPORT extern void
WasmEdge_ConfigureSetEnableWAT(WasmEdge_ConfigureContext *Cxt,
                               const bool IsEnable) WASMEDGE_CAPI_NOEXCEPT;

/// Get the experimental WebAssembly text format input flag.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to check.
///
/// \returns true if the text format input is on, false if not.
WASMEDGE_CAPI_EXPORT extern bool WasmEdge_ConfigureIsEnableWAT(
    const WasmEdge_ConfigureContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// Set the page limit of memory instances.
///
/// Limit the page count (64KiB per page) in memory instances.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to set the maximum page count.
/// \param Page the maximum page count.
WASMEDGE_CAPI_EXPORT extern void
WasmEdge_ConfigureSetMaxMemoryPage(WasmEdge_ConfigureContext *Cxt,
                                   const uint64_t Page) WASMEDGE_CAPI_NOEXCEPT;

/// Get the setting of the page limit of memory instances.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to get the maximum page count
/// setting.
///
/// \returns the page count limitation value.
WASMEDGE_CAPI_EXPORT extern uint64_t WasmEdge_ConfigureGetMaxMemoryPage(
    const WasmEdge_ConfigureContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// Set the size limit of table instances.
///
/// Limit the element count in table instances. The default limit is 10000000
/// elements.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to set the maximum table size.
/// \param Size the maximum table size.
WASMEDGE_CAPI_EXPORT extern void
WasmEdge_ConfigureSetMaxTableSize(WasmEdge_ConfigureContext *Cxt,
                                  const uint64_t Size) WASMEDGE_CAPI_NOEXCEPT;

/// Get the setting of the size limit of table instances.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to get the maximum table size
/// setting.
///
/// \returns the table size limitation value.
WASMEDGE_CAPI_EXPORT extern uint64_t WasmEdge_ConfigureGetMaxTableSize(
    const WasmEdge_ConfigureContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// Set the stack size limit of execution.
///
/// Limit the stack bytes of one execution; exceeding it traps. 0 selects the
/// default (8 MiB interpreter, 512 KiB compiled); UINT64_MAX removes it.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to set the maximum stack size.
/// \param Size the maximum stack size in bytes (0 for the engine default).
WASMEDGE_CAPI_EXPORT extern void
WasmEdge_ConfigureSetMaxStackSize(WasmEdge_ConfigureContext *Cxt,
                                  const uint64_t Size) WASMEDGE_CAPI_NOEXCEPT;

/// Get the setting of the stack size limit of execution.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to get the maximum stack size
/// setting.
///
/// \returns the stack size limit in bytes (0 for the engine default).
WASMEDGE_CAPI_EXPORT extern uint64_t WasmEdge_ConfigureGetMaxStackSize(
    const WasmEdge_ConfigureContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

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

/// Set the option of enabling/disabling AF_UNIX support in the WASI socket.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to set the boolean value.
/// \param EnableAFUNIX the boolean value to determine to enable
/// the AF_UNIX support in the WASI socket or not.
WASMEDGE_CAPI_EXPORT extern void WasmEdge_ConfigureSetAllowAFUNIX(
    WasmEdge_ConfigureContext *Cxt,
    const bool EnableAFUNIX) WASMEDGE_CAPI_NOEXCEPT;

/// Get the AllowAFUNIX option.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to get the boolean value.
///
/// \returns the boolean value to determine to enable AF_UNIX support in the
/// WASI socket or not.
WASMEDGE_CAPI_EXPORT extern bool WasmEdge_ConfigureIsAllowAFUNIX(
    const WasmEdge_ConfigureContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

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

/// Set the dump IR option of the AOT compiler.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to set the boolean value.
/// \param IsDump the boolean value to determine to dump IR or not when
/// compilation in AOT compiler.
WASMEDGE_CAPI_EXPORT extern void
WasmEdge_ConfigureCompilerSetDumpIR(WasmEdge_ConfigureContext *Cxt,
                                    const bool IsDump) WASMEDGE_CAPI_NOEXCEPT;

/// Get the dump IR option of the AOT compiler.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to get the boolean value.
///
/// \returns the boolean value to determine to dump IR or not when compilation
/// in AOT compiler.
WASMEDGE_CAPI_EXPORT extern bool WasmEdge_ConfigureCompilerIsDumpIR(
    const WasmEdge_ConfigureContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// Set the generic binary option of the AOT compiler.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to set the boolean value.
/// \param IsGeneric the boolean value to determine to generate the generic
/// binary or not during compilation in the AOT compiler.
WASMEDGE_CAPI_EXPORT extern void WasmEdge_ConfigureCompilerSetGenericBinary(
    WasmEdge_ConfigureContext *Cxt,
    const bool IsGeneric) WASMEDGE_CAPI_NOEXCEPT;

/// Get the generic binary option of the AOT compiler.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to get the boolean value.
///
/// \returns the boolean value to determine to generate the generic binary or
/// not during compilation in the AOT compiler.
WASMEDGE_CAPI_EXPORT extern bool WasmEdge_ConfigureCompilerIsGenericBinary(
    const WasmEdge_ConfigureContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// Set the interruptible option of the AOT compiler.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to set the boolean value.
/// \param IsInterruptible the boolean value to determine to generate
/// interruptible binary or not during compilation in the AOT compiler.
WASMEDGE_CAPI_EXPORT extern void WasmEdge_ConfigureCompilerSetInterruptible(
    WasmEdge_ConfigureContext *Cxt,
    const bool IsInterruptible) WASMEDGE_CAPI_NOEXCEPT;

/// Get the interruptible option of the AOT compiler.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to get the boolean value.
///
/// \returns the boolean value to determine to generate interruptible binary or
/// not during compilation in the AOT compiler.
WASMEDGE_CAPI_EXPORT extern bool WasmEdge_ConfigureCompilerIsInterruptible(
    const WasmEdge_ConfigureContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// Set the debug info option of the AOT compiler and the JIT.
///
/// When set, the AOT compiler, the JIT, and the lazy JIT translate the DWARF
/// sections of the module into native debug info for source-level debugging.
/// The option needs a WasmEdge built with LLVM, and it works on Linux, macOS,
/// and Windows. On Windows, and on macOS with LLVM 14 or older, the JIT and
/// the lazy JIT cannot give the debugger debug info, so they ignore the option
/// with a warning. The AOT compiler keeps the debug info only in the native
/// shared library output. On macOS, the debug
/// info stays in an object file next to the library. Its name is the library
/// path without its extension, a dot, ten random hexadecimal digits, and
/// ".o", for example "app.0123456789.o" for "app.dylib". With the
/// universal wasm output format, the option is ignored with a warning, and the
/// output keeps only the wasm DWARF sections of the input. Use it
/// with WasmEdge_CompilerOptimizationLevel_Og to get optimized code that a
/// debugger can still inspect. The JIT and the lazy JIT remove their code
/// from the debugger when they are destroyed. The option is a development aid
/// for trusted modules: the DWARF sections go to the LLVM DWARF parser.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to set the boolean value.
/// \param IsDebugInfo the boolean value to determine to generate native debug
/// info from the DWARF sections of the module during compilation.
WASMEDGE_CAPI_EXPORT extern void WasmEdge_ConfigureCompilerSetDebugInfo(
    WasmEdge_ConfigureContext *Cxt,
    const bool IsDebugInfo) WASMEDGE_CAPI_NOEXCEPT;

/// Get the debug info option of the AOT compiler and the JIT.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to get the boolean value.
///
/// \returns the boolean value to determine to generate native debug info or
/// not during compilation.
WASMEDGE_CAPI_EXPORT extern bool WasmEdge_ConfigureCompilerIsDebugInfo(
    const WasmEdge_ConfigureContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// Set the instruction counting option for the statistics.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to set the boolean value.
/// \param IsCount the boolean value to determine to support instruction
/// counting during execution or not after compilation by the AOT compiler.
WASMEDGE_CAPI_EXPORT extern void
WasmEdge_ConfigureStatisticsSetInstructionCounting(
    WasmEdge_ConfigureContext *Cxt, const bool IsCount) WASMEDGE_CAPI_NOEXCEPT;

/// Get the instruction counting option for the statistics.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to get the boolean value.
///
/// \returns the boolean value to determine to support instruction counting when
/// execution or not after compilation by the AOT compiler.
WASMEDGE_CAPI_EXPORT extern bool
WasmEdge_ConfigureStatisticsIsInstructionCounting(
    const WasmEdge_ConfigureContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// Set the cost measuring option for the statistics.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to set the boolean value.
/// \param IsMeasure the boolean value to determine to support cost measuring
/// during execution or not after compilation by the AOT compiler.
WASMEDGE_CAPI_EXPORT extern void WasmEdge_ConfigureStatisticsSetCostMeasuring(
    WasmEdge_ConfigureContext *Cxt,
    const bool IsMeasure) WASMEDGE_CAPI_NOEXCEPT;

/// Get the cost measuring option for the statistics.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to get the boolean value.
///
/// \returns the boolean value to determine to support cost measuring when
/// execution or not after compilation by the AOT compiler.
WASMEDGE_CAPI_EXPORT extern bool WasmEdge_ConfigureStatisticsIsCostMeasuring(
    const WasmEdge_ConfigureContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// Set the time measuring option for the statistics.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to set the boolean value.
/// \param IsMeasure the boolean value to determine to support time measuring
/// during execution or not after compilation by the AOT compiler.
WASMEDGE_CAPI_EXPORT extern void WasmEdge_ConfigureStatisticsSetTimeMeasuring(
    WasmEdge_ConfigureContext *Cxt,
    const bool IsMeasure) WASMEDGE_CAPI_NOEXCEPT;

/// Get the time measuring option for the statistics.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to get the boolean value.
///
/// \returns the boolean value to determine to support time measuring when
/// execution or not after compilation by the AOT compiler.
WASMEDGE_CAPI_EXPORT extern bool WasmEdge_ConfigureStatisticsIsTimeMeasuring(
    const WasmEdge_ConfigureContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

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
