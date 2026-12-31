// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors
//
// Regression tests for WasmEdge's wasm-c-api implementation.

#include "../common/subprocess.h"

// The import of the C++ classes from a DLL instantiates implicit operators.
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-copy-with-dtor"
#endif

#include "wasm.h"
#include "wasm.hh"

#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#include "gtest/gtest.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
/// Size of the allocations that the replaced `operator new` counts on this
/// thread, or 0 for none.
thread_local std::size_t CountedNewSize = 0;
/// Counted allocations before one fails.
thread_local uint32_t NewsBeforeFailure = 0;
thread_local std::size_t LastNewSize = 0;
} // namespace

#if defined(__GNUC__) && !defined(__clang__)
#define WASM_C_TEST_NOINLINE __attribute__((noinline))
#else
#define WASM_C_TEST_NOINLINE
#endif
WASM_C_TEST_NOINLINE void *operator new(std::size_t Size) {
  LastNewSize = Size;
  if (CountedNewSize != 0 && Size == CountedNewSize) {
    if (NewsBeforeFailure == 0) {
      CountedNewSize = 0;
      throw std::bad_alloc();
    }
    --NewsBeforeFailure;
  }
  if (void *P = std::malloc(Size == 0 ? 1 : Size)) {
    return P;
  }
  throw std::bad_alloc();
}
WASM_C_TEST_NOINLINE void operator delete(void *P) noexcept { std::free(P); }
WASM_C_TEST_NOINLINE void operator delete(void *P, std::size_t) noexcept {
  std::free(P);
}

namespace {

// wasm.h's WASM_*_VAL macros use designated initializers, which MSVC rejects
// under /std:c++17.
[[maybe_unused]] inline wasm_val_t initVal() {
  wasm_val_t v{};
  v.kind = WASM_EXTERNREF;
  v.of.ref = nullptr;
  return v;
}
[[maybe_unused]] inline wasm_val_t i32Val(int32_t i) {
  wasm_val_t v{};
  v.kind = WASM_I32;
  v.of.i32 = i;
  return v;
}
[[maybe_unused]] inline wasm_val_t i64Val(int64_t i) {
  wasm_val_t v{};
  v.kind = WASM_I64;
  v.of.i64 = i;
  return v;
}
[[maybe_unused]] inline wasm_val_t f32Val(float f) {
  wasm_val_t v{};
  v.kind = WASM_F32;
  v.of.f32 = f;
  return v;
}
[[maybe_unused]] inline wasm_val_t f64Val(double f) {
  wasm_val_t v{};
  v.kind = WASM_F64;
  v.of.f64 = f;
  return v;
}

int HelloCallCount = 0;
wasm_trap_t *helloCallback(const wasm_val_vec_t *, wasm_val_vec_t *) {
  HelloCallCount += 1;
  return nullptr;
}

int LogCallCount = 0;
int32_t LogLastArg = 0;
wasm_trap_t *logCallback(const wasm_val_vec_t *args, wasm_val_vec_t *) {
  LogCallCount += 1;
  LogLastArg = args->data[0].of.i32;
  return nullptr;
}
wasm_trap_t *addCallback(const wasm_val_vec_t *args, wasm_val_vec_t *results) {
  results->data[0].kind = WASM_I32;
  results->data[0].of.i32 = args->data[0].of.i32 + args->data[1].of.i32;
  return nullptr;
}

wasm_trap_t *mixedHostI32Callback(const wasm_val_vec_t *,
                                  wasm_val_vec_t *results) {
  results->data[0].kind = WASM_I32;
  results->data[0].of.i32 = 99;
  return nullptr;
}

wasm_trap_t *mixedHostI64Callback(const wasm_val_vec_t *,
                                  wasm_val_vec_t *results) {
  results->data[0].kind = WASM_I64;
  results->data[0].of.i64 = 999;
  return nullptr;
}

// Function imports: host functions are reusable across instances, wasm exports
// work as imports beside host functions, and (module, name) pairs are honored.
TEST(APIWasmCRegressionTest, FuncImports) {
  // Test function imports.
  //
  //   1.  A host function is reusable as an import of several instances.
  //   2.  A function exported by one instance works as an import of another.
  //   3.  The (module, name) pairs of the imports are honored.
  //   4.  Host and exported functions under one module name keep their slots.

  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);

  // The same host wasm_func_t must be reusable as an import to several
  // instances: imports are borrowed, not consumed.
  {
    // (module
    //   (func $hello (import "" "hello"))
    //   (func (export "run") (call $hello))
    // )
    std::array<uint8_t, 47> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
        0x00, 0x00, 0x02, 0x0a, 0x01, 0x00, 0x05, 0x68, 0x65, 0x6c, 0x6c, 0x6f,
        0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x07, 0x07, 0x01, 0x03, 0x72, 0x75,
        0x6e, 0x00, 0x01, 0x0a, 0x06, 0x01, 0x04, 0x00, 0x10, 0x00, 0x0b};

    HelloCallCount = 0;

    wasm_byte_vec_t binary;
    wasm_byte_vec_new_uninitialized(&binary, Wasm.size());
    std::copy(Wasm.begin(), Wasm.end(), binary.data);
    wasm_module_t *module = wasm_module_new(store, &binary);
    wasm_byte_vec_delete(&binary);
    ASSERT_NE(nullptr, module);

    wasm_functype_t *hello_type = wasm_functype_new_0_0();
    wasm_func_t *hello_func = wasm_func_new(store, hello_type, helloCallback);
    wasm_functype_delete(hello_type);

    // First instantiation: pass hello_func, call run, expect callback fires.
    wasm_extern_t *imports1[] = {wasm_func_as_extern(hello_func)};
    wasm_extern_vec_t imports1_vec = {1, imports1};
    wasm_trap_t *trap1 = nullptr;
    wasm_instance_t *inst1 =
        wasm_instance_new(store, module, &imports1_vec, &trap1);
    ASSERT_NE(nullptr, inst1);
    wasm_extern_vec_t exports1;
    wasm_instance_exports(inst1, &exports1);
    wasm_val_vec_t empty_args = {0, nullptr};
    wasm_val_vec_t empty_res = {0, nullptr};
    ASSERT_EQ(nullptr, wasm_func_call(wasm_extern_as_func(exports1.data[0]),
                                      &empty_args, &empty_res));
    EXPECT_EQ(1, HelloCallCount);

    // Second instantiation: reuse the SAME hello_func. Before the fix, the
    // first instantiation would have stripped hello_func->inst.
    wasm_extern_t *imports2[] = {wasm_func_as_extern(hello_func)};
    wasm_extern_vec_t imports2_vec = {1, imports2};
    wasm_trap_t *trap2 = nullptr;
    wasm_instance_t *inst2 =
        wasm_instance_new(store, module, &imports2_vec, &trap2);
    ASSERT_NE(nullptr, inst2);
    wasm_extern_vec_t exports2;
    wasm_instance_exports(inst2, &exports2);
    ASSERT_EQ(nullptr, wasm_func_call(wasm_extern_as_func(exports2.data[0]),
                                      &empty_args, &empty_res));
    EXPECT_EQ(2, HelloCallCount);

