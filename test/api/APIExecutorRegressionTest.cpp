// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "wasmedge/wasmedge.h"

#include <array>
#include <cstdint>
#include <fmt/format.h>
#include <gtest/gtest.h>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace {

// The following are the functions and class definitions passed as references.

// Test: function passed as a function pointer.
uint32_t MulFunc(uint32_t A, uint32_t B) { return A * B; }

// Test: class passed as a reference.
class AddClass {
public:
  uint32_t add(uint32_t A, uint32_t B) const { return A + B; }
};

// Test: functor passed as a reference.
struct SquareStruct {
  uint32_t operator()(uint32_t Val) const { return Val * Val; }
};

// The following are the host function definitions.

// Host function to call a functor through an external reference.
WasmEdge_Result ExternFunctorSquare(void *,
                                    const WasmEdge_CallingFrameContext *,
                                    const WasmEdge_Value *In,
                                    WasmEdge_Value *Out) {
  // Function type: {externref, i32} -> {i32}
  void *Ptr = WasmEdge_ValueGetExternRef(In[0]);
  SquareStruct &Obj = *reinterpret_cast<SquareStruct *>(Ptr);
  uint32_t C = Obj(static_cast<uint32_t>(WasmEdge_ValueGetI32(In[1])));
  Out[0] = WasmEdge_ValueGenI32(static_cast<int32_t>(C));
  return WasmEdge_Result_Success;
}

// Host function to access a class through an external reference.
WasmEdge_Result ExternClassAdd(void *, const WasmEdge_CallingFrameContext *,
                               const WasmEdge_Value *In, WasmEdge_Value *Out) {
  // Function type: {externref, i32, i32} -> {i32}
  void *Ptr = WasmEdge_ValueGetExternRef(In[0]);
  AddClass &Obj = *reinterpret_cast<AddClass *>(Ptr);
  uint32_t C = Obj.add(static_cast<uint32_t>(WasmEdge_ValueGetI32(In[1])),
                       static_cast<uint32_t>(WasmEdge_ValueGetI32(In[2])));
  Out[0] = WasmEdge_ValueGenI32(static_cast<int32_t>(C));
  return WasmEdge_Result_Success;
}

// Host function to call a function through an external reference as a function
// pointer.
WasmEdge_Result ExternFuncMul(void *, const WasmEdge_CallingFrameContext *,
                              const WasmEdge_Value *In, WasmEdge_Value *Out) {
  // Function type: {externref, i32, i32} -> {i32}
  void *Ptr = WasmEdge_ValueGetExternRef(In[0]);
  uint32_t (*Obj)(uint32_t, uint32_t) =
      *reinterpret_cast<uint32_t (*)(uint32_t, uint32_t)>(Ptr);
  uint32_t C = Obj(static_cast<uint32_t>(WasmEdge_ValueGetI32(In[1])),
                   static_cast<uint32_t>(WasmEdge_ValueGetI32(In[2])));
  Out[0] = WasmEdge_ValueGenI32(static_cast<int32_t>(C));
  return WasmEdge_Result_Success;
}

// Host function to output std::string through std::ostream
WasmEdge_Result ExternSTLOStreamStr(void *,
                                    const WasmEdge_CallingFrameContext *,
                                    const WasmEdge_Value *In,
                                    WasmEdge_Value *) {
  // Function type: {externref, externref} -> {}
  void *Ptr0 = WasmEdge_ValueGetExternRef(In[0]);
  void *Ptr1 = WasmEdge_ValueGetExternRef(In[1]);
  std::ostream &RefOS = *reinterpret_cast<std::ostream *>(Ptr0);
  std::string &RefStr = *reinterpret_cast<std::string *>(Ptr1);
  RefOS << RefStr;
  return WasmEdge_Result_Success;
}

// Host function to output uint32_t through std::ostream
WasmEdge_Result ExternSTLOStreamU32(void *,
                                    const WasmEdge_CallingFrameContext *,
                                    const WasmEdge_Value *In,
                                    WasmEdge_Value *) {
  // Function type: {externref, i32} -> {}
  void *Ptr = WasmEdge_ValueGetExternRef(In[0]);
  std::ostream &RefOS = *reinterpret_cast<std::ostream *>(Ptr);
  RefOS << static_cast<uint32_t>(WasmEdge_ValueGetI32(In[1]));
  return WasmEdge_Result_Success;
}

// Host function to insert {key, val} into std::map<std::string, std::string>.
WasmEdge_Result ExternSTLMapInsert(void *, const WasmEdge_CallingFrameContext *,
                                   const WasmEdge_Value *In, WasmEdge_Value *) {
  // Function type: {externref, externref, externref} -> {}
  void *Ptr0 = WasmEdge_ValueGetExternRef(In[0]);
  void *Ptr1 = WasmEdge_ValueGetExternRef(In[1]);
  void *Ptr2 = WasmEdge_ValueGetExternRef(In[2]);
  auto &Map = *reinterpret_cast<std::map<std::string, std::string> *>(Ptr0);
  auto &Key = *reinterpret_cast<std::string *>(Ptr1);
  auto &Val = *reinterpret_cast<std::string *>(Ptr2);
  Map[Key] = Val;
  return WasmEdge_Result_Success;
}

// Host function to erase std::map<std::string, std::string> by key.
WasmEdge_Result ExternSTLMapErase(void *, const WasmEdge_CallingFrameContext *,
                                  const WasmEdge_Value *In, WasmEdge_Value *) {
  // Function type: {externref, externref} -> {}
  void *Ptr0 = WasmEdge_ValueGetExternRef(In[0]);
  void *Ptr1 = WasmEdge_ValueGetExternRef(In[1]);
  auto &Map = *reinterpret_cast<std::map<std::string, std::string> *>(Ptr0);
  auto &Key = *reinterpret_cast<std::string *>(Ptr1);
  Map.erase(Key);
  return WasmEdge_Result_Success;
}

// Host function to insert a key into std::set<uint32_t>.
WasmEdge_Result ExternSTLSetInsert(void *, const WasmEdge_CallingFrameContext *,
                                   const WasmEdge_Value *In, WasmEdge_Value *) {
  // Function type: {externref, i32} -> {}
  void *Ptr = WasmEdge_ValueGetExternRef(In[0]);
  auto &Set = *reinterpret_cast<std::set<uint32_t> *>(Ptr);
  Set.insert(static_cast<uint32_t>(WasmEdge_ValueGetI32(In[1])));
  return WasmEdge_Result_Success;
}

// Host function to erase std::set<uint32_t> by key.
WasmEdge_Result ExternSTLSetErase(void *, const WasmEdge_CallingFrameContext *,
                                  const WasmEdge_Value *In, WasmEdge_Value *) {
  // Function type: {externref, i32} -> {}
  void *Ptr = WasmEdge_ValueGetExternRef(In[0]);
  auto &Set = *reinterpret_cast<std::set<uint32_t> *>(Ptr);
  Set.erase(static_cast<uint32_t>(WasmEdge_ValueGetI32(In[1])));
  return WasmEdge_Result_Success;
}

