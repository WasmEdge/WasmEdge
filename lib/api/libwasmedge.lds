WASMEDGE_0.16 {
  global:
    WasmEdge*;
    extern "C++" {
      WasmEdge::*
    };
    extern "C++" {
      wasm::*
    };
    wasm_*;
    __jit_debug_descriptor;
    __jit_debug_register_code;

  local:
    # Internal names of the backward-compat shims (see
    # lib/api/wasmedge_compat.cpp).
    # They need default visibility so `.symver` can export their versioned
    # aliases, but their own names match the `WasmEdge*` pattern above; listing
    # them here (an exact match outranks the wildcard) keeps them unexported.
    WasmEdge_LimitIsEqual_Compat_016;
    WasmEdge_MemoryTypeCreate_Compat_016;
    WasmEdge_MemoryTypeGetLimit_Compat_016;
    WasmEdge_TableTypeCreate_Compat_016;
    WasmEdge_TableTypeGetLimit_Compat_016;
    WasmEdge_ModuleInstanceAddFunction_Compat_017;
    WasmEdge_ModuleInstanceAddTable_Compat_017;
    WasmEdge_ModuleInstanceAddMemory_Compat_017;
    WasmEdge_ModuleInstanceAddGlobal_Compat_017;
    *;
};

WASMEDGE_0.17 {
  global:
    WasmEdge_LimitIsEqual;
    WasmEdge_MemoryTypeCreate;
    WasmEdge_MemoryTypeGetLimit;
    WasmEdge_TableTypeCreate;
    WasmEdge_TableTypeGetLimit;
} WASMEDGE_0.16;

WASMEDGE_0.18 {
  global:
    wasmedge_plugin_runtime_attach_v1;
    wasmedge_refheap_attach;
    WasmEdge_ModuleInstanceAddFunction;
    WasmEdge_ModuleInstanceAddTable;
    WasmEdge_ModuleInstanceAddMemory;
    WasmEdge_ModuleInstanceAddGlobal;
} WASMEDGE_0.17;