    wasm_extern_vec_delete(&exports2);
    wasm_extern_vec_delete(&exports1);
    wasm_instance_delete(inst2);
    wasm_instance_delete(inst1);
    wasm_func_delete(hello_func);
    wasm_module_delete(module);
  }

  // A wasm function exported from one instance must be usable as an import of
  // another one (the wrapper dispatches via Executor::invoke).
  {
    // (module (func (export "add") (param i32 i32) (result i32)
    //   (i32.add (local.get 0) (local.get 1))))
    std::array<uint8_t, 41> ProviderWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x07, 0x01,
        0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x07,
        0x07, 0x01, 0x03, 0x61, 0x64, 0x64, 0x00, 0x00, 0x0a, 0x09, 0x01,
        0x07, 0x00, 0x20, 0x00, 0x20, 0x01, 0x6a, 0x0b};

    // (module
    //   (import "" "add" (func $add (param i32 i32) (result i32)))
    //   (func (export "call_add") (param i32 i32) (result i32)
    //     (call $add (local.get 0) (local.get 1))))
    std::array<uint8_t, 57> ConsumerWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x07, 0x01, 0x60,
        0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x02, 0x08, 0x01, 0x00, 0x03, 0x61, 0x64,
        0x64, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x07, 0x0c, 0x01, 0x08, 0x63,
        0x61, 0x6c, 0x6c, 0x5f, 0x61, 0x64, 0x64, 0x00, 0x01, 0x0a, 0x0a, 0x01,
        0x08, 0x00, 0x20, 0x00, 0x20, 0x01, 0x10, 0x00, 0x0b};

    // Instantiate provider; pick up its exported "add".
    wasm_byte_vec_t prov_bin;
    wasm_byte_vec_new_uninitialized(&prov_bin, ProviderWasm.size());
    std::copy(ProviderWasm.begin(), ProviderWasm.end(), prov_bin.data);
    wasm_module_t *prov_mod = wasm_module_new(store, &prov_bin);
    wasm_byte_vec_delete(&prov_bin);
    ASSERT_NE(nullptr, prov_mod);

    wasm_extern_vec_t no_imports = {0, nullptr};
    wasm_trap_t *trap = nullptr;
    wasm_instance_t *prov_inst =
        wasm_instance_new(store, prov_mod, &no_imports, &trap);
    ASSERT_NE(nullptr, prov_inst);

    wasm_extern_vec_t prov_exports;
    wasm_instance_exports(prov_inst, &prov_exports);
    ASSERT_EQ(1U, prov_exports.size);
    wasm_func_t *add_fn = wasm_extern_as_func(prov_exports.data[0]);
    ASSERT_NE(nullptr, add_fn);

    // Instantiate consumer, passing the provider's "add" as its import.
    wasm_byte_vec_t cons_bin;
    wasm_byte_vec_new_uninitialized(&cons_bin, ConsumerWasm.size());
    std::copy(ConsumerWasm.begin(), ConsumerWasm.end(), cons_bin.data);
    wasm_module_t *cons_mod = wasm_module_new(store, &cons_bin);
    wasm_byte_vec_delete(&cons_bin);
    ASSERT_NE(nullptr, cons_mod);

    wasm_extern_t *imports[] = {wasm_func_as_extern(add_fn)};
    wasm_extern_vec_t imports_vec = {1, imports};
    wasm_instance_t *cons_inst =
        wasm_instance_new(store, cons_mod, &imports_vec, &trap);
    ASSERT_NE(nullptr, cons_inst);

    wasm_extern_vec_t cons_exports;
    wasm_instance_exports(cons_inst, &cons_exports);
    wasm_func_t *call_add = wasm_extern_as_func(cons_exports.data[0]);

    // call_add(3, 4) should reach the provider's add and return 7.
    wasm_val_t arg_buf[2] = {i32Val(3), i32Val(4)};
    wasm_val_t res_buf[1] = {initVal()};
    wasm_val_vec_t args = {2, arg_buf};
    wasm_val_vec_t results = {1, res_buf};
    ASSERT_EQ(nullptr, wasm_func_call(call_add, &args, &results));
    EXPECT_EQ(7, res_buf[0].of.i32);

    wasm_extern_vec_delete(&cons_exports);
    wasm_instance_delete(cons_inst);
    wasm_module_delete(cons_mod);
    wasm_extern_vec_delete(&prov_exports);
    wasm_instance_delete(prov_inst);
    wasm_module_delete(prov_mod);
  }

  // Imports are positional, but the engine must honor the (module, name) pairs
  // the module declares, including non-"" module names.
  {
    // (module
    //   (import "env" "log" (func $log (param i32)))
    //   (import "math" "add" (func $add (param i32 i32) (result i32)))
    //   (func (export "run") (param i32 i32) (result i32)
    //     (call $log (local.get 0))
    //     (call $add (local.get 0) (local.get 1))))
    std::array<uint8_t, 74> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0b, 0x02,
        0x60, 0x01, 0x7f, 0x00, 0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x02,
        0x16, 0x02, 0x03, 0x65, 0x6e, 0x76, 0x03, 0x6c, 0x6f, 0x67, 0x00,
        0x00, 0x04, 0x6d, 0x61, 0x74, 0x68, 0x03, 0x61, 0x64, 0x64, 0x00,
        0x01, 0x03, 0x02, 0x01, 0x01, 0x07, 0x07, 0x01, 0x03, 0x72, 0x75,
        0x6e, 0x00, 0x02, 0x0a, 0x0e, 0x01, 0x0c, 0x00, 0x20, 0x00, 0x10,
        0x00, 0x20, 0x00, 0x20, 0x01, 0x10, 0x01, 0x0b};

    LogCallCount = 0;

    wasm_byte_vec_t binary;
    wasm_byte_vec_new_uninitialized(&binary, Wasm.size());
    std::copy(Wasm.begin(), Wasm.end(), binary.data);
    wasm_module_t *module = wasm_module_new(store, &binary);
    wasm_byte_vec_delete(&binary);
    ASSERT_NE(nullptr, module);

    wasm_functype_t *log_type = wasm_functype_new_1_0(wasm_valtype_new_i32());
    wasm_func_t *log_func = wasm_func_new(store, log_type, logCallback);
    wasm_functype_delete(log_type);

    wasm_functype_t *add_type = wasm_functype_new_2_1(
        wasm_valtype_new_i32(), wasm_valtype_new_i32(), wasm_valtype_new_i32());
    wasm_func_t *add_func = wasm_func_new(store, add_type, addCallback);
    wasm_functype_delete(add_type);

    // Positional vec: imports[0] -> ("env","log"), imports[1] ->
    // ("math","add").
    wasm_extern_t *ext_imports[] = {wasm_func_as_extern(log_func),
                                    wasm_func_as_extern(add_func)};
    wasm_extern_vec_t imports_vec = {2, ext_imports};
    wasm_trap_t *trap = nullptr;
    wasm_instance_t *instance =
        wasm_instance_new(store, module, &imports_vec, &trap);
    ASSERT_NE(nullptr, instance);
    ASSERT_EQ(nullptr, trap);

    wasm_extern_vec_t exports;
    wasm_instance_exports(instance, &exports);
    ASSERT_EQ(1U, exports.size);
    wasm_func_t *run = wasm_extern_as_func(exports.data[0]);

    wasm_val_t arg_buf[2] = {i32Val(5), i32Val(7)};
    wasm_val_t res_buf[1] = {initVal()};
    wasm_val_vec_t args = {2, arg_buf};
    wasm_val_vec_t results = {1, res_buf};
    ASSERT_EQ(nullptr, wasm_func_call(run, &args, &results));
    EXPECT_EQ(12, res_buf[0].of.i32);
    EXPECT_EQ(1, LogCallCount);
    EXPECT_EQ(5, LogLastArg);

    wasm_extern_vec_delete(&exports);
    wasm_instance_delete(instance);
    wasm_func_delete(add_func);
    wasm_func_delete(log_func);
    wasm_module_delete(module);
  }

  // Host and module-exported functions mixed under one import module name must
  // bind each export index to the matching slot (same or distinct signatures).
  {
    // (module
    //   (func (export "wf1") (result i32) (i32.const 11))
    //   (func (export "wf2") (result i32) (i32.const 42)))
    std::array<uint8_t, 48> ProviderWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60,
        0x00, 0x01, 0x7f, 0x03, 0x03, 0x02, 0x00, 0x00, 0x07, 0x0d, 0x02, 0x03,
        0x77, 0x66, 0x31, 0x00, 0x00, 0x03, 0x77, 0x66, 0x32, 0x00, 0x01, 0x0a,
        0x0b, 0x02, 0x04, 0x00, 0x41, 0x0b, 0x0b, 0x04, 0x00, 0x41, 0x2a, 0x0b};

    // (module
    //   (import "env" "w1" (func (result i32)))
    //   (import "env" "h" (func (result i32)))
    //   (import "env" "w2" (func (result i32)))
    //   (func (export "call_all") (result i32 i32 i32)
    //     (call 0) (call 1) (call 2)))
    std::array<uint8_t, 80> SameSigConsumerWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0b, 0x02, 0x60,
        0x00, 0x01, 0x7f, 0x60, 0x00, 0x03, 0x7f, 0x7f, 0x7f, 0x02, 0x1b, 0x03,
        0x03, 0x65, 0x6e, 0x76, 0x02, 0x77, 0x31, 0x00, 0x00, 0x03, 0x65, 0x6e,
        0x76, 0x01, 0x68, 0x00, 0x00, 0x03, 0x65, 0x6e, 0x76, 0x02, 0x77, 0x32,
        0x00, 0x00, 0x03, 0x02, 0x01, 0x01, 0x07, 0x0c, 0x01, 0x08, 0x63, 0x61,
        0x6c, 0x6c, 0x5f, 0x61, 0x6c, 0x6c, 0x00, 0x03, 0x0a, 0x0a, 0x01, 0x08,
        0x00, 0x10, 0x00, 0x10, 0x01, 0x10, 0x02, 0x0b};

    // (module
    //   (import "env" "h" (func (result i64)))
    //   (import "env" "w" (func (result i32)))
    //   (func (export "call_w") (result i32)
    //     (call 1)))
    std::array<uint8_t, 62> DiffSigConsumerWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x09, 0x02,
        0x60, 0x00, 0x01, 0x7e, 0x60, 0x00, 0x01, 0x7f, 0x02, 0x11, 0x02,
        0x03, 0x65, 0x6e, 0x76, 0x01, 0x68, 0x00, 0x00, 0x03, 0x65, 0x6e,
        0x76, 0x01, 0x77, 0x00, 0x01, 0x03, 0x02, 0x01, 0x01, 0x07, 0x0a,
        0x01, 0x06, 0x63, 0x61, 0x6c, 0x6c, 0x5f, 0x77, 0x00, 0x02, 0x0a,
        0x06, 0x01, 0x04, 0x00, 0x10, 0x01, 0x0b};

    wasm_byte_vec_t prov_bin;
    wasm_byte_vec_new_uninitialized(&prov_bin, ProviderWasm.size());
    std::copy(ProviderWasm.begin(), ProviderWasm.end(), prov_bin.data);
    wasm_module_t *prov_mod = wasm_module_new(store, &prov_bin);
    wasm_byte_vec_delete(&prov_bin);
    ASSERT_NE(nullptr, prov_mod);

    wasm_extern_vec_t no_imports = {0, nullptr};
    wasm_trap_t *trap = nullptr;
    wasm_instance_t *prov_inst =
        wasm_instance_new(store, prov_mod, &no_imports, &trap);
    ASSERT_NE(nullptr, prov_inst);
    ASSERT_EQ(nullptr, trap);

    wasm_extern_vec_t prov_exports;
    wasm_instance_exports(prov_inst, &prov_exports);
    ASSERT_EQ(2U, prov_exports.size);

    wasm_functype_t *i32_type = wasm_functype_new_0_1(wasm_valtype_new_i32());
    wasm_func_t *host_i32 =
        wasm_func_new(store, i32_type, mixedHostI32Callback);
    wasm_functype_delete(i32_type);

    wasm_functype_t *i64_type = wasm_functype_new_0_1(wasm_valtype_new_i64());
    wasm_func_t *host_i64 =
        wasm_func_new(store, i64_type, mixedHostI64Callback);
    wasm_functype_delete(i64_type);

    wasm_byte_vec_t same_bin;
    wasm_byte_vec_new_uninitialized(&same_bin, SameSigConsumerWasm.size());
    std::copy(SameSigConsumerWasm.begin(), SameSigConsumerWasm.end(),
              same_bin.data);
    wasm_module_t *same_mod = wasm_module_new(store, &same_bin);
    wasm_byte_vec_delete(&same_bin);
    ASSERT_NE(nullptr, same_mod);

    wasm_extern_t *same_imports[] = {prov_exports.data[0],
                                     wasm_func_as_extern(host_i32),
                                     prov_exports.data[1]};
    wasm_extern_vec_t same_imports_vec = {3, same_imports};
    wasm_instance_t *same_inst =
        wasm_instance_new(store, same_mod, &same_imports_vec, &trap);
    ASSERT_NE(nullptr, same_inst);
    ASSERT_EQ(nullptr, trap);

    wasm_extern_vec_t same_exports;
    wasm_instance_exports(same_inst, &same_exports);
    ASSERT_EQ(1U, same_exports.size);
    wasm_val_t same_res_buf[3] = {initVal(), initVal(), initVal()};
    wasm_val_vec_t no_args = {0, nullptr};
    wasm_val_vec_t same_results = {3, same_res_buf};
    ASSERT_EQ(nullptr, wasm_func_call(wasm_extern_as_func(same_exports.data[0]),
                                      &no_args, &same_results));
    EXPECT_EQ(11, same_res_buf[0].of.i32);
    EXPECT_EQ(99, same_res_buf[1].of.i32);
    EXPECT_EQ(42, same_res_buf[2].of.i32);

    wasm_byte_vec_t diff_bin;
    wasm_byte_vec_new_uninitialized(&diff_bin, DiffSigConsumerWasm.size());
    std::copy(DiffSigConsumerWasm.begin(), DiffSigConsumerWasm.end(),
              diff_bin.data);
    wasm_module_t *diff_mod = wasm_module_new(store, &diff_bin);
    wasm_byte_vec_delete(&diff_bin);
    ASSERT_NE(nullptr, diff_mod);

    wasm_extern_t *diff_imports[] = {wasm_func_as_extern(host_i64),
                                     prov_exports.data[1]};
    wasm_extern_vec_t diff_imports_vec = {2, diff_imports};
    wasm_instance_t *diff_inst =
        wasm_instance_new(store, diff_mod, &diff_imports_vec, &trap);
    ASSERT_NE(nullptr, diff_inst);
    ASSERT_EQ(nullptr, trap);

    wasm_extern_vec_t diff_exports;
    wasm_instance_exports(diff_inst, &diff_exports);
    ASSERT_EQ(1U, diff_exports.size);
    wasm_val_t diff_res_buf[1] = {initVal()};
    wasm_val_vec_t diff_results = {1, diff_res_buf};
    ASSERT_EQ(nullptr, wasm_func_call(wasm_extern_as_func(diff_exports.data[0]),
                                      &no_args, &diff_results));
    EXPECT_EQ(42, diff_res_buf[0].of.i32);

    wasm_extern_vec_delete(&diff_exports);
    wasm_instance_delete(diff_inst);
    wasm_module_delete(diff_mod);
    wasm_extern_vec_delete(&same_exports);
    wasm_instance_delete(same_inst);
    wasm_module_delete(same_mod);
    wasm_func_delete(host_i64);
    wasm_func_delete(host_i32);
    wasm_extern_vec_delete(&prov_exports);
    wasm_instance_delete(prov_inst);
    wasm_module_delete(prov_mod);
  }

  wasm_store_delete(store);
  wasm_engine_delete(engine);
}

