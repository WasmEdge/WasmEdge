// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/wasmedge_instance.h - WasmEdge C API ---------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains functions for runtime instances (module instance,
/// function instance, table instance, memory instance, tag instance, and global
/// instance) in WasmEdge C API.
///
//===----------------------------------------------------------------------===//

#ifndef WASMEDGE_C_API_INSTANCE_H
#define WASMEDGE_C_API_INSTANCE_H

#include "wasmedge/wasmedge_ast.h"
#include "wasmedge/wasmedge_basic.h"
#include "wasmedge/wasmedge_value.h"

#ifdef __cplusplus
extern "C" {
#endif

// >>>>>>>> WasmEdge module instance functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

/// Creation of the WasmEdge_ModuleInstanceContext.
///
/// Create a module instance context with exported module name for host
/// instances. Developers can use this API to create a module instance for
/// collecting host functions, tables, memories, tags, and globals.
/// The caller owns the object and should call `WasmEdge_ModuleInstanceDelete`
/// to destroy it.
///
/// The created module instance is mutable: host instances can be added through
/// the `WasmEdge_ModuleInstanceAdd*` APIs until its first registration in a
/// store or a VM, or its first use in an execution (e.g. one of its host
/// functions is invoked). After that it becomes finalized (immutable), and
/// subsequent `WasmEdge_ModuleInstanceAdd*` calls fail with
/// `WrongVMWorkflow`. A failed registration does not finalize it.
///
/// The creation also fails if the runtime cannot start its reference heap. A
/// later call tries again.
///
/// \param ModuleName the module name WasmEdge_String of this host module to
/// import.
///
/// \returns pointer to context, NULL if failed.
WASMEDGE_CAPI_EXPORT extern WasmEdge_ModuleInstanceContext *
WasmEdge_ModuleInstanceCreate(const WasmEdge_String ModuleName)
    WASMEDGE_CAPI_NOEXCEPT;

/// Creation of the WasmEdge_ModuleInstanceContext with host data.
///
/// Create a module instance context with exported module name, host data, and
/// host data finalizer for host instances. Developers can use this API to
/// create a module instance for collecting host functions, tables, memories,
/// tags, and globals. When this module instance is destroyed, the host data
/// finalizer will be invoked. The caller owns the object and should call
/// `WasmEdge_ModuleInstanceDelete` to destroy it.
///
/// The created module instance is mutable: host instances can be added through
/// the `WasmEdge_ModuleInstanceAdd*` APIs until its first registration in a
/// store or a VM, or its first use in an execution (e.g. one of its host
/// functions is invoked). After that it becomes finalized (immutable), and
/// subsequent `WasmEdge_ModuleInstanceAdd*` calls fail with
/// `WrongVMWorkflow`. A failed registration does not finalize it.
///
/// The creation also fails if the runtime cannot start its reference heap. A
/// later call tries again.
///
/// \param ModuleName the module name WasmEdge_String of this host module to
/// import.
/// \param HostData the host data to set for the module instance. When calling
/// the finalizer, this pointer will be passed as the argument to the finalizer
/// function.
/// \param Finalizer the function to finalize the host data. It can run on any
/// thread that drops the last thing that keeps the instance, for example the
/// thread that ends the last importer. It can start executions, but it cannot
/// wait for an asynchronous one, and it cannot reset or delete a VM or delete
/// an executor. It must not wait for work of the host that needs the finalizer
/// to return first. In this version, a delete during a call by name of a VM
/// can leave the instance in memory, and then the finalizer does not run.
///
/// \returns pointer to context, NULL if failed.
WASMEDGE_CAPI_EXPORT extern WasmEdge_ModuleInstanceContext *
WasmEdge_ModuleInstanceCreateWithData(const WasmEdge_String ModuleName,
                                      void *HostData, void (*Finalizer)(void *))
    WASMEDGE_CAPI_NOEXCEPT;

/// Creation of the WasmEdge_ModuleInstanceContext for the WASI specification.
///
/// This function will create a WASI host module that contains the WASI host
/// functions and initialize it. The caller owns the object and should call
/// `WasmEdge_ModuleInstanceDelete` to destroy it.
///
/// The creation also fails if the runtime cannot start its reference heap. A
/// later call tries again.
///
/// \param Args the command line arguments. The first argument suggests being
/// the program name. NULL if the length is 0.
/// \param ArgLen the length of the command line arguments.
/// \param Envs the environment variables in the format `ENV=VALUE`. NULL if the
/// length is 0.
/// \param EnvLen the length of the environment variables.
/// \param Preopens the directory paths to preopen. String format in
/// `GUEST_PATH:HOST_PATH` means the path mapping, or the same path will be
/// mapped. Use `GUEST_PATH::HOST_PATH` if a path contains `:`. NULL if the
/// length is 0.
/// \param PreopenLen the length of the directory paths to preopen.
///
/// \returns pointer to context, NULL if failed.
WASMEDGE_CAPI_EXPORT extern WasmEdge_ModuleInstanceContext *
WasmEdge_ModuleInstanceCreateWASI(
    const char *const *Args, const uint32_t ArgLen, const char *const *Envs,
    const uint32_t EnvLen, const char *const *Preopens,
    const uint32_t PreopenLen) WASMEDGE_CAPI_NOEXCEPT;

/// Same as WasmEdge_ModuleInstanceCreateWASI but with extended support for
/// File Descriptors
///
/// The creation also fails if the runtime cannot start its reference heap. A
/// later call tries again.
///
/// \param StdInFd  File descriptor to be mapped to WASI `stdin`.
/// \param StdOutFd File descriptor to be mapped to WASI `stdout`.
/// \param StdErrFd File descriptor to be mapped to WASI `stderr`.
/// \returns pointer to context, NULL if failed.
WASMEDGE_CAPI_EXPORT extern WasmEdge_ModuleInstanceContext *
WasmEdge_ModuleInstanceCreateWASIWithFds(
    const char *const *Args, const uint32_t ArgLen, const char *const *Envs,
    const uint32_t EnvLen, const char *const *Preopens,
    const uint32_t PreopenLen, const int32_t StdInFd, const int32_t StdOutFd,
    const int32_t StdErrFd) WASMEDGE_CAPI_NOEXCEPT;
/// Initialize the WasmEdge_ModuleInstanceContext for the WASI specification.
///
/// This function will initialize the WASI host module with the parameters.
///
/// \param Cxt the WasmEdge_ModuleInstanceContext of WASI import object.
/// \param Args the command line arguments. The first argument suggests being
/// the program name. NULL if the length is 0.
/// \param ArgLen the length of the command line arguments.
/// \param Envs the environment variables in the format `ENV=VALUE`. NULL if the
/// length is 0.
/// \param EnvLen the length of the environment variables.
/// \param Preopens the directory paths to preopen. String format in
/// `GUEST_PATH:HOST_PATH` means the path mapping, or the same path will be
/// mapped. Use `GUEST_PATH::HOST_PATH` if a path contains `:`. NULL if the
/// length is 0.
/// \param PreopenLen the length of the directory paths to preopen.
WASMEDGE_CAPI_EXPORT extern void WasmEdge_ModuleInstanceInitWASI(
    WasmEdge_ModuleInstanceContext *Cxt, const char *const *Args,
    const uint32_t ArgLen, const char *const *Envs, const uint32_t EnvLen,
    const char *const *Preopens,
    const uint32_t PreopenLen) WASMEDGE_CAPI_NOEXCEPT;

/// Same as WasmEdge_ModuleInstanceInitWASI but with extended support for File
/// Descriptors
///
/// \param StdInFd  File descriptor to be mapped to WASI `stdin`.
/// \param StdOutFd File descriptor to be mapped to WASI `stdout`.
/// \param StdErrFd File descriptor to be mapped to WASI `stderr`.
WASMEDGE_CAPI_EXPORT extern void WasmEdge_ModuleInstanceInitWASIWithFds(
    WasmEdge_ModuleInstanceContext *Cxt, const char *const *Args,
    const uint32_t ArgLen, const char *const *Envs, const uint32_t EnvLen,
    const char *const *Preopens, const uint32_t PreopenLen,
    const int32_t StdInFd, const int32_t StdOutFd,
    const int32_t StdErrFd) WASMEDGE_CAPI_NOEXCEPT;

/// Get the WASI exit code.
///
/// This function will return the exit code after running the "_start" function
/// of a `wasm32-wasi` program.
///
/// \param Cxt the WasmEdge_ModuleInstanceContext of WASI import object.
///
/// \returns the exit code after executing the "_start" function. Return
/// `EXIT_FAILURE` if the `Cxt` is NULL or not a WASI host module.
WASMEDGE_CAPI_EXPORT extern uint32_t WasmEdge_ModuleInstanceWASIGetExitCode(
    const WasmEdge_ModuleInstanceContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// Get the native handler from the WASI mapped FD/Handler.
///
/// This function will return the raw FD/Handler from a given mapped Fd
/// or Handler.
///
/// \param Cxt the WasmEdge_ModuleInstanceContext of WASI import object.
/// \param Fd the WASI mapped Fd.
/// \param [out] NativeHandler the raw Fd/Handler.
///
/// \returns the error code. Return `0` if the Native Handler is found.
/// Return `1` if the `Cxt` is `NULL`.
/// Return `2` if the given mapped Fd/handler is not found.
WASMEDGE_CAPI_EXPORT extern uint32_t
WasmEdge_ModuleInstanceWASIGetNativeHandler(
    const WasmEdge_ModuleInstanceContext *Cxt, int32_t Fd,
    uint64_t *NativeHandler) WASMEDGE_CAPI_NOEXCEPT;

/// Get the export module name of a module instance.
///
/// The returned string object is linked to the module name of the module
/// instance, and the caller should __NOT__ call the `WasmEdge_StringDelete`.
///
/// \param Cxt the WasmEdge_ModuleInstanceContext.
///
/// \returns string object. Length will be 0 and Buf will be NULL if failed.
WASMEDGE_CAPI_EXPORT extern WasmEdge_String
WasmEdge_ModuleInstanceGetModuleName(const WasmEdge_ModuleInstanceContext *Cxt)
    WASMEDGE_CAPI_NOEXCEPT;

/// Get the host data set for the module instance during creation.
///
/// The returned data is owned by the module instance, and will be passed to
/// the finalizer during deletion of this module instance.
///
/// \param Cxt the WasmEdge_ModuleInstanceContext.
///
/// \returns host data. NULL if the module instance context is NULL or no host
/// data is set for the module instance.
WASMEDGE_CAPI_EXPORT extern void *WasmEdge_ModuleInstanceGetHostData(
    const WasmEdge_ModuleInstanceContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// Get the exported function instance context of a module instance.
///
/// The result function instance context links to the function instance in the
/// module instance context and owned by the module instance context, and the
/// caller should __NOT__ call the `WasmEdge_FunctionInstanceDelete`.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ModuleInstanceContext.
/// \param Name the function name WasmEdge_String.
///
/// \returns pointer to the function instance context. NULL if not found.
WASMEDGE_CAPI_EXPORT extern WasmEdge_FunctionInstanceContext *
WasmEdge_ModuleInstanceFindFunction(const WasmEdge_ModuleInstanceContext *Cxt,
                                    const WasmEdge_String Name)
    WASMEDGE_CAPI_NOEXCEPT;

/// Get the exported table instance context of a module instance.
///
/// The result table instance context links to the table instance in the module
/// instance context and owned by the module instance context, and the caller
/// should __NOT__ call the `WasmEdge_TableInstanceDelete`.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ModuleInstanceContext.
/// \param Name the table name WasmEdge_String.
///
/// \returns pointer to the table instance context. NULL if not found.
WASMEDGE_CAPI_EXPORT extern WasmEdge_TableInstanceContext *
WasmEdge_ModuleInstanceFindTable(const WasmEdge_ModuleInstanceContext *Cxt,
                                 const WasmEdge_String Name)
    WASMEDGE_CAPI_NOEXCEPT;

/// Get the exported memory instance context of a module instance.
///
/// The result memory instance context links to the memory instance in the
/// module instance context and owned by the module instance context, and the
/// caller should __NOT__ call the `WasmEdge_MemoryInstanceDelete`.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ModuleInstanceContext.
/// \param Name the memory name WasmEdge_String.
///
/// \returns pointer to the memory instance context. NULL if not found.
WASMEDGE_CAPI_EXPORT extern WasmEdge_MemoryInstanceContext *
WasmEdge_ModuleInstanceFindMemory(const WasmEdge_ModuleInstanceContext *Cxt,
                                  const WasmEdge_String Name)
    WASMEDGE_CAPI_NOEXCEPT;

/// Get the exported tag instance context of a module instance.
///
/// The result tag instance context links to the tag instance in the
/// module instance context and owned by the module instance context.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ModuleInstanceContext.
/// \param Name the tag name WasmEdge_String.
///
/// \returns pointer to the tag instance context. NULL if not found.
WASMEDGE_CAPI_EXPORT extern WasmEdge_TagInstanceContext *
WasmEdge_ModuleInstanceFindTag(const WasmEdge_ModuleInstanceContext *Cxt,
                               const WasmEdge_String Name)
    WASMEDGE_CAPI_NOEXCEPT;

/// Get the exported global instance context of a module instance.
///
/// The result global instance context links to the global instance in the
/// module instance context and owned by the module instance context, and the
/// caller should __NOT__ call the `WasmEdge_GlobalInstanceDelete`.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ModuleInstanceContext.
/// \param Name the global name WasmEdge_String.
///
/// \returns pointer to the global instance context. NULL if not found.
WASMEDGE_CAPI_EXPORT extern WasmEdge_GlobalInstanceContext *
WasmEdge_ModuleInstanceFindGlobal(const WasmEdge_ModuleInstanceContext *Cxt,
                                  const WasmEdge_String Name)
    WASMEDGE_CAPI_NOEXCEPT;

/// Get the length of exported function list of a module instance.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ModuleInstanceContext.
///
/// \returns length of the exported function list.
WASMEDGE_CAPI_EXPORT extern uint32_t WasmEdge_ModuleInstanceListFunctionLength(
    const WasmEdge_ModuleInstanceContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// List the exported function names of a module instance.
///
/// The returned function names stored in the `Names` array are linked to the
/// exported names of functions of the module instance context, and the caller
/// should __NOT__ call the `WasmEdge_StringDelete`.
/// If the `Names` buffer length is smaller than the result of the exported
/// function list size, the overflowed return values will be discarded.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ModuleInstanceContext.
/// \param [out] Names the output WasmEdge_String buffer of the function names.
/// \param Len the buffer length.
///
/// \returns actual exported function list size.
WASMEDGE_CAPI_EXPORT extern uint32_t
WasmEdge_ModuleInstanceListFunction(const WasmEdge_ModuleInstanceContext *Cxt,
                                    WasmEdge_String *Names,
                                    const uint32_t Len) WASMEDGE_CAPI_NOEXCEPT;

/// Get the length of exported table list of a module instance.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ModuleInstanceContext.
///
/// \returns length of the exported table list.
WASMEDGE_CAPI_EXPORT extern uint32_t WasmEdge_ModuleInstanceListTableLength(
    const WasmEdge_ModuleInstanceContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// List the exported table names of a module instance.
///
/// The returned table names stored in the `Names` array are linked to the
/// exported names of tables of the module instance context, and the caller
/// should __NOT__ call the `WasmEdge_StringDelete`.
/// If the `Names` buffer length is smaller than the result of the exported
/// table list size, the overflowed return values will be discarded.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ModuleInstanceContext.
/// \param [out] Names the output WasmEdge_String buffer of the table names.
/// \param Len the buffer length.
///
/// \returns actual exported table list size.
WASMEDGE_CAPI_EXPORT extern uint32_t
WasmEdge_ModuleInstanceListTable(const WasmEdge_ModuleInstanceContext *Cxt,
                                 WasmEdge_String *Names,
                                 const uint32_t Len) WASMEDGE_CAPI_NOEXCEPT;

/// Get the length of exported memory list of a module instance.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ModuleInstanceContext.
///
/// \returns length of the exported memory list.
WASMEDGE_CAPI_EXPORT extern uint32_t WasmEdge_ModuleInstanceListMemoryLength(
    const WasmEdge_ModuleInstanceContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// List the exported memory names of a module instance.
///
/// The returned memory names stored in the `Names` array are linked to the
/// exported names of memories of the module instance context, and the caller
/// should __NOT__ call the `WasmEdge_StringDelete`.
/// If the `Names` buffer length is smaller than the result of the exported
/// memory list size, the overflowed return values will be discarded.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ModuleInstanceContext.
/// \param [out] Names the output WasmEdge_String buffer of the memory names.
/// \param Len the buffer length.
///
/// \returns actual exported memory list size.
WASMEDGE_CAPI_EXPORT extern uint32_t
WasmEdge_ModuleInstanceListMemory(const WasmEdge_ModuleInstanceContext *Cxt,
                                  WasmEdge_String *Names,
                                  const uint32_t Len) WASMEDGE_CAPI_NOEXCEPT;

/// Get the length of exported tag list of a module instance.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ModuleInstanceContext.
///
/// \returns length of the exported tag list.
WASMEDGE_CAPI_EXPORT extern uint32_t WasmEdge_ModuleInstanceListTagLength(
    const WasmEdge_ModuleInstanceContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// List the exported tag names of a module instance.
///
/// The returned tag names stored in the `Names` array are linked to the
/// exported names of tags of the module instance context, and the caller
/// should __NOT__ call the `WasmEdge_StringDelete`.
/// If the `Names` buffer length is smaller than the result of the exported
/// tag list size, the overflowed return values will be discarded.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ModuleInstanceContext.
/// \param [out] Names the output WasmEdge_String buffer of the tag names.
/// \param Len the buffer length.
///
/// \returns actual exported tag list size.
WASMEDGE_CAPI_EXPORT extern uint32_t
WasmEdge_ModuleInstanceListTag(const WasmEdge_ModuleInstanceContext *Cxt,
                               WasmEdge_String *Names,
                               const uint32_t Len) WASMEDGE_CAPI_NOEXCEPT;

/// Get the length of exported global list of a module instance.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ModuleInstanceContext.
///
/// \returns length of the exported global list.
WASMEDGE_CAPI_EXPORT extern uint32_t WasmEdge_ModuleInstanceListGlobalLength(
    const WasmEdge_ModuleInstanceContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// List the exported global names of a module instance.
///
/// The returned global names stored in the `Names` array are linked to the
/// exported names of globals of the module instance context, and the caller
/// should __NOT__ call the `WasmEdge_StringDelete`.
/// If the `Names` buffer length is smaller than the result of the exported
/// global list size, the overflowed return values will be discarded.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ModuleInstanceContext.
/// \param [out] Names the output WasmEdge_String buffer of the global names.
/// \param Len the buffer length.
///
/// \returns actual exported global list size.
WASMEDGE_CAPI_EXPORT extern uint32_t
WasmEdge_ModuleInstanceListGlobal(const WasmEdge_ModuleInstanceContext *Cxt,
                                  WasmEdge_String *Names,
                                  const uint32_t Len) WASMEDGE_CAPI_NOEXCEPT;

/// Add a function instance context to a WasmEdge_ModuleInstanceContext.
///
/// On success, export and move the ownership of the function instance into the
/// module instance; the caller should __NOT__ access or destroy the function
/// instance context afterwards. On failure, the ownership is __NOT__ taken: the
/// caller still owns the function instance context and is responsible for
/// destroying it.
///
/// This function will fail with `WrongVMWorkflow` if the module instance has
/// already been finalized and become immutable. Its first registration in a
/// store or a VM finalizes it, and so does its first use in an execution.
///
/// If `FuncCxt` is NULL, for example because the function instance could not
/// be created, this function returns `WrongVMWorkflow`. If a module instance
/// that is not finalized cannot add the function instance, it records the
/// failure, or `WrongInstanceAddress` for a NULL `FuncCxt`. A finalized module
/// instance records nothing. A plugin module with a recorded failure is not
/// used.
///
/// The function has two more refusals. In both, the caller still owns the
/// function instance context. The first refusal is for a misuse: the caller
/// must not use the module instance context after
/// `WasmEdge_ModuleInstanceDelete`. The runtime detects this only while the
/// instance still exists. Then, for an instance that is not finalized, this
/// function returns `ModuleReleased` and records nothing. If the type of the
/// function does not match its type in the module instance, this function
/// returns `TypeMismatch`, and the module instance records the failure. This
/// happens if a type index in the type of the function names another type in
/// the module instance.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ModuleInstanceContext to add the function instance.
/// \param Name the export function name WasmEdge_String.
/// \param FuncCxt the WasmEdge_FunctionInstanceContext to add.
///
/// \returns WasmEdge_Result. Call `WasmEdge_ResultOK` to check the value.
WASMEDGE_CAPI_EXPORT extern WasmEdge_Result WasmEdge_ModuleInstanceAddFunction(
    WasmEdge_ModuleInstanceContext *Cxt, const WasmEdge_String Name,
    WasmEdge_FunctionInstanceContext *FuncCxt) WASMEDGE_CAPI_NOEXCEPT;

/// Add a table instance context to a WasmEdge_ModuleInstanceContext.
///
/// On success, export and move the ownership of the table instance into the
/// module instance; the caller should __NOT__ access or destroy the table
/// instance context afterwards. On failure, the ownership is __NOT__ taken: the
/// caller still owns the table instance context and is responsible for
/// destroying it.
///
/// This function will fail with `WrongVMWorkflow` if the module instance has
/// already been finalized and become immutable. Its first registration in a
/// store or a VM finalizes it, and so does its first use in an execution.
///
/// This function is thread-safe.
///
/// No other thread can use the table instance context before this call returns,
/// not even through a getter or a setter.
///
/// \param Cxt the WasmEdge_ModuleInstanceContext to add the table instance.
/// \param Name the export table name WasmEdge_String.
/// \param TableCxt the WasmEdge_TableInstanceContext to add.
///
/// \returns WasmEdge_Result. Call `WasmEdge_ResultOK` to check the value.
WASMEDGE_CAPI_EXPORT extern WasmEdge_Result WasmEdge_ModuleInstanceAddTable(
    WasmEdge_ModuleInstanceContext *Cxt, const WasmEdge_String Name,
    WasmEdge_TableInstanceContext *TableCxt) WASMEDGE_CAPI_NOEXCEPT;

/// Add a memory instance context to a WasmEdge_ModuleInstanceContext.
///
/// On success, export and move the ownership of the memory instance into the
/// module instance; the caller should __NOT__ access or destroy the memory
/// instance context afterwards. On failure, the ownership is __NOT__ taken: the
/// caller still owns the memory instance context and is responsible for
/// destroying it.
///
/// This function will fail with `WrongVMWorkflow` if the module instance has
/// already been finalized and become immutable. Its first registration in a
/// store or a VM finalizes it, and so does its first use in an execution.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ModuleInstanceContext to add the memory instance.
/// \param Name the export memory name WasmEdge_String.
/// \param MemoryCxt the WasmEdge_MemoryInstanceContext to add.
///
/// \returns WasmEdge_Result. Call `WasmEdge_ResultOK` to check the value.
WASMEDGE_CAPI_EXPORT extern WasmEdge_Result WasmEdge_ModuleInstanceAddMemory(
    WasmEdge_ModuleInstanceContext *Cxt, const WasmEdge_String Name,
    WasmEdge_MemoryInstanceContext *MemoryCxt) WASMEDGE_CAPI_NOEXCEPT;

/// Add a global instance context to a WasmEdge_ModuleInstanceContext.
///
/// On success, export and move the ownership of the global instance into the
/// module instance; the caller should __NOT__ access or destroy the global
/// instance context afterwards. On failure, the ownership is __NOT__ taken: the
/// caller still owns the global instance context and is responsible for
/// destroying it.
///
/// This function will fail with `WrongVMWorkflow` if the module instance has
/// already been finalized and become immutable. Its first registration in a
/// store or a VM finalizes it, and so does its first use in an execution.
///
/// This function is thread-safe.
///
/// No other thread can use the global instance context before this call
/// returns, not even through a getter or a setter.
///
/// \param Cxt the WasmEdge_ModuleInstanceContext to add the global instance.
/// \param Name the export global name WasmEdge_String.
/// \param GlobalCxt the WasmEdge_GlobalInstanceContext to add.
///
/// \returns WasmEdge_Result. Call `WasmEdge_ResultOK` to check the value.
WASMEDGE_CAPI_EXPORT extern WasmEdge_Result WasmEdge_ModuleInstanceAddGlobal(
    WasmEdge_ModuleInstanceContext *Cxt, const WasmEdge_String Name,
    WasmEdge_GlobalInstanceContext *GlobalCxt) WASMEDGE_CAPI_NOEXCEPT;

/// Deletion of the WasmEdge_ModuleInstanceContext.
///
/// After calling this function, the context will be destroyed and should
/// __NOT__ be used.
/// If the module instance has been registered in one or more store contexts,
/// it will be automatically unregistered.
/// The instance can live on after this call. An importer of the instance, or an
/// execution of one of its functions that `WasmEdge_ExecutorAsyncInvoke`
/// started, keeps it until the importer or the execution ends. The finalizer
/// runs only then.
///
/// The runtime can also still reference the instance if a reference to one of
/// its functions or tags left it, for example to the host or to a table of
/// another module instance. In this version, such an instance stays in memory
/// until the process exits, and its finalizer does not run. The same applies to
/// each instance that it imports from, also if no reference left that instance.
/// A later version frees these instances when it collects modules, and their
/// finalizers run only then.
///
/// In this version, if you delete the instance during a call by name of a VM
/// that runs it, the instance can stay in memory. Its finalizer then does not
/// run.
///
/// \param Cxt the WasmEdge_ModuleInstanceContext to destroy.
WASMEDGE_CAPI_EXPORT extern void WasmEdge_ModuleInstanceDelete(
    WasmEdge_ModuleInstanceContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

// <<<<<<<< WasmEdge module instance functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge function instance functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

/// Body of a host function.
///
/// The references in `Params` are valid until the host function returns.
///
/// The runtime takes the references in `Returns` after the host function
/// returns. Until then, something must keep each struct and each array in it
/// alive: an argument in `Params`, or a retention that no other thread
/// releases. See `WasmEdge_ExecutorReleaseRef`. The host function can release
/// its own retention before it returns. It must not give a reference that only
/// a WasmEdge_Async owns and delete that object, and it must not let a host
/// function in a nested execution release the only retention.
typedef WasmEdge_Result (*WasmEdge_HostFunc_t)(
    void *Data, const WasmEdge_CallingFrameContext *CallFrameCxt,
    const WasmEdge_Value *Params, WasmEdge_Value *Returns);
/// Creation of the WasmEdge_FunctionInstanceContext for host functions.
///
/// The caller owns the object and should call `WasmEdge_FunctionInstanceDelete`
/// to destroy it if the returned object is not added to a
/// `WasmEdge_ModuleInstanceContext`. The following is an example of creating a
/// host function context.
/// ```c
/// WasmEdge_Result FuncAdd(void *Data,
///                         const WasmEdge_CallingFrameContext *CallFrameCxt,
///                         const WasmEdge_Value *In, WasmEdge_Value *Out) {
///   // Function to return A + B.
///   int32_t A = WasmEdge_ValueGetI32(In[0]);
///   int32_t B = WasmEdge_ValueGetI32(In[1]);
///   Out[0] = WasmEdge_ValueGenI32(A + B);
///   // Return execution status
///   return WasmEdge_Result_Success;
/// }
///
/// WasmEdge_ValType Params[2] = {WasmEdge_ValTypeGenI32(),
///                               WasmEdge_ValTypeGenI32()};
/// WasmEdge_ValType Returns[1] = {WasmEdge_ValTypeGenI32()};
/// WasmEdge_FunctionTypeContext *FuncType =
///     WasmEdge_FunctionTypeCreate(Params, 2, Returns, 1);
/// WasmEdge_FunctionInstanceContext *HostFunc =
///     WasmEdge_FunctionInstanceCreate(FuncType, FuncAdd, NULL, 0);
/// WasmEdge_FunctionTypeDelete(FuncType);
/// ...
/// ```
///
/// A function instance that no module instance owns is standalone. Add it to a
/// module instance before any other thread uses it, or a reference to it. A
/// retained function reference does not keep a standalone function instance.
///
/// The creation also fails if the runtime cannot start its reference heap. A
/// later call tries again.
///
/// \param Type the function type context to describe the host function
/// signature.
/// \param HostFunc the host function pointer. The host function signature must
/// be as follows:
/// ```c
/// typedef WasmEdge_Result (*WasmEdge_HostFunc_t)(
///     void *Data,
///     const WasmEdge_CallingFrameContext *CallFrameCxt,
///     const WasmEdge_Value *Params,
///     WasmEdge_Value *Returns);
/// ```
/// The `Params` array has a length guaranteed to be the same as the parameter
/// types in the `Type`. The `Returns` array has a length guaranteed to be the
/// same as the result types in the `Type`. The return value is
/// `WasmEdge_Result` for the execution status.
/// \param Data the additional object, such as the pointer to a data structure,
/// to set to this host function context. The caller should guarantee the
/// lifetime of the object. NULL if the additional data object is not needed.
/// \param Cost the function cost in statistics. Pass 0 if the calculation is
/// not needed.
///
/// \returns pointer to context, NULL if failed.
WASMEDGE_CAPI_EXPORT extern WasmEdge_FunctionInstanceContext *
WasmEdge_FunctionInstanceCreate(const WasmEdge_FunctionTypeContext *Type,
                                WasmEdge_HostFunc_t HostFunc, void *Data,
                                const uint64_t Cost) WASMEDGE_CAPI_NOEXCEPT;

/// Body of a host function of a language binding. The rules for the references
/// are those of `WasmEdge_HostFunc_t`.
typedef WasmEdge_Result (*WasmEdge_WrapFunc_t)(
    void *This, void *Data, const WasmEdge_CallingFrameContext *CallFrameCxt,
    const WasmEdge_Value *Params, const uint32_t ParamLen,
    WasmEdge_Value *Returns, const uint32_t ReturnLen);
/// Creation of the WasmEdge_FunctionInstanceContext for host functions.
///
/// This function is for the languages that cannot pass the function pointer of
/// the host function into this shared library directly. The caller owns the
/// object and should call `WasmEdge_FunctionInstanceDelete` to destroy it if
/// the returned object is not added to a `WasmEdge_ModuleInstanceContext`.
/// The following is an example of creating a host function context for other
/// languages.
/// ```c
/// // `RealFunc` is the pointer to the function in other languages.
///
/// WasmEdge_Result FuncAddWrap(
///     void *This, void *Data,
///     const WasmEdge_CallingFrameContext *CallFrameCxt,
///     const WasmEdge_Value *In, const uint32_t InLen, WasmEdge_Value *Out,
///     const uint32_t OutLen) {
///   // Wrapper function for a host function that returns A + B.
///
///   // `This` is the same as `RealFunc`.
///   int32_t A = WasmEdge_ValueGetI32(In[0]);
///   int32_t B = WasmEdge_ValueGetI32(In[1]);
///
///   // Call the function pointed to by `This` in the host language ...
///   int32_t Result = ...;
///
///   Out[0] = Result;
///   // Return the execution status.
///   return WasmEdge_Result_Success;
/// }
///
/// WasmEdge_ValType Params[2] = {WasmEdge_ValTypeGenI32(),
///                               WasmEdge_ValTypeGenI32()};
/// WasmEdge_ValType Returns[1] = {WasmEdge_ValTypeGenI32()};
/// WasmEdge_FunctionTypeContext *FuncType =
///     WasmEdge_FunctionTypeCreate(Params, 2, Returns, 1);
/// WasmEdge_FunctionInstanceContext *HostFunc =
///     WasmEdge_FunctionInstanceCreateBinding(
///         FuncType, FuncAddWrap, RealFunc, NULL, 0);
/// WasmEdge_FunctionTypeDelete(FuncType);
/// ...
/// ```
///
/// A function instance that no module instance owns is standalone. Add it to a
/// module instance before any other thread uses it, or a reference to it. A
/// retained function reference does not keep a standalone function instance.
///
/// The creation also fails if the runtime cannot start its reference heap. A
/// later call tries again.
///
/// \param Type the function type context to describe the host function
/// signature.
/// \param WrapFunc the wrapper function pointer. The wrapper function signature
/// must be as follows:
/// ```c
/// typedef WasmEdge_Result (*WasmEdge_WrapFunc_t)(
///     void *This,
///     void *Data,
///     WasmEdge_CallingFrameContext *FrameCxt,
///     const WasmEdge_Value *Params,
///     const uint32_t ParamLen,
///     WasmEdge_Value *Returns,
///     const uint32_t ReturnLen);
/// ```
/// The `This` pointer is the same as the `Binding` parameter of this function.
/// The `Params` array has a length guaranteed to be the same as the parameter
/// types in the `Type`, and the `ParamLen` is the length of the array. The
/// `Returns` array has a length guaranteed to be the same as the result types
/// in the `Type`, and the `ReturnLen` is the length of the array. The return
/// value is `WasmEdge_Result` for the execution status.
/// \param Binding the `this` pointer of the host function target or a function
/// index maintained by the caller to identify the host function. When invoking
/// the host function, this pointer will be passed as the first argument to the
/// wrapper function.
/// \param Data the additional object, such as the pointer to a data structure,
/// to set to this host function context. The caller should guarantee the
/// lifetime of the object. NULL if the additional data object is not needed.
/// \param Cost the function cost in statistics. Pass 0 if the calculation is
/// not needed.
///
/// \returns pointer to context, NULL if failed.
WASMEDGE_CAPI_EXPORT extern WasmEdge_FunctionInstanceContext *
WasmEdge_FunctionInstanceCreateBinding(
    const WasmEdge_FunctionTypeContext *Type, WasmEdge_WrapFunc_t WrapFunc,
    void *Binding, void *Data, const uint64_t Cost) WASMEDGE_CAPI_NOEXCEPT;

/// Get the function data field of the function instance.
///
/// The function data is the `Data` argument of the
/// `WasmEdge_FunctionInstanceCreate()` or
/// `WasmEdge_FunctionInstanceCreateBinding()` calls.
///
/// \param Cxt the WasmEdge_FunctionInstanceContext.
///
/// \returns pointer to Data, NULL if the function instance is not created by
/// the C API.
WASMEDGE_CAPI_EXPORT extern const void *WasmEdge_FunctionInstanceGetData(
    const WasmEdge_FunctionInstanceContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// Get the function type context of the function instance.
///
/// The function type context links to the function type in the function
/// instance context and owned by the context. The caller should __NOT__ call
/// the `WasmEdge_FunctionTypeDelete`.
///
/// \param Cxt the WasmEdge_FunctionInstanceContext.
///
/// \returns pointer to context, NULL if failed.
WASMEDGE_CAPI_EXPORT extern const WasmEdge_FunctionTypeContext *
WasmEdge_FunctionInstanceGetFunctionType(
    const WasmEdge_FunctionInstanceContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// Deletion of the WasmEdge_FunctionInstanceContext.
///
/// After calling this function, the context will be destroyed and should
/// __NOT__ be used.
///
/// \param Cxt the WasmEdge_FunctionInstanceContext to destroy.
WASMEDGE_CAPI_EXPORT extern void WasmEdge_FunctionInstanceDelete(
    WasmEdge_FunctionInstanceContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

// <<<<<<<< WasmEdge function instance functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge table instance functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

/// Creation of the WasmEdge_TableInstanceContext.
///
/// The caller owns the object and should call `WasmEdge_TableInstanceDelete` to
/// destroy it if the returned object is not added to a
/// `WasmEdge_ModuleInstanceContext`.
/// The default value of the elements in the output table instance will be null
/// references with the same reference type in the table type when table grows.
/// If the reference type of the input table type is a non-nullable value type,
/// a non-null default initial value is required. In this case, please use the
/// `WasmEdge_TableInstanceCreateWithInit` API instead.
///
/// The creation also fails if the runtime cannot start its reference heap. A
/// later call tries again.
///
/// \param TabType the table type context to initialize the table instance
/// context.
///
/// \returns pointer to context, NULL if failed.
WASMEDGE_CAPI_EXPORT extern WasmEdge_TableInstanceContext *
WasmEdge_TableInstanceCreate(const WasmEdge_TableTypeContext *TabType)
    WASMEDGE_CAPI_NOEXCEPT;

/// Creation of the WasmEdge_TableInstanceContext with the default initial
/// value.
///
/// The caller owns the object and should call `WasmEdge_TableInstanceDelete` to
/// destroy it if the returned object is not added to a
/// `WasmEdge_ModuleInstanceContext`.
/// The value type of the default initial value should be compatible with the
/// reference type of the input table type. Otherwise, this function will fail.
/// If the reference type of the input table type is a non-nullable value type,
/// this function will fail if the default initial value is a null reference.
/// This function also fails if the reference type names a defined type, because
/// its type index has no meaning out of a module.
///
/// The creation also fails if the runtime cannot start its reference heap. A
/// later call tries again.
///
/// \param TabType the table type context to initialize the table instance
/// context.
/// \param Value the default initial value for the table element when table
/// grows.
///
/// \returns pointer to context, NULL if failed.
WASMEDGE_CAPI_EXPORT extern WasmEdge_TableInstanceContext *
WasmEdge_TableInstanceCreateWithInit(const WasmEdge_TableTypeContext *TabType,
                                     const WasmEdge_Value Value)
    WASMEDGE_CAPI_NOEXCEPT;

/// Creation of the WasmEdge_TableInstanceContext with the size limit.
///
/// The caller owns the object and should call `WasmEdge_TableInstanceDelete` to
/// destroy it if the returned object is not added to a
/// `WasmEdge_ModuleInstanceContext`.
/// The table instance will not grow beyond the size limit, no matter what the
/// maximum of the table type is. This is the same limit as the one set by
/// `WasmEdge_ConfigureSetMaxTableSize` for the tables instantiated from WASM
/// modules. If the minimum of the table type is larger than the size limit, the
/// table instance is created with the size limit as its size.
/// The default value of the elements is the same as the one in the
/// `WasmEdge_TableInstanceCreate` API.
///
/// The creation also fails if the runtime cannot start its reference heap. A
/// later call tries again.
///
/// \param TabType the table type context to initialize the table instance
/// context.
/// \param SizeLimit the limit of the element count of the table instance.
///
/// \returns pointer to context, NULL if failed.
WASMEDGE_CAPI_EXPORT extern WasmEdge_TableInstanceContext *
WasmEdge_TableInstanceCreateWithSizeLimit(
    const WasmEdge_TableTypeContext *TabType,
    const uint64_t SizeLimit) WASMEDGE_CAPI_NOEXCEPT;

/// Creation of the WasmEdge_TableInstanceContext with the default initial
/// value and the size limit.
///
/// The caller owns the object and should call `WasmEdge_TableInstanceDelete` to
/// destroy it if the returned object is not added to a
/// `WasmEdge_ModuleInstanceContext`.
/// The default initial value is checked in the same way as the
/// `WasmEdge_TableInstanceCreateWithInit` API, and the size limit works in the
/// same way as the `WasmEdge_TableInstanceCreateWithSizeLimit` API.
///
/// The creation also fails if the runtime cannot start its reference heap. A
/// later call tries again.
///
/// \param TabType the table type context to initialize the table instance
/// context.
/// \param Value the default initial value for the table element when table
/// grows.
/// \param SizeLimit the limit of the element count of the table instance.
///
/// \returns pointer to context, NULL if failed.
WASMEDGE_CAPI_EXPORT extern WasmEdge_TableInstanceContext *
WasmEdge_TableInstanceCreateWithInitAndSizeLimit(
    const WasmEdge_TableTypeContext *TabType, const WasmEdge_Value Value,
    const uint64_t SizeLimit) WASMEDGE_CAPI_NOEXCEPT;

/// Get the table type context from a table instance.
///
/// The table type context links to the table type in the table instance context
/// and owned by the context. The caller should __NOT__ call the
/// `WasmEdge_TableTypeDelete`.
///
/// A grow of the table changes the limit in the context. So the caller reads
/// the limit only while no other thread can grow the table.
/// `WasmEdge_TableInstanceGetSize` has no such rule.
///
/// \param Cxt the WasmEdge_TableInstanceContext.
///
/// \returns pointer to context, NULL if failed.
WASMEDGE_CAPI_EXPORT extern const WasmEdge_TableTypeContext *
WasmEdge_TableInstanceGetTableType(const WasmEdge_TableInstanceContext *Cxt)
    WASMEDGE_CAPI_NOEXCEPT;

/// Get the reference value in a table instance.
///
/// This function retains nothing. For a struct, an array, or an exception, it
/// gives a null reference of the nullable form of the reference type of the
/// table. Use `WasmEdge_TableInstanceGetDataRetained` to get the value. Another
/// reference is borrowed: a function reference is valid only while the owner of
/// its module instance has not released it.
///
/// \param Cxt the WasmEdge_TableInstanceContext.
/// \param [out] Data the result reference value.
/// \param Offset the reference value offset (index) in the table instance.
///
/// \returns WasmEdge_Result. Call `WasmEdge_ResultGetMessage` for the error
/// message.
WASMEDGE_CAPI_EXPORT extern WasmEdge_Result
WasmEdge_TableInstanceGetData(const WasmEdge_TableInstanceContext *Cxt,
                              WasmEdge_Value *Data,
                              const uint64_t Offset) WASMEDGE_CAPI_NOEXCEPT;

/// Get the reference value in a table instance, and retain it.
///
/// This function gives the real value. If it is a struct, an array, an
/// exception, or a function, the executor retains it until the caller releases
/// it. See `WasmEdge_ExecutorReleaseRef`. Each call adds one retention.
///
/// This function returns an error if a context or the `Data` is NULL, or if the
/// offset is not in the table. Then it retains nothing.
///
/// \param ExecCxt the WasmEdge_ExecutorContext that retains the reference. For
/// a VM, use `WasmEdge_VMGetExecutorContext`.
/// \param Cxt the WasmEdge_TableInstanceContext.
/// \param [out] Data the result reference value.
/// \param Offset the reference value offset (index) in the table instance.
///
/// \returns WasmEdge_Result. Call `WasmEdge_ResultGetMessage` for the error
/// message.
WASMEDGE_CAPI_EXPORT extern WasmEdge_Result
WasmEdge_TableInstanceGetDataRetained(
    WasmEdge_ExecutorContext *ExecCxt, const WasmEdge_TableInstanceContext *Cxt,
    WasmEdge_Value *Data, const uint64_t Offset) WASMEDGE_CAPI_NOEXCEPT;

/// Set the reference value in a table instance.
///
/// \param Cxt the WasmEdge_TableInstanceContext.
/// \param Data the reference value to set in the table instance.
/// \param Offset the reference value offset (index) in the table instance.
///
/// \returns WasmEdge_Result. Call `WasmEdge_ResultGetMessage` for the error
/// message.
WASMEDGE_CAPI_EXPORT extern WasmEdge_Result
WasmEdge_TableInstanceSetData(WasmEdge_TableInstanceContext *Cxt,
                              WasmEdge_Value Data,
                              const uint64_t Offset) WASMEDGE_CAPI_NOEXCEPT;

/// Get the size of a table instance.
///
/// A grow on another thread can run at the same time. The function then gives
/// the size before or after that grow.
///
/// \param Cxt the WasmEdge_TableInstanceContext.
///
/// \returns the size of the table instance.
WASMEDGE_CAPI_EXPORT extern uint64_t WasmEdge_TableInstanceGetSize(
    const WasmEdge_TableInstanceContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// Grow a table instance with a size.
///
/// The grow stops the threads that run Wasm while it moves the entries. It can
/// wait for a cycle of the collector. The new entries hold the initial value
/// of the table.
///
/// \param Cxt the WasmEdge_TableInstanceContext.
/// \param Size the count of reference values to grow in the table instance.
///
/// \returns WasmEdge_Result. Call `WasmEdge_ResultGetMessage` for the error
/// message.
WASMEDGE_CAPI_EXPORT extern WasmEdge_Result
WasmEdge_TableInstanceGrow(WasmEdge_TableInstanceContext *Cxt,
                           const uint64_t Size) WASMEDGE_CAPI_NOEXCEPT;

/// Deletion of the WasmEdge_TableInstanceContext.
///
/// After calling this function, the context will be destroyed and should
/// __NOT__ be used.
///
/// \param Cxt the WasmEdge_TableInstanceContext to destroy.
WASMEDGE_CAPI_EXPORT extern void WasmEdge_TableInstanceDelete(
    WasmEdge_TableInstanceContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

// <<<<<<<< WasmEdge table instance functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge memory instance functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

/// Creation of the WasmEdge_MemoryInstanceContext.
///
/// The caller owns the object and should call `WasmEdge_MemoryInstanceDelete`
/// to destroy it if the returned object is not added to a
/// `WasmEdge_ModuleInstanceContext`.
///
/// The creation also fails if the runtime cannot start its reference heap. A
/// later call tries again.
///
/// \param MemType the memory type context to initialize the memory instance
/// context.
///
/// \returns pointer to context, NULL if failed.
WASMEDGE_CAPI_EXPORT extern WasmEdge_MemoryInstanceContext *
WasmEdge_MemoryInstanceCreate(const WasmEdge_MemoryTypeContext *MemType)
    WASMEDGE_CAPI_NOEXCEPT;

/// Creation of the WasmEdge_MemoryInstanceContext with the page limit.
///
/// The caller owns the object and should call `WasmEdge_MemoryInstanceDelete`
/// to destroy it if the returned object is not added to a
/// `WasmEdge_ModuleInstanceContext`.
/// The memory instance will not grow beyond the page limit, no matter what the
/// maximum of the memory type is. This is the same limit as the one set by
/// `WasmEdge_ConfigureSetMaxMemoryPage` for the memories instantiated from
/// WASM modules. If the minimum of the memory type is larger than the page
/// limit, the memory instance is created with the page limit as its size.
///
/// The creation also fails if the runtime cannot start its reference heap. A
/// later call tries again.
///
/// \param MemType the memory type context to initialize the memory instance
/// context.
/// \param PageLimit the limit of the page count of the memory instance.
///
/// \returns pointer to context, NULL if failed.
WASMEDGE_CAPI_EXPORT extern WasmEdge_MemoryInstanceContext *
WasmEdge_MemoryInstanceCreateWithPageLimit(
    const WasmEdge_MemoryTypeContext *MemType,
    const uint64_t PageLimit) WASMEDGE_CAPI_NOEXCEPT;

/// Get the memory type context from a memory instance.
///
/// The memory type context links to the memory type in the memory instance
/// context and owned by the context. The caller should __NOT__ call the
/// `WasmEdge_MemoryTypeDelete`.
///
/// \param Cxt the WasmEdge_MemoryInstanceContext.
///
/// \returns pointer to context, NULL if failed.
WASMEDGE_CAPI_EXPORT extern const WasmEdge_MemoryTypeContext *
WasmEdge_MemoryInstanceGetMemoryType(const WasmEdge_MemoryInstanceContext *Cxt)
    WASMEDGE_CAPI_NOEXCEPT;

/// Copy the data to the output buffer from a memory instance.
///
/// \param Cxt the WasmEdge_MemoryInstanceContext.
/// \param [out] Data the output buffer for copied data.
/// \param Offset the data start offset in the memory instance.
/// \param Length the requested data length. If the `Offset + Length` is larger
/// than the data size in the memory instance, this function will fail.
///
/// \returns WasmEdge_Result. Call `WasmEdge_ResultGetMessage` for the error
/// message.
WASMEDGE_CAPI_EXPORT extern WasmEdge_Result
WasmEdge_MemoryInstanceGetData(const WasmEdge_MemoryInstanceContext *Cxt,
                               uint8_t *Data, const uint64_t Offset,
                               const uint64_t Length) WASMEDGE_CAPI_NOEXCEPT;

/// Copy the data into a memory instance from the input buffer.
///
/// \param Cxt the WasmEdge_MemoryInstanceContext.
/// \param Data the data buffer to copy.
/// \param Offset the data start offset in the memory instance.
/// \param Length the data buffer length. If the `Offset + Length` is larger
/// than the data size in the memory instance, this function will fail.
///
/// \returns WasmEdge_Result. Call `WasmEdge_ResultGetMessage` for the error
/// message.
WASMEDGE_CAPI_EXPORT extern WasmEdge_Result
WasmEdge_MemoryInstanceSetData(WasmEdge_MemoryInstanceContext *Cxt,
                               const uint8_t *Data, const uint64_t Offset,
                               const uint64_t Length) WASMEDGE_CAPI_NOEXCEPT;

/// Get the data pointer in a memory instance.
///
/// \param Cxt the WasmEdge_MemoryInstanceContext.
/// \param Offset the data start offset in the memory instance.
/// \param Length the requested data length. If the `Offset + Length` is larger
/// than the data size in the memory instance, this function will return NULL.
///
/// \returns the pointer to data with the start offset. NULL if failed.
WASMEDGE_CAPI_EXPORT extern uint8_t *
WasmEdge_MemoryInstanceGetPointer(WasmEdge_MemoryInstanceContext *Cxt,
                                  const uint64_t Offset,
                                  const uint64_t Length) WASMEDGE_CAPI_NOEXCEPT;

/// Get the const data pointer in a const memory instance.
///
/// \param Cxt the WasmEdge_MemoryInstanceContext.
/// \param Offset the data start offset in the memory instance.
/// \param Length the requested data length. If the `Offset + Length` is larger
/// than the data size in the memory instance, this function will return NULL.
///
/// \returns the pointer to data with the start offset. NULL if failed.
WASMEDGE_CAPI_EXPORT extern const uint8_t *
WasmEdge_MemoryInstanceGetPointerConst(
    const WasmEdge_MemoryInstanceContext *Cxt, const uint64_t Offset,
    const uint64_t Length) WASMEDGE_CAPI_NOEXCEPT;

/// Get the current page size (64 KiB of each page) of a memory instance.
///
/// \param Cxt the WasmEdge_MemoryInstanceContext.
///
/// \returns the page size of the memory instance.
WASMEDGE_CAPI_EXPORT extern uint64_t WasmEdge_MemoryInstanceGetPageSize(
    const WasmEdge_MemoryInstanceContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// Grow a memory instance with a page size.
///
/// \param Cxt the WasmEdge_MemoryInstanceContext.
/// \param Page the page count to grow in the memory instance.
///
/// \returns WasmEdge_Result. Call `WasmEdge_ResultGetMessage` for the error
/// message.
WASMEDGE_CAPI_EXPORT extern WasmEdge_Result
WasmEdge_MemoryInstanceGrowPage(WasmEdge_MemoryInstanceContext *Cxt,
                                const uint64_t Page) WASMEDGE_CAPI_NOEXCEPT;

/// Deletion of the WasmEdge_MemoryInstanceContext.
///
/// After calling this function, the context will be destroyed and should
/// __NOT__ be used.
///
/// \param Cxt the WasmEdge_MemoryInstanceContext to destroy.
WASMEDGE_CAPI_EXPORT extern void WasmEdge_MemoryInstanceDelete(
    WasmEdge_MemoryInstanceContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

// <<<<<<<< WasmEdge memory instance functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge tag instance functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

/// Get the tag type context from a tag instance.
///
/// The tag type context links to the tag type in the tag instance
/// context and owned by the context.
///
/// \param Cxt the WasmEdge_TagInstanceContext.
///
/// \returns pointer to context, NULL if failed.
WASMEDGE_CAPI_EXPORT extern const WasmEdge_TagTypeContext *
WasmEdge_TagInstanceGetTagType(const WasmEdge_TagInstanceContext *Cxt)
    WASMEDGE_CAPI_NOEXCEPT;

// <<<<<<<< WasmEdge tag instance functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge global instance functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

/// Creation of the WasmEdge_GlobalInstanceContext.
///
/// The caller owns the object and should call `WasmEdge_GlobalInstanceDelete`
/// to destroy it if the returned object is not added to a
/// `WasmEdge_ModuleInstanceContext`.
/// This function fails if the value type names a defined type, because its type
/// index has no meaning out of a module.
///
/// The creation also fails if the runtime cannot start its reference heap. A
/// later call tries again.
///
/// \param GlobType the global type context to initialize the global instance
/// context.
/// \param Value the initial value with its value type of the global instance.
/// This function will fail if the value types of `GlobType` and `Value` do not
/// match.
///
/// \returns pointer to context, NULL if failed.
WASMEDGE_CAPI_EXPORT extern WasmEdge_GlobalInstanceContext *
WasmEdge_GlobalInstanceCreate(const WasmEdge_GlobalTypeContext *GlobType,
                              const WasmEdge_Value Value)
    WASMEDGE_CAPI_NOEXCEPT;

/// Get the global type context from a global instance.
///
/// The global type context links to the global type in the global instance
/// context and owned by the context. The caller should __NOT__ call the
/// `WasmEdge_GlobalTypeDelete`.
///
/// \param Cxt the WasmEdge_GlobalInstanceContext.
///
/// \returns pointer to context, NULL if failed.
WASMEDGE_CAPI_EXPORT extern const WasmEdge_GlobalTypeContext *
WasmEdge_GlobalInstanceGetGlobalType(const WasmEdge_GlobalInstanceContext *Cxt)
    WASMEDGE_CAPI_NOEXCEPT;

/// Get the value from a global instance.
///
/// This function retains nothing. For a struct, an array, or an exception, it
/// gives a null reference of the nullable form of the value type of the global.
/// Use `WasmEdge_GlobalInstanceGetValueRetained` to get the value. Another
/// reference is borrowed: a function reference is valid only while the owner of
/// its module instance has not released it.
///
/// \param Cxt the WasmEdge_GlobalInstanceContext.
///
/// \returns the current value of the global instance.
WASMEDGE_CAPI_EXPORT extern WasmEdge_Value WasmEdge_GlobalInstanceGetValue(
    const WasmEdge_GlobalInstanceContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// Get the value from a global instance, and retain it.
///
/// This function gives the real value. If it is a struct, an array, an
/// exception, or a function, the executor retains it until the caller releases
/// it. See `WasmEdge_ExecutorReleaseRef`. Each call adds one retention.
///
/// This function returns an error if a context or the `Value` is NULL. Then it
/// retains nothing.
///
/// \param ExecCxt the WasmEdge_ExecutorContext that retains the reference. For
/// a VM, use `WasmEdge_VMGetExecutorContext`.
/// \param Cxt the WasmEdge_GlobalInstanceContext.
/// \param [out] Value the current value of the global instance.
///
/// \returns WasmEdge_Result. Call `WasmEdge_ResultGetMessage` for the error
/// message.
WASMEDGE_CAPI_EXPORT extern WasmEdge_Result
WasmEdge_GlobalInstanceGetValueRetained(
    WasmEdge_ExecutorContext *ExecCxt,
    const WasmEdge_GlobalInstanceContext *Cxt,
    WasmEdge_Value *Value) WASMEDGE_CAPI_NOEXCEPT;

/// Set the value in a global instance.
///
/// This function will return an error if the global context is set as the
/// `Const` mutation or the value type does not match.
///
/// \param Cxt the WasmEdge_GlobalInstanceContext.
/// \param Value the value to set in the global context.
///
/// \returns WasmEdge_Result. Call `WasmEdge_ResultGetMessage` for the error
/// message.
WASMEDGE_CAPI_EXPORT extern WasmEdge_Result WasmEdge_GlobalInstanceSetValue(
    WasmEdge_GlobalInstanceContext *Cxt,
    const WasmEdge_Value Value) WASMEDGE_CAPI_NOEXCEPT;

/// Deletion of the WasmEdge_GlobalInstanceContext.
///
/// After calling this function, the context will be destroyed and should
/// __NOT__ be used.
///
/// \param Cxt the WasmEdge_GlobalInstanceContext to destroy.
WASMEDGE_CAPI_EXPORT extern void WasmEdge_GlobalInstanceDelete(
    WasmEdge_GlobalInstanceContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

// <<<<<<<< WasmEdge global instance functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

#ifdef __cplusplus
} /// extern "C"
#endif

#endif /// WASMEDGE_C_API_INSTANCE_H