// Host function to push a value into std::vector<uint32_t>.
WasmEdge_Result ExternSTLVectorPush(void *,
                                    const WasmEdge_CallingFrameContext *,
                                    const WasmEdge_Value *In,
                                    WasmEdge_Value *) {
  // Function type: {externref, i32} -> {}
  void *Ptr = WasmEdge_ValueGetExternRef(In[0]);
  auto &Vec = *reinterpret_cast<std::vector<uint32_t> *>(Ptr);
  Vec.push_back(static_cast<uint32_t>(WasmEdge_ValueGetI32(In[1])));
  return WasmEdge_Result_Success;
}

// Host function to sum values in a slice of std::vector<uint32_t>.
WasmEdge_Result ExternSTLVectorSum(void *, const WasmEdge_CallingFrameContext *,
                                   const WasmEdge_Value *In,
                                   WasmEdge_Value *Out) {
  // Function type: {externref, externref} -> {i32}
  void *Ptr0 = WasmEdge_ValueGetExternRef(In[0]);
  void *Ptr1 = WasmEdge_ValueGetExternRef(In[1]);
  auto &It = *reinterpret_cast<std::vector<uint32_t>::iterator *>(Ptr0);
  auto &ItEnd = *reinterpret_cast<std::vector<uint32_t>::iterator *>(Ptr1);
  uint32_t Sum = 0;
  while (It != ItEnd) {
    Sum += *It;
    It++;
  }
  Out[0] = WasmEdge_ValueGenI32(static_cast<int32_t>(Sum));
  return WasmEdge_Result_Success;
}

// Host function to tell whether an external reference holds a host object.
WasmEdge_Result ExternIsObject(void *, const WasmEdge_CallingFrameContext *,
                               const WasmEdge_Value *In, WasmEdge_Value *Out) {
  // Function type: {externref} -> {i32}
  void *Ptr = WasmEdge_ValueGetExternRef(In[0]);
  Out[0] = WasmEdge_ValueGenI32(Ptr != nullptr ? 1 : 0);
  return WasmEdge_Result_Success;
}

// Helper function to create the "extern_module" module instance.
WasmEdge_ModuleInstanceContext *createExternModule() {
  WasmEdge_String HostName;
  WasmEdge_FunctionTypeContext *HostFType = nullptr;
  WasmEdge_FunctionInstanceContext *HostFunc = nullptr;
  WasmEdge_ValType P[3], R[1];

  HostName = WasmEdge_StringCreateByCString("extern_module");
  WasmEdge_ModuleInstanceContext *HostMod =
      WasmEdge_ModuleInstanceCreate(HostName);
  WasmEdge_StringDelete(HostName);

  // Add host function "functor_square": {externref, i32} -> {i32}
  P[0] = WasmEdge_ValTypeGenExternRef();
  P[1] = WasmEdge_ValTypeGenI32();
  R[0] = WasmEdge_ValTypeGenI32();
  HostFType = WasmEdge_FunctionTypeCreate(P, 2, R, 1);
  HostFunc = WasmEdge_FunctionInstanceCreate(HostFType, ExternFunctorSquare,
                                             nullptr, 0);
  WasmEdge_FunctionTypeDelete(HostFType);
  HostName = WasmEdge_StringCreateByCString("functor_square");
  WasmEdge_ModuleInstanceAddFunction(HostMod, HostName, HostFunc);
  WasmEdge_StringDelete(HostName);

  // Add host function "class_add": {externref, i32, i32} -> {i32}
  P[2] = WasmEdge_ValTypeGenI32();
  HostFType = WasmEdge_FunctionTypeCreate(P, 3, R, 1);
  HostFunc =
      WasmEdge_FunctionInstanceCreate(HostFType, ExternClassAdd, nullptr, 0);
  WasmEdge_FunctionTypeDelete(HostFType);
  HostName = WasmEdge_StringCreateByCString("class_add");
  WasmEdge_ModuleInstanceAddFunction(HostMod, HostName, HostFunc);
  WasmEdge_StringDelete(HostName);

  // Add host function "func_mul": {externref, i32, i32} -> {i32}
  HostFType = WasmEdge_FunctionTypeCreate(P, 3, R, 1);
  HostFunc =
      WasmEdge_FunctionInstanceCreate(HostFType, ExternFuncMul, nullptr, 0);
  WasmEdge_FunctionTypeDelete(HostFType);
  HostName = WasmEdge_StringCreateByCString("func_mul");
  WasmEdge_ModuleInstanceAddFunction(HostMod, HostName, HostFunc);
  WasmEdge_StringDelete(HostName);

  // Add host function "stl_ostream_str": {externref, externref} -> {}
  P[1] = WasmEdge_ValTypeGenExternRef();
  HostFType = WasmEdge_FunctionTypeCreate(P, 2, nullptr, 0);
  HostFunc = WasmEdge_FunctionInstanceCreate(HostFType, ExternSTLOStreamStr,
                                             nullptr, 0);
  WasmEdge_FunctionTypeDelete(HostFType);
  HostName = WasmEdge_StringCreateByCString("stl_ostream_str");
  WasmEdge_ModuleInstanceAddFunction(HostMod, HostName, HostFunc);
  WasmEdge_StringDelete(HostName);

  // Add host function "stl_ostream_u32": {externref, i32} -> {}
  P[1] = WasmEdge_ValTypeGenI32();
  HostFType = WasmEdge_FunctionTypeCreate(P, 2, nullptr, 0);
  HostFunc = WasmEdge_FunctionInstanceCreate(HostFType, ExternSTLOStreamU32,
                                             nullptr, 0);
  WasmEdge_FunctionTypeDelete(HostFType);
  HostName = WasmEdge_StringCreateByCString("stl_ostream_u32");
  WasmEdge_ModuleInstanceAddFunction(HostMod, HostName, HostFunc);
  WasmEdge_StringDelete(HostName);

  // Add host function "stl_map_insert": {externref, externref, externref}->{}
  P[1] = WasmEdge_ValTypeGenExternRef();
  P[2] = WasmEdge_ValTypeGenExternRef();
  HostFType = WasmEdge_FunctionTypeCreate(P, 3, nullptr, 0);
  HostFunc = WasmEdge_FunctionInstanceCreate(HostFType, ExternSTLMapInsert,
                                             nullptr, 0);
  WasmEdge_FunctionTypeDelete(HostFType);
  HostName = WasmEdge_StringCreateByCString("stl_map_insert");
  WasmEdge_ModuleInstanceAddFunction(HostMod, HostName, HostFunc);
  WasmEdge_StringDelete(HostName);

  // Add host function "stl_map_erase": {externref, externref}->{}
  HostFType = WasmEdge_FunctionTypeCreate(P, 2, nullptr, 0);
  HostFunc =
      WasmEdge_FunctionInstanceCreate(HostFType, ExternSTLMapErase, nullptr, 0);
  WasmEdge_FunctionTypeDelete(HostFType);
  HostName = WasmEdge_StringCreateByCString("stl_map_erase");
  WasmEdge_ModuleInstanceAddFunction(HostMod, HostName, HostFunc);
  WasmEdge_StringDelete(HostName);

  // Add host function "stl_set_insert": {externref, i32}->{}
  P[1] = WasmEdge_ValTypeGenI32();
  HostFType = WasmEdge_FunctionTypeCreate(P, 2, nullptr, 0);
  HostFunc = WasmEdge_FunctionInstanceCreate(HostFType, ExternSTLSetInsert,
                                             nullptr, 0);
  WasmEdge_FunctionTypeDelete(HostFType);
  HostName = WasmEdge_StringCreateByCString("stl_set_insert");
  WasmEdge_ModuleInstanceAddFunction(HostMod, HostName, HostFunc);
  WasmEdge_StringDelete(HostName);

  // Add host function "stl_set_erase": {externref, i32}->{}
  HostFType = WasmEdge_FunctionTypeCreate(P, 2, nullptr, 0);
  HostFunc =
      WasmEdge_FunctionInstanceCreate(HostFType, ExternSTLSetErase, nullptr, 0);
  WasmEdge_FunctionTypeDelete(HostFType);
  HostName = WasmEdge_StringCreateByCString("stl_set_erase");
  WasmEdge_ModuleInstanceAddFunction(HostMod, HostName, HostFunc);
  WasmEdge_StringDelete(HostName);

  // Add host function "stl_vector_push": {externref, i32}->{}
  HostFType = WasmEdge_FunctionTypeCreate(P, 2, nullptr, 0);
  HostFunc = WasmEdge_FunctionInstanceCreate(HostFType, ExternSTLVectorPush,
                                             nullptr, 0);
  WasmEdge_FunctionTypeDelete(HostFType);
  HostName = WasmEdge_StringCreateByCString("stl_vector_push");
  WasmEdge_ModuleInstanceAddFunction(HostMod, HostName, HostFunc);
  WasmEdge_StringDelete(HostName);

  // Add host function "stl_vector_sum": {externref, externref} -> {i32}
  P[1] = WasmEdge_ValTypeGenExternRef();
  HostFType = WasmEdge_FunctionTypeCreate(P, 2, R, 1);
  HostFunc = WasmEdge_FunctionInstanceCreate(HostFType, ExternSTLVectorSum,
                                             nullptr, 0);
  WasmEdge_FunctionTypeDelete(HostFType);
  HostName = WasmEdge_StringCreateByCString("stl_vector_sum");
  WasmEdge_ModuleInstanceAddFunction(HostMod, HostName, HostFunc);
  WasmEdge_StringDelete(HostName);

  // Add host function "is_object": {externref} -> {i32}
  HostFType = WasmEdge_FunctionTypeCreate(P, 1, R, 1);
  HostFunc =
      WasmEdge_FunctionInstanceCreate(HostFType, ExternIsObject, nullptr, 0);
  WasmEdge_FunctionTypeDelete(HostFType);
  HostName = WasmEdge_StringCreateByCString("is_object");
  WasmEdge_ModuleInstanceAddFunction(HostMod, HostName, HostFunc);
  WasmEdge_StringDelete(HostName);

  return HostMod;
}