wasm_func_t *ReentrantInner = nullptr;
int ReentrantCbCount = 0;
int32_t ReentrantInnerResult = 0;
wasm_trap_t *reentrantCallback(const wasm_val_vec_t *, wasm_val_vec_t *) {
  ReentrantCbCount += 1;
  wasm_val_t buf[1] = {initVal()};
  wasm_val_vec_t no_args = {0, nullptr};
  wasm_val_vec_t res = {1, buf};
  if (wasm_trap_t *inner_trap =
          wasm_func_call(ReentrantInner, &no_args, &res)) {
    return inner_trap;
  }
  ReentrantInnerResult = buf[0].of.i32;
  return nullptr;
}

// A host callback invoked from wasm calls wasm_func_call on another export.
TEST(APIWasmCRegressionTest, HostfuncReentrancy) {
  // (module
  //   (import "" "cb" (func $cb))
  //   (func $inner (export "inner") (result i32) (i32.const 42))
  //   (func (export "outer") (result i32)
  //     (call $cb)
  //     (call $inner)))
  std::array<uint8_t, 66> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02,
      0x60, 0x00, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x02, 0x07, 0x01, 0x00,
      0x02, 0x63, 0x62, 0x00, 0x00, 0x03, 0x03, 0x02, 0x01, 0x01, 0x07,
      0x11, 0x02, 0x05, 0x69, 0x6e, 0x6e, 0x65, 0x72, 0x00, 0x01, 0x05,
      0x6f, 0x75, 0x74, 0x65, 0x72, 0x00, 0x02, 0x0a, 0x0d, 0x02, 0x04,
      0x00, 0x41, 0x2a, 0x0b, 0x06, 0x00, 0x10, 0x00, 0x10, 0x01, 0x0b};

  ReentrantInner = nullptr;
  ReentrantCbCount = 0;
  ReentrantInnerResult = 0;

  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);

  wasm_byte_vec_t binary;
  wasm_byte_vec_new_uninitialized(&binary, Wasm.size());
  std::copy(Wasm.begin(), Wasm.end(), binary.data);
  wasm_module_t *module = wasm_module_new(store, &binary);
  wasm_byte_vec_delete(&binary);
  ASSERT_NE(nullptr, module);

  wasm_functype_t *cb_type = wasm_functype_new_0_0();
  wasm_func_t *cb_func = wasm_func_new(store, cb_type, reentrantCallback);
  wasm_functype_delete(cb_type);

  wasm_extern_t *ext_imports[] = {wasm_func_as_extern(cb_func)};
  wasm_extern_vec_t imports_vec = {1, ext_imports};
  wasm_trap_t *trap = nullptr;
  wasm_instance_t *instance =
      wasm_instance_new(store, module, &imports_vec, &trap);
  ASSERT_NE(nullptr, instance);

  wasm_extern_vec_t exports;
  wasm_instance_exports(instance, &exports);
  ASSERT_EQ(2U, exports.size);
  ReentrantInner = wasm_extern_as_func(exports.data[0]);
  wasm_func_t *outer = wasm_extern_as_func(exports.data[1]);

  wasm_val_t res_buf[1] = {initVal()};
  wasm_val_vec_t no_args = {0, nullptr};
  wasm_val_vec_t results = {1, res_buf};
  ASSERT_EQ(nullptr, wasm_func_call(outer, &no_args, &results));
  EXPECT_EQ(42, res_buf[0].of.i32);
  EXPECT_EQ(1, ReentrantCbCount);
  EXPECT_EQ(42, ReentrantInnerResult);

  wasm_extern_vec_delete(&exports);
  wasm_instance_delete(instance);
  wasm_func_delete(cb_func);
  wasm_module_delete(module);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
}

TEST(APIWasmCRegressionTest, TagExportAndImport) {
  // (module
  //   (tag $e (export "e") (param i32))
  //   (func (export "throw_e") (param i32)
  //     (local.get 0)
  //     (throw $e)))
  std::array<uint8_t, 51> ProviderWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01,
      0x60, 0x01, 0x7f, 0x00, 0x03, 0x02, 0x01, 0x00, 0x0d, 0x03, 0x01,
      0x00, 0x00, 0x07, 0x0f, 0x02, 0x01, 0x65, 0x04, 0x00, 0x07, 0x74,
      0x68, 0x72, 0x6f, 0x77, 0x5f, 0x65, 0x00, 0x00, 0x0a, 0x08, 0x01,
      0x06, 0x00, 0x20, 0x00, 0x08, 0x00, 0x0b};

  // (module
  //   (import "env" "e" (tag $e (param i32)))
  //   (import "env" "throw_e" (func $throw_e (param i32)))
  //   (export "re_e" (tag $e))
  //   (func (export "catch_e") (param i32) (result i32)
  //     (block $h (result i32)
  //       (try_table (catch $e $h)
  //         (local.get 0)
  //         (call $throw_e))
  //       (i32.const -1))))
  std::array<uint8_t, 92> ConsumerWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0a, 0x02, 0x60,
      0x01, 0x7f, 0x00, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x02, 0x18, 0x02, 0x03,
      0x65, 0x6e, 0x76, 0x01, 0x65, 0x04, 0x00, 0x00, 0x03, 0x65, 0x6e, 0x76,
      0x07, 0x74, 0x68, 0x72, 0x6f, 0x77, 0x5f, 0x65, 0x00, 0x00, 0x03, 0x02,
      0x01, 0x01, 0x07, 0x12, 0x02, 0x04, 0x72, 0x65, 0x5f, 0x65, 0x04, 0x00,
      0x07, 0x63, 0x61, 0x74, 0x63, 0x68, 0x5f, 0x65, 0x00, 0x01, 0x0a, 0x14,
      0x01, 0x12, 0x00, 0x02, 0x7f, 0x1f, 0x40, 0x01, 0x00, 0x00, 0x00, 0x20,
      0x00, 0x10, 0x00, 0x0b, 0x41, 0x7f, 0x0b, 0x0b};

  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);

  wasm_byte_vec_t prov_bin;
  wasm_byte_vec_new_uninitialized(&prov_bin, ProviderWasm.size());
  std::copy(ProviderWasm.begin(), ProviderWasm.end(), prov_bin.data);
  wasm_module_t *prov_mod = wasm_module_new(store, &prov_bin);
  wasm_byte_vec_delete(&prov_bin);
  ASSERT_NE(nullptr, prov_mod);

  wasm_extern_vec_t no_imports = {0, nullptr};
  wasm_trap_t *trap = nullptr;
  wasm_instance_t *prov_inst =
      wasm_instance_new(store, prov_mod, &no_imports, &trap);
  ASSERT_NE(nullptr, prov_inst);
  ASSERT_EQ(nullptr, trap);

  // Provider exports tag "e" (i32) and func "throw_e" (i32 -> ()).
  wasm_extern_vec_t prov_exports;
  wasm_instance_exports(prov_inst, &prov_exports);
  ASSERT_EQ(2U, prov_exports.size);
  EXPECT_EQ(WASM_EXTERN_TAG, wasm_extern_kind(prov_exports.data[0]));
  EXPECT_EQ(WASM_EXTERN_FUNC, wasm_extern_kind(prov_exports.data[1]));

  wasm_byte_vec_t cons_bin;
  wasm_byte_vec_new_uninitialized(&cons_bin, ConsumerWasm.size());
  std::copy(ConsumerWasm.begin(), ConsumerWasm.end(), cons_bin.data);
  wasm_module_t *cons_mod = wasm_module_new(store, &cons_bin);
  wasm_byte_vec_delete(&cons_bin);
  ASSERT_NE(nullptr, cons_mod);

  wasm_extern_t *imports[] = {prov_exports.data[0], prov_exports.data[1]};
  wasm_extern_vec_t imports_vec = {2, imports};
  wasm_instance_t *cons_inst =
      wasm_instance_new(store, cons_mod, &imports_vec, &trap);
  ASSERT_NE(nullptr, cons_inst);
  ASSERT_EQ(nullptr, trap);

  wasm_extern_vec_t cons_exports;
  wasm_instance_exports(cons_inst, &cons_exports);
  ASSERT_EQ(2U, cons_exports.size);
  EXPECT_EQ(WASM_EXTERN_TAG, wasm_extern_kind(cons_exports.data[0]));
  wasm_func_t *catch_fn = wasm_extern_as_func(cons_exports.data[1]);
  ASSERT_NE(nullptr, catch_fn);

  wasm_val_t arg_buf[1] = {i32Val(55)};
  wasm_val_t res_buf[1] = {initVal()};
  wasm_val_vec_t args = {1, arg_buf};
  wasm_val_vec_t results = {1, res_buf};
  ASSERT_EQ(nullptr, wasm_func_call(catch_fn, &args, &results));
  EXPECT_EQ(WASM_I32, res_buf[0].kind);
  EXPECT_EQ(55, res_buf[0].of.i32);

  wasm_extern_vec_delete(&cons_exports);
  wasm_instance_delete(cons_inst);
  wasm_module_delete(cons_mod);
  wasm_extern_vec_delete(&prov_exports);
  wasm_instance_delete(prov_inst);
  wasm_module_delete(prov_mod);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
}

