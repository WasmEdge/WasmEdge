// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/wasmedge_plugin.h - WasmEdge C API -----------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the functions and data structures about plugins in
/// WasmEdge C API.
///
//===----------------------------------------------------------------------===//

#ifndef WASMEDGE_C_API_PLUGIN_H
#define WASMEDGE_C_API_PLUGIN_H

#include "wasmedge/wasmedge_basic.h"

/// Type of option value.
typedef enum WasmEdge_ProgramOptionType {
  /// No option value.
  WasmEdge_ProgramOptionType_None,
  /// Boolean value.
  WasmEdge_ProgramOptionType_Toggle,
  WasmEdge_ProgramOptionType_Int8,
  WasmEdge_ProgramOptionType_Int16,
  WasmEdge_ProgramOptionType_Int32,
  WasmEdge_ProgramOptionType_Int64,
  WasmEdge_ProgramOptionType_UInt8,
  WasmEdge_ProgramOptionType_UInt16,
  WasmEdge_ProgramOptionType_UInt32,
  WasmEdge_ProgramOptionType_UInt64,
  WasmEdge_ProgramOptionType_Float,
  WasmEdge_ProgramOptionType_Double,
  /// WasmEdge_String.
  WasmEdge_ProgramOptionType_String,
} WasmEdge_ProgramOptionType;

/// Program option for plugins.
typedef struct WasmEdge_ProgramOption {
  const char *Name;
  const char *Description;
  WasmEdge_ProgramOptionType Type;
  void *Storage;
  const void *DefaultValue;
} WasmEdge_ProgramOption;

/// Module descriptor for plugins.
///
/// A VM can call `Create` while modules of an earlier set still exist.
typedef struct WasmEdge_ModuleDescriptor {
  const char *Name;
  const char *Description;
  WasmEdge_ModuleInstanceContext *(*Create)(
      const struct WasmEdge_ModuleDescriptor *);
} WasmEdge_ModuleDescriptor;

/// Version data for plugins.
typedef struct WasmEdge_PluginVersionData {
  uint32_t Major;
  uint32_t Minor;
  uint32_t Patch;
  uint32_t Build;
} WasmEdge_PluginVersionData;

/// Plugin descriptor for plugins.
typedef struct WasmEdge_PluginDescriptor {
  const char *Name;
  const char *Description;
  /// Must be `WasmEdge_Plugin_CurrentAPIVersion`. The runtime loads only
  /// plugins of the current version. Version 7 keeps reference values as
  /// offsets in the reference heap, version 8 adds the runtime fields at the
  /// end of the descriptor, and version 9 changes the C++ classes of module
  /// instances. A plugin built for an earlier version must be rebuilt, also
  /// when it uses only the C API.
  uint32_t APIVersion;
  WasmEdge_PluginVersionData Version;
  uint32_t ModuleCount;
  uint32_t ProgramOptionCount;
  WasmEdge_ModuleDescriptor *ModuleDescriptions;
  WasmEdge_ProgramOption *ProgramOptions;
  /// Returns the address of the state that the runtime of the plugin uses. The
  /// runtime refuses a plugin with a null probe. Set this field and the next
  /// one with `WasmEdge_Plugin_RuntimeFields`.
  const void *(*RuntimeProbe)(void)WASMEDGE_CAPI_NOEXCEPT;
  /// Makes the runtime of the plugin use the state of the host. The host calls
  /// it only if the probe gives another state than that of the host.
  uint32_t (*RuntimeAttach)(const void *Envelope) WASMEDGE_CAPI_NOEXCEPT;
} WasmEdge_PluginDescriptor;

/// The fields `RuntimeProbe` and `RuntimeAttach` of a
/// `WasmEdge_PluginDescriptor`, for the runtime that the plugin links. Every
/// plugin needs them. Put the macro at the end of the initializer:
///
///   static WasmEdge_PluginDescriptor Desc = {
///       .Name = "my_plugin",
///       .APIVersion = WasmEdge_Plugin_CurrentAPIVersion,
///       .ModuleCount = 1,
///       .ModuleDescriptions = ModuleDesc,
///       WasmEdge_Plugin_RuntimeFields,
///   };
///
/// In C, the other fields can have designators or not. In C++, the macro has no
/// designators, so the initializer gives every earlier field in order and
/// without one. In C, MSVC gives the warning C4232 at level 4, because the two
/// functions come from a DLL. The plugin can disable it.
#ifdef __cplusplus
#define WasmEdge_Plugin_RuntimeFields                                          \
  &WasmEdge_RuntimeGetBoundState, &wasmedge_plugin_runtime_attach_v1