TEST(APIExecutorRegressionTest, ExternRef) {
  // Test externref arguments.
  //
  //   1.  Host functions and class objects.
  //   2.  STL streams and containers.
  //   3.  References that a module converts from its own.

  // Host functions and class objects.
  {
    // (module
    //   (type (;0;) (func (param externref i32) (result i32)))
    //   (type (;1;) (func (param externref i32 i32) (result i32)))
    //   (type (;2;) (func (param externref externref i32 i32) (result i32)))
    //   (import "extern_module" "functor_square"
    //     (func $functor_square (type 0)))
    //   (import "extern_module" "class_add" (func $class_add (;1;) (type 1)))
    //   (import "extern_module" "func_mul" (func $func_mul (;2;) (type 1)))
    //   (memory (;0;) 1)
    //   (export "memory" (memory 0))
    //   (export "call_add" (func 3))
    //   (export "call_mul" (func 4))
    //   (export "call_square" (func 5))
    //   (export "call_add_square" (func 6))
    //   (func (;3;) (type 1) (param externref i32 i32) (result i32)
    //     local.get 0
    //     local.get 1
    //     local.get 2
    //     call $class_add
    //   )
    //   (func (;4;) (type 1) (param externref i32 i32) (result i32)
    //     local.get 0
    //     local.get 1
    //     local.get 2
    //     call $func_mul
    //   )
    //   (func (;5;) (type 0) (param externref i32) (result i32)
    //     local.get 0
    //     local.get 1
    //     call $functor_square
    //   )
    //   (func (;6;) (type 2) (param externref externref i32 i32) (result i32)
    //     local.get 1
    //     local.get 0
    //     local.get 2
    //     local.get 3
    //     call $class_add
    //     call $functor_square
    //   )
    // )
    std::array<uint8_t, 348> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x16, 0x03, 0x60,
        0x02, 0x6f, 0x7f, 0x01, 0x7f, 0x60, 0x03, 0x6f, 0x7f, 0x7f, 0x01, 0x7f,
        0x60, 0x04, 0x6f, 0x6f, 0x7f, 0x7f, 0x01, 0x7f, 0x02, 0x53, 0x03, 0x0d,
        0x65, 0x78, 0x74, 0x65, 0x72, 0x6e, 0x5f, 0x6d, 0x6f, 0x64, 0x75, 0x6c,
        0x65, 0x0e, 0x66, 0x75, 0x6e, 0x63, 0x74, 0x6f, 0x72, 0x5f, 0x73, 0x71,
        0x75, 0x61, 0x72, 0x65, 0x00, 0x00, 0x0d, 0x65, 0x78, 0x74, 0x65, 0x72,
        0x6e, 0x5f, 0x6d, 0x6f, 0x64, 0x75, 0x6c, 0x65, 0x09, 0x63, 0x6c, 0x61,
        0x73, 0x73, 0x5f, 0x61, 0x64, 0x64, 0x00, 0x01, 0x0d, 0x65, 0x78, 0x74,
        0x65, 0x72, 0x6e, 0x5f, 0x6d, 0x6f, 0x64, 0x75, 0x6c, 0x65, 0x08, 0x66,
        0x75, 0x6e, 0x63, 0x5f, 0x6d, 0x75, 0x6c, 0x00, 0x01, 0x03, 0x05, 0x04,
        0x01, 0x01, 0x00, 0x02, 0x05, 0x03, 0x01, 0x00, 0x01, 0x07, 0x40, 0x05,
        0x06, 0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02, 0x00, 0x08, 0x63, 0x61,
        0x6c, 0x6c, 0x5f, 0x61, 0x64, 0x64, 0x00, 0x03, 0x08, 0x63, 0x61, 0x6c,
        0x6c, 0x5f, 0x6d, 0x75, 0x6c, 0x00, 0x04, 0x0b, 0x63, 0x61, 0x6c, 0x6c,
        0x5f, 0x73, 0x71, 0x75, 0x61, 0x72, 0x65, 0x00, 0x05, 0x0f, 0x63, 0x61,
        0x6c, 0x6c, 0x5f, 0x61, 0x64, 0x64, 0x5f, 0x73, 0x71, 0x75, 0x61, 0x72,
        0x65, 0x00, 0x06, 0x0a, 0x2f, 0x04, 0x0a, 0x00, 0x20, 0x00, 0x20, 0x01,
        0x20, 0x02, 0x10, 0x01, 0x0b, 0x0a, 0x00, 0x20, 0x00, 0x20, 0x01, 0x20,
        0x02, 0x10, 0x02, 0x0b, 0x08, 0x00, 0x20, 0x00, 0x20, 0x01, 0x10, 0x00,
        0x0b, 0x0e, 0x00, 0x20, 0x01, 0x20, 0x00, 0x20, 0x02, 0x20, 0x03, 0x10,
        0x01, 0x10, 0x00, 0x0b, 0x00, 0x66, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x01,
        0x26, 0x03, 0x00, 0x0e, 0x66, 0x75, 0x6e, 0x63, 0x74, 0x6f, 0x72, 0x5f,
        0x73, 0x71, 0x75, 0x61, 0x72, 0x65, 0x01, 0x09, 0x63, 0x6c, 0x61, 0x73,
        0x73, 0x5f, 0x61, 0x64, 0x64, 0x02, 0x08, 0x66, 0x75, 0x6e, 0x63, 0x5f,
        0x6d, 0x75, 0x6c, 0x02, 0x37, 0x07, 0x00, 0x02, 0x00, 0x00, 0x01, 0x00,
        0x01, 0x03, 0x00, 0x00, 0x01, 0x00, 0x02, 0x00, 0x02, 0x03, 0x00, 0x00,
        0x01, 0x00, 0x02, 0x00, 0x03, 0x03, 0x00, 0x00, 0x01, 0x00, 0x02, 0x00,
        0x04, 0x03, 0x00, 0x00, 0x01, 0x00, 0x02, 0x00, 0x05, 0x02, 0x00, 0x00,
        0x01, 0x00, 0x06, 0x04, 0x00, 0x00, 0x01, 0x00, 0x02, 0x00, 0x03, 0x00};

    WasmEdge_VMContext *VMCxt = WasmEdge_VMCreate(nullptr, nullptr);
    WasmEdge_ModuleInstanceContext *HostMod = createExternModule();
    WasmEdge_Value P[4], R[1];
    WasmEdge_String FuncName;

    EXPECT_TRUE(
        WasmEdge_ResultOK(WasmEdge_VMRegisterModuleFromImport(VMCxt, HostMod)));
    EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMLoadWasmFromBuffer(
        VMCxt, Wasm.data(), static_cast<uint32_t>(Wasm.size()))));
    EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMValidate(VMCxt)));
    EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMInstantiate(VMCxt)));

    // Functor instance
    SquareStruct SS;
    // Class instance
    AddClass AC;

    // Test 1: call add -- 1234 + 5678
    P[0] = WasmEdge_ValueGenExternRef(&AC);
    P[1] = WasmEdge_ValueGenI32(1234);
    P[2] = WasmEdge_ValueGenI32(5678);
    FuncName = WasmEdge_StringCreateByCString("call_add");
    EXPECT_TRUE(
        WasmEdge_ResultOK(WasmEdge_VMExecute(VMCxt, FuncName, P, 3, R, 1)));
    WasmEdge_StringDelete(FuncName);
    EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
    EXPECT_EQ(WasmEdge_ValueGetI32(R[0]), 6912);

    // Test 2: call mul -- 789 * 4321
    P[0] = WasmEdge_ValueGenExternRef(reinterpret_cast<void *>(&MulFunc));
    P[1] = WasmEdge_ValueGenI32(789);
    P[2] = WasmEdge_ValueGenI32(4321);
    FuncName = WasmEdge_StringCreateByCString("call_mul");
    EXPECT_TRUE(
        WasmEdge_ResultOK(WasmEdge_VMExecute(VMCxt, FuncName, P, 3, R, 1)));
    WasmEdge_StringDelete(FuncName);
    EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
    EXPECT_EQ(WasmEdge_ValueGetI32(R[0]), 3409269);

    // Test 3: call square -- 8256^2
    P[0] = WasmEdge_ValueGenExternRef(&SS);
    P[1] = WasmEdge_ValueGenI32(8256);
    FuncName = WasmEdge_StringCreateByCString("call_square");
    EXPECT_TRUE(
        WasmEdge_ResultOK(WasmEdge_VMExecute(VMCxt, FuncName, P, 2, R, 1)));
    WasmEdge_StringDelete(FuncName);
    EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
    EXPECT_EQ(WasmEdge_ValueGetI32(R[0]), 68161536);

    // Test 4: call sum and square -- (210 + 654)^2
    P[0] = WasmEdge_ValueGenExternRef(&AC);
    P[1] = WasmEdge_ValueGenExternRef(&SS);
    P[2] = WasmEdge_ValueGenI32(210);
    P[3] = WasmEdge_ValueGenI32(654);
    FuncName = WasmEdge_StringCreateByCString("call_add_square");
    EXPECT_TRUE(
        WasmEdge_ResultOK(WasmEdge_VMExecute(VMCxt, FuncName, P, 4, R, 1)));
    WasmEdge_StringDelete(FuncName);
    EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
    EXPECT_EQ(WasmEdge_ValueGetI32(R[0]), 746496);

    WasmEdge_VMDelete(VMCxt);
    WasmEdge_ModuleInstanceDelete(HostMod);
  }

  // STL streams and containers.
  {
    // (module
    //   (type (;0;) (func (param externref externref)))
    //   (type (;1;) (func (param externref i32)))
    //   (type (;2;) (func (param externref externref externref)))
    //   (type (;3;) (func (param externref externref) (result i32)))
    //   (import "extern_module" "stl_ostream_str"
    //     (func $stl_ostream_str (;0;) (type 0)))
    //   (import "extern_module" "stl_ostream_u32"
    //     (func $stl_ostream_u32 (;1;) (type 1)))
    //   (import "extern_module" "stl_map_insert"
    //     (func $stl_map_insert (;2;) (type 2)))
    //   (import "extern_module" "stl_map_erase"
    //     (func $stl_map_erase (;3;) (type 0)))
    //   (import "extern_module" "stl_set_insert"
    //     (func $stl_set_insert (;4;) (type 1)))
    //   (import "extern_module" "stl_set_erase"
    //     (func $stl_set_erase (;5;) (type 1)))
    //   (import "extern_module" "stl_vector_push"
    //     (func $stl_vector_push (;6;) (type 1)))
    //   (import "extern_module" "stl_vector_sum"
    //     (func $stl_vector_sum (;7;) (type 3)))
    //   (memory (;0;) 1)
    //   (export "memory" (memory 0))
    //   (export "call_ostream_str" (func 8))
    //   (export "call_ostream_u32" (func 9))
    //   (export "call_map_insert" (func 10))
    //   (export "call_map_erase" (func 11))
    //   (export "call_set_insert" (func 12))
    //   (export "call_set_erase" (func 13))
    //   (export "call_vector_push" (func 14))
    //   (export "call_vector_sum" (func 15))
    //   (func (;8;) (type 0) (param externref externref)
    //     local.get 0
    //     local.get 1
    //     call $stl_ostream_str
    //   )
    //   (func (;9;) (type 1) (param externref i32)
    //     local.get 0
    //     local.get 1
    //     call $stl_ostream_u32
    //   )
    //   (func (;10;) (type 2) (param externref externref externref)
    //     local.get 0
    //     local.get 1
    //     local.get 2
    //     call $stl_map_insert
    //   )
    //   (func (;11;) (type 0) (param externref externref)
    //     local.get 0
    //     local.get 1
    //     call $stl_map_erase
    //   )
    //   (func (;12;) (type 1) (param externref i32)
    //     local.get 0
    //     local.get 1
    //     call $stl_set_insert
    //   )
    //   (func (;13;) (type 1) (param externref i32)
    //     local.get 0
    //     local.get 1
    //     call $stl_set_erase
    //   )
    //   (func (;14;) (type 1) (param externref i32)
    //     local.get 0
    //     local.get 1
    //     call $stl_vector_push
    //   )
    //   (func (;15;) (type 3) (param externref externref) (result i32)
    //     local.get 0
    //     local.get 1
    //     call $stl_vector_sum
    //   )
    // )
    std::array<uint8_t, 781> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x17, 0x04, 0x60,
        0x02, 0x6f, 0x6f, 0x00, 0x60, 0x02, 0x6f, 0x7f, 0x00, 0x60, 0x03, 0x6f,
        0x6f, 0x6f, 0x00, 0x60, 0x02, 0x6f, 0x6f, 0x01, 0x7f, 0x02, 0xfa, 0x01,
        0x08, 0x0d, 0x65, 0x78, 0x74, 0x65, 0x72, 0x6e, 0x5f, 0x6d, 0x6f, 0x64,
        0x75, 0x6c, 0x65, 0x0f, 0x73, 0x74, 0x6c, 0x5f, 0x6f, 0x73, 0x74, 0x72,
        0x65, 0x61, 0x6d, 0x5f, 0x73, 0x74, 0x72, 0x00, 0x00, 0x0d, 0x65, 0x78,
        0x74, 0x65, 0x72, 0x6e, 0x5f, 0x6d, 0x6f, 0x64, 0x75, 0x6c, 0x65, 0x0f,
        0x73, 0x74, 0x6c, 0x5f, 0x6f, 0x73, 0x74, 0x72, 0x65, 0x61, 0x6d, 0x5f,
        0x75, 0x33, 0x32, 0x00, 0x01, 0x0d, 0x65, 0x78, 0x74, 0x65, 0x72, 0x6e,
        0x5f, 0x6d, 0x6f, 0x64, 0x75, 0x6c, 0x65, 0x0e, 0x73, 0x74, 0x6c, 0x5f,
        0x6d, 0x61, 0x70, 0x5f, 0x69, 0x6e, 0x73, 0x65, 0x72, 0x74, 0x00, 0x02,
        0x0d, 0x65, 0x78, 0x74, 0x65, 0x72, 0x6e, 0x5f, 0x6d, 0x6f, 0x64, 0x75,
        0x6c, 0x65, 0x0d, 0x73, 0x74, 0x6c, 0x5f, 0x6d, 0x61, 0x70, 0x5f, 0x65,
        0x72, 0x61, 0x73, 0x65, 0x00, 0x00, 0x0d, 0x65, 0x78, 0x74, 0x65, 0x72,
        0x6e, 0x5f, 0x6d, 0x6f, 0x64, 0x75, 0x6c, 0x65, 0x0e, 0x73, 0x74, 0x6c,
        0x5f, 0x73, 0x65, 0x74, 0x5f, 0x69, 0x6e, 0x73, 0x65, 0x72, 0x74, 0x00,
        0x01, 0x0d, 0x65, 0x78, 0x74, 0x65, 0x72, 0x6e, 0x5f, 0x6d, 0x6f, 0x64,
        0x75, 0x6c, 0x65, 0x0d, 0x73, 0x74, 0x6c, 0x5f, 0x73, 0x65, 0x74, 0x5f,
        0x65, 0x72, 0x61, 0x73, 0x65, 0x00, 0x01, 0x0d, 0x65, 0x78, 0x74, 0x65,
        0x72, 0x6e, 0x5f, 0x6d, 0x6f, 0x64, 0x75, 0x6c, 0x65, 0x0f, 0x73, 0x74,
        0x6c, 0x5f, 0x76, 0x65, 0x63, 0x74, 0x6f, 0x72, 0x5f, 0x70, 0x75, 0x73,
        0x68, 0x00, 0x01, 0x0d, 0x65, 0x78, 0x74, 0x65, 0x72, 0x6e, 0x5f, 0x6d,
        0x6f, 0x64, 0x75, 0x6c, 0x65, 0x0e, 0x73, 0x74, 0x6c, 0x5f, 0x76, 0x65,
        0x63, 0x74, 0x6f, 0x72, 0x5f, 0x73, 0x75, 0x6d, 0x00, 0x03, 0x03, 0x09,
        0x08, 0x00, 0x01, 0x02, 0x00, 0x01, 0x01, 0x01, 0x03, 0x05, 0x03, 0x01,
        0x00, 0x01, 0x07, 0x9b, 0x01, 0x09, 0x06, 0x6d, 0x65, 0x6d, 0x6f, 0x72,
        0x79, 0x02, 0x00, 0x10, 0x63, 0x61, 0x6c, 0x6c, 0x5f, 0x6f, 0x73, 0x74,
        0x72, 0x65, 0x61, 0x6d, 0x5f, 0x73, 0x74, 0x72, 0x00, 0x08, 0x10, 0x63,
        0x61, 0x6c, 0x6c, 0x5f, 0x6f, 0x73, 0x74, 0x72, 0x65, 0x61, 0x6d, 0x5f,
        0x75, 0x33, 0x32, 0x00, 0x09, 0x0f, 0x63, 0x61, 0x6c, 0x6c, 0x5f, 0x6d,
        0x61, 0x70, 0x5f, 0x69, 0x6e, 0x73, 0x65, 0x72, 0x74, 0x00, 0x0a, 0x0e,
        0x63, 0x61, 0x6c, 0x6c, 0x5f, 0x6d, 0x61, 0x70, 0x5f, 0x65, 0x72, 0x61,
        0x73, 0x65, 0x00, 0x0b, 0x0f, 0x63, 0x61, 0x6c, 0x6c, 0x5f, 0x73, 0x65,
        0x74, 0x5f, 0x69, 0x6e, 0x73, 0x65, 0x72, 0x74, 0x00, 0x0c, 0x0e, 0x63,
        0x61, 0x6c, 0x6c, 0x5f, 0x73, 0x65, 0x74, 0x5f, 0x65, 0x72, 0x61, 0x73,
        0x65, 0x00, 0x0d, 0x10, 0x63, 0x61, 0x6c, 0x6c, 0x5f, 0x76, 0x65, 0x63,
        0x74, 0x6f, 0x72, 0x5f, 0x70, 0x75, 0x73, 0x68, 0x00, 0x0e, 0x0f, 0x63,
        0x61, 0x6c, 0x6c, 0x5f, 0x76, 0x65, 0x63, 0x74, 0x6f, 0x72, 0x5f, 0x73,
        0x75, 0x6d, 0x00, 0x0f, 0x0a, 0x4b, 0x08, 0x08, 0x00, 0x20, 0x00, 0x20,
        0x01, 0x10, 0x00, 0x0b, 0x08, 0x00, 0x20, 0x00, 0x20, 0x01, 0x10, 0x01,
        0x0b, 0x0a, 0x00, 0x20, 0x00, 0x20, 0x01, 0x20, 0x02, 0x10, 0x02, 0x0b,
        0x08, 0x00, 0x20, 0x00, 0x20, 0x01, 0x10, 0x03, 0x0b, 0x08, 0x00, 0x20,
        0x00, 0x20, 0x01, 0x10, 0x04, 0x0b, 0x08, 0x00, 0x20, 0x00, 0x20, 0x01,
        0x10, 0x05, 0x0b, 0x08, 0x00, 0x20, 0x00, 0x20, 0x01, 0x10, 0x06, 0x0b,
        0x08, 0x00, 0x20, 0x00, 0x20, 0x01, 0x10, 0x07, 0x0b, 0x00, 0xf1, 0x01,
        0x04, 0x6e, 0x61, 0x6d, 0x65, 0x01, 0x82, 0x01, 0x08, 0x00, 0x0f, 0x73,
        0x74, 0x6c, 0x5f, 0x6f, 0x73, 0x74, 0x72, 0x65, 0x61, 0x6d, 0x5f, 0x73,
        0x74, 0x72, 0x01, 0x0f, 0x73, 0x74, 0x6c, 0x5f, 0x6f, 0x73, 0x74, 0x72,
        0x65, 0x61, 0x6d, 0x5f, 0x75, 0x33, 0x32, 0x02, 0x0e, 0x73, 0x74, 0x6c,
        0x5f, 0x6d, 0x61, 0x70, 0x5f, 0x69, 0x6e, 0x73, 0x65, 0x72, 0x74, 0x03,
        0x0d, 0x73, 0x74, 0x6c, 0x5f, 0x6d, 0x61, 0x70, 0x5f, 0x65, 0x72, 0x61,
        0x73, 0x65, 0x04, 0x0e, 0x73, 0x74, 0x6c, 0x5f, 0x73, 0x65, 0x74, 0x5f,
        0x69, 0x6e, 0x73, 0x65, 0x72, 0x74, 0x05, 0x0d, 0x73, 0x74, 0x6c, 0x5f,
        0x73, 0x65, 0x74, 0x5f, 0x65, 0x72, 0x61, 0x73, 0x65, 0x06, 0x0f, 0x73,
        0x74, 0x6c, 0x5f, 0x76, 0x65, 0x63, 0x74, 0x6f, 0x72, 0x5f, 0x70, 0x75,
        0x73, 0x68, 0x07, 0x0e, 0x73, 0x74, 0x6c, 0x5f, 0x76, 0x65, 0x63, 0x74,
        0x6f, 0x72, 0x5f, 0x73, 0x75, 0x6d, 0x02, 0x65, 0x10, 0x00, 0x02, 0x00,
        0x00, 0x01, 0x00, 0x01, 0x02, 0x00, 0x00, 0x01, 0x00, 0x02, 0x03, 0x00,
        0x00, 0x01, 0x00, 0x02, 0x00, 0x03, 0x02, 0x00, 0x00, 0x01, 0x00, 0x04,
        0x02, 0x00, 0x00, 0x01, 0x00, 0x05, 0x02, 0x00, 0x00, 0x01, 0x00, 0x06,
        0x02, 0x00, 0x00, 0x01, 0x00, 0x07, 0x02, 0x00, 0x00, 0x01, 0x00, 0x08,
        0x02, 0x00, 0x00, 0x01, 0x00, 0x09, 0x02, 0x00, 0x00, 0x01, 0x00, 0x0a,
        0x03, 0x00, 0x00, 0x01, 0x00, 0x02, 0x00, 0x0b, 0x02, 0x00, 0x00, 0x01,
        0x00, 0x0c, 0x02, 0x00, 0x00, 0x01, 0x00, 0x0d, 0x02, 0x00, 0x00, 0x01,
        0x00, 0x0e, 0x02, 0x00, 0x00, 0x01, 0x00, 0x0f, 0x02, 0x00, 0x00, 0x01,
        0x00};

    WasmEdge_VMContext *VMCxt = WasmEdge_VMCreate(nullptr, nullptr);
    WasmEdge_ModuleInstanceContext *HostMod = createExternModule();
    WasmEdge_Value P[3], R[1];
    WasmEdge_String FuncName;

    EXPECT_TRUE(
        WasmEdge_ResultOK(WasmEdge_VMRegisterModuleFromImport(VMCxt, HostMod)));
    EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMLoadWasmFromBuffer(
        VMCxt, Wasm.data(), static_cast<uint32_t>(Wasm.size()))));
    EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMValidate(VMCxt)));
    EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMInstantiate(VMCxt)));

    // STL Instances
    std::stringstream STLSS;
    std::string STLStr, STLStrKey, STLStrVal;
    std::vector<uint32_t> STLVec;
    std::map<std::string, std::string> STLMap;
    std::set<uint32_t> STLSet;

    // Test 1: call ostream << std::string
    STLStr = "hello world!";
    P[0] = WasmEdge_ValueGenExternRef(&STLSS);
    P[1] = WasmEdge_ValueGenExternRef(&STLStr);
    FuncName = WasmEdge_StringCreateByCString("call_ostream_str");
    EXPECT_TRUE(WasmEdge_ResultOK(
        WasmEdge_VMExecute(VMCxt, FuncName, P, 2, nullptr, 0)));
    WasmEdge_StringDelete(FuncName);
    EXPECT_EQ(STLSS.str(), "hello world!");

    // Test 2: call ostream << uint32_t
    P[0] = WasmEdge_ValueGenExternRef(&STLSS);
    P[1] = WasmEdge_ValueGenI32(123456);
    FuncName = WasmEdge_StringCreateByCString("call_ostream_u32");
    EXPECT_TRUE(WasmEdge_ResultOK(
        WasmEdge_VMExecute(VMCxt, FuncName, P, 2, nullptr, 0)));
    WasmEdge_StringDelete(FuncName);
    EXPECT_EQ(STLSS.str(), "hello world!123456");

    // Test 3: call map insert {key, val}
    STLStrKey = "one";
    STLStrVal = "1";
    P[0] = WasmEdge_ValueGenExternRef(&STLMap);
    P[1] = WasmEdge_ValueGenExternRef(&STLStrKey);
    P[2] = WasmEdge_ValueGenExternRef(&STLStrVal);
    FuncName = WasmEdge_StringCreateByCString("call_map_insert");
    EXPECT_TRUE(WasmEdge_ResultOK(
        WasmEdge_VMExecute(VMCxt, FuncName, P, 3, nullptr, 0)));
    WasmEdge_StringDelete(FuncName);
    EXPECT_NE(STLMap.find(STLStrKey), STLMap.end());
    EXPECT_EQ(STLMap.find(STLStrKey)->second, STLStrVal);

    // Test 4: call map erase {key}
    STLStrKey = "one";
    P[0] = WasmEdge_ValueGenExternRef(&STLMap);
    P[1] = WasmEdge_ValueGenExternRef(&STLStrKey);
    FuncName = WasmEdge_StringCreateByCString("call_map_erase");
    EXPECT_TRUE(WasmEdge_ResultOK(
        WasmEdge_VMExecute(VMCxt, FuncName, P, 2, nullptr, 0)));
    WasmEdge_StringDelete(FuncName);
    EXPECT_EQ(STLMap.find(STLStrKey), STLMap.end());

    // Test 5: call set insert {key}
    P[0] = WasmEdge_ValueGenExternRef(&STLSet);
    P[1] = WasmEdge_ValueGenI32(123456);
    FuncName = WasmEdge_StringCreateByCString("call_set_insert");
    EXPECT_TRUE(WasmEdge_ResultOK(
        WasmEdge_VMExecute(VMCxt, FuncName, P, 2, nullptr, 0)));
    WasmEdge_StringDelete(FuncName);
    EXPECT_NE(STLSet.find(123456), STLSet.end());

    // Test 6: call set erase {key}
    STLSet.insert(3456);
    P[0] = WasmEdge_ValueGenExternRef(&STLSet);
    P[1] = WasmEdge_ValueGenI32(3456);
    FuncName = WasmEdge_StringCreateByCString("call_set_erase");
    EXPECT_TRUE(WasmEdge_ResultOK(
        WasmEdge_VMExecute(VMCxt, FuncName, P, 2, nullptr, 0)));
    WasmEdge_StringDelete(FuncName);
    EXPECT_NE(STLSet.find(123456), STLSet.end());
    EXPECT_EQ(STLSet.find(3456), STLSet.end());

    // Test 7: call vector push {val}
    STLVec = {10, 20, 30, 40, 50, 60, 70, 80, 90};
    P[0] = WasmEdge_ValueGenExternRef(&STLVec);
    P[1] = WasmEdge_ValueGenI32(100);
    FuncName = WasmEdge_StringCreateByCString("call_vector_push");
    EXPECT_TRUE(WasmEdge_ResultOK(
        WasmEdge_VMExecute(VMCxt, FuncName, P, 2, nullptr, 0)));
    WasmEdge_StringDelete(FuncName);
    EXPECT_EQ(STLVec.size(), 10U);
    EXPECT_EQ(STLVec[9], 100U);

    // Test 8: call vector[3:8) sum
    auto ItBegin = STLVec.begin() + 3;
    auto ItEnd = STLVec.end() - 2;
    P[0] = WasmEdge_ValueGenExternRef(&ItBegin);
    P[1] = WasmEdge_ValueGenExternRef(&ItEnd);
    FuncName = WasmEdge_StringCreateByCString("call_vector_sum");
    EXPECT_TRUE(
        WasmEdge_ResultOK(WasmEdge_VMExecute(VMCxt, FuncName, P, 2, R, 1)));
    WasmEdge_StringDelete(FuncName);
    EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
    EXPECT_EQ(WasmEdge_ValueGetI32(R[0]), 40 + 50 + 60 + 70 + 80);

    WasmEdge_VMDelete(VMCxt);
    WasmEdge_ModuleInstanceDelete(HostMod);
  }

  // References that a module converts from its own.
  {
    // (module
    //   (type (struct (field i32)))
    //   (type (func (param externref) (result i32)))
    //   (import "extern_module" "is_object" (func (type 1)))
    //   (global (export "glob") (mut externref) (ref.null extern))
    //   (table (export "tab") 1 externref)
    //   (func (export "pass") (type 1)
    //     (call 0 (local.get 0)))
    //   (func (export "pass_any") (type 1)
    //     (call 0 (extern.convert_any (any.convert_extern (local.get 0)))))
    //   (func (export "pass_i31") (result i32)
    //     (call 0 (extern.convert_any (ref.i31 (i32.const 7)))))
    //   (func (export "pass_struct") (result i32)
    //     (call 0 (extern.convert_any (struct.new 0 (i32.const 42)))))
    //   (func (export "wrap_i31") (result externref)
    //     (extern.convert_any (ref.i31 (i32.const 7))))
    //   (func (export "store")
    //     (global.set 0 (extern.convert_any (ref.i31 (i32.const 7))))
    //     (table.set 0 (i32.const 0)
    //       (extern.convert_any (struct.new 0 (i32.const 42))))))
    std::array<uint8_t, 236> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x15, 0x05, 0x5f,
        0x01, 0x7f, 0x00, 0x60, 0x01, 0x6f, 0x01, 0x7f, 0x60, 0x00, 0x01, 0x7f,
        0x60, 0x00, 0x01, 0x6f, 0x60, 0x00, 0x00, 0x02, 0x1b, 0x01, 0x0d, 0x65,
        0x78, 0x74, 0x65, 0x72, 0x6e, 0x5f, 0x6d, 0x6f, 0x64, 0x75, 0x6c, 0x65,
        0x09, 0x69, 0x73, 0x5f, 0x6f, 0x62, 0x6a, 0x65, 0x63, 0x74, 0x00, 0x01,
        0x03, 0x07, 0x06, 0x01, 0x01, 0x02, 0x02, 0x03, 0x04, 0x04, 0x04, 0x01,
        0x6f, 0x00, 0x01, 0x06, 0x06, 0x01, 0x6f, 0x01, 0xd0, 0x6f, 0x0b, 0x07,
        0x4c, 0x08, 0x04, 0x67, 0x6c, 0x6f, 0x62, 0x03, 0x00, 0x03, 0x74, 0x61,
        0x62, 0x01, 0x00, 0x04, 0x70, 0x61, 0x73, 0x73, 0x00, 0x01, 0x08, 0x70,
        0x61, 0x73, 0x73, 0x5f, 0x61, 0x6e, 0x79, 0x00, 0x02, 0x08, 0x70, 0x61,
        0x73, 0x73, 0x5f, 0x69, 0x33, 0x31, 0x00, 0x03, 0x0b, 0x70, 0x61, 0x73,
        0x73, 0x5f, 0x73, 0x74, 0x72, 0x75, 0x63, 0x74, 0x00, 0x04, 0x08, 0x77,
        0x72, 0x61, 0x70, 0x5f, 0x69, 0x33, 0x31, 0x00, 0x05, 0x05, 0x73, 0x74,
        0x6f, 0x72, 0x65, 0x00, 0x06, 0x0a, 0x49, 0x06, 0x06, 0x00, 0x20, 0x00,
        0x10, 0x00, 0x0b, 0x0a, 0x00, 0x20, 0x00, 0xfb, 0x1a, 0xfb, 0x1b, 0x10,
        0x00, 0x0b, 0x0a, 0x00, 0x41, 0x07, 0xfb, 0x1c, 0xfb, 0x1b, 0x10, 0x00,
        0x0b, 0x0b, 0x00, 0x41, 0x2a, 0xfb, 0x00, 0x00, 0xfb, 0x1b, 0x10, 0x00,
        0x0b, 0x08, 0x00, 0x41, 0x07, 0xfb, 0x1c, 0xfb, 0x1b, 0x0b, 0x15, 0x00,
        0x41, 0x07, 0xfb, 0x1c, 0xfb, 0x1b, 0x24, 0x00, 0x41, 0x00, 0x41, 0x2a,
        0xfb, 0x00, 0x00, 0xfb, 0x1b, 0x26, 0x00, 0x0b};

    WasmEdge_VMContext *VMCxt = WasmEdge_VMCreate(nullptr, nullptr);
    WasmEdge_ModuleInstanceContext *HostMod = createExternModule();
    WasmEdge_Value P[1], R[1];
    WasmEdge_String FuncName;

    EXPECT_TRUE(
        WasmEdge_ResultOK(WasmEdge_VMRegisterModuleFromImport(VMCxt, HostMod)));
    EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMLoadWasmFromBuffer(
        VMCxt, Wasm.data(), static_cast<uint32_t>(Wasm.size()))));
    EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMValidate(VMCxt)));
    EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMInstantiate(VMCxt)));

    // Host object
    int Object = 0;

    // Test 1: pass the host object -- seen, also through anyref and back
    P[0] = WasmEdge_ValueGenExternRef(&Object);
    FuncName = WasmEdge_StringCreateByCString("pass");
    EXPECT_TRUE(
        WasmEdge_ResultOK(WasmEdge_VMExecute(VMCxt, FuncName, P, 1, R, 1)));
    WasmEdge_StringDelete(FuncName);
    EXPECT_EQ(WasmEdge_ValueGetI32(R[0]), 1);
    FuncName = WasmEdge_StringCreateByCString("pass_any");
    EXPECT_TRUE(
        WasmEdge_ResultOK(WasmEdge_VMExecute(VMCxt, FuncName, P, 1, R, 1)));
    WasmEdge_StringDelete(FuncName);
    EXPECT_EQ(WasmEdge_ValueGetI32(R[0]), 1);

    // Test 2: pass a reference of the module -- not a host object
    FuncName = WasmEdge_StringCreateByCString("pass_i31");
    EXPECT_TRUE(WasmEdge_ResultOK(
        WasmEdge_VMExecute(VMCxt, FuncName, nullptr, 0, R, 1)));
    WasmEdge_StringDelete(FuncName);
    EXPECT_EQ(WasmEdge_ValueGetI32(R[0]), 0);
    FuncName = WasmEdge_StringCreateByCString("pass_struct");
    EXPECT_TRUE(WasmEdge_ResultOK(
        WasmEdge_VMExecute(VMCxt, FuncName, nullptr, 0, R, 1)));
    WasmEdge_StringDelete(FuncName);
    EXPECT_EQ(WasmEdge_ValueGetI32(R[0]), 0);

    // Test 3: get a reference of the module -- not null, not a host object
    FuncName = WasmEdge_StringCreateByCString("wrap_i31");
    EXPECT_TRUE(WasmEdge_ResultOK(
        WasmEdge_VMExecute(VMCxt, FuncName, nullptr, 0, R, 1)));
    WasmEdge_StringDelete(FuncName);
    EXPECT_TRUE(WasmEdge_ValTypeIsExternRef(R[0].Type));
    EXPECT_FALSE(WasmEdge_ValueIsNullRef(R[0]));
    EXPECT_EQ(WasmEdge_ValueGetExternRef(R[0]), nullptr);

    // Test 4: read references of the module from a global and a table
    FuncName = WasmEdge_StringCreateByCString("store");
    EXPECT_TRUE(WasmEdge_ResultOK(
        WasmEdge_VMExecute(VMCxt, FuncName, nullptr, 0, nullptr, 0)));
    WasmEdge_StringDelete(FuncName);
    const WasmEdge_ModuleInstanceContext *ModCxt =
        WasmEdge_VMGetActiveModule(VMCxt);
    FuncName = WasmEdge_StringCreateByCString("glob");
    EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_GlobalInstanceGetValueRetained(
        WasmEdge_VMGetExecutorContext(VMCxt),
        WasmEdge_ModuleInstanceFindGlobal(ModCxt, FuncName), &R[0])));
    WasmEdge_StringDelete(FuncName);
    EXPECT_FALSE(WasmEdge_ValueIsNullRef(R[0]));
    EXPECT_EQ(WasmEdge_ValueGetExternRef(R[0]), nullptr);
    FuncName = WasmEdge_StringCreateByCString("tab");
    EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_TableInstanceGetDataRetained(
        WasmEdge_VMGetExecutorContext(VMCxt),
        WasmEdge_ModuleInstanceFindTable(ModCxt, FuncName), &R[0], 0)));
    WasmEdge_StringDelete(FuncName);
    EXPECT_FALSE(WasmEdge_ValueIsNullRef(R[0]));
    EXPECT_EQ(WasmEdge_ValueGetExternRef(R[0]), nullptr);

    WasmEdge_VMDelete(VMCxt);
    WasmEdge_ModuleInstanceDelete(HostMod);
  }
}