// A reference that a module converts from its own is no reference of the host:
// a result, a global and a table give none for it.
TEST(APIWasmCRegressionTest, ExternConvertAny) {
  // (module
  //   (type (struct (field i32)))
  //   (global (mut externref) (ref.null extern))
  //   (table 1 externref)
  //   (func (result externref)
  //     (extern.convert_any (ref.i31 (i32.const 7))))
  //   (func
  //     (global.set 0 (extern.convert_any (ref.i31 (i32.const 7))))
  //     (table.set 0 (i32.const 0)
  //       (extern.convert_any (struct.new 0 (i32.const 42)))))
  //   (export "wrap" (func 0))
  //   (export "store" (func 1))
  //   (export "glob" (global 0))
  //   (export "tab" (table 0)))
  std::array<uint8_t, 106> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0c, 0x03, 0x5f,
      0x01, 0x7f, 0x00, 0x60, 0x00, 0x01, 0x6f, 0x60, 0x00, 0x00, 0x03, 0x03,
      0x02, 0x01, 0x02, 0x04, 0x04, 0x01, 0x6f, 0x00, 0x01, 0x06, 0x06, 0x01,
      0x6f, 0x01, 0xd0, 0x6f, 0x0b, 0x07, 0x1d, 0x04, 0x04, 0x77, 0x72, 0x61,
      0x70, 0x00, 0x00, 0x05, 0x73, 0x74, 0x6f, 0x72, 0x65, 0x00, 0x01, 0x04,
      0x67, 0x6c, 0x6f, 0x62, 0x03, 0x00, 0x03, 0x74, 0x61, 0x62, 0x01, 0x00,
      0x0a, 0x20, 0x02, 0x08, 0x00, 0x41, 0x07, 0xfb, 0x1c, 0xfb, 0x1b, 0x0b,
      0x15, 0x00, 0x41, 0x07, 0xfb, 0x1c, 0xfb, 0x1b, 0x24, 0x00, 0x41, 0x00,
      0x41, 0x2a, 0xfb, 0x00, 0x00, 0xfb, 0x1b, 0x26, 0x00, 0x0b};

  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);

  wasm_byte_vec_t binary;
  wasm_byte_vec_new_uninitialized(&binary, Wasm.size());
  std::copy(Wasm.begin(), Wasm.end(), binary.data);
  wasm_module_t *module = wasm_module_new(store, &binary);
  wasm_byte_vec_delete(&binary);
  ASSERT_NE(nullptr, module);

  wasm_extern_vec_t imports_vec = {0, nullptr};
  wasm_trap_t *trap = nullptr;
  wasm_instance_t *instance =
      wasm_instance_new(store, module, &imports_vec, &trap);
  ASSERT_NE(nullptr, instance);

  wasm_extern_vec_t exports;
  wasm_instance_exports(instance, &exports);
  ASSERT_EQ(4U, exports.size);
  wasm_func_t *wrap = wasm_extern_as_func(exports.data[0]);
  wasm_func_t *store_refs = wasm_extern_as_func(exports.data[1]);
  wasm_global_t *glob = wasm_extern_as_global(exports.data[2]);
  wasm_table_t *tab = wasm_extern_as_table(exports.data[3]);

  wasm_val_t res_buf[1] = {i32Val(1)};
  wasm_val_vec_t no_args = {0, nullptr};
  wasm_val_vec_t results = {1, res_buf};
  ASSERT_EQ(nullptr, wasm_func_call(wrap, &no_args, &results));
  EXPECT_EQ(WASM_EXTERNREF, res_buf[0].kind);
  EXPECT_EQ(nullptr, res_buf[0].of.ref);

  wasm_val_vec_t no_results = {0, nullptr};
  ASSERT_EQ(nullptr, wasm_func_call(store_refs, &no_args, &no_results));
  wasm_val_t got = i32Val(1);
  wasm_global_get(glob, &got);
  EXPECT_EQ(WASM_EXTERNREF, got.kind);
  EXPECT_EQ(nullptr, got.of.ref);
  EXPECT_EQ(nullptr, wasm_table_get(tab, 0));

  wasm_extern_vec_delete(&exports);
  wasm_instance_delete(instance);
  wasm_module_delete(module);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
}

// Test fixture for TypedTableUpdate: tables of a concrete function type, one
// nullable and one not, and a function of that type and one of another.
//
// (module
//   (type $t (func (result i32)))
//   (type $u (func (param i32)))
//   (func $f (export "f") (type $t) (i32.const 7))
//   (func $g (export "g") (type $u))
//   (table (export "nullable") 2 (ref null $t))
//   (table (export "nonnull") 1 (ref $t) (ref.func $f))
//   (elem declare func $f)
// )
const std::array<uint8_t, 90> TypedTableWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x09, 0x02, 0x60,
    0x00, 0x01, 0x7f, 0x60, 0x01, 0x7f, 0x00, 0x03, 0x03, 0x02, 0x00, 0x01,
    0x04, 0x0e, 0x02, 0x63, 0x00, 0x00, 0x02, 0x40, 0x00, 0x64, 0x00, 0x00,
    0x01, 0xd2, 0x00, 0x0b, 0x07, 0x1e, 0x04, 0x01, 0x66, 0x00, 0x00, 0x01,
    0x67, 0x00, 0x01, 0x08, 0x6e, 0x75, 0x6c, 0x6c, 0x61, 0x62, 0x6c, 0x65,
    0x01, 0x00, 0x07, 0x6e, 0x6f, 0x6e, 0x6e, 0x75, 0x6c, 0x6c, 0x01, 0x01,
    0x09, 0x05, 0x01, 0x03, 0x00, 0x01, 0x00, 0x0a, 0x09, 0x02, 0x04, 0x00,
    0x41, 0x07, 0x0b, 0x02, 0x00, 0x0b};

// Regression test: an exported table of a concrete function type accepts a
// function of that type, and rejects a function of another type and a null
// in a table that is not nullable.
TEST(APIWasmCRegressionTest, TypedTableUpdate) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);

  wasm_byte_vec_t binary;
  wasm_byte_vec_new_uninitialized(&binary, TypedTableWasm.size());
  std::copy(TypedTableWasm.begin(), TypedTableWasm.end(), binary.data);
  wasm_module_t *module = wasm_module_new(store, &binary);
  wasm_byte_vec_delete(&binary);
  ASSERT_NE(nullptr, module);

  wasm_extern_vec_t imports_vec = {0, nullptr};
  wasm_trap_t *trap = nullptr;
  wasm_instance_t *instance =
      wasm_instance_new(store, module, &imports_vec, &trap);
  ASSERT_NE(nullptr, instance);

  wasm_extern_vec_t exports;
  wasm_instance_exports(instance, &exports);
  ASSERT_EQ(4U, exports.size);
  wasm_ref_t *f = wasm_func_as_ref(wasm_extern_as_func(exports.data[0]));
  wasm_ref_t *g = wasm_func_as_ref(wasm_extern_as_func(exports.data[1]));
  wasm_table_t *nullable = wasm_extern_as_table(exports.data[2]);
  wasm_table_t *nonnull = wasm_extern_as_table(exports.data[3]);
  ASSERT_NE(nullptr, nullable);
  ASSERT_NE(nullptr, nonnull);

  EXPECT_TRUE(wasm_table_set(nullable, 0, f));
  EXPECT_FALSE(wasm_table_set(nullable, 1, g));
  EXPECT_TRUE(wasm_table_set(nullable, 1, nullptr));
  EXPECT_TRUE(wasm_table_grow(nullable, 1, f));
  EXPECT_FALSE(wasm_table_grow(nullable, 1, g));
  EXPECT_EQ(3U, wasm_table_size(nullable));

  EXPECT_TRUE(wasm_table_set(nonnull, 0, f));
  EXPECT_FALSE(wasm_table_set(nonnull, 0, nullptr));
  EXPECT_FALSE(wasm_table_grow(nonnull, 1, nullptr));
  EXPECT_EQ(1U, wasm_table_size(nonnull));

  wasm_extern_vec_delete(&exports);
  wasm_instance_delete(instance);
  wasm_module_delete(module);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
}

// Test fixture for TypedGlobalUpdate: mutable globals of a concrete function
// type, one nullable and one not, and a function of that type and one of
// another.
//
// (module
//   (type $t (func (result i32)))
//   (type $u (func (param i32)))
//   (func $f (export "f") (type $t) (i32.const 7))
//   (func $g (export "g") (type $u))
//   (global (export "nullable") (mut (ref null $t)) (ref.func $f))
//   (global (export "nonnull") (mut (ref $t)) (ref.func $f))
// )
const std::array<uint8_t, 82> TypedGlobalWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x09, 0x02, 0x60,
    0x00, 0x01, 0x7f, 0x60, 0x01, 0x7f, 0x00, 0x03, 0x03, 0x02, 0x00, 0x01,
    0x06, 0x0d, 0x02, 0x63, 0x00, 0x01, 0xd2, 0x00, 0x0b, 0x64, 0x00, 0x01,
    0xd2, 0x00, 0x0b, 0x07, 0x1e, 0x04, 0x01, 0x66, 0x00, 0x00, 0x01, 0x67,
    0x00, 0x01, 0x08, 0x6e, 0x75, 0x6c, 0x6c, 0x61, 0x62, 0x6c, 0x65, 0x03,
    0x00, 0x07, 0x6e, 0x6f, 0x6e, 0x6e, 0x75, 0x6c, 0x6c, 0x03, 0x01, 0x0a,
    0x09, 0x02, 0x04, 0x00, 0x41, 0x07, 0x0b, 0x02, 0x00, 0x0b};

// Whether the funcref global `global` holds null.
bool isGlobalNull(wasm_global_t *global) {
  wasm_val_t val;
  wasm_global_get(global, &val);
  const bool null = val.of.ref == nullptr;
  wasm_val_delete(&val);
  return null;
}

// Call the function in the funcref global `global` and give its i32 result.
// Adds a failure and gives -1 if the global holds null or the call traps.
int32_t callGlobalFunc(wasm_global_t *global) {
  wasm_val_t val;
  wasm_global_get(global, &val);
  wasm_func_t *func = val.of.ref ? wasm_ref_as_func(val.of.ref) : nullptr;
  int32_t result = -1;
  EXPECT_NE(nullptr, func);
  if (func) {
    wasm_val_t res[1] = {initVal()};
    wasm_val_vec_t args = WASM_EMPTY_VEC;
    wasm_val_vec_t rets = WASM_ARRAY_VEC(res);
    wasm_trap_t *trap = wasm_func_call(func, &args, &rets);
    EXPECT_EQ(nullptr, trap);
    if (trap) {
      wasm_trap_delete(trap);
    } else {
      result = res[0].of.i32;
    }
  }
  wasm_val_delete(&val);
  return result;
}