#else
#define WasmEdge_Plugin_RuntimeFields                                          \
  .RuntimeProbe = &WasmEdge_RuntimeGetBoundState,                              \
  .RuntimeAttach = &wasmedge_plugin_runtime_attach_v1
#endif

#ifdef __cplusplus
extern "C" {
#endif

// >>>>>>>> WasmEdge Plugin functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

// The C++ header of the runtime also declares this function.
#ifndef WASMEDGE_PLUGIN_RUNTIME_ATTACH_V1
#define WASMEDGE_PLUGIN_RUNTIME_ATTACH_V1
/// Make the copy of the runtime that has this function use the state of another
/// copy, the host. The plugin loader calls it through the plugin descriptor.
///
/// \param Envelope the envelope of the host, from
/// `WasmEdge_RuntimeGetAttachEnvelope`.
///
/// \returns 0 if the copy now uses the state of the host. 1 if it never can,
/// and 2 if a later call can succeed.
WASMEDGE_CAPI_EXPORT extern uint32_t
wasmedge_plugin_runtime_attach_v1(const void *Envelope) WASMEDGE_CAPI_NOEXCEPT;
#endif

/// Load plugins with the default search paths.
///
/// The default paths are:
///   1. The paths in the environment variable "WASMEDGE_PLUGIN_PATH",
///      separated by ':' (';' on Windows). Empty entries are ignored.
///   2. The "../plugin/" directory related to the library path if WasmEdge is
///      not installed under "/usr", or the library path itself on Windows.
///   3. The "wasmedge/" directory under the library path, where the plugins
///      are installed ("../lib/wasmedge/" on Windows).
///   4. The ".wasmedge/plugin/" directory under the user profile on Windows.
WASMEDGE_CAPI_EXPORT extern void
WasmEdge_PluginLoadWithDefaultPaths(void) WASMEDGE_CAPI_NOEXCEPT;

/// Load the plugin with the given file or directory.
///
/// For the given file path, this function will load the plug-in.
/// For the given directory path, this function will load the plug-ins under the
/// directory recursively.
///
/// The runtime refuses a plug-in whose plug-in API version, copy of the
/// runtime, C++ ABI, or C++ allocator does not fit, and logs the reason. It
/// remembers such a refusal by the identity of the file (the device and the
/// inode, or the volume and the file index on Windows). So the file stays
/// refused by every path until the process exits, also after a change of its
/// content in place. The same applies to a file without a plug-in descriptor,
/// and to a plug-in whose name is already loaded, but only the debug log has
/// the reason of these two.
///
/// Other refusals are temporary, and the runtime does not remember them.
/// Examples are a library that cannot be opened, and a runtime that cannot
/// create its reference heap. A later call for the same file can then succeed.
///
/// The runtime remembers an accepted file also by its path, as the caller gave
/// it. A later call with the same path does nothing, also if the path then
/// names another file. This is the case after a replacement of the file, and
/// for a relative path after a change of the working directory.
///
/// If a rename puts a new file at the path of a refused one, the new file is
/// not refused for the old reason. But glibc still gives the old library for a
/// path while that library is loaded, and the runtime unloads no library. So
/// the path does not give the new file. On Linux with procfs, the runtime finds
/// that the library in memory is not the file at the path, and refuses it. On
/// other hosts, this check uses the path of the library, so it can miss a file
/// that was replaced.
///
/// If the process refused the old version of a plug-in, the caller can put the
/// new version at a path that the process did not load before. If the process
/// accepted the old version, only a new process can load the new one, because a
/// plug-in with the same name is already loaded.
///
/// A library that this function opened is never unloaded, also if it is
/// refused. The caller must limit the number of different files that it loads.
///
/// The call can wait for another thread that loads the same file. It fails at
/// once instead if the calling thread loads a plug-in itself, is in a call of a
/// VM, or runs a finalizer. A later call can then succeed.
///
/// \param Path the path to plug-in file or directory.
WASMEDGE_CAPI_EXPORT extern void
WasmEdge_PluginLoadFromPath(const char *Path) WASMEDGE_CAPI_NOEXCEPT;

/// Get the length of loaded plug-in list.
///
/// \returns length of loaded plug-in list.
WASMEDGE_CAPI_EXPORT extern uint32_t
WasmEdge_PluginListPluginsLength(void) WASMEDGE_CAPI_NOEXCEPT;

/// List the loaded plug-ins with their names.
///
/// The returned plug-in names stored in the `Names` array are owned by the
/// internal WasmEdge plug-in storage, and the caller should __NOT__ call the
/// `WasmEdge_StringDelete`.
/// If the `Names` buffer length is smaller than the result of the loaded
/// plug-in list size, the overflowed return values will be discarded.
///
/// \param [out] Names the output WasmEdge_String buffer of the function names.
/// \param Len the buffer length.
///
/// \returns actual loaded plug-in list size.
WASMEDGE_CAPI_EXPORT extern uint32_t
WasmEdge_PluginListPlugins(WasmEdge_String *Names,
                           const uint32_t Len) WASMEDGE_CAPI_NOEXCEPT;

/// Find the loaded plug-in context by name.
///
/// After loading the plug-ins from default paths or the given path, developers
/// can use this API to retrieve the plug-in context by name. Then developers
/// can create the module instance from the plug-in contexts.
///
/// \param Name the plug-in name WasmEdge_String.
///
/// \returns pointer to the plug-in context. NULL if the plug-in not found.
WASMEDGE_CAPI_EXPORT extern const WasmEdge_PluginContext *
WasmEdge_PluginFind(const WasmEdge_String Name) WASMEDGE_CAPI_NOEXCEPT;

/// Get the plug-in name of the plug-in context.
///
/// The returned string object is linked to the plug-in name of the plug-in
/// context, and the caller should __NOT__ call the `WasmEdge_StringDelete`.
///
/// \param Cxt the WasmEdge_PluginContext.
///
/// \returns string object. Length will be 0 and Buf will be NULL if failed.
WASMEDGE_CAPI_EXPORT extern WasmEdge_String WasmEdge_PluginGetPluginName(
    const WasmEdge_PluginContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// Get the length of module list in the plug-in context.
///
/// There may be several modules in a plug-in. Developers can use this function
/// to get the length of the module list in a plug-in.
///
/// \param Cxt the WasmEdge_PluginContext to get the length of the module list.
///
/// \returns length of module list.
WASMEDGE_CAPI_EXPORT extern uint32_t WasmEdge_PluginListModuleLength(
    const WasmEdge_PluginContext *Cxt) WASMEDGE_CAPI_NOEXCEPT;

/// List the modules in the plug-in context with their names.
///
/// The returned module names stored in the `Names` array are owned by the
/// internal WasmEdge plug-in storage, and the caller should __NOT__ call the
/// `WasmEdge_StringDelete`.
/// If the `Names` buffer length is smaller than the result of the loaded
/// plug-in list size, the overflowed return values will be discarded.
///
/// \param Cxt the WasmEdge_PluginContext to list the modules.
/// \param [out] Names the output WasmEdge_String buffer of the function names.
/// \param Len the buffer length.
///
/// \returns actual module list size of the plug-in.
WASMEDGE_CAPI_EXPORT extern uint32_t
WasmEdge_PluginListModule(const WasmEdge_PluginContext *Cxt,
                          WasmEdge_String *Names,
                          const uint32_t Len) WASMEDGE_CAPI_NOEXCEPT;

/// Create the module instance in the plug-in by the module name.
///
/// By giving the module name, developers can retrieve the module in the plug-in
/// and create the module instance.
/// The caller owns the object and should call `WasmEdge_ModuleInstanceDelete`
/// to destroy it.
///
/// The creation also fails if the runtime cannot start its reference heap. A
/// later call tries again.
///
/// \param Cxt the WasmEdge_PluginContext to retrieve and create module.
/// \param ModuleName the module name to retrieve.
///
/// \returns pointer to the module instance context, NULL if the module name not
/// found in the plug-in or the plug-in is not valid.
WASMEDGE_CAPI_EXPORT extern WasmEdge_ModuleInstanceContext *
WasmEdge_PluginCreateModule(const WasmEdge_PluginContext *Cxt,
                            const WasmEdge_String ModuleName)
    WASMEDGE_CAPI_NOEXCEPT;

/// Initialize the wasi_nn plug-in.
///
/// This function will initialize the wasi_nn plug-in with the preloads string
/// list. Only available after loading the wasi_nn plug-in and before creating
/// the module instance from the plug-in.
///
/// \param NNPreloads the preload string list. NULL if the length is 0.
/// \param PreloadsLen the length of the preload list.
WASMEDGE_CAPI_EXPORT extern void
WasmEdge_PluginInitWASINN(const char *const *NNPreloads,
                          const uint32_t PreloadsLen) WASMEDGE_CAPI_NOEXCEPT;

/// Implemented by plugins to return the plugin descriptor.
///
/// This function and the runtime fields of the descriptor must not use a VM or
/// an executor. A static initializer of the plugin must not call WasmEdge.
///
/// \returns the plugin descriptor.
WASMEDGE_CAPI_PLUGIN_EXPORT extern const WasmEdge_PluginDescriptor *
WasmEdge_Plugin_GetDescriptor(void);

// <<<<<<<< WasmEdge Plugin functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

#ifdef __cplusplus
} /// extern "C"
#endif

#endif /// WASMEDGE_C_API_PLUGIN_H
