// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/wasmedge_execution.h - WasmEdge C API --------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains functions for WASM execution (loader, validator,
/// executor, calling frame, store, and async) in WasmEdge C API.
///
//===----------------------------------------------------------------------===//

#ifndef WASMEDGE_C_API_EXECUTION_H
#define WASMEDGE_C_API_EXECUTION_H

#include "wasmedge/wasmedge_basic.h"
#include "wasmedge/wasmedge_value.h"

#ifdef __cplusplus
extern "C" {
#endif

// >>>>>>>> WasmEdge loader functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

/// Creation of the WasmEdge_LoaderContext.
///
/// The caller owns the object and should call `WasmEdge_LoaderDelete` to
/// destroy it.
///
/// \param ConfCxt the WasmEdge_ConfigureContext as the configuration of Loader.
/// NULL for the default configuration.
///
/// \returns pointer to context, NULL if failed.
WASMEDGE_CAPI_EXPORT extern WasmEdge_LoaderContext *WasmEdge_LoaderCreate(
    const WasmEdge_ConfigureContext *ConfCxt) WASMEDGE_CAPI_NOEXCEPT;

/// Load and parse the WASM module from a WASM file into a
/// WasmEdge_ASTModuleContext.
///
/// Load and parse the WASM module from the file path, and return a
/// `WasmEdge_ASTModuleContext` as the result. The caller owns the
/// `WasmEdge_ASTModuleContext` object and should call
/// `WasmEdge_ASTModuleDelete` to destroy it.
///
/// \param Cxt the WasmEdge_LoaderContext.
/// \param [out] Module the output WasmEdge_ASTModuleContext on success.
/// \param Path the NULL-terminated C string of the WASM file path.
///
/// \returns WasmEdge_Result. Call `WasmEdge_ResultGetMessage` for the error
/// message.
WASMEDGE_CAPI_EXPORT extern WasmEdge_Result
WasmEdge_LoaderParseFromFile(WasmEdge_LoaderContext *Cxt,
                             WasmEdge_ASTModuleContext **Module,
                             const char *Path) WASMEDGE_CAPI_NOEXCEPT;

/// Load and parse the WASM module from a WasmEdge_Bytes into
/// WasmEdge_ASTModuleContext.
///
/// Load and parse the WASM module from a buffer, and return a
/// WasmEdge_ASTModuleContext as the result. The caller owns the
/// WasmEdge_ASTModuleContext object and should call `WasmEdge_ASTModuleDelete`
/// to destroy it.
///
/// \param Cxt the WasmEdge_LoaderContext.
/// \param [out] Module the output WasmEdge_ASTModuleContext on success.
/// \param Bytes the WasmEdge_Bytes of WASM binary.
///
/// \returns WasmEdge_Result. Call `WasmEdge_ResultGetMessage` for the error
/// message.
WASMEDGE_CAPI_EXPORT extern WasmEdge_Result WasmEdge_LoaderParseFromBytes(
    WasmEdge_LoaderContext *Cxt, WasmEdge_ASTModuleContext **Module,
    const WasmEdge_Bytes Bytes) WASMEDGE_CAPI_NOEXCEPT;

/// Serialize the WasmEdge_ASTModuleContext into WASM binary.
///
/// Serialize the loaded WasmEdge_ASTModuleContext into the WASM binary format.
/// If the serialization succeeded, this API will allocate a new
/// `WasmEdge_Bytes` object and store it in `Buf`. The caller owns the
/// `WasmEdge_Bytes` object and should call `WasmEdge_BytesDelete` to destroy
/// it.
///
/// \param Cxt the WasmEdge_LoaderContext.
/// \param ASTCxt the WasmEdge_ASTModuleContext to serialize.
/// \param [out] Buf the WasmEdge_Bytes to fill the serialized WASM binary.
///
/// \returns WasmEdge_Result. Call `WasmEdge_ResultGetMessage` for the error
/// message.
WASMEDGE_CAPI_EXPORT extern WasmEdge_Result
WasmEdge_LoaderSerializeASTModule(WasmEdge_LoaderContext *Cxt,
                                  const WasmEdge_ASTModuleContext *ASTCxt,
                                  WasmEdge_Bytes *Buf) WASMEDGE_CAPI_NOEXCEPT;

/// Deletion of the WasmEdge_LoaderContext.
///
/// After calling this function, the context will be destroyed and should
/// __NOT__ be used.
///
/// \param Cxt the WasmEdge_LoaderContext to destroy.
WASMEDGE_CAPI_EXPORT extern void
WasmEdge_LoaderDelete(WasmEdge_LoaderContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

// <<<<<<<< WasmEdge loader functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge validator functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

/// Creation of the WasmEdge_ValidatorContext.
///
/// The caller owns the object and should call `WasmEdge_ValidatorDelete` to
/// destroy it.
///
/// \param ConfCxt the WasmEdge_ConfigureContext as the configuration of
/// Validator. NULL for the default configuration.
///
/// \returns pointer to context, NULL if failed.
WASMEDGE_CAPI_EXPORT extern WasmEdge_ValidatorContext *WasmEdge_ValidatorCreate(
    const WasmEdge_ConfigureContext *ConfCxt) WASMEDGE_CAPI_NOEXCEPT;

/// Validate the WasmEdge AST Module.
///
/// \param Cxt the WasmEdge_ValidatorContext.
/// \param ASTCxt the WasmEdge_ASTModuleContext to validate.
///
/// \returns WasmEdge_Result. Call `WasmEdge_ResultGetMessage` for the error
/// message.
WASMEDGE_CAPI_EXPORT extern WasmEdge_Result WasmEdge_ValidatorValidate(
    WasmEdge_ValidatorContext *Cxt,
    const WasmEdge_ASTModuleContext *ASTCxt) WASMEDGE_CAPI_NOEXCEPT;

/// Deletion of the WasmEdge_ValidatorContext.
///
/// After calling this function, the context will be destroyed and should
/// __NOT__ be used.
///
/// \param Cxt the WasmEdge_ValidatorContext to destroy.
WASMEDGE_CAPI_EXPORT extern void
WasmEdge_ValidatorDelete(WasmEdge_ValidatorContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

// <<<<<<<< WasmEdge validator functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge executor functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

/// Creation of the WasmEdge_ExecutorContext.
///
/// The caller owns the object and should call `WasmEdge_ExecutorDelete` to
/// delete it.
///
/// The creation also fails if the runtime cannot start its reference heap. A
/// later call tries again.
///
/// \param ConfCxt the WasmEdge_ConfigureContext as the configuration of
/// Executor. NULL for the default configuration.
/// \param StatCxt the WasmEdge_StatisticsContext as the statistics object set
/// in Executor. The statistics will refer to this context, and the lifetime
/// should be guaranteed until the executor context is deleted. NULL to disable
/// statistics.
///
/// \returns pointer to context, NULL if failed.
WASMEDGE_CAPI_EXPORT extern WasmEdge_ExecutorContext *WasmEdge_ExecutorCreate(
    const WasmEdge_ConfigureContext *ConfCxt,
    WasmEdge_StatisticsContext *StatCxt) WASMEDGE_CAPI_NOEXCEPT;

/// Instantiate an AST Module into a module instance.
///
/// Instantiate an AST Module, and return an instantiated module instance
/// context as the result. The caller owns the object and should call
/// `WasmEdge_ModuleInstanceDelete` to destroy it. Developers can use the
/// `WasmEdge_ModuleInstanceListFunction`,
/// `WasmEdge_ModuleInstanceFindFunction`, etc. APIs to retrieve the exported
/// instances from the result module instance.
///
/// One process can hold at most 16777216 function instances, host functions
/// included, over all VM and store contexts. An instantiation that needs more
/// fails with the error "reference heap full".
///
/// This function copies the active data segments to their memories with no
/// synchronization. So these rules apply to each memory that an active data
/// segment of the module writes, also to an imported one, from the call until
/// this function returns:
///
/// - No other thread grows a shared memory, or accesses the bytes of a segment
///   in it. This includes atomic accesses.
/// - No other thread uses a memory that is not shared.
///
/// The rules apply to WASM code and to native code, and also if this function
/// fails, because it can write some segments before the error. A thread that
/// uses the bytes later must synchronize with the return of this function, for
/// example with a mutex. A function of the module that appears in a table does
/// not tell that the data is ready.
///
/// \param Cxt the WasmEdge_ExecutorContext to instantiate the module.
/// \param [out] ModuleCxt the output WasmEdge_ModuleInstanceContext if
/// succeeded.
/// \param StoreCxt the WasmEdge_StoreContext to link the imports.
/// \param ASTCxt the WasmEdge AST Module context generated by loader or
/// compiler.
///
/// \returns WasmEdge_Result. Call `WasmEdge_ResultGetMessage` for the error
/// message.
WASMEDGE_CAPI_EXPORT extern WasmEdge_Result WasmEdge_ExecutorInstantiate(
    WasmEdge_ExecutorContext *Cxt, WasmEdge_ModuleInstanceContext **ModuleCxt,
    WasmEdge_StoreContext *StoreCxt,
    const WasmEdge_ASTModuleContext *ASTCxt) WASMEDGE_CAPI_NOEXCEPT;

/// Instantiate an AST Module as a named module instance and link it to the
/// store.
///
/// Instantiate an AST Module with the module name, return the instantiated
/// module instance context as the result, and also register the module instance
/// to the store. The caller owns the object and should call
/// `WasmEdge_ModuleInstanceDelete` to destroy it.
/// Developers can use the `WasmEdge_ModuleInstanceListFunction`,
/// `WasmEdge_ModuleInstanceFindFunction`, etc. APIs to retrieve the exported
/// instances from the result module instance.
/// After calling this function, the output module instance will also be
/// registered in the store, and the other modules can import the exported
/// instances for linking during instantiation. Developers SHOULD guarantee the
/// lifetime of this output module instance, or an error will occur during
/// execution after the module instance is destroyed if it has been imported
/// by other modules. That is, developers are responsible for deleting the
/// output module instance even if the store is destroyed. When the
/// module instance is deleted, it will be unregistered from the store
/// automatically.
///
/// See `WasmEdge_ExecutorInstantiate` for the memories that other threads must
/// not use during the call.
///
/// \param Cxt the WasmEdge_ExecutorContext to instantiate the module.
/// \param [out] ModuleCxt the output WasmEdge_ModuleInstanceContext if
/// succeeded.
/// \param StoreCxt the WasmEdge_StoreContext to link the imports.
/// \param ASTCxt the WasmEdge AST Module context generated by loader or
/// compiler.
/// \param ModuleName the module name WasmEdge_String for all exported
/// instances.
///
/// \returns WasmEdge_Result. Call `WasmEdge_ResultGetMessage` for the error
/// message.
WASMEDGE_CAPI_EXPORT extern WasmEdge_Result WasmEdge_ExecutorRegister(
    WasmEdge_ExecutorContext *Cxt, WasmEdge_ModuleInstanceContext **ModuleCxt,
    WasmEdge_StoreContext *StoreCxt, const WasmEdge_ASTModuleContext *ASTCxt,
    WasmEdge_String ModuleName) WASMEDGE_CAPI_NOEXCEPT;

/// Register a module instance in a store by exporting its module name.
///
/// Register an existing module into the store with its module name.
/// After calling this function, the existing module instance will be registered
/// into the store, and the other modules can import the exported instances for
/// linking during instantiation. Developers SHOULD guarantee the lifetime of
/// this existing module instance, or an error will occur during execution
/// after the module instance is destroyed if it has been imported by other
/// modules. When the module instance is deleted, it will be unregistered from
/// the store automatically.
///
/// \param Cxt the WasmEdge_ExecutorContext to instantiate the module.
/// \param StoreCxt the WasmEdge_StoreContext to store the instantiated module.
/// \param ImportCxt the WasmEdge_ModuleInstanceContext to register.
///
/// \returns WasmEdge_Result. Call `WasmEdge_ResultGetMessage` for the error
/// message.
WASMEDGE_CAPI_EXPORT extern WasmEdge_Result WasmEdge_ExecutorRegisterImport(
    WasmEdge_ExecutorContext *Cxt, WasmEdge_StoreContext *StoreCxt,
    const WasmEdge_ModuleInstanceContext *ImportCxt) WASMEDGE_CAPI_NOEXCEPT;

/// Register a module instance into a store under the given alias name.
///
/// Similar to WasmEdge_ExecutorRegisterImport(), but registers the module
/// under the provided ModuleName instead of the module's own name. This is
/// useful for making a module accessible under a different import namespace.
///
/// \param Cxt the WasmEdge_ExecutorContext.
/// \param StoreCxt the WasmEdge_StoreContext to store the module instance.
/// \param ImportCxt the WasmEdge_ModuleInstanceContext to register.
/// \param ModuleName the WasmEdge_String of module name to register as.
///
/// \returns WasmEdge_Result. Call `WasmEdge_ResultGetMessage` for the error
/// message.
WASMEDGE_CAPI_EXPORT extern WasmEdge_Result
WasmEdge_ExecutorRegisterImportWithAlias(
    WasmEdge_ExecutorContext *Cxt, WasmEdge_StoreContext *StoreCxt,
    const WasmEdge_ModuleInstanceContext *ImportCxt,
    const WasmEdge_String ModuleName) WASMEDGE_CAPI_NOEXCEPT;

/// Invoke a WASM function by the function instance.
///
/// After instantiating a WASM module, developers can get the function instance
/// context from the module instance. Then developers can invoke the function
/// through this API.
///
/// If the `Returns` buffer length is smaller than the arity of the function,
/// the overflowed return values will be discarded.
///
/// The executor retains each struct, array, exception, and function that it
/// writes to `Returns`, until the caller releases it. See
/// `WasmEdge_ExecutorReleaseRef`. It retains no discarded value.
///
/// \param Cxt the WasmEdge_ExecutorContext.
/// \param FuncCxt the function instance context to invoke.
/// \param Params the WasmEdge_Value buffer with the parameter values.
/// \param ParamLen the parameter buffer length.
/// \param [out] Returns the WasmEdge_Value buffer to fill the return values.
/// \param ReturnLen the return buffer length.
///
/// \returns WasmEdge_Result. Call `WasmEdge_ResultGetMessage` for the error
/// message.
WASMEDGE_CAPI_EXPORT extern WasmEdge_Result
WasmEdge_ExecutorInvoke(WasmEdge_ExecutorContext *Cxt,
                        const WasmEdge_FunctionInstanceContext *FuncCxt,
                        const WasmEdge_Value *Params, const uint32_t ParamLen,
                        WasmEdge_Value *Returns,
                        const uint32_t ReturnLen) WASMEDGE_CAPI_NOEXCEPT;

/// Asynchronously invoke a WASM function by the function instance.
///
/// After instantiating a WASM module, developers can get the function instance
/// context from the module instance. Then developers can invoke the function
/// asynchronously through this API.
///
/// The execution keeps the module instance of the function, so the caller can
/// delete the module instance after this function returns.
///
/// \param Cxt the WasmEdge_ExecutorContext.
/// \param FuncCxt the function instance context to invoke.
/// \param Params the WasmEdge_Value buffer with the parameter values.
/// \param ParamLen the parameter buffer length.
///
/// \returns WasmEdge_Async. Call `WasmEdge_AsyncGet` for the result, and call
/// `WasmEdge_AsyncDelete` to destroy this object.
WASMEDGE_CAPI_EXPORT extern WasmEdge_Async *
WasmEdge_ExecutorAsyncInvoke(WasmEdge_ExecutorContext *Cxt,
                             const WasmEdge_FunctionInstanceContext *FuncCxt,
                             const WasmEdge_Value *Params,
                             const uint32_t ParamLen) WASMEDGE_CAPI_NOEXCEPT;

/// Release one retention of a reference.
///
/// A reference that the runtime gives to the host stays valid in one of three
/// ways:
///
/// - Retained: the executor keeps the reference until a release, until
///   `WasmEdge_ExecutorReleaseAllRefs`, or until the deletion of the executor.
///   The functions that invoke a WASM function and wait for it, and the
///   functions with the suffix `Retained`, give retained references.
/// - Owned by the handle: a WasmEdge_Async keeps the results of its execution
///   until its deletion. `WasmEdge_AsyncGet` gives these.
/// - Borrowed: nothing keeps the reference for the host. The parameters of a
///   host function are valid until it returns. The getters without the suffix
///   give a null reference instead of a struct, an array, or an exception. They
///   give a borrowed function reference. It is valid only while the owner of
///   the module instance of the function has not released it.
///
/// In this version, an exception reference is valid only while the module
/// instance that first caught the exception with `catch_ref` or
/// `catch_all_ref` exists. This limit applies to each of the three ways. If
/// that module instance is not the one of the tag, a retention does not keep
/// it.
///
/// The runtime retains a struct, an array, an exception, or a function whatever
/// its value type is, so also one that the WASM code converted to an externref.
/// It retains no other value, such as an i31, a null reference, or an external
/// reference of the host.
///
/// A retained function or exception reference keeps the module instance of the
/// function or of the tag of the exception. So if the host never releases it,
/// the module instance stays. It does not keep a function that no module
/// instance owns.
///
/// Each retention is independent. If the host got the same reference three
/// times, it releases it three times. A VM and its executor share their
/// retentions. Two other executors do not.
///
/// This function compares only the bits of the reference, not its value type.
/// So the value can also be one that was released before, also if its target is
/// already freed. The bits of a freed object come back for a new one only after
/// about four billion allocations, and then this function can release the new
/// one. Release only what this executor retained. The runtime cannot always
/// detect another value.
///
/// After the last retention of an object or an exception ends, the value can be
/// used only with the release functions. Any other use is undefined, and the
/// runtime does not always detect it. The exception is a host function that
/// still runs: it can release a reference that it returns or still uses. The
/// reference stays valid until the host function returns. A function reference
/// with no retention left is a borrowed one.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ExecutorContext.
/// \param Ref the WasmEdge_Value with the reference to release.
///
/// \returns true if the function released a retention. False if the executor
/// has no retention of this value, or if the `Cxt` is NULL.
WASMEDGE_CAPI_EXPORT extern bool
WasmEdge_ExecutorReleaseRef(WasmEdge_ExecutorContext *Cxt,
                            const WasmEdge_Value Ref) WASMEDGE_CAPI_NOEXCEPT;

/// Release one retention for each value of an array.
///
/// This function does the same as `WasmEdge_ExecutorReleaseRef` for each value.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ExecutorContext.
/// \param Refs the WasmEdge_Value buffer with the references to release.
/// \param Len the buffer length.
///
/// \returns the number of the released retentions. 0 if the `Cxt` or the `Refs`
/// is NULL.
WASMEDGE_CAPI_EXPORT extern uint32_t
WasmEdge_ExecutorReleaseRefs(WasmEdge_ExecutorContext *Cxt,
                             const WasmEdge_Value *Refs,
                             const uint32_t Len) WASMEDGE_CAPI_NOEXCEPT;

/// Release all retentions of an executor.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_ExecutorContext.
WASMEDGE_CAPI_EXPORT extern void WasmEdge_ExecutorReleaseAllRefs(
    WasmEdge_ExecutorContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// Deletion of the WasmEdge_ExecutorContext.
///
/// After calling this function, the context will be destroyed and should
/// __NOT__ be used. This function releases all references that the executor
/// retains.
///
/// This function asks the executions of the executor to stop and waits for the
/// end of each asynchronous one. So it also waits for a host function of such
/// an execution, and for an execution that the host function started in another
/// executor or VM. It does not wait for a synchronous execution on another
/// thread, so the caller must make sure that none runs.
///
/// The wait has no end if a host function never returns, or if compiled code
/// without the interruptible option loops forever.
///
/// This function is not supported in the finalizer of a module instance, and in
/// a host function that this executor runs. There it logs an error and does not
/// delete the context, which stays valid. The caller must not delete an
/// executor with asynchronous executions in a host function that a VM runs.
///
/// \param Cxt the WasmEdge_ExecutorContext to destroy.
WASMEDGE_CAPI_EXPORT extern void
WasmEdge_ExecutorDelete(WasmEdge_ExecutorContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

// <<<<<<<< WasmEdge executor functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge store functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

/// Creation of the WasmEdge_StoreContext.
///
/// The caller owns the object and should call `WasmEdge_StoreDelete` to destroy
/// it.
/// The store is the linker for multiple WASM module instances. The store will
/// not own any module instance registered in it, and the module instances
/// will automatically be unregistered if they are destroyed.
///
/// \returns pointer to context, NULL if failed.
WASMEDGE_CAPI_EXPORT extern WasmEdge_StoreContext *
WasmEdge_StoreCreate(void) WASMEDGE_CAPI_NOEXCEPT;

/// Get the module instance context by the module name.
///
/// After registering a WASM module, developers can call this function to find
/// and get the registered module instance context by the module name.
///
/// The result is borrowed. It is valid only while the owner of the module
/// instance has not released it. The name is no authority: a registration can
/// end and another module instance can then take the same name. So do not take
/// the name as proof of which module instance this is.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_StoreContext.
/// \param Name the module name WasmEdge_String.
///
/// \returns pointer to the module instance context. NULL if not found.
WASMEDGE_CAPI_EXPORT extern const WasmEdge_ModuleInstanceContext *
WasmEdge_StoreFindModule(const WasmEdge_StoreContext *Cxt,
                         const WasmEdge_String Name) WASMEDGE_CAPI_NOEXCEPT;

/// Get the length of registered module list in store.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_StoreContext.
///
/// \returns length of registered named module list.
WASMEDGE_CAPI_EXPORT extern uint32_t WasmEdge_StoreListModuleLength(
    const WasmEdge_StoreContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// List the registered module names.
///
/// This function will list all registered module names.
/// The returned module names stored in the `Names` array are linked to the
/// registered module names in the store context, and the caller should __NOT__
/// call the `WasmEdge_StringDelete`.
/// If the `Names` buffer length is smaller than the result of the registered
/// named module list size, the overflowed return values will be discarded.
///
/// This function is thread-safe.
///
/// \param Cxt the WasmEdge_StoreContext.
/// \param [out] Names the output names WasmEdge_String buffer of named modules.
/// \param Len the buffer length.
///
/// \returns actual registered named module list size.
WASMEDGE_CAPI_EXPORT extern uint32_t
WasmEdge_StoreListModule(const WasmEdge_StoreContext *Cxt,
                         WasmEdge_String *Names,
                         const uint32_t Len) WASMEDGE_CAPI_NOEXCEPT;

/// Deletion of the WasmEdge_StoreContext.
///
/// After calling this function, the context will be destroyed and should
/// __NOT__ be used.
/// If there are module instances registered in this store context, they will
/// be automatically unlinked from this store context.
///
/// \param Cxt the WasmEdge_StoreContext to destroy.
WASMEDGE_CAPI_EXPORT extern void
WasmEdge_StoreDelete(WasmEdge_StoreContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

// <<<<<<<< WasmEdge store functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge calling frame functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

/// Get the executor context from the current calling frame.
///
/// \param Cxt the WasmEdge_CallingFrameContext.
///
/// \returns the executor context, NULL if the Cxt is NULL.
WASMEDGE_CAPI_EXPORT extern WasmEdge_ExecutorContext *
WasmEdge_CallingFrameGetExecutor(const WasmEdge_CallingFrameContext *Cxt)
    WASMEDGE_CAPI_NOEXCEPT;

/// Get the module instance of the current calling frame.
///
/// When a WASM function executes and starts to call a host function, a frame
/// with the module instance to which the WASM function belongs will be pushed
/// onto the stack. Therefore, the calling frame context will record that module
/// instance.
/// The module instance will be `NULL` when developers execute a host function
/// instance that is not added to a module instance.
///
/// \param Cxt the WasmEdge_CallingFrameContext.
///
/// \returns the module instance of the current calling frame.
WASMEDGE_CAPI_EXPORT extern const WasmEdge_ModuleInstanceContext *
WasmEdge_CallingFrameGetModuleInstance(const WasmEdge_CallingFrameContext *Cxt)
    WASMEDGE_CAPI_NOEXCEPT;

/// Get the memory instance by index from the module instance of the current
/// calling frame.
///
/// By default, a WASM module has only one memory instance after instantiation.
/// Therefore, developers can use:
///   `WasmEdge_CallingFrameGetMemoryInstance(Cxt, 0)`
/// to get the memory instance in host function body.
/// This extension is for the WASM multiple memories proposal. After enabling
/// the proposal, there may be more than one memory instance in a WASM module.
/// Developers can use this function to access memory instances that are not at
/// index 0.
///
/// \param Cxt the WasmEdge_CallingFrameContext.
/// \param Idx the index of the memory instance in the module instance.
///
/// \returns the memory instance, NULL if not found.
WASMEDGE_CAPI_EXPORT extern WasmEdge_MemoryInstanceContext *
WasmEdge_CallingFrameGetMemoryInstance(const WasmEdge_CallingFrameContext *Cxt,
                                       const uint32_t Idx)
    WASMEDGE_CAPI_NOEXCEPT;

// <<<<<<<< WasmEdge calling frame functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge Async functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

/// Wait for a WasmEdge_Async execution.
///
/// When this function returns, the result is ready. The thread of the execution
/// can still run for a short time. The caller must not wait in a host function
/// that a VM runs for an execution of the same VM, because both can need the
/// lock of the VM. This rule applies to each function that waits.
///
/// In the finalizer of a module instance, each function that waits returns at
/// once. `WasmEdge_AsyncWaitFor` gives false there, `WasmEdge_AsyncGet` and
/// `WasmEdge_AsyncGetRetained` give the error
/// `WasmEdge_ErrCode_WrongVMWorkflow`, and `WasmEdge_AsyncGetReturnsLength`
/// gives 0.
///
/// \param Cxt the WasmEdge_Async.
WASMEDGE_CAPI_EXPORT void
WasmEdge_AsyncWait(const WasmEdge_Async *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// Wait for a WasmEdge_Async execution with timeout.
///
/// \param Cxt the WasmEdge_Async.
/// \param Milliseconds times to wait.
///
/// \returns result of waiting: true if execution ended, false if timeout
/// occurred.
WASMEDGE_CAPI_EXPORT bool
WasmEdge_AsyncWaitFor(const WasmEdge_Async *Cxt,
                      uint64_t Milliseconds) WASMEDGE_CAPI_NOEXCEPT;

/// Cancel a WasmEdge_Async execution.
///
/// This function stops only this execution. It does not stop a host function,
/// or an execution that a host function started, also one of the same VM or
/// executor. This execution stops after the host function returns. A stop of
/// the whole VM or executor also reaches the executions that host functions
/// started on it, but only the C++ API has such a stop. This function does
/// nothing if the result is ready.
///
/// A loop of compiled code sees the cancel only if it was compiled with the
/// option of `WasmEdge_ConfigureCompilerSetInterruptible`.
///
/// \param Cxt the WasmEdge_Async.
WASMEDGE_CAPI_EXPORT void
WasmEdge_AsyncCancel(WasmEdge_Async *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// Wait and get the return list length of the WasmEdge_Async execution.
///
/// This function will wait until the execution finishes and return the return
/// value list length of the executed function. This function will return 0 if
/// the `Cxt` is NULL, the execution failed, or the execution was canceled.
/// Developers can call the `WasmEdge_AsyncGet` to get the execution status and
/// the return values.
///
/// \param Cxt the WasmEdge_Async.
///
/// \returns the return list length of the executed function.
WASMEDGE_CAPI_EXPORT uint32_t WasmEdge_AsyncGetReturnsLength(
    const WasmEdge_Async *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// Wait and get the result of WasmEdge_Async execution.
///
/// This function will wait until the execution finishes and return the
/// execution status and the return values.
/// If the `Returns` buffer length is smaller than the arity of the function,
/// the overflowed return values will be discarded.
/// Each call gives the same result. This function returns an error if the `Cxt`
/// is NULL.
///
/// The WasmEdge_Async owns the references in the return values. They are valid
/// until its deletion, and the caller does not release them. To keep one
/// longer, use `WasmEdge_AsyncGetRetained`. An exception reference has the
/// limit that `WasmEdge_ExecutorReleaseRef` describes.
///
/// \param Cxt the WasmEdge_Async.
/// \param [out] Returns the WasmEdge_Value buffer to fill the return values.
/// \param ReturnLen the return buffer length.
///
/// \returns WasmEdge_Result. Call `WasmEdge_ResultGetMessage` for the error
/// message.
WASMEDGE_CAPI_EXPORT WasmEdge_Result
WasmEdge_AsyncGet(const WasmEdge_Async *Cxt, WasmEdge_Value *Returns,
                  const uint32_t ReturnLen) WASMEDGE_CAPI_NOEXCEPT;

/// Wait and get the result of WasmEdge_Async execution, and retain the
/// references.
///
/// This function does the same as `WasmEdge_AsyncGet`. In addition, `Producer`
/// retains each struct, array, exception, and function that this function
/// writes to `Returns`, until the caller releases it. See
/// `WasmEdge_ExecutorReleaseRef`. So the values stay valid after the deletion
/// of the WasmEdge_Async. An exception reference has the limit that
/// `WasmEdge_ExecutorReleaseRef` describes. Each call adds one retention for
/// each of them, and a discarded value gets none.
///
/// `Producer` can be another executor than the one of the execution. For the
/// executor of a VM, use `WasmEdge_VMGetExecutorContext`.
///
/// This function returns an error if the `Producer` or the `Cxt` is NULL, or if
/// the execution failed. Then it retains nothing.
///
/// \param Producer the WasmEdge_ExecutorContext that retains the references.
/// \param Cxt the WasmEdge_Async.
/// \param [out] Returns the WasmEdge_Value buffer to fill the return values.
/// \param ReturnLen the return buffer length.
///
/// \returns WasmEdge_Result. Call `WasmEdge_ResultGetMessage` for the error
/// message.
WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_AsyncGetRetained(
    WasmEdge_ExecutorContext *Producer, const WasmEdge_Async *Cxt,
    WasmEdge_Value *Returns, const uint32_t ReturnLen) WASMEDGE_CAPI_NOEXCEPT;

/// Deletion of the WasmEdge_Async.
///
/// After calling this function, the context will be destroyed and should
/// __NOT__ be used. An execution that did not end continues to run. A reference
/// that `WasmEdge_AsyncGet` gave is not valid any more.
///
/// \param Cxt the WasmEdge_Async to destroy.
WASMEDGE_CAPI_EXPORT void
WasmEdge_AsyncDelete(WasmEdge_Async *Cxt) WASMEDGE_CAPI_NOEXCEPT;

// <<<<<<<< WasmEdge Async functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

#ifdef __cplusplus
} /// extern "C"
#endif

#endif /// WASMEDGE_C_API_EXECUTION_H