// Regression test: a mutable global of a concrete function type keeps its
// value when it is set to a function of another type, or to null when it is
// not nullable, and takes a function of its type.
TEST(APIWasmCRegressionTest, TypedGlobalUpdate) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);

  wasm_byte_vec_t binary;
  wasm_byte_vec_new_uninitialized(&binary, TypedGlobalWasm.size());
  std::copy(TypedGlobalWasm.begin(), TypedGlobalWasm.end(), binary.data);
  wasm_module_t *module = wasm_module_new(store, &binary);
  wasm_byte_vec_delete(&binary);
  ASSERT_NE(nullptr, module);

  wasm_extern_vec_t imports_vec = {0, nullptr};
  wasm_trap_t *trap = nullptr;
  wasm_instance_t *instance =
      wasm_instance_new(store, module, &imports_vec, &trap);
  ASSERT_NE(nullptr, instance);

  wasm_extern_vec_t exports;
  wasm_instance_exports(instance, &exports);
  ASSERT_EQ(4U, exports.size);
  wasm_ref_t *f = wasm_func_as_ref(wasm_extern_as_func(exports.data[0]));
  wasm_ref_t *g = wasm_func_as_ref(wasm_extern_as_func(exports.data[1]));
  wasm_global_t *nullable = wasm_extern_as_global(exports.data[2]);
  wasm_global_t *nonnull = wasm_extern_as_global(exports.data[3]);
  ASSERT_NE(nullptr, nullable);
  ASSERT_NE(nullptr, nonnull);

  wasm_val_t other = initVal();
  other.kind = WASM_FUNCREF;
  other.of.ref = g;
  wasm_global_set(nullable, &other);
  EXPECT_EQ(7, callGlobalFunc(nullable));
  wasm_val_t null = initVal();
  null.kind = WASM_FUNCREF;
  null.of.ref = nullptr;
  wasm_global_set(nonnull, &null);
  EXPECT_EQ(7, callGlobalFunc(nonnull));

  wasm_global_set(nullable, &null);
  EXPECT_TRUE(isGlobalNull(nullable));
  wasm_val_t same = initVal();
  same.kind = WASM_FUNCREF;
  same.of.ref = f;
  wasm_global_set(nullable, &same);
  EXPECT_EQ(7, callGlobalFunc(nullable));

  wasm_extern_vec_delete(&exports);
  wasm_instance_delete(instance);
  wasm_module_delete(module);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
}

wasm_trap_t *dropCallback(const wasm_val_vec_t *, wasm_val_vec_t *) {
  return nullptr;
}

// Regression test: a new host function does not take the place of a released
// one in a table. The element reads as null.
TEST(APIWasmCRegressionTest, ReleasedFuncLeavesTable) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);

  wasm_limits_t limits = {1, 1};
  wasm_tabletype_t *ttype =
      wasm_tabletype_new(wasm_valtype_new(WASM_FUNCREF), &limits);
  wasm_table_t *table = wasm_table_new(store, ttype, nullptr);
  wasm_tabletype_delete(ttype);
  ASSERT_NE(nullptr, table);

  wasm_functype_t *ftype = wasm_functype_new_0_0();
  wasm_func_t *first = wasm_func_new(store, ftype, dropCallback);
  ASSERT_NE(nullptr, first);
  ASSERT_TRUE(wasm_table_set(table, 0, wasm_func_as_ref(first)));
  wasm_func_delete(first);
  wasm_func_t *second = wasm_func_new(store, ftype, dropCallback);
  ASSERT_NE(nullptr, second);
  wasm_functype_delete(ftype);

  EXPECT_EQ(nullptr, wasm_table_get(table, 0));

  wasm_func_delete(second);
  wasm_table_delete(table);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
}

// Regression test: a view of a released host function does not reach a new
// function in the same slot. A call traps and the view is not stored.
TEST(APIWasmCRegressionTest, ReleasedFuncLeavesView) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);
  wasm_functype_t *ftype = wasm_functype_new_0_1(wasm_valtype_new(WASM_I32));
  wasm_globaltype_t *gtype =
      wasm_globaltype_new(wasm_valtype_new(WASM_FUNCREF), WASM_VAR);
  wasm_val_t null = initVal();
  null.kind = WASM_FUNCREF;

  for (const bool Reuse : {true, false}) {
    wasm_func_t *first = wasm_func_new(store, ftype, mixedHostI32Callback);
    ASSERT_NE(nullptr, first);
    wasm_val_t init = initVal();
    init.kind = WASM_FUNCREF;
    init.of.ref = wasm_func_as_ref(first);
    wasm_global_t *global = wasm_global_new(store, gtype, &init);
    ASSERT_NE(nullptr, global);
    wasm_val_t view = initVal();
    wasm_global_get(global, &view);
    ASSERT_NE(nullptr, view.of.ref);
    const wasm_func_t *func = wasm_ref_as_func(view.of.ref);
    EXPECT_EQ(1U, wasm_func_result_arity(func));

    wasm_global_set(global, &null);
    wasm_func_delete(first);
    wasm_func_t *second =
        Reuse ? wasm_func_new(store, ftype, mixedHostI32Callback) : nullptr;

    EXPECT_EQ(0U, wasm_func_result_arity(func));
    wasm_val_t result = i32Val(0);
    wasm_val_vec_t args = {0, nullptr};
    wasm_val_vec_t results = {1, &result};
    wasm_trap_t *trap = wasm_func_call(func, &args, &results);
    EXPECT_NE(nullptr, trap);
    EXPECT_EQ(0, result.of.i32);
    if (trap) {
      wasm_trap_delete(trap);
    }
    wasm_global_set(global, &view);
    EXPECT_TRUE(isGlobalNull(global));

    wasm_val_delete(&view);
    if (second) {
      wasm_func_delete(second);
    }
    wasm_global_delete(global);
  }

  wasm_globaltype_delete(gtype);
  wasm_functype_delete(ftype);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
}

// (module (func (export "f") (result i32) (i32.const N))), N below 64.
std::array<uint8_t, 34> constWasm(uint8_t N) {
  return {0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01,
          0x05, 0x01, 0x60, 0x00, 0x01, 0x7f, 0x03, 0x02, 0x01,
          0x00, 0x07, 0x05, 0x01, 0x01, 0x66, 0x00, 0x00, 0x0a,
          0x06, 0x01, 0x04, 0x00, 0x41, N,    0x0b};
}

wasm_instance_t *instantiateConst(wasm_store_t *store, uint8_t N) {
  const auto bytes = constWasm(N);
  wasm_byte_vec_t binary;
  wasm_byte_vec_new_uninitialized(&binary, bytes.size());
  std::copy(bytes.begin(), bytes.end(), binary.data);
  wasm_module_t *module = wasm_module_new(store, &binary);
  wasm_byte_vec_delete(&binary);
  if (module == nullptr) {
    return nullptr;
  }
  wasm_extern_vec_t imports = {0, nullptr};
  wasm_instance_t *instance =
      wasm_instance_new(store, module, &imports, nullptr);
  wasm_module_delete(module);
  return instance;
}

// Regression test: a function of a later instance does not take the place of
// a function of a released instance in a table. The element reads as null.
TEST(APIWasmCRegressionTest, ReleasedInstanceLeavesTable) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);

  wasm_limits_t limits = {1, 1};
  wasm_tabletype_t *ttype =
      wasm_tabletype_new(wasm_valtype_new(WASM_FUNCREF), &limits);
  wasm_table_t *table = wasm_table_new(store, ttype, nullptr);
  wasm_tabletype_delete(ttype);
  ASSERT_NE(nullptr, table);

  wasm_instance_t *first = instantiateConst(store, 42);
  ASSERT_NE(nullptr, first);
  wasm_extern_vec_t exports;
  wasm_instance_exports(first, &exports);
  ASSERT_EQ(1U, exports.size);
  ASSERT_TRUE(wasm_table_set(
      table, 0, wasm_func_as_ref(wasm_extern_as_func(exports.data[0]))));
  wasm_extern_vec_delete(&exports);
  wasm_instance_delete(first);
  wasm_instance_t *second = instantiateConst(store, 7);
  ASSERT_NE(nullptr, second);

  EXPECT_EQ(nullptr, wasm_table_get(table, 0));

  wasm_instance_delete(second);
  wasm_table_delete(table);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
}

// (module
//   (import "" "cb" (func $cb (param funcref)))
//   (func $f (result i32) (i32.const 42))
//   (elem declare func $f)
//   (func $start (call $cb (ref.func $f)))
//   (start $start))
const std::array<uint8_t, 61> StartCallbackWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0c, 0x03,
    0x60, 0x00, 0x01, 0x7f, 0x60, 0x01, 0x70, 0x00, 0x60, 0x00, 0x00,
    0x02, 0x07, 0x01, 0x00, 0x02, 0x63, 0x62, 0x00, 0x01, 0x03, 0x03,
    0x02, 0x00, 0x02, 0x08, 0x01, 0x02, 0x09, 0x05, 0x01, 0x03, 0x00,
    0x01, 0x01, 0x0a, 0x0d, 0x02, 0x04, 0x00, 0x41, 0x2a, 0x0b, 0x06,
    0x00, 0xd2, 0x01, 0x10, 0x00, 0x0b};

wasm_trap_t *copyCallback(void *env, const wasm_val_vec_t *args,
                          wasm_val_vec_t *) {
  *static_cast<wasm_ref_t **>(env) = wasm_ref_copy(args->data[0].of.ref);
  return nullptr;
}

// Regression test: a function reference that the start function gives to the
// host keeps its instance, although the instance did not exist yet.
TEST(APIWasmCRegressionTest, StartCallbackKeepsInstance) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);

  wasm_ref_t *kept = nullptr;
  wasm_functype_t *ftype =
      wasm_functype_new_1_0(wasm_valtype_new(WASM_FUNCREF));
  wasm_func_t *callback =
      wasm_func_new_with_env(store, ftype, copyCallback, &kept, nullptr);
  wasm_functype_delete(ftype);
  ASSERT_NE(nullptr, callback);

  wasm_byte_vec_t binary;
  wasm_byte_vec_new_uninitialized(&binary, StartCallbackWasm.size());
  std::copy(StartCallbackWasm.begin(), StartCallbackWasm.end(), binary.data);
  wasm_module_t *module = wasm_module_new(store, &binary);
  wasm_byte_vec_delete(&binary);
  ASSERT_NE(nullptr, module);
  wasm_extern_t *externs[] = {wasm_func_as_extern(callback)};
  wasm_extern_vec_t imports = WASM_ARRAY_VEC(externs);
  wasm_instance_t *first = wasm_instance_new(store, module, &imports, nullptr);
  wasm_module_delete(module);
  ASSERT_NE(nullptr, first);
  wasm_instance_delete(first);
  wasm_instance_t *second = instantiateConst(store, 7);
  ASSERT_NE(nullptr, second);

  ASSERT_NE(nullptr, kept);
  wasm_func_t *func = wasm_ref_as_func(kept);
  ASSERT_NE(nullptr, func);
  wasm_val_t result = i32Val(0);
  wasm_val_vec_t args = {0, nullptr};
  wasm_val_vec_t results = {1, &result};
  EXPECT_EQ(nullptr, wasm_func_call(func, &args, &results));
  EXPECT_EQ(42, result.of.i32);

  wasm_ref_delete(kept);
  wasm_instance_delete(second);
  wasm_func_delete(callback);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
}

