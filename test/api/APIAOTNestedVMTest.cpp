// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

// Regression test: a host function that runs compiled wasm in a nested VM must
// not clobber the executor reference seen by the outer compiled wasm.

#include "wasmedge/wasmedge.h"

#include <array>
#include <cstdint>
#include <gtest/gtest.h>

namespace {

const char *PathNestedWasmCompiled = "aot_nested.wasm";

// Data of the host functions.
struct HostData {
  WasmEdge_ExecutorContext *Executor = nullptr;
  WasmEdge_ExecutorContext *NestedExecutor = nullptr;
  uint32_t CalledHostFnCheck = 0;
  uint32_t CalledHostFnOverwrite = 0;
};

void callWasm(HostData &Data, WasmEdge_ExecutorContext *Executor,
              const char *FnName);

// Host function to check the executor of the calling frame.
WasmEdge_Result hostFnCheck(void *Data,
                            const WasmEdge_CallingFrameContext *Frame,
                            const WasmEdge_Value *, WasmEdge_Value *) {
  // Function type: {} -> {}
  auto *Host = static_cast<HostData *>(Data);
  ++Host->CalledHostFnCheck;
  EXPECT_EQ(WasmEdge_CallingFrameGetExecutor(Frame), Host->Executor);
  return WasmEdge_Result_Success;
}

// Host function to run the function "wasmFnOverwrite" in a nested VM.
WasmEdge_Result hostFnOverwrite(void *Data,
                                const WasmEdge_CallingFrameContext *,
                                const WasmEdge_Value *, WasmEdge_Value *) {
  // Function type: {} -> {}
  auto *Host = static_cast<HostData *>(Data);
  ++Host->CalledHostFnOverwrite;
  callWasm(*Host, Host->NestedExecutor, "wasmFnOverwrite");
  return WasmEdge_Result_Success;
}

// Helper function to run a function of the compiled module in a new store.
void callWasm(HostData &Data, WasmEdge_ExecutorContext *Executor,
              const char *FnName) {
  WasmEdge_String Name;
  WasmEdge_FunctionTypeContext *HostFType = nullptr;
  WasmEdge_FunctionInstanceContext *HostFunc = nullptr;

  // Load and validate the compiled module.
  WasmEdge_ConfigureContext *Conf = WasmEdge_ConfigureCreate();
  WasmEdge_ConfigureSetRunMode(Conf, WasmEdge_RunMode_AOT);
  WasmEdge_LoaderContext *Loader = WasmEdge_LoaderCreate(Conf);
  WasmEdge_ConfigureDelete(Conf);
  WasmEdge_ASTModuleContext *Module = nullptr;
  ASSERT_TRUE(WasmEdge_ResultOK(
      WasmEdge_LoaderParseFromFile(Loader, &Module, PathNestedWasmCompiled)));
  WasmEdge_LoaderDelete(Loader);
  WasmEdge_ValidatorContext *Validator = WasmEdge_ValidatorCreate(nullptr);
  ASSERT_TRUE(WasmEdge_ResultOK(WasmEdge_ValidatorValidate(Validator, Module)));
  WasmEdge_ValidatorDelete(Validator);

  // Register the module instance "env" with the host functions.
  WasmEdge_StoreContext *Store = WasmEdge_StoreCreate();
  Name = WasmEdge_StringCreateByCString("env");
  WasmEdge_ModuleInstanceContext *HostMod = WasmEdge_ModuleInstanceCreate(Name);
  WasmEdge_StringDelete(Name);
  HostFType = WasmEdge_FunctionTypeCreate(nullptr, 0, nullptr, 0);
  HostFunc = WasmEdge_FunctionInstanceCreate(HostFType, hostFnCheck, &Data, 0);
  Name = WasmEdge_StringCreateByCString("hostFnCheck");
  WasmEdge_ModuleInstanceAddFunction(HostMod, Name, HostFunc);
  WasmEdge_StringDelete(Name);
  HostFunc =
      WasmEdge_FunctionInstanceCreate(HostFType, hostFnOverwrite, &Data, 0);
  Name = WasmEdge_StringCreateByCString("hostFnOverwrite");
  WasmEdge_ModuleInstanceAddFunction(HostMod, Name, HostFunc);
  WasmEdge_StringDelete(Name);
  WasmEdge_FunctionTypeDelete(HostFType);
  ASSERT_TRUE(WasmEdge_ResultOK(
      WasmEdge_ExecutorRegisterImport(Executor, Store, HostMod)));

  // Instantiate the module and invoke the function.
  WasmEdge_ModuleInstanceContext *Instance = nullptr;
  ASSERT_TRUE(WasmEdge_ResultOK(
      WasmEdge_ExecutorInstantiate(Executor, &Instance, Store, Module)));
  Name = WasmEdge_StringCreateByCString(FnName);
  WasmEdge_FunctionInstanceContext *WasmFn =
      WasmEdge_ModuleInstanceFindFunction(Instance, Name);
  WasmEdge_StringDelete(Name);
  ASSERT_NE(WasmFn, nullptr);
  ASSERT_TRUE(WasmEdge_ResultOK(
      WasmEdge_ExecutorInvoke(Executor, WasmFn, nullptr, 0, nullptr, 0)));

  WasmEdge_ModuleInstanceDelete(Instance);
  WasmEdge_ModuleInstanceDelete(HostMod);
  WasmEdge_StoreDelete(Store);
  WasmEdge_ASTModuleDelete(Module);
}

// wasmFn calls hostFnCheck, then hostFnOverwrite (nested VM running
// wasmFnOverwrite), then hostFnCheck, which must still see the outer executor.
TEST(APIAOTNestedVMTest, NestedVM) {
  // (module
  //   (import "env" "hostFnCheck" (func $hostFnCheck))
  //   (import "env" "hostFnOverwrite" (func $hostFnOverwrite))
  //   (func (export "wasmFnOverwrite")
  //   )
  //   (func (export "wasmFn")
  //     call $hostFnCheck
  //     call $hostFnOverwrite
  //     call $hostFnCheck
  //   )
  // )
  std::array<uint8_t, 107> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
      0x00, 0x00, 0x02, 0x29, 0x02, 0x03, 0x65, 0x6e, 0x76, 0x0b, 0x68, 0x6f,
      0x73, 0x74, 0x46, 0x6e, 0x43, 0x68, 0x65, 0x63, 0x6b, 0x00, 0x00, 0x03,
      0x65, 0x6e, 0x76, 0x0f, 0x68, 0x6f, 0x73, 0x74, 0x46, 0x6e, 0x4f, 0x76,
      0x65, 0x72, 0x77, 0x72, 0x69, 0x74, 0x65, 0x00, 0x00, 0x03, 0x03, 0x02,
      0x00, 0x00, 0x07, 0x1c, 0x02, 0x0f, 0x77, 0x61, 0x73, 0x6d, 0x46, 0x6e,
      0x4f, 0x76, 0x65, 0x72, 0x77, 0x72, 0x69, 0x74, 0x65, 0x00, 0x02, 0x06,
      0x77, 0x61, 0x73, 0x6d, 0x46, 0x6e, 0x00, 0x03, 0x0a, 0x0d, 0x02, 0x02,
      0x00, 0x0b, 0x08, 0x00, 0x10, 0x00, 0x10, 0x01, 0x10, 0x00, 0x0b};

  WasmEdge_CompilerContext *Compiler = WasmEdge_CompilerCreate(nullptr);
  ASSERT_TRUE(WasmEdge_ResultOK(WasmEdge_CompilerCompileFromBuffer(
      Compiler, Wasm.data(), Wasm.size(), PathNestedWasmCompiled)));
  WasmEdge_CompilerDelete(Compiler);

  HostData Data;
  Data.Executor = WasmEdge_ExecutorCreate(nullptr, nullptr);
  Data.NestedExecutor = WasmEdge_ExecutorCreate(nullptr, nullptr);
  callWasm(Data, Data.Executor, "wasmFn");
  // wasmedge doesn't build GMock by default
  EXPECT_EQ(Data.CalledHostFnCheck, 2U);
  EXPECT_EQ(Data.CalledHostFnOverwrite, 1U);
  WasmEdge_ExecutorDelete(Data.NestedExecutor);
  WasmEdge_ExecutorDelete(Data.Executor);
}

} // namespace