TEST(APIExecutorRegressionTest, ExternConvertAnyWithBrOnCast) {
  // (module
  //   (type $0 (;0;) (func (result f32 externref)))
  //   (export "main" (func $0))
  //   (func $0 (;0;) (type $0) (result f32 externref)
  //     block (type $0) (result f32 externref) ;; label = @1
  //       f32.const 0x1.ccccccp+0 (;=1.8;)
  //       i32.const 0
  //       ref.i31
  //       extern.convert_any
  //       br_on_cast 0 (;@1;) (ref extern) (ref extern)
  //       drop
  //       drop
  //       f32.const 0x1.99999ap+1 (;=3.2;)
  //       ref.null extern
  //     end
  //   )
  // )
  std::array<uint8_t, 84> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06, 0x01, 0x60,
      0x00, 0x02, 0x7d, 0x6f, 0x03, 0x02, 0x01, 0x00, 0x07, 0x08, 0x01, 0x04,
      0x6d, 0x61, 0x69, 0x6e, 0x00, 0x00, 0x0a, 0x21, 0x01, 0x1f, 0x00, 0x02,
      0x00, 0x43, 0x66, 0x66, 0xe6, 0x3f, 0x41, 0x00, 0xfb, 0x1c, 0xfb, 0x1b,
      0xfb, 0x18, 0x00, 0x00, 0x6f, 0x6f, 0x1a, 0x1a, 0x43, 0xcd, 0xcc, 0x4c,
      0x40, 0xd0, 0x6f, 0x0b, 0x0b, 0x00, 0x11, 0x04, 0x6e, 0x61, 0x6d, 0x65,
      0x01, 0x04, 0x01, 0x00, 0x01, 0x30, 0x04, 0x04, 0x01, 0x00, 0x01, 0x30};

  WasmEdge_VMContext *VMCxt = WasmEdge_VMCreate(nullptr, nullptr);
  WasmEdge_Value R[2];
  WasmEdge_String FuncName;

  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMLoadWasmFromBuffer(
      VMCxt, Wasm.data(), static_cast<uint32_t>(Wasm.size()))));
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMValidate(VMCxt)));
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMInstantiate(VMCxt)));

  FuncName = WasmEdge_StringCreateByCString("main");
  auto Result = WasmEdge_VMExecute(VMCxt, FuncName, nullptr, 0, R, 2);
  WasmEdge_StringDelete(FuncName);

  EXPECT_TRUE(WasmEdge_ResultOK(Result));

  // The cast must succeed as in wasmtime: 1.8 (not 3.2) and a non-null ref.
  EXPECT_TRUE(WasmEdge_ValTypeIsF32(R[0].Type));
  EXPECT_EQ(WasmEdge_ValueGetF32(R[0]), 1.8f);

  EXPECT_TRUE(WasmEdge_ValTypeIsRef(R[1].Type));
  EXPECT_FALSE(WasmEdge_ValueIsNullRef(R[1]));

  WasmEdge_VMDelete(VMCxt);
}

} // namespace