// (module
//   (import "" "cb" (func $cb (param funcref)))
//   (func $f (result i32) (i32.const N))
//   (elem declare func $f)
//   (func $start (call $cb (ref.func $f)) (unreachable))
//   (start $start))
std::array<uint8_t, 62> failingStartWasm(uint8_t N) {
  return {0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0c, 0x03,
          0x60, 0x00, 0x01, 0x7f, 0x60, 0x01, 0x70, 0x00, 0x60, 0x00, 0x00,
          0x02, 0x07, 0x01, 0x00, 0x02, 0x63, 0x62, 0x00, 0x01, 0x03, 0x03,
          0x02, 0x00, 0x02, 0x08, 0x01, 0x02, 0x09, 0x05, 0x01, 0x03, 0x00,
          0x01, 0x01, 0x0a, 0x0e, 0x02, 0x04, 0x00, 0x41, N,    0x0b, 0x07,
          0x00, 0xd2, 0x01, 0x10, 0x00, 0x00, 0x0b};
}

bool instantiateFailingStart(wasm_store_t *store, wasm_func_t *callback,
                             uint8_t N, std::string_view ImportModule = {}) {
  const auto Bytes = failingStartWasm(N);
  std::vector<uint8_t> Wasm(Bytes.begin(), Bytes.end());
  Wasm[23] = static_cast<uint8_t>(Wasm[23] + ImportModule.size());
  Wasm[25] = static_cast<uint8_t>(ImportModule.size());
  Wasm.insert(Wasm.begin() + 26, ImportModule.begin(), ImportModule.end());
  wasm_byte_vec_t binary;
  wasm_byte_vec_new_uninitialized(&binary, Wasm.size());
  std::copy(Wasm.begin(), Wasm.end(), binary.data);
  wasm_module_t *module = wasm_module_new(store, &binary);
  wasm_byte_vec_delete(&binary);
  if (!module) {
    return false;
  }
  wasm_extern_t *externs[] = {wasm_func_as_extern(callback)};
  wasm_extern_vec_t imports = WASM_ARRAY_VEC(externs);
  wasm_trap_t *trap = nullptr;
  wasm_instance_t *inst = wasm_instance_new(store, module, &imports, &trap);
  wasm_module_delete(module);
  const bool Failed = inst == nullptr && trap != nullptr;
  wasm_instance_delete(inst);
  wasm_trap_delete(trap);
  return Failed;
}

// Regression test: the import shims of a failed instantiation stay alive while
// the store keeps the failed module, which imports from them.
TEST(APIWasmCRegressionTest, FailedStartKeepsImports) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);
  wasm_functype_t *ftype =
      wasm_functype_new_1_0(wasm_valtype_new(WASM_FUNCREF));
  wasm_func_t *drop = wasm_func_new(store, ftype, dropCallback);
  wasm_functype_delete(ftype);
  ASSERT_NE(nullptr, drop);

  EXPECT_TRUE(instantiateFailingStart(store, drop, 7));
  EXPECT_TRUE(instantiateFailingStart(store, drop, 9));

  wasm_func_delete(drop);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
}

// Regression test: a function reference that a failed start function gives to
// the host keeps its module, also after a later failure replaces the module
// that the store keeps.
TEST(APIWasmCRegressionTest, FailedStartCallbackKeepsModule) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);

  wasm_ref_t *kept = nullptr;
  wasm_functype_t *ftype =
      wasm_functype_new_1_0(wasm_valtype_new(WASM_FUNCREF));
  wasm_func_t *keep =
      wasm_func_new_with_env(store, ftype, copyCallback, &kept, nullptr);
  wasm_func_t *drop = wasm_func_new(store, ftype, dropCallback);
  wasm_functype_delete(ftype);
  ASSERT_NE(nullptr, keep);
  ASSERT_NE(nullptr, drop);

  ASSERT_TRUE(instantiateFailingStart(store, keep, 42));
  ASSERT_TRUE(instantiateFailingStart(store, drop, 7));
  wasm_instance_t *other = instantiateConst(store, 9);
  ASSERT_NE(nullptr, other);

  ASSERT_NE(nullptr, kept);
  wasm_func_t *func = wasm_ref_as_func(kept);
  ASSERT_NE(nullptr, func);
  wasm_val_t result = i32Val(0);
  wasm_val_vec_t args = {0, nullptr};
  wasm_val_vec_t results = {1, &result};
  EXPECT_EQ(nullptr, wasm_func_call(func, &args, &results));
  EXPECT_EQ(42, result.of.i32);

  wasm_ref_delete(kept);
  wasm_instance_delete(other);
  wasm_func_delete(drop);
  wasm_func_delete(keep);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
}

// Regression test: a C++ callback gives away the last view of a function of a
// failed module as its result. The function works in the caller, although the
// end of the callback deletes the view.
//
// (module
//   (type $r (func (result i32)))
//   (import "" "get" (func $get (result funcref)))
//   (table 1 funcref)
//   (func (export "run") (result i32)
//     (table.set 0 (i32.const 0) (call $get))
//     (call_indirect (type $r) (i32.const 0))))
TEST(APIWasmCRegressionTest, CallbackResultEscapes) {
  const std::array<uint8_t, 65> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x09, 0x02,
      0x60, 0x00, 0x01, 0x7f, 0x60, 0x00, 0x01, 0x70, 0x02, 0x08, 0x01,
      0x00, 0x03, 0x67, 0x65, 0x74, 0x00, 0x01, 0x03, 0x02, 0x01, 0x00,
      0x04, 0x04, 0x01, 0x70, 0x00, 0x01, 0x07, 0x07, 0x01, 0x03, 0x72,
      0x75, 0x6e, 0x00, 0x01, 0x0a, 0x0f, 0x01, 0x0d, 0x00, 0x41, 0x00,
      0x10, 0x00, 0x26, 0x00, 0x41, 0x00, 0x11, 0x00, 0x00, 0x0b};
  using Imports = wasm::vec<wasm::Extern *>;
  using Vals = wasm::vec<wasm::Val>;
  using Types = wasm::ownvec<wasm::ValType>;
  using RefT = wasm::own<wasm::Ref>;
  WasmEdge::Subprocess::runWithPendingModules([&] {
    const auto engine = wasm::Engine::make();
    const auto store = wasm::Store::make(engine.get());
    const auto instantiate = [&store](const auto &bytes, wasm::Func *import) {
      auto binary = wasm::vec<byte_t>::make_uninitialized(bytes.size());
      std::memcpy(binary.get(), bytes.data(), bytes.size());
      const auto module = wasm::Module::make(store.get(), binary);
      auto imports = Imports::make_uninitialized(1);
      imports[0] = import;
      return wasm::Instance::make(store.get(), module.get(), imports);
    };
    const auto funcref = [] {
      return Types::make(wasm::ValType::make(wasm::ValKind::FUNCREF));
    };

    // The start function gives the view to the host and traps.
    RefT last;
    const auto keep = wasm::Func::make(
        store.get(), wasm::FuncType::make(funcref()).get(),
        [](void *env, const Vals &args, Vals &) -> wasm::own<wasm::Trap> {
          *static_cast<RefT *>(env) = args[0].ref()->copy();
          return nullptr;
        },
        &last);
    ASSERT_EQ(nullptr, instantiate(failingStartWasm(42), keep.get()));
    ASSERT_NE(nullptr, last);
    // Only the view holds the first module after a second failure.
    const auto drop = wasm::Func::make(
        store.get(), wasm::FuncType::make(funcref()).get(),
        [](const Vals &, Vals &) -> wasm::own<wasm::Trap> { return nullptr; });
    ASSERT_EQ(nullptr, instantiate(failingStartWasm(7), drop.get()));

    const auto get = wasm::Func::make(
        store.get(), wasm::FuncType::make(Types::make(), funcref()).get(),
        [](void *env, const Vals &, Vals &results) -> wasm::own<wasm::Trap> {
          results[0] = wasm::Val::ref(std::move(*static_cast<RefT *>(env)));
          return nullptr;
        },
        &last);
    const auto guest = instantiate(Wasm, get.get());
    ASSERT_NE(nullptr, guest);
    const auto exports = guest->exports();
    ASSERT_EQ(1U, exports.size());
    auto results = Vals::make_uninitialized(1);
    ASSERT_EQ(nullptr,
              exports[0]->func()->call(Vals::make_uninitialized(), results));
    EXPECT_EQ(nullptr, last);
    EXPECT_EQ(42, results[0].i32());
  });
}

// (module
//   (import "" "cb" (func $cb (param funcref)))
//   (import "" "g" (func $g (result i32)))
//   (func $f (result i32) (call $g))
//   (elem declare func $f)
//   (func $start (call $cb (ref.func $f)) (unreachable))
//   (start $start))
const std::array<uint8_t, 67> FailedStartImportWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0c, 0x03, 0x60,
    0x01, 0x70, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x60, 0x00, 0x00, 0x02, 0x0c,
    0x02, 0x00, 0x02, 0x63, 0x62, 0x00, 0x00, 0x00, 0x01, 0x67, 0x00, 0x01,
    0x03, 0x03, 0x02, 0x01, 0x02, 0x08, 0x01, 0x03, 0x09, 0x05, 0x01, 0x03,
    0x00, 0x01, 0x02, 0x0a, 0x0e, 0x02, 0x04, 0x00, 0x10, 0x01, 0x0b, 0x07,
    0x00, 0xd2, 0x02, 0x10, 0x00, 0x00, 0x0b};

struct ImportEnv {
  bool Finalized = false;
};

wasm_trap_t *importCallback(void *env, const wasm_val_vec_t *,
                            wasm_val_vec_t *results) {
  results->data[0] = i32Val(static_cast<ImportEnv *>(env)->Finalized ? -1 : 42);
  return nullptr;
}

void finalizeImport(void *env) {
  static_cast<ImportEnv *>(env)->Finalized = true;
}

