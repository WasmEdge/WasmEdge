// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/wasmedge_deprecated.h - WasmEdge C API -------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the deprecated functions in WasmEdge C API.
///
//===----------------------------------------------------------------------===//

#ifndef WASMEDGE_C_API_DEPRECATED_H
#define WASMEDGE_C_API_DEPRECATED_H

#include "wasmedge/wasmedge_basic.h"
#include "wasmedge/wasmedge_value.h"

#ifdef __cplusplus
extern "C" {
#endif

// >>>>>>>> WasmEdge AOT compiler functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

/// Compile the input WASM from the given buffer.
///
/// CAUTION: This function will be deprecated and replaced by
/// `WasmEdge_CompilerCompileFromBytes()` API in the future.
///
/// The compiler compiles the WASM from the given buffer for the
/// ahead-of-time mode and stores the result to the output file path.
///
/// \param Cxt the WasmEdge_CompilerContext.
/// \param InBuffer the input WASM binary buffer.
/// \param InBufferLen the length of the input WASM binary buffer.
/// \param OutPath the output WASM file path.
///
/// \returns WasmEdge_Result. Call `WasmEdge_ResultGetMessage` for the error
/// message.
WASMEDGE_CAPI_EXPORT extern WasmEdge_Result WasmEdge_CompilerCompileFromBuffer(
    WasmEdge_CompilerContext *Cxt, const uint8_t *InBuffer,
    const uint64_t InBufferLen, const char *OutPath) WASMEDGE_CAPI_NOEXCEPT;

// <<<<<<<< WasmEdge AOT compiler functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge VM functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

/// Register and instantiate WASM into the store in the VM from a buffer.
///
/// CAUTION: This function will be deprecated and replaced by
/// `WasmEdge_VMRegisterModuleFromBytes()` API in the future.
///
/// Load a WASM module from a buffer, and register all exported instances and
/// instantiate them into the store in the VM with their exported name and
/// module name.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_VMContext that contains the store.
/// \param ModuleName the WasmEdge_String of module name for all exported
/// instances.
/// \param Buf the buffer of WASM binary.
/// \param BufLen the length of the buffer.
///
/// \returns WasmEdge_Result. Call `WasmEdge_ResultGetMessage` for the error
/// message.
WASMEDGE_CAPI_EXPORT extern WasmEdge_Result WasmEdge_VMRegisterModuleFromBuffer(
    WasmEdge_VMContext *Cxt, const WasmEdge_String ModuleName,
    const uint8_t *Buf, const uint32_t BufLen) WASMEDGE_CAPI_NOEXCEPT;

/// Instantiate the WASM module from a buffer and invoke a function by name.
///
/// CAUTION: This function will be deprecated and replaced by
/// `WasmEdge_VMRunWasmFromBytes()` API in the future.
///
/// Invoke a WASM function rapidly.
/// Load and instantiate the WASM module from a buffer, and then invoke a
/// function by name and parameters. If the `Returns` buffer length is smaller
/// than the arity of the function, the overflowed return values will be
/// discarded.
/// After calling this function, a new anonymous module instance owned by the VM
/// is instantiated, and the old one will be destroyed.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_VMContext.
/// \param Buf the buffer of WASM binary.
/// \param BufLen the length of the buffer.
/// \param FuncName the function name WasmEdge_String.
/// \param Params the WasmEdge_Value buffer with the parameter values.
/// \param ParamLen the parameter buffer length.
/// \param [out] Returns the WasmEdge_Value buffer to fill the return values.
/// \param ReturnLen the return buffer length.
///
/// \returns WasmEdge_Result. Call `WasmEdge_ResultGetMessage` for the error
/// message.
WASMEDGE_CAPI_EXPORT extern WasmEdge_Result WasmEdge_VMRunWasmFromBuffer(
    WasmEdge_VMContext *Cxt, const uint8_t *Buf, const uint32_t BufLen,
    const WasmEdge_String FuncName, const WasmEdge_Value *Params,
    const uint32_t ParamLen, WasmEdge_Value *Returns,
    const uint32_t ReturnLen) WASMEDGE_CAPI_NOEXCEPT;

/// Instantiate the WASM module from a buffer and asynchronously invoke a
/// function by name.
///
/// CAUTION: This function will be deprecated and replaced by
/// `WasmEdge_VMAsyncRunWasmFromBytes()` API in the future.
///
/// Invoke a WASM function rapidly.
/// Load and instantiate the WASM module from a buffer, and then invoke a
/// function by name and parameters. If the `Returns` buffer length is smaller
/// than the arity of the function, the overflowed return values will be
/// discarded.
/// After calling this function, a new anonymous module instance owned by the VM
/// is instantiated, and the old one will be destroyed.
///
/// The caller owns the object and should call `WasmEdge_AsyncDelete` to destroy
/// it.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_VMContext.
/// \param Buf the buffer of WASM binary.
/// \param BufLen the length of the buffer.
/// \param FuncName the function name WasmEdge_String.
/// \param Params the WasmEdge_Value buffer with the parameter values.
/// \param ParamLen the parameter buffer length.
///
/// \returns WasmEdge_Async. Call `WasmEdge_AsyncGet` for the result, and call
/// `WasmEdge_AsyncDelete` to destroy this object.
WASMEDGE_CAPI_EXPORT extern WasmEdge_Async *WasmEdge_VMAsyncRunWasmFromBuffer(
    WasmEdge_VMContext *Cxt, const uint8_t *Buf, const uint32_t BufLen,
    const WasmEdge_String FuncName, const WasmEdge_Value *Params,
    const uint32_t ParamLen) WASMEDGE_CAPI_NOEXCEPT;

/// Load the WASM module from a buffer.
///
/// CAUTION: This function will be deprecated and replaced by
/// `WasmEdge_VMLoadWasmFromBytes()` API in the future.
///
/// This is the first step for step-by-step WASM function invocation.
/// Load and parse the WASM module from a buffer. You can then call
/// `WasmEdge_VMValidate` for the next step.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_VMContext.
/// \param Buf the buffer of WASM binary.
/// \param BufLen the length of the buffer.
///
/// \returns WasmEdge_Result. Call `WasmEdge_ResultGetMessage` for the error
/// message.
WASMEDGE_CAPI_EXPORT extern WasmEdge_Result
WasmEdge_VMLoadWasmFromBuffer(WasmEdge_VMContext *Cxt, const uint8_t *Buf,
                              const uint32_t BufLen) WASMEDGE_CAPI_NOEXCEPT;

/// Forcibly delete a registered module from the VM context.
///
/// CAUTION: This function is deprecated and replaced by
/// `WasmEdge_VMDeleteRegisteredModule()` API.
///
/// \param Cxt the WasmEdge_VMContext to delete the module from.
/// \param ModuleName the name of the module to delete.
WASMEDGE_CAPI_EXPORT extern void WasmEdge_VMForceDeleteRegisteredModule(
    const WasmEdge_VMContext *Cxt,
    const WasmEdge_String ModuleName) WASMEDGE_CAPI_NOEXCEPT;

// <<<<<<<< WasmEdge VM functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge Configure functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

/// Set the force interpreter mode execution option.
///
/// CAUTION: This function will be deprecated and replaced by
/// `WasmEdge_ConfigureSetRunMode()` API in the future. Use
/// `WasmEdge_ConfigureSetRunMode(Cxt, WasmEdge_RunMode_Interpreter)` instead.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to set the boolean value.
/// \param IsForceInterpreter the boolean value to determine to forcibly run
/// WASM in interpreter mode or not. Passing `false` is a no-op.
WASMEDGE_CAPI_EXPORT extern void WasmEdge_ConfigureSetForceInterpreter(
    WasmEdge_ConfigureContext *Cxt,
    const bool IsForceInterpreter) WASMEDGE_CAPI_NOEXCEPT;

/// Get the force interpreter mode execution option.
///
/// CAUTION: This function will be deprecated and replaced by
/// `WasmEdge_ConfigureGetRunMode()` API in the future. Use
/// `WasmEdge_ConfigureGetRunMode(Cxt) == WasmEdge_RunMode_Interpreter`
/// instead.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to get the boolean value.
///
/// \returns true when the configured run mode is interpreter; false otherwise.
WASMEDGE_CAPI_EXPORT extern bool WasmEdge_ConfigureIsForceInterpreter(
    const WasmEdge_ConfigureContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// Set the experimental WebAssembly text format input flag.
///
/// CAUTION: This function will be deprecated and replaced by
/// `WasmEdge_ConfigureSetFlag()` API in the future. Use
/// `WasmEdge_ConfigureSetFlag(Cxt, WasmEdge_ConfigureFlag_WAT, IsEnable)`
/// instead.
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
/// CAUTION: This function will be deprecated and replaced by
/// `WasmEdge_ConfigureGetFlag()` API in the future. Use
/// `WasmEdge_ConfigureGetFlag(Cxt, WasmEdge_ConfigureFlag_WAT)` instead.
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
/// CAUTION: This function will be deprecated and replaced by
/// `WasmEdge_ConfigureSetLimit()` API in the future. Use
/// `WasmEdge_ConfigureSetLimit(Cxt, WasmEdge_ConfigureLimit_MemoryPage, Page)`
/// instead.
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
/// CAUTION: This function will be deprecated and replaced by
/// `WasmEdge_ConfigureGetLimit()` API in the future. Use
/// `WasmEdge_ConfigureGetLimit(Cxt, WasmEdge_ConfigureLimit_MemoryPage)`
/// instead.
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
/// CAUTION: This function will be deprecated and replaced by
/// `WasmEdge_ConfigureSetLimit()` API in the future. Use
/// `WasmEdge_ConfigureSetLimit(Cxt, WasmEdge_ConfigureLimit_TableSize, Size)`
/// instead.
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
/// CAUTION: This function will be deprecated and replaced by
/// `WasmEdge_ConfigureGetLimit()` API in the future. Use
/// `WasmEdge_ConfigureGetLimit(Cxt, WasmEdge_ConfigureLimit_TableSize)`
/// instead.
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
/// CAUTION: This function will be deprecated and replaced by
/// `WasmEdge_ConfigureSetLimit()` API in the future. Use
/// `WasmEdge_ConfigureSetLimit(Cxt, WasmEdge_ConfigureLimit_StackSize, Size)`
/// instead.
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
/// CAUTION: This function will be deprecated and replaced by
/// `WasmEdge_ConfigureGetLimit()` API in the future. Use
/// `WasmEdge_ConfigureGetLimit(Cxt, WasmEdge_ConfigureLimit_StackSize)`
/// instead.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to get the maximum stack size
/// setting.
///
/// \returns the stack size limit in bytes (0 for the engine default).
WASMEDGE_CAPI_EXPORT extern uint64_t WasmEdge_ConfigureGetMaxStackSize(
    const WasmEdge_ConfigureContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// Set the option of enabling/disabling AF_UNIX support in the WASI socket.
///
/// CAUTION: This function will be deprecated and replaced by
/// `WasmEdge_ConfigureSetFlag()` API in the future. Use
/// `WasmEdge_ConfigureSetFlag(Cxt, WasmEdge_ConfigureFlag_AllowAFUNIX,
/// EnableAFUNIX)` instead.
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
/// CAUTION: This function will be deprecated and replaced by
/// `WasmEdge_ConfigureGetFlag()` API in the future. Use
/// `WasmEdge_ConfigureGetFlag(Cxt, WasmEdge_ConfigureFlag_AllowAFUNIX)`
/// instead.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to get the boolean value.
///
/// \returns the boolean value to determine to enable AF_UNIX support in the
/// WASI socket or not.
WASMEDGE_CAPI_EXPORT extern bool WasmEdge_ConfigureIsAllowAFUNIX(
    const WasmEdge_ConfigureContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// Set the dump IR option of the AOT compiler.
///
/// CAUTION: This function will be deprecated and replaced by
/// `WasmEdge_ConfigureSetFlag()` API in the future. Use
/// `WasmEdge_ConfigureSetFlag(Cxt, WasmEdge_ConfigureFlag_CompilerDumpIR,
/// IsDump)` instead.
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
/// CAUTION: This function will be deprecated and replaced by
/// `WasmEdge_ConfigureGetFlag()` API in the future. Use
/// `WasmEdge_ConfigureGetFlag(Cxt, WasmEdge_ConfigureFlag_CompilerDumpIR)`
/// instead.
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
/// CAUTION: This function will be deprecated and replaced by
/// `WasmEdge_ConfigureSetFlag()` API in the future. Use
/// `WasmEdge_ConfigureSetFlag(Cxt,
/// WasmEdge_ConfigureFlag_CompilerGenericBinary, IsGeneric)` instead.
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
/// CAUTION: This function will be deprecated and replaced by
/// `WasmEdge_ConfigureGetFlag()` API in the future. Use
/// `WasmEdge_ConfigureGetFlag(Cxt,
/// WasmEdge_ConfigureFlag_CompilerGenericBinary)` instead.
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
/// CAUTION: This function will be deprecated and replaced by
/// `WasmEdge_ConfigureSetFlag()` API in the future. Use
/// `WasmEdge_ConfigureSetFlag(Cxt,
/// WasmEdge_ConfigureFlag_CompilerInterruptible, IsInterruptible)` instead.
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
/// CAUTION: This function will be deprecated and replaced by
/// `WasmEdge_ConfigureGetFlag()` API in the future. Use
/// `WasmEdge_ConfigureGetFlag(Cxt,
/// WasmEdge_ConfigureFlag_CompilerInterruptible)` instead.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to get the boolean value.
///
/// \returns the boolean value to determine to generate interruptible binary or
/// not during compilation in the AOT compiler.
WASMEDGE_CAPI_EXPORT extern bool WasmEdge_ConfigureCompilerIsInterruptible(
    const WasmEdge_ConfigureContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// Set the instruction counting option for the statistics.
///
/// CAUTION: This function will be deprecated and replaced by
/// `WasmEdge_ConfigureSetFlag()` API in the future. Use
/// `WasmEdge_ConfigureSetFlag(Cxt,
/// WasmEdge_ConfigureFlag_StatisticsInstructionCounting, IsCount)` instead.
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
/// CAUTION: This function will be deprecated and replaced by
/// `WasmEdge_ConfigureGetFlag()` API in the future. Use
/// `WasmEdge_ConfigureGetFlag(Cxt,
/// WasmEdge_ConfigureFlag_StatisticsInstructionCounting)` instead.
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
/// CAUTION: This function will be deprecated and replaced by
/// `WasmEdge_ConfigureSetFlag()` API in the future. Use
/// `WasmEdge_ConfigureSetFlag(Cxt,
/// WasmEdge_ConfigureFlag_StatisticsCostMeasuring, IsMeasure)` instead.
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
/// CAUTION: This function will be deprecated and replaced by
/// `WasmEdge_ConfigureGetFlag()` API in the future. Use
/// `WasmEdge_ConfigureGetFlag(Cxt,
/// WasmEdge_ConfigureFlag_StatisticsCostMeasuring)` instead.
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
/// CAUTION: This function will be deprecated and replaced by
/// `WasmEdge_ConfigureSetFlag()` API in the future. Use
/// `WasmEdge_ConfigureSetFlag(Cxt,
/// WasmEdge_ConfigureFlag_StatisticsTimeMeasuring, IsMeasure)` instead.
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
/// CAUTION: This function will be deprecated and replaced by
/// `WasmEdge_ConfigureGetFlag()` API in the future. Use
/// `WasmEdge_ConfigureGetFlag(Cxt,
/// WasmEdge_ConfigureFlag_StatisticsTimeMeasuring)` instead.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ConfigureContext to get the boolean value.
///
/// \returns the boolean value to determine to support time measuring when
/// execution or not after compilation by the AOT compiler.
WASMEDGE_CAPI_EXPORT extern bool WasmEdge_ConfigureStatisticsIsTimeMeasuring(
    const WasmEdge_ConfigureContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

// <<<<<<<< WasmEdge Configure functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge module instance functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

/// Initialize the WasmEdge_ModuleInstanceContext for the wasmedge_process
/// specification.
///
/// CAUTION: The wasmedge_process plug-in is removed. This function has no
/// effect unless an external plug-in named `wasmedge_process` is loaded, and
/// will be deleted in the future.
///
/// This function will initialize the wasmedge_process host module with the
/// parameters.
///
/// \param AllowedCmds the allowed command list. NULL if the
/// length is 0.
/// \param CmdsLen the length of the allowed command list.
/// \param AllowAll the boolean value to allow all commands. `false` is
/// recommended. If this value is `true`, the allowed command list will not
/// be recorded and all commands can be executed by wasmedge_process.
WASMEDGE_CAPI_EXPORT extern void WasmEdge_ModuleInstanceInitWasmEdgeProcess(
    const char *const *AllowedCmds, const uint32_t CmdsLen,
    const bool AllowAll) WASMEDGE_CAPI_NOEXCEPT;

// <<<<<<<< WasmEdge module instance functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

#ifdef __cplusplus
} /// extern "C"
#endif

#endif /// WASMEDGE_C_API_DEPRECATED_H