// Regression test: a function reference that a failed start function gives to
// the host keeps the imports that the function calls.
TEST(APIWasmCRegressionTest, FailedStartKeepsCalledImports) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);

  wasm_ref_t *kept = nullptr;
  wasm_functype_t *cbtype =
      wasm_functype_new_1_0(wasm_valtype_new(WASM_FUNCREF));
  wasm_func_t *keep =
      wasm_func_new_with_env(store, cbtype, copyCallback, &kept, nullptr);
  wasm_functype_delete(cbtype);
  ImportEnv env;
  wasm_functype_t *gtype = wasm_functype_new_0_1(wasm_valtype_new_i32());
  wasm_func_t *g = wasm_func_new_with_env(store, gtype, importCallback, &env,
                                          finalizeImport);
  wasm_functype_delete(gtype);
  ASSERT_NE(nullptr, keep);
  ASSERT_NE(nullptr, g);

  wasm_byte_vec_t binary;
  wasm_byte_vec_new_uninitialized(&binary, FailedStartImportWasm.size());
  std::copy(FailedStartImportWasm.begin(), FailedStartImportWasm.end(),
            binary.data);
  wasm_module_t *module = wasm_module_new(store, &binary);
  wasm_byte_vec_delete(&binary);
  ASSERT_NE(nullptr, module);
  wasm_extern_t *externs[] = {wasm_func_as_extern(keep),
                              wasm_func_as_extern(g)};
  wasm_extern_vec_t imports = WASM_ARRAY_VEC(externs);
  wasm_trap_t *trap = nullptr;
  EXPECT_EQ(nullptr, wasm_instance_new(store, module, &imports, &trap));
  EXPECT_NE(nullptr, trap);
  wasm_trap_delete(trap);
  wasm_module_delete(module);
  wasm_func_delete(g);
  wasm_func_delete(keep);
  EXPECT_FALSE(env.Finalized);

  ASSERT_NE(nullptr, kept);
  wasm_func_t *func = wasm_ref_as_func(kept);
  ASSERT_NE(nullptr, func);
  wasm_val_t result = i32Val(0);
  wasm_val_vec_t args = {0, nullptr};
  wasm_val_vec_t results = {1, &result};
  EXPECT_EQ(nullptr, wasm_func_call(func, &args, &results));
  EXPECT_EQ(42, result.of.i32);

  wasm_ref_delete(kept);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
  EXPECT_TRUE(env.Finalized);
}

wasm_trap_t *dropEnvCallback(void *, const wasm_val_vec_t *, wasm_val_vec_t *) {
  return nullptr;
}

// Regression test: an instantiation whose allocation fails before the executor
// runs gives no instance and no trap, and leaves no import module in the store.
TEST(APIWasmCRegressionTest, InstantiationAllocationFailure) {
  // Test wasm_instance_new with failed allocations.
  //
  //   1.  The copy of the import vector fails.
  //   2.  Each copy of an import module name fails.

  // (module
  //   (import "aaa..." "f" (func))    ;; 1000 letters
  //   (import "bbb..." "f" (func)))   ;; 1000 letters
  constexpr size_t NameLength = 1000;
  std::vector<uint8_t> wasm{0x00, 0x61, 0x73, 0x6d, 0x01, 0x00,
                            0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
                            0x00, 0x00, 0x02, 0xdd, 0x0f, 0x02};
  for (const uint8_t letter : {uint8_t{'a'}, uint8_t{'b'}}) {
    wasm.insert(wasm.end(), {0xe8, 0x07});
    wasm.insert(wasm.end(), NameLength, letter);
    wasm.insert(wasm.end(), {0x01, 'f', 0x00, 0x00});
  }

  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);
  wasm_byte_vec_t binary;
  wasm_byte_vec_new_uninitialized(&binary, wasm.size());
  std::copy(wasm.begin(), wasm.end(), binary.data);
  wasm_module_t *module = wasm_module_new(store, &binary);
  wasm_byte_vec_delete(&binary);
  ASSERT_NE(nullptr, module);
  wasm_functype_t *ftype = wasm_functype_new_0_0();
  wasm_func_t *func = wasm_func_new(store, ftype, helloCallback);
  wasm_functype_delete(ftype);
  wasm_extern_t *externs[] = {wasm_func_as_extern(func),
                              wasm_func_as_extern(func)};
  wasm_extern_vec_t imports = {2, externs};

  // Fail an allocation of the given size. Gives whether one failed.
  const auto failNew = [&](size_t size, uint32_t before) {
    wasm_trap_t *trap = reinterpret_cast<wasm_trap_t *>(&imports);
    CountedNewSize = size;
    NewsBeforeFailure = before;
    wasm_instance_t *instance =
        wasm_instance_new(store, module, &imports, &trap);
    const bool failed = CountedNewSize == 0;
    CountedNewSize = 0;
    EXPECT_EQ(nullptr, trap);
    EXPECT_EQ(failed, instance == nullptr);
    if (instance) {
      wasm_instance_delete(instance);
    }
    return failed;
  };
  // Instantiate without a failure in the same store.
  const auto retry = [&]() {
    wasm_trap_t *trap = nullptr;
    wasm_instance_t *instance =
        wasm_instance_new(store, module, &imports, &trap);
    EXPECT_EQ(nullptr, trap);
    ASSERT_NE(nullptr, instance);
    wasm_instance_delete(instance);
  };

  const std::string name(NameLength, 'a');
  const size_t nameSize = LastNewSize;
  ASSERT_GT(nameSize, NameLength);
  const bool reachesLibrary = failNew(nameSize, 0);
  if (reachesLibrary) {
    // The copy of the import vector fails.
    EXPECT_TRUE(failNew(sizeof(externs), 0));
    retry();

    // Each copy of an import module name fails.
    uint32_t before = 0;
    while (before < 100 && failNew(nameSize, before)) {
      SCOPED_TRACE(before);
      retry();
      ++before;
    }
    EXPECT_GT(before, 4U);
    EXPECT_LT(before, 100U);
  }

  wasm_func_delete(func);
  wasm_module_delete(module);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
  if (!reachesLibrary) {
    GTEST_SKIP() << "the replaced operator new does not reach the library";
  }
}

// Regression test: when a later failure replaces the failed module that the
// store keeps, and no function view holds the old module, the imports of the
// old module are released before the store is deleted.
TEST(APIWasmCRegressionTest, FailedInstantiationReleasesImports) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);

  wasm_functype_t *ftype =
      wasm_functype_new_1_0(wasm_valtype_new(WASM_FUNCREF));
  ImportEnv first;
  ImportEnv second;
  wasm_func_t *f1 = wasm_func_new_with_env(store, ftype, dropEnvCallback,
                                           &first, finalizeImport);
  wasm_func_t *f2 = wasm_func_new_with_env(store, ftype, dropEnvCallback,
                                           &second, finalizeImport);
  wasm_functype_delete(ftype);
  ASSERT_NE(nullptr, f1);
  ASSERT_NE(nullptr, f2);

  ASSERT_TRUE(instantiateFailingStart(store, f1, 1));
  wasm_func_delete(f1);
  EXPECT_FALSE(first.Finalized);
  ASSERT_TRUE(instantiateFailingStart(store, f2, 2));
  wasm_func_delete(f2);
  EXPECT_TRUE(first.Finalized);
  EXPECT_FALSE(second.Finalized);

  wasm_store_delete(store);
  wasm_engine_delete(engine);
  EXPECT_TRUE(second.Finalized);
}

// (module
//   (import "" "cb" (func $cb (param funcref)))
//   (func $f (result funcref) (ref.func $f))
//   (elem declare func $f)
//   (func $start (call $cb (ref.func $f)) (unreachable))
//   (start $start))
const std::array<uint8_t, 62> FailedStartSelfRefWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0c, 0x03,
    0x60, 0x01, 0x70, 0x00, 0x60, 0x00, 0x01, 0x70, 0x60, 0x00, 0x00,
    0x02, 0x07, 0x01, 0x00, 0x02, 0x63, 0x62, 0x00, 0x00, 0x03, 0x03,
    0x02, 0x01, 0x02, 0x08, 0x01, 0x02, 0x09, 0x05, 0x01, 0x03, 0x00,
    0x01, 0x01, 0x0a, 0x0e, 0x02, 0x04, 0x00, 0xd2, 0x01, 0x0b, 0x07,
    0x00, 0xd2, 0x01, 0x10, 0x00, 0x00, 0x0b};

// Regression test: a function reference that the host gets from a call into a
// failed module, after the start function returned, keeps that module when
// the reference from the start function is deleted and a later failure
// replaces the module that the store keeps.
TEST(APIWasmCRegressionTest, FailedModuleViewFromCallKeepsModule) {
  WasmEdge::Subprocess::runWithPendingModules([] {
    wasm_engine_t *engine = wasm_engine_new();
    wasm_store_t *store = wasm_store_new(engine);

    wasm_functype_t *ftype =
        wasm_functype_new_1_0(wasm_valtype_new(WASM_FUNCREF));
    wasm_ref_t *kept = nullptr;
    wasm_func_t *copy =
        wasm_func_new_with_env(store, ftype, copyCallback, &kept, nullptr);
    wasm_func_t *drop = wasm_func_new(store, ftype, dropCallback);
    wasm_functype_delete(ftype);
    ASSERT_NE(nullptr, copy);
    ASSERT_NE(nullptr, drop);

    wasm_byte_vec_t binary;
    wasm_byte_vec_new_uninitialized(&binary, FailedStartSelfRefWasm.size());
    std::copy(FailedStartSelfRefWasm.begin(), FailedStartSelfRefWasm.end(),
              binary.data);
    wasm_module_t *module = wasm_module_new(store, &binary);
    wasm_byte_vec_delete(&binary);
    ASSERT_NE(nullptr, module);
    wasm_extern_t *externs[] = {wasm_func_as_extern(copy)};
    wasm_extern_vec_t imports = WASM_ARRAY_VEC(externs);
    wasm_trap_t *trap = nullptr;
    EXPECT_EQ(nullptr, wasm_instance_new(store, module, &imports, &trap));
    EXPECT_NE(nullptr, trap);
    wasm_trap_delete(trap);
    wasm_module_delete(module);
    ASSERT_NE(nullptr, kept);

    wasm_val_t result;
    result.kind = WASM_FUNCREF;
    result.of.ref = nullptr;
    wasm_val_vec_t args = {0, nullptr};
    wasm_val_vec_t results = {1, &result};
    EXPECT_EQ(nullptr, wasm_func_call(wasm_ref_as_func(kept), &args, &results));
    wasm_ref_t *got = result.of.ref;
    ASSERT_NE(nullptr, got);
    wasm_ref_delete(kept);
    ASSERT_TRUE(instantiateFailingStart(store, drop, 7));

    result.of.ref = nullptr;
    EXPECT_EQ(nullptr, wasm_func_call(wasm_ref_as_func(got), &args, &results));
    EXPECT_NE(nullptr, result.of.ref);

    wasm_ref_delete(result.of.ref);
    wasm_ref_delete(got);
    wasm_func_delete(drop);
    wasm_func_delete(copy);
    wasm_store_delete(store);
    wasm_engine_delete(engine);
  });
}

struct ReenterEnv {
  wasm_store_t *Store;
  wasm_func_t *Keep;
  bool Failed = false;
};

void finalizeReenter(void *env) {
  auto *Env = static_cast<ReenterEnv *>(env);
  Env->Failed = instantiateFailingStart(Env->Store, Env->Keep, 42, "nested");
}

// Regression test: when the release of a replaced failed module runs an import
// finalizer that fails another instantiation in the same store, the store
// keeps the module of that nested failure, and a function reference that its
// start function gives to the host stays usable.
TEST(APIWasmCRegressionTest, FailedInstantiationReentersFinalizer) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);

  wasm_ref_t *kept = nullptr;
  wasm_functype_t *ftype =
      wasm_functype_new_1_0(wasm_valtype_new(WASM_FUNCREF));
  wasm_func_t *keep =
      wasm_func_new_with_env(store, ftype, copyCallback, &kept, nullptr);
  ReenterEnv env{store, keep};
  wasm_func_t *reenter = wasm_func_new_with_env(store, ftype, dropEnvCallback,
                                                &env, finalizeReenter);
  wasm_func_t *drop = wasm_func_new(store, ftype, dropCallback);
  wasm_functype_delete(ftype);
  ASSERT_NE(nullptr, keep);
  ASSERT_NE(nullptr, reenter);
  ASSERT_NE(nullptr, drop);

  ASSERT_TRUE(instantiateFailingStart(store, reenter, 1));
  wasm_func_delete(reenter);
  ASSERT_TRUE(instantiateFailingStart(store, drop, 7));
  EXPECT_TRUE(env.Failed);

  ASSERT_NE(nullptr, kept);
  wasm_func_t *func = wasm_ref_as_func(kept);
  ASSERT_NE(nullptr, func);
  wasm_val_t result = i32Val(0);
  wasm_val_vec_t args = {0, nullptr};
  wasm_val_vec_t results = {1, &result};
  EXPECT_EQ(nullptr, wasm_func_call(func, &args, &results));
  EXPECT_EQ(42, result.of.i32);

  wasm_ref_delete(kept);
  wasm_func_delete(drop);
  wasm_func_delete(keep);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
}

void countFinalizer(void *info) { *static_cast<int *>(info) += 1; }

// (module (func (export "f") (param externref)))
const std::array<uint8_t, 32> DropExternWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01,
    0x60, 0x01, 0x6f, 0x00, 0x03, 0x02, 0x01, 0x00, 0x07, 0x05, 0x01,
    0x01, 0x66, 0x00, 0x00, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b};

// Regression test: a reference that the caller passes to a function and then
// deletes is finalized at once, not when the store is deleted.
TEST(APIWasmCRegressionTest, PassedRefIsFinalized) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);
  wasm_byte_vec_t binary;
  wasm_byte_vec_new_uninitialized(&binary, DropExternWasm.size());
  std::copy(DropExternWasm.begin(), DropExternWasm.end(), binary.data);
  wasm_module_t *module = wasm_module_new(store, &binary);
  wasm_byte_vec_delete(&binary);
  ASSERT_NE(nullptr, module);
  wasm_extern_vec_t imports = {0, nullptr};
  wasm_instance_t *instance =
      wasm_instance_new(store, module, &imports, nullptr);
  wasm_module_delete(module);
  ASSERT_NE(nullptr, instance);
  wasm_extern_vec_t exports;
  wasm_instance_exports(instance, &exports);
  ASSERT_EQ(1U, exports.size);

  int finalized = 0;
  for (int i = 0; i < 100; ++i) {
    wasm_foreign_t *foreign = wasm_foreign_new(store);
    ASSERT_NE(nullptr, foreign);
    wasm_foreign_set_host_info_with_finalizer(foreign, &finalized,
                                              countFinalizer);
    wasm_val_t arg;
    arg.kind = WASM_EXTERNREF;
    arg.of.ref = wasm_foreign_as_ref(foreign);
    wasm_val_vec_t args = {1, &arg};
    wasm_val_vec_t results = {0, nullptr};
    EXPECT_EQ(nullptr, wasm_func_call(wasm_extern_as_func(exports.data[0]),
                                      &args, &results));
    wasm_foreign_delete(foreign);
    EXPECT_EQ(i + 1, finalized);
  }

  wasm_extern_vec_delete(&exports);
  wasm_instance_delete(instance);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
  EXPECT_EQ(100, finalized);
}

struct TableFinalizerEnv {
  wasm_table_t *table;
  wasm_ref_t *seen;
};

void readTableFinalizer(void *data) {
  auto *env = static_cast<TableFinalizerEnv *>(data);
  env->seen = wasm_table_get(env->table, 0);
}

// Regression test: an externref in a table reads as null after its object is
// deleted, also in the finalizer and after a new object takes the address.
TEST(APIWasmCRegressionTest, ReleasedForeignLeavesTable) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);
  wasm_limits_t limits = {1, 1};
  wasm_tabletype_t *ttype =
      wasm_tabletype_new(wasm_valtype_new(WASM_EXTERNREF), &limits);
  wasm_table_t *table = wasm_table_new(store, ttype, nullptr);
  wasm_tabletype_delete(ttype);
  ASSERT_NE(nullptr, table);

  wasm_foreign_t *first = wasm_foreign_new(store);
  ASSERT_NE(nullptr, first);
  TableFinalizerEnv env = {table, wasm_foreign_as_ref(first)};
  wasm_foreign_set_host_info_with_finalizer(first, &env, readTableFinalizer);
  ASSERT_TRUE(wasm_table_set(table, 0, wasm_foreign_as_ref(first)));
  wasm_ref_t *got = wasm_table_get(table, 0);
  ASSERT_NE(nullptr, got);
  EXPECT_TRUE(wasm_ref_same(got, wasm_foreign_as_ref(first)));
  wasm_ref_delete(got);

  wasm_foreign_delete(first);
  EXPECT_EQ(nullptr, env.seen);
  EXPECT_EQ(nullptr, wasm_table_get(table, 0));

  wasm_foreign_t *second = wasm_foreign_new(store);
  ASSERT_NE(nullptr, second);
  wasm_tabletype_t *otype = wasm_table_type(table);
  wasm_table_t *other =
      wasm_table_new(store, otype, wasm_foreign_as_ref(second));
  wasm_tabletype_delete(otype);
  ASSERT_NE(nullptr, other);
  EXPECT_EQ(nullptr, wasm_table_get(table, 0));

  wasm_table_delete(other);
  wasm_foreign_delete(second);
  wasm_table_delete(table);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
}

// Regression test: a global keeps the reference that the caller set, and two
// globals that hold each other are deleted with the store.
TEST(APIWasmCRegressionTest, GlobalKeepsReleasedRef) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);
  wasm_globaltype_t *gtype =
      wasm_globaltype_new(wasm_valtype_new(WASM_EXTERNREF), WASM_VAR);
  wasm_val_t null;
  null.kind = WASM_EXTERNREF;
  null.of.ref = nullptr;
  wasm_global_t *first = wasm_global_new(store, gtype, &null);
  wasm_global_t *second = wasm_global_new(store, gtype, &null);
  wasm_globaltype_delete(gtype);
  ASSERT_NE(nullptr, first);
  ASSERT_NE(nullptr, second);

  int finalized = 0;
  wasm_foreign_t *foreign = wasm_foreign_new(store);
  ASSERT_NE(nullptr, foreign);
  wasm_foreign_set_host_info_with_finalizer(foreign, &finalized,
                                            countFinalizer);
  wasm_val_t val;
  val.kind = WASM_EXTERNREF;
  val.of.ref = wasm_foreign_as_ref(foreign);
  wasm_global_set(first, &val);
  wasm_foreign_delete(foreign);
  EXPECT_EQ(0, finalized);
  wasm_val_t got;
  wasm_global_get(first, &got);
  ASSERT_NE(nullptr, got.of.ref);
  EXPECT_EQ(&finalized, wasm_ref_get_host_info(got.of.ref));
  wasm_val_delete(&got);

  val.of.ref = wasm_global_as_ref(second);
  wasm_global_set(first, &val);
  EXPECT_EQ(1, finalized);
  val.of.ref = wasm_global_as_ref(first);
  wasm_global_set(second, &val);
  wasm_global_delete(first);
  wasm_global_delete(second);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
}

// (module
//   (table (export "nf") 1 nullfuncref)
//   (table (export "ne") 1 nullexternref))
const std::array<uint8_t, 30> BottomTablesWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x04, 0x07,
    0x02, 0x73, 0x00, 0x01, 0x72, 0x00, 0x01, 0x07, 0x0b, 0x02,
    0x02, 0x6e, 0x66, 0x01, 0x00, 0x02, 0x6e, 0x65, 0x01, 0x01};

// Regression test: a table of a bottom reference type accepts only null.
TEST(APIWasmCRegressionTest, BottomTableTakesOnlyNull) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);

  wasm_byte_vec_t binary;
  wasm_byte_vec_new_uninitialized(&binary, BottomTablesWasm.size());
  std::copy(BottomTablesWasm.begin(), BottomTablesWasm.end(), binary.data);
  wasm_module_t *module = wasm_module_new(store, &binary);
  wasm_byte_vec_delete(&binary);
  ASSERT_NE(nullptr, module);
  wasm_extern_vec_t imports = {0, nullptr};
  wasm_instance_t *instance =
      wasm_instance_new(store, module, &imports, nullptr);
  wasm_module_delete(module);
  ASSERT_NE(nullptr, instance);

  wasm_functype_t *ftype = wasm_functype_new_0_0();
  wasm_func_t *func = wasm_func_new(store, ftype, dropCallback);
  wasm_functype_delete(ftype);
  ASSERT_NE(nullptr, func);

  wasm_extern_vec_t exports;
  wasm_instance_exports(instance, &exports);
  ASSERT_EQ(2U, exports.size);
  for (size_t i = 0; i < exports.size; ++i) {
    wasm_table_t *table = wasm_extern_as_table(exports.data[i]);
    ASSERT_NE(nullptr, table) << i;
    EXPECT_FALSE(wasm_table_set(table, 0, wasm_func_as_ref(func))) << i;
    EXPECT_EQ(nullptr, wasm_table_get(table, 0)) << i;
    EXPECT_TRUE(wasm_table_set(table, 0, nullptr)) << i;
    EXPECT_FALSE(wasm_table_grow(table, 1, wasm_func_as_ref(func))) << i;
    EXPECT_FALSE(wasm_table_grow(table, 0, wasm_func_as_ref(func))) << i;
    EXPECT_TRUE(wasm_table_grow(table, 0, nullptr)) << i;
    EXPECT_EQ(1U, wasm_table_size(table)) << i;
  }

  wasm_extern_vec_delete(&exports);
  wasm_func_delete(func);
  wasm_instance_delete(instance);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
}

} // namespace
