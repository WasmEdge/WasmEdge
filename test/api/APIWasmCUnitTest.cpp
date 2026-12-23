// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "runtime/refheap.h"
#include "wasm.h"
#include "wasmedge/wasmedge.h"

#include "gtest/gtest.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <string>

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

// Helper macro for the WASM_DECLARE_OWN_IMPL test.
#define WASM_DECLARE_OWN_TEST(name, obj)                                       \
  wasm_##name##_delete(nullptr);                                               \
  wasm_##name##_delete(obj);

// Helper macro for the WASM_DECLARE_VEC_IMPL test.
#define WASM_DECLARE_VEC_TEST(name, n, vals, out, copy)                        \
  wasm_##name##_vec_new_empty(nullptr);                                        \
  wasm_##name##_vec_new_empty(&out);                                           \
  EXPECT_EQ(0U, out.size);                                                     \
  wasm_##name##_vec_delete(&out);                                              \
  wasm_##name##_vec_new_uninitialized(nullptr, n);                             \
  wasm_##name##_vec_new_uninitialized(&out, 0);                                \
  EXPECT_EQ(0U, out.size);                                                     \
  wasm_##name##_vec_delete(&out);                                              \
  wasm_##name##_vec_new_uninitialized(&out, n);                                \
  EXPECT_EQ((size_t)(n), out.size);                                            \
  EXPECT_NE(nullptr, out.data);                                                \
  wasm_##name##_vec_delete(&out);                                              \
  wasm_##name##_vec_new(nullptr, n, vals);                                     \
  wasm_##name##_vec_new(&out, 0, nullptr);                                     \
  EXPECT_EQ(0U, out.size);                                                     \
  wasm_##name##_vec_delete(&out);                                              \
  wasm_##name##_vec_new(&out, n, nullptr);                                     \
  EXPECT_EQ(0U, out.size);                                                     \
  EXPECT_EQ(nullptr, out.data);                                                \
  wasm_##name##_vec_new(&out, n, vals);                                        \
  EXPECT_EQ((size_t)(n), out.size);                                            \
  EXPECT_NE(nullptr, out.data);                                                \
  wasm_##name##_vec_new_empty(&copy);                                          \
  wasm_##name##_vec_copy(nullptr, nullptr);                                    \
  wasm_##name##_vec_copy(nullptr, &out);                                       \
  wasm_##name##_vec_copy(&copy, nullptr);                                      \
  {                                                                            \
    wasm_##name##_vec_t nodata_##name = {(size_t)(n), nullptr};                \
    wasm_##name##_vec_copy(&copy, &nodata_##name);                             \
    EXPECT_EQ(0U, copy.size);                                                  \
    EXPECT_EQ(nullptr, copy.data);                                             \
  }                                                                            \
  wasm_##name##_vec_copy(&copy, &out);                                         \
  EXPECT_EQ(out.size, copy.size);

// Helper macro for the deletion function of WASM_DECLARE_VEC_IMPL test.
#define WASM_DECLARE_VEC_DEL_TEST(name, out, copy)                             \
  wasm_##name##_vec_delete(&out);                                              \
  wasm_##name##_vec_delete(&copy);                                             \
  wasm_##name##_vec_delete(&out);

// Helper macro for the WASM_DECLARE_TYPE_IMPL test.
#define WASM_DECLARE_TYPE_TEST(name, n, vals, out, copy)                       \
  wasm_##name##_t *dup_##name = wasm_##name##_copy(vals[0]);                   \
  EXPECT_NE(nullptr, dup_##name);                                              \
  WASM_DECLARE_OWN_TEST(name, dup_##name)                                      \
  dup_##name = wasm_##name##_copy(nullptr);                                    \
  EXPECT_EQ(nullptr, dup_##name);                                              \
  WASM_DECLARE_VEC_TEST(name, n, vals, out, copy)

// Recording finalizer for WASM_DECLARE_REF_BASE_TEST.
extern int FinalizerCalled;
extern void recordingFinalizer(void *env);

// Helper macro for the WASM_DECLARE_REF_BASE_IMPL test.
#define WASM_DECLARE_REF_BASE_TEST(name, obj, fin_obj)                         \
  /* copy + same */                                                            \
  {                                                                            \
    wasm_##name##_t *cp_##name = wasm_##name##_copy(obj);                      \
    ASSERT_NE(nullptr, cp_##name);                                             \
    EXPECT_TRUE(wasm_##name##_same(obj, cp_##name));                           \
    wasm_##name##_delete(cp_##name);                                           \
    EXPECT_EQ(nullptr, wasm_##name##_copy(nullptr));                           \
    EXPECT_TRUE(wasm_##name##_same(nullptr, nullptr));                         \
    EXPECT_FALSE(wasm_##name##_same(obj, nullptr));                            \
    EXPECT_FALSE(wasm_##name##_same(nullptr, obj));                            \
  }                                                                            \
  /* host_info round-trip */                                                   \
  {                                                                            \
    int marker_##name = 0;                                                     \
    EXPECT_EQ(nullptr, wasm_##name##_get_host_info(obj));                      \
    wasm_##name##_set_host_info(obj, &marker_##name);                          \
    EXPECT_EQ(&marker_##name, wasm_##name##_get_host_info(obj));               \
    wasm_##name##_set_host_info(obj, nullptr);                                 \
    EXPECT_EQ(nullptr, wasm_##name##_get_host_info(nullptr));                  \
    wasm_##name##_set_host_info(nullptr, &marker_##name);                      \
    wasm_##name##_set_host_info_with_finalizer(nullptr, &marker_##name,        \
                                               recordingFinalizer);            \
  }                                                                            \
  /* host_info_with_finalizer: fires on the last delete */                     \
  {                                                                            \
    FinalizerCalled = 0;                                                       \
    int env_##name = 0;                                                        \
    wasm_##name##_set_host_info_with_finalizer(fin_obj, &env_##name,           \
                                               recordingFinalizer);            \
    EXPECT_EQ(&env_##name, wasm_##name##_get_host_info(fin_obj));              \
    wasm_##name##_delete(fin_obj);                                             \
    EXPECT_EQ(1, FinalizerCalled);                                             \
    EXPECT_EQ(1, env_##name);                                                  \
  }

// Helper macro for the WASM_DECLARE_REF_IMPL test.
#define WASM_DECLARE_REF_TEST(name, obj, fin_obj)                              \
  WASM_DECLARE_REF_BASE_TEST(name, obj, fin_obj) {                             \
    wasm_ref_t *r_##name = wasm_##name##_as_ref(obj);                          \
    ASSERT_NE(nullptr, r_##name);                                              \
    EXPECT_EQ(obj, wasm_ref_as_##name(r_##name));                              \
    const wasm_ref_t *rc_##name = wasm_##name##_as_ref_const(obj);             \
    EXPECT_EQ(obj, wasm_ref_as_##name##_const(rc_##name));                     \
    EXPECT_EQ(nullptr, wasm_##name##_as_ref(nullptr));                         \
    EXPECT_EQ(nullptr, wasm_ref_as_##name(nullptr));                           \
    EXPECT_EQ(nullptr, wasm_##name##_as_ref_const(nullptr));                   \
    EXPECT_EQ(nullptr, wasm_ref_as_##name##_const(nullptr));                   \
  }

// Helper macro for the WASM_DECLARE_SHARABLE_REF_IMPL test.
#define WASM_DECLARE_SHARABLE_REF_TEST(name, obj, fin_obj, store)              \
  WASM_DECLARE_REF_TEST(name, obj, fin_obj) {                                  \
    wasm_shared_##name##_t *sh_##name = wasm_##name##_share(obj);              \
    ASSERT_NE(nullptr, sh_##name);                                             \
    wasm_##name##_t *obtained_##name = wasm_##name##_obtain(store, sh_##name); \
    ASSERT_NE(nullptr, obtained_##name);                                       \
    wasm_##name##_delete(obtained_##name);                                     \
    EXPECT_EQ(nullptr, wasm_##name##_share(nullptr));                          \
    EXPECT_EQ(nullptr, wasm_##name##_obtain(nullptr, sh_##name));              \
    EXPECT_EQ(nullptr, wasm_##name##_obtain(store, nullptr));                  \
    WASM_DECLARE_OWN_TEST(shared_##name, sh_##name)                            \
  }

TEST(APIWasmCUnitTest, Byte) {
  wasm_byte_t bytes[10] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
  wasm_byte_vec_t out, copy;
  WASM_DECLARE_VEC_TEST(byte, 10, bytes, out, copy)
  WASM_DECLARE_VEC_DEL_TEST(byte, out, copy)
  EXPECT_TRUE(true);
}

TEST(APIWasmCUnitTest, Store) {
  wasm_config_t *conf = wasm_config_new();
  WASM_DECLARE_OWN_TEST(config, conf)
  conf = wasm_config_new();
  wasm_engine_t *engine = wasm_engine_new();
  WASM_DECLARE_OWN_TEST(engine, engine)
  engine = wasm_engine_new_with_config(conf);
  wasm_store_t *store = wasm_store_new(nullptr);
  WASM_DECLARE_OWN_TEST(store, store)
  store = wasm_store_new(engine);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
  EXPECT_TRUE(true);
}

TEST(APIWasmCUnitTest, ValType) {
  wasm_valtype_t *valtypes[6] = {
      wasm_valtype_new(WASM_I32),       wasm_valtype_new(WASM_I64),
      wasm_valtype_new(WASM_F32),       wasm_valtype_new(WASM_F64),
      wasm_valtype_new(WASM_EXTERNREF), wasm_valtype_new(WASM_FUNCREF)};
  EXPECT_EQ(WASM_EXTERNREF, wasm_valtype_kind(valtypes[4]));
  EXPECT_EQ(WASM_I32, wasm_valtype_kind(nullptr));
  wasm_valtype_vec_t out, copy;
  WASM_DECLARE_TYPE_TEST(valtype, 6, valtypes, out, copy)
  EXPECT_EQ(WASM_I32, wasm_valtype_kind(copy.data[0]));
  EXPECT_EQ(WASM_I64, wasm_valtype_kind(copy.data[1]));
  EXPECT_EQ(WASM_F32, wasm_valtype_kind(copy.data[2]));
  EXPECT_EQ(WASM_F64, wasm_valtype_kind(copy.data[3]));
  EXPECT_EQ(WASM_EXTERNREF, wasm_valtype_kind(copy.data[4]));
  EXPECT_EQ(WASM_FUNCREF, wasm_valtype_kind(copy.data[5]));
  EXPECT_EQ(WASM_I32, wasm_valtype_kind(out.data[0]));
  EXPECT_EQ(WASM_I64, wasm_valtype_kind(out.data[1]));
  EXPECT_EQ(WASM_F32, wasm_valtype_kind(out.data[2]));
  EXPECT_EQ(WASM_F64, wasm_valtype_kind(out.data[3]));
  EXPECT_EQ(WASM_EXTERNREF, wasm_valtype_kind(out.data[4]));
  EXPECT_EQ(WASM_FUNCREF, wasm_valtype_kind(out.data[5]));
  WASM_DECLARE_VEC_DEL_TEST(valtype, out, copy)
  EXPECT_TRUE(true);
}

TEST(APIWasmCUnitTest, FuncType) {
  wasm_valtype_vec_t vt[8];
  wasm_valtype_t *valtypes[4] = {
      wasm_valtype_new(WASM_I32), wasm_valtype_new(WASM_I64),
      wasm_valtype_new(WASM_F32), wasm_valtype_new(WASM_F64)};
  wasm_valtype_vec_new(&vt[0], 4, valtypes);
  for (uint32_t i = 1; i < 8; i++) {
    wasm_valtype_vec_copy(&vt[i], &vt[0]);
  }
  wasm_valtype_vec_t nodata = {4, nullptr};
  EXPECT_EQ(nullptr, wasm_functype_new(nullptr, &vt[1]));
  EXPECT_EQ(nullptr, wasm_functype_new(&vt[0], nullptr));
  EXPECT_EQ(nullptr, wasm_functype_new(&nodata, &vt[1]));
  EXPECT_EQ(nullptr, wasm_functype_new(&vt[0], &nodata));
  wasm_functype_t *functypes[4] = {
      wasm_functype_new(&vt[0], &vt[1]), wasm_functype_new(&vt[2], &vt[3]),
      wasm_functype_new(&vt[4], &vt[5]), wasm_functype_new(&vt[6], &vt[7])};
  EXPECT_NE(nullptr, wasm_functype_params(functypes[0]));
  EXPECT_EQ(nullptr, wasm_functype_params(nullptr));
  EXPECT_NE(nullptr, wasm_functype_results(functypes[0]));
  EXPECT_EQ(nullptr, wasm_functype_results(nullptr));
  wasm_functype_vec_t out, copy;
  WASM_DECLARE_TYPE_TEST(functype, 4, functypes, out, copy)
  EXPECT_EQ(WASM_F32,
            wasm_valtype_kind(wasm_functype_params(copy.data[0])->data[2]));
  EXPECT_EQ(WASM_F32,
            wasm_valtype_kind(wasm_functype_params(copy.data[1])->data[2]));
  EXPECT_EQ(WASM_F32,
            wasm_valtype_kind(wasm_functype_params(copy.data[2])->data[2]));
  EXPECT_EQ(WASM_F32,
            wasm_valtype_kind(wasm_functype_params(copy.data[3])->data[2]));
  EXPECT_EQ(WASM_I64,
            wasm_valtype_kind(wasm_functype_results(copy.data[0])->data[1]));
  EXPECT_EQ(WASM_I64,
            wasm_valtype_kind(wasm_functype_results(copy.data[1])->data[1]));
  EXPECT_EQ(WASM_I64,
            wasm_valtype_kind(wasm_functype_results(copy.data[2])->data[1]));
  EXPECT_EQ(WASM_I64,
            wasm_valtype_kind(wasm_functype_results(copy.data[3])->data[1]));
  WASM_DECLARE_VEC_DEL_TEST(functype, out, copy)
  EXPECT_TRUE(true);
}

TEST(APIWasmCUnitTest, GlobalType) {
  wasm_valtype_t *valtypes[6] = {
      wasm_valtype_new(WASM_I32),       wasm_valtype_new(WASM_I64),
      wasm_valtype_new(WASM_F32),       wasm_valtype_new(WASM_F64),
      wasm_valtype_new(WASM_EXTERNREF), wasm_valtype_new(WASM_FUNCREF)};
  wasm_globaltype_t *globaltypes[6] = {
      wasm_globaltype_new(valtypes[0], WASM_CONST),
      wasm_globaltype_new(valtypes[1], WASM_VAR),
      wasm_globaltype_new(valtypes[2], WASM_CONST),
      wasm_globaltype_new(valtypes[3], WASM_VAR),
      wasm_globaltype_new(valtypes[4], WASM_CONST),
      wasm_globaltype_new(valtypes[5], WASM_VAR)};
  EXPECT_NE(nullptr, wasm_globaltype_content(globaltypes[0]));
  EXPECT_EQ(nullptr, wasm_globaltype_content(nullptr));
  EXPECT_EQ(WASM_VAR, wasm_globaltype_mutability(globaltypes[1]));
  EXPECT_EQ(WASM_CONST, wasm_globaltype_mutability(nullptr));
  wasm_globaltype_vec_t out, copy;
  WASM_DECLARE_TYPE_TEST(globaltype, 6, globaltypes, out, copy)
  EXPECT_EQ(WASM_I32, wasm_valtype_kind(wasm_globaltype_content(copy.data[0])));
  EXPECT_EQ(WASM_I64, wasm_valtype_kind(wasm_globaltype_content(copy.data[1])));
  EXPECT_EQ(WASM_F32, wasm_valtype_kind(wasm_globaltype_content(copy.data[2])));
  EXPECT_EQ(WASM_F64, wasm_valtype_kind(wasm_globaltype_content(copy.data[3])));
  EXPECT_EQ(WASM_EXTERNREF,
            wasm_valtype_kind(wasm_globaltype_content(copy.data[4])));
  EXPECT_EQ(WASM_FUNCREF,
            wasm_valtype_kind(wasm_globaltype_content(copy.data[5])));
  EXPECT_EQ(WASM_CONST, wasm_globaltype_mutability(copy.data[0]));
  EXPECT_EQ(WASM_VAR, wasm_globaltype_mutability(copy.data[1]));
  EXPECT_EQ(WASM_CONST, wasm_globaltype_mutability(copy.data[2]));
  EXPECT_EQ(WASM_VAR, wasm_globaltype_mutability(copy.data[3]));
  EXPECT_EQ(WASM_CONST, wasm_globaltype_mutability(copy.data[4]));
  EXPECT_EQ(WASM_VAR, wasm_globaltype_mutability(copy.data[5]));
  WASM_DECLARE_VEC_DEL_TEST(globaltype, out, copy)
  EXPECT_TRUE(true);
}

TEST(APIWasmCUnitTest, TableType) {
  wasm_valtype_t *valtypes[3] = {wasm_valtype_new(WASM_EXTERNREF),
                                 wasm_valtype_new(WASM_FUNCREF),
                                 wasm_valtype_new(WASM_FUNCREF)};
  wasm_limits_t limits = {10, 20};
  wasm_tabletype_t *tabletypes[3] = {
      wasm_tabletype_new(valtypes[0], &limits),
      wasm_tabletype_new(valtypes[1], &limits),
      wasm_tabletype_new(valtypes[2], &limits),
  };
  EXPECT_NE(nullptr, wasm_tabletype_element(tabletypes[0]));
  EXPECT_EQ(nullptr, wasm_tabletype_element(nullptr));
  EXPECT_NE(nullptr, wasm_tabletype_limits(tabletypes[0]));
  EXPECT_EQ(nullptr, wasm_tabletype_limits(nullptr));
  wasm_tabletype_vec_t out, copy;
  WASM_DECLARE_TYPE_TEST(tabletype, 3, tabletypes, out, copy)
  EXPECT_EQ(WASM_EXTERNREF,
            wasm_valtype_kind(wasm_tabletype_element(copy.data[0])));
  EXPECT_EQ(WASM_FUNCREF,
            wasm_valtype_kind(wasm_tabletype_element(copy.data[1])));
  EXPECT_EQ(WASM_FUNCREF,
            wasm_valtype_kind(wasm_tabletype_element(copy.data[2])));
  EXPECT_EQ(10U, wasm_tabletype_limits(copy.data[0])->min);
  EXPECT_EQ(10U, wasm_tabletype_limits(copy.data[1])->min);
  EXPECT_EQ(10U, wasm_tabletype_limits(copy.data[2])->min);
  EXPECT_EQ(20U, wasm_tabletype_limits(copy.data[0])->max);
  EXPECT_EQ(20U, wasm_tabletype_limits(copy.data[1])->max);
  EXPECT_EQ(20U, wasm_tabletype_limits(copy.data[2])->max);
  WASM_DECLARE_VEC_DEL_TEST(tabletype, out, copy)
  EXPECT_TRUE(true);
}

TEST(APIWasmCUnitTest, MemoryType) {
  wasm_limits_t limits = {10, 20};
  wasm_memorytype_t *memorytypes[3] = {wasm_memorytype_new(&limits),
                                       wasm_memorytype_new(&limits),
                                       wasm_memorytype_new(&limits)};
  EXPECT_NE(nullptr, wasm_memorytype_limits(memorytypes[0]));
  EXPECT_EQ(nullptr, wasm_memorytype_limits(nullptr));
  wasm_memorytype_vec_t out, copy;
  WASM_DECLARE_TYPE_TEST(memorytype, 3, memorytypes, out, copy)
  EXPECT_EQ(10U, wasm_memorytype_limits(copy.data[0])->min);
  EXPECT_EQ(10U, wasm_memorytype_limits(copy.data[1])->min);
  EXPECT_EQ(10U, wasm_memorytype_limits(copy.data[2])->min);
  EXPECT_EQ(20U, wasm_memorytype_limits(copy.data[0])->max);
  EXPECT_EQ(20U, wasm_memorytype_limits(copy.data[1])->max);
  EXPECT_EQ(20U, wasm_memorytype_limits(copy.data[2])->max);
  WASM_DECLARE_VEC_DEL_TEST(memorytype, out, copy)
  EXPECT_TRUE(true);
}

TEST(APIWasmCUnitTest, TagType) {
  auto makeTagFunctype = [](wasm_valkind_t kind) {
    wasm_valtype_t *vs[1] = {wasm_valtype_new(kind)};
    wasm_valtype_vec_t params, results;
    wasm_valtype_vec_new(&params, 1, vs);
    wasm_valtype_vec_new_empty(&results);
    return wasm_functype_new(&params, &results);
  };
  wasm_tagtype_t *tagtypes[3] = {wasm_tagtype_new(makeTagFunctype(WASM_I32)),
                                 wasm_tagtype_new(makeTagFunctype(WASM_I64)),
                                 wasm_tagtype_new(makeTagFunctype(WASM_F32))};
  ASSERT_NE(nullptr, tagtypes[0]);
  EXPECT_NE(nullptr, wasm_tagtype_functype(tagtypes[0]));
  EXPECT_EQ(nullptr, wasm_tagtype_functype(nullptr));
  EXPECT_EQ(nullptr, wasm_tagtype_new(nullptr));

  wasm_tagtype_vec_t out, copy;
  WASM_DECLARE_TYPE_TEST(tagtype, 3, tagtypes, out, copy)

  // Verify each tagtype carries its original parameter kind through the
  // vec_copy round-trip.
  EXPECT_EQ(
      WASM_I32,
      wasm_valtype_kind(
          wasm_functype_params(wasm_tagtype_functype(copy.data[0]))->data[0]));
  EXPECT_EQ(
      WASM_I64,
      wasm_valtype_kind(
          wasm_functype_params(wasm_tagtype_functype(copy.data[1]))->data[0]));
  EXPECT_EQ(
      WASM_F32,
      wasm_valtype_kind(
          wasm_functype_params(wasm_tagtype_functype(copy.data[2]))->data[0]));
  WASM_DECLARE_VEC_DEL_TEST(tagtype, out, copy)
  EXPECT_TRUE(true);
}

TEST(APIWasmCUnitTest, ExternType) {
  // Create functype
  wasm_valtype_vec_t params, results;
  wasm_valtype_t *valtypes[4] = {
      wasm_valtype_new(WASM_I32), wasm_valtype_new(WASM_I64),
      wasm_valtype_new(WASM_F32), wasm_valtype_new(WASM_F64)};
  wasm_valtype_vec_new(&params, 4, valtypes);
  wasm_valtype_vec_copy(&results, &params);
  wasm_functype_t *functype = wasm_functype_new(&params, &results);
  // Create globaltype
  wasm_valtype_t *valtype = wasm_valtype_new(WASM_I64);
  wasm_globaltype_t *globaltype = wasm_globaltype_new(valtype, WASM_VAR);
  // Create tabletype
  wasm_limits_t limits = {10, 20};
  valtype = wasm_valtype_new(WASM_EXTERNREF);
  wasm_tabletype_t *tabletype = wasm_tabletype_new(valtype, &limits);
  // Create memorytype
  wasm_memorytype_t *memorytype = wasm_memorytype_new(&limits);
  // Create tagtype (i32 -> ())
  wasm_valtype_t *tagvs[1] = {wasm_valtype_new(WASM_I32)};
  wasm_valtype_vec_t tagparams, tagresults;
  wasm_valtype_vec_new(&tagparams, 1, tagvs);
  wasm_valtype_vec_new_empty(&tagresults);
  wasm_tagtype_t *tagtype =
      wasm_tagtype_new(wasm_functype_new(&tagparams, &tagresults));

  // Test for conversions
  wasm_externtype_t *extfunc = wasm_functype_as_externtype(functype);
  EXPECT_EQ(functype, wasm_externtype_as_functype(extfunc));
  EXPECT_EQ(WASM_EXTERN_FUNC, wasm_externtype_kind(extfunc));
  wasm_externtype_t *extglobal = wasm_globaltype_as_externtype(globaltype);
  EXPECT_EQ(globaltype, wasm_externtype_as_globaltype(extglobal));
  EXPECT_EQ(WASM_EXTERN_GLOBAL, wasm_externtype_kind(extglobal));
  wasm_externtype_t *exttable = wasm_tabletype_as_externtype(tabletype);
  EXPECT_EQ(tabletype, wasm_externtype_as_tabletype(exttable));
  EXPECT_EQ(WASM_EXTERN_TABLE, wasm_externtype_kind(exttable));
  wasm_externtype_t *extmemory = wasm_memorytype_as_externtype(memorytype);
  EXPECT_EQ(memorytype, wasm_externtype_as_memorytype(extmemory));
  EXPECT_EQ(WASM_EXTERN_MEMORY, wasm_externtype_kind(extmemory));
  wasm_externtype_t *exttag = wasm_tagtype_as_externtype(tagtype);
  EXPECT_EQ(tagtype, wasm_externtype_as_tagtype(exttag));
  EXPECT_EQ(WASM_EXTERN_TAG, wasm_externtype_kind(exttag));
  const wasm_externtype_t *cextfunc =
      wasm_functype_as_externtype_const(functype);
  EXPECT_EQ(functype, wasm_externtype_as_functype_const(cextfunc));
  EXPECT_EQ(WASM_EXTERN_FUNC, wasm_externtype_kind(cextfunc));
  const wasm_externtype_t *cextglobal =
      wasm_globaltype_as_externtype_const(globaltype);
  EXPECT_EQ(globaltype, wasm_externtype_as_globaltype_const(cextglobal));
  EXPECT_EQ(WASM_EXTERN_GLOBAL, wasm_externtype_kind(cextglobal));
  const wasm_externtype_t *cexttable =
      wasm_tabletype_as_externtype_const(tabletype);
  EXPECT_EQ(tabletype, wasm_externtype_as_tabletype_const(cexttable));
  EXPECT_EQ(WASM_EXTERN_TABLE, wasm_externtype_kind(cexttable));
  const wasm_externtype_t *cextmemory =
      wasm_memorytype_as_externtype_const(memorytype);
  EXPECT_EQ(memorytype, wasm_externtype_as_memorytype_const(cextmemory));
  EXPECT_EQ(WASM_EXTERN_MEMORY, wasm_externtype_kind(cextmemory));
  const wasm_externtype_t *cexttag = wasm_tagtype_as_externtype_const(tagtype);
  EXPECT_EQ(tagtype, wasm_externtype_as_tagtype_const(cexttag));
  EXPECT_EQ(WASM_EXTERN_TAG, wasm_externtype_kind(cexttag));

  EXPECT_EQ(nullptr, wasm_externtype_as_functype(nullptr));
  EXPECT_EQ(nullptr, wasm_externtype_as_functype_const(nullptr));
  EXPECT_EQ(nullptr, wasm_externtype_as_globaltype(nullptr));
  EXPECT_EQ(nullptr, wasm_externtype_as_globaltype_const(nullptr));
  EXPECT_EQ(nullptr, wasm_externtype_as_tabletype(nullptr));
  EXPECT_EQ(nullptr, wasm_externtype_as_tabletype_const(nullptr));
  EXPECT_EQ(nullptr, wasm_externtype_as_memorytype(nullptr));
  EXPECT_EQ(nullptr, wasm_externtype_as_memorytype_const(nullptr));
  EXPECT_EQ(nullptr, wasm_externtype_as_tagtype(nullptr));
  EXPECT_EQ(nullptr, wasm_externtype_as_tagtype_const(nullptr));
  EXPECT_EQ(WASM_EXTERN_FUNC, wasm_externtype_kind(nullptr));

  wasm_externtype_t *externtypes[5] = {extfunc, extglobal, exttable, extmemory,
                                       exttag};
  wasm_externtype_vec_t out, copy;
  WASM_DECLARE_TYPE_TEST(externtype, 5, externtypes, out, copy)
  EXPECT_EQ(WASM_F32, wasm_valtype_kind(
                          wasm_functype_params(
                              wasm_externtype_as_functype_const(copy.data[0]))
                              ->data[2]));
  EXPECT_EQ(WASM_I64, wasm_valtype_kind(wasm_globaltype_content(
                          wasm_externtype_as_globaltype_const(copy.data[1]))));
  EXPECT_EQ(WASM_EXTERNREF,
            wasm_valtype_kind(wasm_tabletype_element(
                wasm_externtype_as_tabletype_const(copy.data[2]))));
  EXPECT_EQ(10U, wasm_memorytype_limits(
                     wasm_externtype_as_memorytype_const(copy.data[3]))
                     ->min);
  EXPECT_EQ(20U, wasm_memorytype_limits(
                     wasm_externtype_as_memorytype_const(copy.data[3]))
                     ->max);
  EXPECT_EQ(
      WASM_I32,
      wasm_valtype_kind(wasm_functype_params(
                            wasm_tagtype_functype(
                                wasm_externtype_as_tagtype_const(copy.data[4])))
                            ->data[0]));
  WASM_DECLARE_VEC_DEL_TEST(externtype, out, copy)
  EXPECT_TRUE(true);
}

TEST(APIWasmCUnitTest, ImportType) {
  // Create globaltype
  wasm_globaltype_t *globaltypes[3] = {
      wasm_globaltype_new(wasm_valtype_new(WASM_I32), WASM_CONST),
      wasm_globaltype_new(wasm_valtype_new(WASM_I64), WASM_VAR),
      wasm_globaltype_new(wasm_valtype_new(WASM_F32), WASM_CONST)};
  // Create externtype
  wasm_externtype_t *externtypes[3] = {
      wasm_globaltype_as_externtype(globaltypes[0]),
      wasm_globaltype_as_externtype(globaltypes[1]),
      wasm_globaltype_as_externtype(globaltypes[2])};
  EXPECT_EQ(WASM_EXTERN_GLOBAL, wasm_externtype_kind(externtypes[0]));
  EXPECT_EQ(WASM_EXTERN_GLOBAL, wasm_externtype_kind(externtypes[1]));
  EXPECT_EQ(WASM_EXTERN_GLOBAL, wasm_externtype_kind(externtypes[2]));
  // Create names
  wasm_name_t modnames[3], names[3];
  wasm_name_new_from_string(&modnames[0], "module");
  wasm_name_new_from_string(&modnames[1], "module");
  wasm_name_new_from_string(&modnames[2], "module");
  wasm_name_new_from_string(&names[0], "global1");
  wasm_name_new_from_string(&names[1], "global2");
  wasm_name_new_from_string(&names[2], "global3");
  wasm_name_t nodata = {4, nullptr};
  EXPECT_EQ(nullptr, wasm_importtype_new(&nodata, &names[0], externtypes[0]));
  EXPECT_EQ(nullptr,
            wasm_importtype_new(&modnames[0], &nodata, externtypes[0]));
  wasm_importtype_t *importtypes[3] = {
      wasm_importtype_new(&modnames[0], &names[0], externtypes[0]),
      wasm_importtype_new(&modnames[1], &names[1], externtypes[1]),
      wasm_importtype_new(&modnames[2], &names[2], externtypes[2])};
  EXPECT_NE(nullptr, wasm_importtype_module(importtypes[0]));
  EXPECT_EQ(nullptr, wasm_importtype_module(nullptr));
  EXPECT_NE(nullptr, wasm_importtype_name(importtypes[0]));
  EXPECT_EQ(nullptr, wasm_importtype_name(nullptr));
  EXPECT_NE(nullptr, wasm_importtype_type(importtypes[0]));
  EXPECT_EQ(nullptr, wasm_importtype_type(nullptr));
  wasm_importtype_vec_t out, copy;
  WASM_DECLARE_TYPE_TEST(importtype, 3, importtypes, out, copy)
  EXPECT_EQ(std::string("module"),
            std::string(wasm_importtype_module(copy.data[0])->data,
                        wasm_importtype_module(copy.data[0])->size));
  EXPECT_EQ(std::string("module"),
            std::string(wasm_importtype_module(copy.data[1])->data,
                        wasm_importtype_module(copy.data[1])->size));
  EXPECT_EQ(std::string("module"),
            std::string(wasm_importtype_module(copy.data[2])->data,
                        wasm_importtype_module(copy.data[2])->size));
  EXPECT_EQ(std::string("global1"),
            std::string(wasm_importtype_name(copy.data[0])->data,
                        wasm_importtype_name(copy.data[0])->size));
  EXPECT_EQ(std::string("global2"),
            std::string(wasm_importtype_name(copy.data[1])->data,
                        wasm_importtype_name(copy.data[1])->size));
  EXPECT_EQ(std::string("global3"),
            std::string(wasm_importtype_name(copy.data[2])->data,
                        wasm_importtype_name(copy.data[2])->size));
  EXPECT_EQ(WASM_I32, wasm_valtype_kind(wasm_globaltype_content(
                          wasm_externtype_as_globaltype_const(
                              wasm_importtype_type(copy.data[0])))));
  EXPECT_EQ(WASM_I64, wasm_valtype_kind(wasm_globaltype_content(
                          wasm_externtype_as_globaltype_const(
                              wasm_importtype_type(copy.data[1])))));
  EXPECT_EQ(WASM_F32, wasm_valtype_kind(wasm_globaltype_content(
                          wasm_externtype_as_globaltype_const(
                              wasm_importtype_type(copy.data[2])))));
  WASM_DECLARE_VEC_DEL_TEST(importtype, out, copy)
  EXPECT_TRUE(true);
}

TEST(APIWasmCUnitTest, ExportType) {
  // Create globaltype
  wasm_globaltype_t *globaltypes[3] = {
      wasm_globaltype_new(wasm_valtype_new(WASM_I32), WASM_CONST),
      wasm_globaltype_new(wasm_valtype_new(WASM_I64), WASM_VAR),
      wasm_globaltype_new(wasm_valtype_new(WASM_F32), WASM_CONST)};
  // Create externtype
  wasm_externtype_t *externtypes[3] = {
      wasm_globaltype_as_externtype(globaltypes[0]),
      wasm_globaltype_as_externtype(globaltypes[1]),
      wasm_globaltype_as_externtype(globaltypes[2])};
  EXPECT_EQ(WASM_EXTERN_GLOBAL, wasm_externtype_kind(externtypes[0]));
  EXPECT_EQ(WASM_EXTERN_GLOBAL, wasm_externtype_kind(externtypes[1]));
  EXPECT_EQ(WASM_EXTERN_GLOBAL, wasm_externtype_kind(externtypes[2]));
  // Create names
  wasm_name_t names[3];
  wasm_name_new_from_string(&names[0], "global1");
  wasm_name_new_from_string(&names[1], "global2");
  wasm_name_new_from_string(&names[2], "global3");
  wasm_name_t nodata = {4, nullptr};
  EXPECT_EQ(nullptr, wasm_exporttype_new(&nodata, externtypes[0]));
  wasm_exporttype_t *exporttypes[3] = {
      wasm_exporttype_new(&names[0], externtypes[0]),
      wasm_exporttype_new(&names[1], externtypes[1]),
      wasm_exporttype_new(&names[2], externtypes[2])};
  EXPECT_NE(nullptr, wasm_exporttype_name(exporttypes[0]));
  EXPECT_EQ(nullptr, wasm_exporttype_name(nullptr));
  EXPECT_NE(nullptr, wasm_exporttype_type(exporttypes[0]));
  EXPECT_EQ(nullptr, wasm_exporttype_type(nullptr));
  wasm_exporttype_vec_t out, copy;
  WASM_DECLARE_TYPE_TEST(exporttype, 3, exporttypes, out, copy)
  EXPECT_EQ(std::string("global1"),
            std::string(wasm_exporttype_name(copy.data[0])->data,
                        wasm_exporttype_name(copy.data[0])->size));
  EXPECT_EQ(std::string("global2"),
            std::string(wasm_exporttype_name(copy.data[1])->data,
                        wasm_exporttype_name(copy.data[1])->size));
  EXPECT_EQ(std::string("global3"),
            std::string(wasm_exporttype_name(copy.data[2])->data,
                        wasm_exporttype_name(copy.data[2])->size));
  EXPECT_EQ(WASM_I32, wasm_valtype_kind(wasm_globaltype_content(
                          wasm_externtype_as_globaltype_const(
                              wasm_exporttype_type(copy.data[0])))));
  EXPECT_EQ(WASM_I64, wasm_valtype_kind(wasm_globaltype_content(
                          wasm_externtype_as_globaltype_const(
                              wasm_exporttype_type(copy.data[1])))));
  EXPECT_EQ(WASM_F32, wasm_valtype_kind(wasm_globaltype_content(
                          wasm_externtype_as_globaltype_const(
                              wasm_exporttype_type(copy.data[2])))));
  WASM_DECLARE_VEC_DEL_TEST(exporttype, out, copy)
  EXPECT_TRUE(true);
}

// (module)
const std::array<wasm_byte_t, 8> MinimalModuleBin{0x00, 0x61, 0x73, 0x6d,
                                                  0x01, 0x00, 0x00, 0x00};

// A trivial host function callback used by Func / Extern tests.
wasm_trap_t *trivialCallback(const wasm_val_vec_t *, wasm_val_vec_t *) {
  return nullptr;
}

int FinalizerCalled = 0;
void recordingFinalizer(void *env) {
  FinalizerCalled++;
  if (env) {
    *static_cast<int *>(env) = 1;
  }
}

TEST(APIWasmCUnitTest, Frame) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);

  // Mint a frame via a trap built with wasm_trap_new. Per impl, even
  // user-built traps carry an origin frame (funcidx 0).
  wasm_byte_vec_t msg;
  wasm_name_new_from_string_nt(&msg, "trap-for-frame");
  wasm_trap_t *trap = wasm_trap_new(store, &msg);
  wasm_byte_vec_delete(&msg);
  ASSERT_NE(nullptr, trap);

  wasm_frame_t *frame = wasm_trap_origin(trap);
  ASSERT_NE(nullptr, frame);

  // Accessors.
  EXPECT_EQ(0U, wasm_frame_func_index(frame));
  EXPECT_EQ(0U, wasm_frame_func_offset(frame));
  EXPECT_EQ(0U, wasm_frame_module_offset(frame));
  // The instance pointer is intentionally null in our impl.
  EXPECT_EQ(nullptr, wasm_frame_instance(frame));

  // Null guards.
  EXPECT_EQ(0U, wasm_frame_func_index(nullptr));
  EXPECT_EQ(0U, wasm_frame_func_offset(nullptr));
  EXPECT_EQ(0U, wasm_frame_module_offset(nullptr));
  EXPECT_EQ(nullptr, wasm_frame_instance(nullptr));

  // Copy.
  wasm_frame_t *frame_copy = wasm_frame_copy(frame);
  ASSERT_NE(nullptr, frame_copy);
  EXPECT_EQ(0U, wasm_frame_func_index(frame_copy));
  EXPECT_EQ(nullptr, wasm_frame_copy(nullptr));

  // wasm_frame_delete null guard via WASM_DECLARE_OWN_TEST.
  WASM_DECLARE_OWN_TEST(frame, frame_copy)

  // Frame vec ops. Build several frames from the same trap so the vec test
  // has real values to work with.
  wasm_frame_t *frames[3] = {wasm_trap_origin(trap), wasm_trap_origin(trap),
                             wasm_trap_origin(trap)};
  wasm_frame_vec_t out, copy;
  WASM_DECLARE_VEC_TEST(frame, 3, frames, out, copy)
  WASM_DECLARE_VEC_DEL_TEST(frame, out, copy)

  wasm_frame_delete(frame);
  wasm_trap_delete(trap);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
  EXPECT_TRUE(true);
}

TEST(APIWasmCUnitTest, Trap) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);

  // Null guards on wasm_trap_new.
  wasm_byte_vec_t msg;
  wasm_name_new_from_string_nt(&msg, "boom");
  EXPECT_EQ(nullptr, wasm_trap_new(nullptr, &msg));
  EXPECT_EQ(nullptr, wasm_trap_new(store, nullptr));

  wasm_trap_t *trap = wasm_trap_new(store, &msg);
  wasm_byte_vec_delete(&msg);
  ASSERT_NE(nullptr, trap);

  // Independent finalizer-target trap needs its own message.
  wasm_byte_vec_t fin_msg;
  wasm_name_new_from_string_nt(&fin_msg, "boom-fin");
  wasm_trap_t *trap_fin = wasm_trap_new(store, &fin_msg);
  wasm_byte_vec_delete(&fin_msg);
  ASSERT_NE(nullptr, trap_fin);

  // wasm_trap_message round-trip.
  wasm_message_t out_msg;
  wasm_trap_message(trap, &out_msg);
  ASSERT_NE(nullptr, out_msg.data);
  EXPECT_EQ(std::string("boom"), std::string(out_msg.data, out_msg.size - 1));
  wasm_byte_vec_delete(&out_msg);
  // Null guards on message.
  wasm_trap_message(nullptr, &out_msg);
  EXPECT_EQ(0U, out_msg.size);
  EXPECT_EQ(nullptr, out_msg.data);
  wasm_trap_message(trap, nullptr);

  // wasm_trap_origin returns a non-null frame.
  wasm_frame_t *origin = wasm_trap_origin(trap);
  ASSERT_NE(nullptr, origin);
  EXPECT_EQ(0U, wasm_frame_func_index(origin));
  wasm_frame_delete(origin);
  EXPECT_EQ(nullptr, wasm_trap_origin(nullptr));

  // wasm_trap_trace yields a 1-element vec for user-built traps.
  wasm_frame_vec_t trace;
  wasm_trap_trace(trap, &trace);
  EXPECT_EQ(1U, trace.size);
  wasm_frame_vec_delete(&trace);
  // Null guards on trace.
  wasm_trap_trace(nullptr, &trace);
  EXPECT_EQ(0U, trace.size);
  EXPECT_EQ(nullptr, trace.data);
  wasm_trap_trace(trap, nullptr);

  WASM_DECLARE_REF_TEST(trap, trap, trap_fin)

  // wasm-c-api does not define wasm_trap_vec_t, so no vec ops here.

  WASM_DECLARE_OWN_TEST(trap, trap)
  wasm_store_delete(store);
  wasm_engine_delete(engine);
  EXPECT_TRUE(true);
}

TEST(APIWasmCUnitTest, Foreign) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);

  // wasm_foreign_new with null store returns null.
  EXPECT_EQ(nullptr, wasm_foreign_new(nullptr));

  wasm_foreign_t *foreign = wasm_foreign_new(store);
  ASSERT_NE(nullptr, foreign);
  wasm_foreign_t *foreign_fin = wasm_foreign_new(store);
  ASSERT_NE(nullptr, foreign_fin);

  WASM_DECLARE_REF_TEST(foreign, foreign, foreign_fin)

  // wasm-c-api does not define wasm_foreign_vec_t, so no vec ops here.

  WASM_DECLARE_OWN_TEST(foreign, foreign)
  wasm_store_delete(store);
  wasm_engine_delete(engine);
  EXPECT_TRUE(true);
}

TEST(APIWasmCUnitTest, Module) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);

  wasm_byte_vec_t bin;
  wasm_byte_vec_new(&bin, MinimalModuleBin.size(), MinimalModuleBin.data());

  // wasm_module_validate null guards + happy path.
  EXPECT_FALSE(wasm_module_validate(nullptr, &bin));
  EXPECT_FALSE(wasm_module_validate(store, nullptr));
  wasm_byte_vec_t nodata = {sizeof(MinimalModuleBin), nullptr};
  EXPECT_FALSE(wasm_module_validate(store, &nodata));
  EXPECT_TRUE(wasm_module_validate(store, &bin));

  // wasm_module_new null guards + happy path.
  EXPECT_EQ(nullptr, wasm_module_new(nullptr, &bin));
  EXPECT_EQ(nullptr, wasm_module_new(store, nullptr));
  EXPECT_EQ(nullptr, wasm_module_new(store, &nodata));
  wasm_module_t *module = wasm_module_new(store, &bin);
  wasm_module_t *module_fin = wasm_module_new(store, &bin);
  wasm_byte_vec_delete(&bin);
  ASSERT_NE(nullptr, module);
  ASSERT_NE(nullptr, module_fin);

  // imports / exports both yield empty vecs for (module).
  wasm_importtype_vec_t imports;
  wasm_module_imports(module, &imports);
  EXPECT_EQ(0U, imports.size);
  wasm_importtype_vec_delete(&imports);
  // Null guards on imports.
  wasm_module_imports(nullptr, &imports);
  EXPECT_EQ(0U, imports.size);
  EXPECT_EQ(nullptr, imports.data);
  wasm_module_imports(module, nullptr);

  wasm_exporttype_vec_t exports;
  wasm_module_exports(module, &exports);
  EXPECT_EQ(0U, exports.size);
  wasm_exporttype_vec_delete(&exports);
  wasm_module_exports(nullptr, &exports);
  EXPECT_EQ(0U, exports.size);
  EXPECT_EQ(nullptr, exports.data);
  wasm_module_exports(module, nullptr);

  // serialize + deserialize round-trip.
  wasm_byte_vec_t serialized;
  wasm_module_serialize(module, &serialized);
  ASSERT_NE(nullptr, serialized.data);
  ASSERT_LT(0U, serialized.size);
  wasm_byte_vec_delete(&serialized);
  wasm_module_serialize(nullptr, &serialized);
  EXPECT_EQ(0U, serialized.size);
  EXPECT_EQ(nullptr, serialized.data);
  wasm_module_serialize(module, nullptr);

  wasm_module_serialize(module, &serialized);
  wasm_module_t *module2 = wasm_module_deserialize(store, &serialized);
  wasm_byte_vec_delete(&serialized);
  ASSERT_NE(nullptr, module2);
  wasm_module_delete(module2);

  WASM_DECLARE_SHARABLE_REF_TEST(module, module, module_fin, store)

  // wasm-c-api does not define wasm_module_vec_t, so no vec ops here.

  WASM_DECLARE_OWN_TEST(module, module)
  wasm_store_delete(store);
  wasm_engine_delete(engine);
  EXPECT_TRUE(true);
}

TEST(APIWasmCUnitTest, ModuleValidate) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);
  wasm_byte_vec_t bin;

  // Bytes that are not a module.
  const std::array<wasm_byte_t, 4> garbage{0x7f, 0x7f, 0x7f, 0x7f};
  wasm_byte_vec_new(&bin, garbage.size(), garbage.data());
  EXPECT_FALSE(wasm_module_validate(store, &bin));
  EXPECT_EQ(nullptr, wasm_module_new(store, &bin));
  wasm_byte_vec_delete(&bin);

  // A function body that does not leave the result of its type.
  // (module (func (result i32)))
  const std::array<wasm_byte_t, 25> mistyped{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01,
      0x05, 0x01, 0x60, 0x00, 0x01, 0x7f, 0x03, 0x02, 0x01,
      0x00, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b};
  wasm_byte_vec_new(&bin, mistyped.size(), mistyped.data());
  EXPECT_FALSE(wasm_module_validate(store, &bin));
  EXPECT_EQ(nullptr, wasm_module_new(store, &bin));
  wasm_byte_vec_delete(&bin);

  wasm_store_delete(store);
  wasm_engine_delete(engine);
}

TEST(APIWasmCUnitTest, ModuleExportsReexportedImports) {
  // (module
  //   (type $f_imp (func (param i32) (result i64)))
  //   (type $f_def (func (result f32)))
  //   (type $t_imp (func (param i32)))
  //   (type $t_def (func (param i64)))
  //   (import "m" "f0" (func (type $f_imp)))
  //   (import "m" "mem0" (memory 1 3))
  //   (import "m" "f1" (func (type $f_def)))
  //   (import "m" "tab0" (table 2 5 funcref))
  //   (import "m" "glob0" (global (mut i32)))
  //   (import "m" "tag0" (tag (type $t_imp)))
  //   (func (type $f_def) (f32.const 1.5))
  //   (table 1 externref)
  //   (memory 2)
  //   (global i64 (i64.const 7))
  //   (tag (type $t_def))
  //   (export "imp_f0" (func 0))
  //   (export "imp_f1" (func 1))
  //   (export "def_f2" (func 2))
  //   (export "imp_tab0" (table 0))
  //   (export "def_tab1" (table 1))
  //   (export "imp_mem0" (memory 0))
  //   (export "def_mem1" (memory 1))
  //   (export "imp_glob0" (global 0))
  //   (export "def_glob1" (global 1))
  //   (export "imp_tag0" (tag 0))
  //   (export "def_tag1" (tag 1)))
  const std::array<uint8_t, 248> wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x12, 0x04, 0x60,
      0x01, 0x7f, 0x01, 0x7e, 0x60, 0x00, 0x01, 0x7d, 0x60, 0x01, 0x7f, 0x00,
      0x60, 0x01, 0x7e, 0x00, 0x02, 0x3b, 0x06, 0x01, 0x6d, 0x02, 0x66, 0x30,
      0x00, 0x00, 0x01, 0x6d, 0x04, 0x6d, 0x65, 0x6d, 0x30, 0x02, 0x01, 0x01,
      0x03, 0x01, 0x6d, 0x02, 0x66, 0x31, 0x00, 0x01, 0x01, 0x6d, 0x04, 0x74,
      0x61, 0x62, 0x30, 0x01, 0x70, 0x01, 0x02, 0x05, 0x01, 0x6d, 0x05, 0x67,
      0x6c, 0x6f, 0x62, 0x30, 0x03, 0x7f, 0x01, 0x01, 0x6d, 0x04, 0x74, 0x61,
      0x67, 0x30, 0x04, 0x00, 0x02, 0x03, 0x02, 0x01, 0x01, 0x04, 0x04, 0x01,
      0x6f, 0x00, 0x01, 0x05, 0x03, 0x01, 0x00, 0x02, 0x0d, 0x03, 0x01, 0x00,
      0x03, 0x06, 0x06, 0x01, 0x7e, 0x00, 0x42, 0x07, 0x0b, 0x07, 0x76, 0x0b,
      0x06, 0x69, 0x6d, 0x70, 0x5f, 0x66, 0x30, 0x00, 0x00, 0x06, 0x69, 0x6d,
      0x70, 0x5f, 0x66, 0x31, 0x00, 0x01, 0x06, 0x64, 0x65, 0x66, 0x5f, 0x66,
      0x32, 0x00, 0x02, 0x08, 0x69, 0x6d, 0x70, 0x5f, 0x74, 0x61, 0x62, 0x30,
      0x01, 0x00, 0x08, 0x64, 0x65, 0x66, 0x5f, 0x74, 0x61, 0x62, 0x31, 0x01,
      0x01, 0x08, 0x69, 0x6d, 0x70, 0x5f, 0x6d, 0x65, 0x6d, 0x30, 0x02, 0x00,
      0x08, 0x64, 0x65, 0x66, 0x5f, 0x6d, 0x65, 0x6d, 0x31, 0x02, 0x01, 0x09,
      0x69, 0x6d, 0x70, 0x5f, 0x67, 0x6c, 0x6f, 0x62, 0x30, 0x03, 0x00, 0x09,
      0x64, 0x65, 0x66, 0x5f, 0x67, 0x6c, 0x6f, 0x62, 0x31, 0x03, 0x01, 0x08,
      0x69, 0x6d, 0x70, 0x5f, 0x74, 0x61, 0x67, 0x30, 0x04, 0x00, 0x08, 0x64,
      0x65, 0x66, 0x5f, 0x74, 0x61, 0x67, 0x31, 0x04, 0x01, 0x0a, 0x09, 0x01,
      0x07, 0x00, 0x43, 0x00, 0x00, 0xc0, 0x3f, 0x0b};

  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);
  wasm_byte_vec_t bin;
  wasm_byte_vec_new(&bin, wasm.size(),
                    reinterpret_cast<const wasm_byte_t *>(wasm.data()));
  wasm_module_t *module = wasm_module_new(store, &bin);
  wasm_byte_vec_delete(&bin);
  ASSERT_NE(nullptr, module);

  wasm_exporttype_vec_t exports;
  wasm_module_exports(module, &exports);
  ASSERT_EQ(11U, exports.size);

  auto exportName = [](const wasm_exporttype_t *exp) {
    const wasm_name_t *name = wasm_exporttype_name(exp);
    return std::string(name->data, name->size);
  };

  EXPECT_EQ("imp_f0", exportName(exports.data[0]));
  const wasm_functype_t *imp_f0 =
      wasm_externtype_as_functype_const(wasm_exporttype_type(exports.data[0]));
  ASSERT_NE(nullptr, imp_f0);
  ASSERT_EQ(1U, wasm_functype_params(imp_f0)->size);
  EXPECT_EQ(WASM_I32, wasm_valtype_kind(wasm_functype_params(imp_f0)->data[0]));
  ASSERT_EQ(1U, wasm_functype_results(imp_f0)->size);
  EXPECT_EQ(WASM_I64,
            wasm_valtype_kind(wasm_functype_results(imp_f0)->data[0]));

  EXPECT_EQ("imp_f1", exportName(exports.data[1]));
  const wasm_functype_t *imp_f1 =
      wasm_externtype_as_functype_const(wasm_exporttype_type(exports.data[1]));
  ASSERT_NE(nullptr, imp_f1);
  EXPECT_EQ(0U, wasm_functype_params(imp_f1)->size);
  ASSERT_EQ(1U, wasm_functype_results(imp_f1)->size);
  EXPECT_EQ(WASM_F32,
            wasm_valtype_kind(wasm_functype_results(imp_f1)->data[0]));

  EXPECT_EQ("def_f2", exportName(exports.data[2]));
  const wasm_functype_t *def_f2 =
      wasm_externtype_as_functype_const(wasm_exporttype_type(exports.data[2]));
  ASSERT_NE(nullptr, def_f2);
  EXPECT_EQ(0U, wasm_functype_params(def_f2)->size);
  ASSERT_EQ(1U, wasm_functype_results(def_f2)->size);
  EXPECT_EQ(WASM_F32,
            wasm_valtype_kind(wasm_functype_results(def_f2)->data[0]));

  EXPECT_EQ("imp_tab0", exportName(exports.data[3]));
  const wasm_tabletype_t *imp_tab0 =
      wasm_externtype_as_tabletype_const(wasm_exporttype_type(exports.data[3]));
  ASSERT_NE(nullptr, imp_tab0);
  EXPECT_EQ(WASM_FUNCREF, wasm_valtype_kind(wasm_tabletype_element(imp_tab0)));
  EXPECT_EQ(2U, wasm_tabletype_limits(imp_tab0)->min);
  EXPECT_EQ(5U, wasm_tabletype_limits(imp_tab0)->max);

  EXPECT_EQ("def_tab1", exportName(exports.data[4]));
  const wasm_tabletype_t *def_tab1 =
      wasm_externtype_as_tabletype_const(wasm_exporttype_type(exports.data[4]));
  ASSERT_NE(nullptr, def_tab1);
  EXPECT_EQ(WASM_EXTERNREF,
            wasm_valtype_kind(wasm_tabletype_element(def_tab1)));
  EXPECT_EQ(1U, wasm_tabletype_limits(def_tab1)->min);
  EXPECT_EQ(wasm_limits_max_default, wasm_tabletype_limits(def_tab1)->max);

  EXPECT_EQ("imp_mem0", exportName(exports.data[5]));
  const wasm_memorytype_t *imp_mem0 = wasm_externtype_as_memorytype_const(
      wasm_exporttype_type(exports.data[5]));
  ASSERT_NE(nullptr, imp_mem0);
  EXPECT_EQ(1U, wasm_memorytype_limits(imp_mem0)->min);
  EXPECT_EQ(3U, wasm_memorytype_limits(imp_mem0)->max);

  EXPECT_EQ("def_mem1", exportName(exports.data[6]));
  const wasm_memorytype_t *def_mem1 = wasm_externtype_as_memorytype_const(
      wasm_exporttype_type(exports.data[6]));
  ASSERT_NE(nullptr, def_mem1);
  EXPECT_EQ(2U, wasm_memorytype_limits(def_mem1)->min);
  EXPECT_EQ(wasm_limits_max_default, wasm_memorytype_limits(def_mem1)->max);

  EXPECT_EQ("imp_glob0", exportName(exports.data[7]));
  const wasm_globaltype_t *imp_glob0 = wasm_externtype_as_globaltype_const(
      wasm_exporttype_type(exports.data[7]));
  ASSERT_NE(nullptr, imp_glob0);
  EXPECT_EQ(WASM_I32, wasm_valtype_kind(wasm_globaltype_content(imp_glob0)));
  EXPECT_EQ(WASM_VAR, wasm_globaltype_mutability(imp_glob0));

  EXPECT_EQ("def_glob1", exportName(exports.data[8]));
  const wasm_globaltype_t *def_glob1 = wasm_externtype_as_globaltype_const(
      wasm_exporttype_type(exports.data[8]));
  ASSERT_NE(nullptr, def_glob1);
  EXPECT_EQ(WASM_I64, wasm_valtype_kind(wasm_globaltype_content(def_glob1)));
  EXPECT_EQ(WASM_CONST, wasm_globaltype_mutability(def_glob1));

  EXPECT_EQ("imp_tag0", exportName(exports.data[9]));
  const wasm_tagtype_t *imp_tag0 =
      wasm_externtype_as_tagtype_const(wasm_exporttype_type(exports.data[9]));
  ASSERT_NE(nullptr, imp_tag0);
  ASSERT_EQ(1U, wasm_functype_params(wasm_tagtype_functype(imp_tag0))->size);
  EXPECT_EQ(
      WASM_I32,
      wasm_valtype_kind(
          wasm_functype_params(wasm_tagtype_functype(imp_tag0))->data[0]));

  EXPECT_EQ("def_tag1", exportName(exports.data[10]));
  const wasm_tagtype_t *def_tag1 =
      wasm_externtype_as_tagtype_const(wasm_exporttype_type(exports.data[10]));
  ASSERT_NE(nullptr, def_tag1);
  ASSERT_EQ(1U, wasm_functype_params(wasm_tagtype_functype(def_tag1))->size);
  EXPECT_EQ(
      WASM_I64,
      wasm_valtype_kind(
          wasm_functype_params(wasm_tagtype_functype(def_tag1))->data[0]));

  wasm_exporttype_vec_delete(&exports);
  wasm_module_delete(module);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
}

TEST(APIWasmCUnitTest, ModuleImports) {
  // (module
  //   (type $f (func (param i32) (result f64)))
  //   (type $t (func (param i64)))
  //   (import "m" "f" (func (type $f)))
  //   (import "m" "tab" (table 2 5 funcref))
  //   (import "m" "mem" (memory 1 3))
  //   (import "m" "glob" (global (mut f64)))
  //   (import "m" "tag" (tag (type $t))))
  const std::array<uint8_t, 85> wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0a, 0x02,
      0x60, 0x01, 0x7f, 0x01, 0x7c, 0x60, 0x01, 0x7e, 0x00, 0x02, 0x2f,
      0x05, 0x01, 0x6d, 0x01, 0x66, 0x00, 0x00, 0x01, 0x6d, 0x03, 0x74,
      0x61, 0x62, 0x01, 0x70, 0x01, 0x02, 0x05, 0x01, 0x6d, 0x03, 0x6d,
      0x65, 0x6d, 0x02, 0x01, 0x01, 0x03, 0x01, 0x6d, 0x04, 0x67, 0x6c,
      0x6f, 0x62, 0x03, 0x7c, 0x01, 0x01, 0x6d, 0x03, 0x74, 0x61, 0x67,
      0x04, 0x00, 0x01, 0x00, 0x0e, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x04,
      0x07, 0x02, 0x00, 0x01, 0x66, 0x01, 0x01, 0x74};

  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);
  wasm_byte_vec_t bin;
  wasm_byte_vec_new(&bin, wasm.size(),
                    reinterpret_cast<const wasm_byte_t *>(wasm.data()));
  wasm_module_t *module = wasm_module_new(store, &bin);
  wasm_byte_vec_delete(&bin);
  ASSERT_NE(nullptr, module);

  wasm_importtype_vec_t imports;
  wasm_module_imports(module, &imports);
  ASSERT_EQ(5U, imports.size);

  auto importName = [](const wasm_importtype_t *imp) {
    const wasm_name_t *mod = wasm_importtype_module(imp);
    const wasm_name_t *name = wasm_importtype_name(imp);
    return std::string(mod->data, mod->size) + "." +
           std::string(name->data, name->size);
  };

  EXPECT_EQ("m.f", importName(imports.data[0]));
  const wasm_functype_t *f =
      wasm_externtype_as_functype_const(wasm_importtype_type(imports.data[0]));
  ASSERT_NE(nullptr, f);
  ASSERT_EQ(1U, wasm_functype_params(f)->size);
  EXPECT_EQ(WASM_I32, wasm_valtype_kind(wasm_functype_params(f)->data[0]));
  ASSERT_EQ(1U, wasm_functype_results(f)->size);
  EXPECT_EQ(WASM_F64, wasm_valtype_kind(wasm_functype_results(f)->data[0]));

  EXPECT_EQ("m.tab", importName(imports.data[1]));
  const wasm_tabletype_t *tab =
      wasm_externtype_as_tabletype_const(wasm_importtype_type(imports.data[1]));
  ASSERT_NE(nullptr, tab);
  EXPECT_EQ(WASM_FUNCREF, wasm_valtype_kind(wasm_tabletype_element(tab)));
  EXPECT_EQ(2U, wasm_tabletype_limits(tab)->min);
  EXPECT_EQ(5U, wasm_tabletype_limits(tab)->max);

  EXPECT_EQ("m.mem", importName(imports.data[2]));
  const wasm_memorytype_t *mem = wasm_externtype_as_memorytype_const(
      wasm_importtype_type(imports.data[2]));
  ASSERT_NE(nullptr, mem);
  EXPECT_EQ(1U, wasm_memorytype_limits(mem)->min);
  EXPECT_EQ(3U, wasm_memorytype_limits(mem)->max);

  EXPECT_EQ("m.glob", importName(imports.data[3]));
  const wasm_globaltype_t *glob = wasm_externtype_as_globaltype_const(
      wasm_importtype_type(imports.data[3]));
  ASSERT_NE(nullptr, glob);
  EXPECT_EQ(WASM_F64, wasm_valtype_kind(wasm_globaltype_content(glob)));
  EXPECT_EQ(WASM_VAR, wasm_globaltype_mutability(glob));

  EXPECT_EQ("m.tag", importName(imports.data[4]));
  const wasm_tagtype_t *tag =
      wasm_externtype_as_tagtype_const(wasm_importtype_type(imports.data[4]));
  ASSERT_NE(nullptr, tag);
  ASSERT_EQ(1U, wasm_functype_params(wasm_tagtype_functype(tag))->size);
  EXPECT_EQ(WASM_I64,
            wasm_valtype_kind(
                wasm_functype_params(wasm_tagtype_functype(tag))->data[0]));

  wasm_importtype_vec_delete(&imports);
  wasm_module_delete(module);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
}

TEST(APIWasmCUnitTest, Func) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);

  wasm_functype_t *ftype = wasm_functype_new_0_0();

  // wasm_func_new null guards.
  EXPECT_EQ(nullptr, wasm_func_new(nullptr, ftype, trivialCallback));
  EXPECT_EQ(nullptr, wasm_func_new(store, nullptr, trivialCallback));
  EXPECT_EQ(nullptr, wasm_func_new(store, ftype, nullptr));

  wasm_func_t *func = wasm_func_new(store, ftype, trivialCallback);
  ASSERT_NE(nullptr, func);
  wasm_func_t *func_fin = wasm_func_new(store, ftype, trivialCallback);
  ASSERT_NE(nullptr, func_fin);

  // type / param_arity / result_arity.
  wasm_functype_t *got_type = wasm_func_type(func);
  ASSERT_NE(nullptr, got_type);
  EXPECT_EQ(0U, wasm_functype_params(got_type)->size);
  EXPECT_EQ(0U, wasm_functype_results(got_type)->size);
  wasm_functype_delete(got_type);
  EXPECT_EQ(nullptr, wasm_func_type(nullptr));
  EXPECT_EQ(0U, wasm_func_param_arity(func));
  EXPECT_EQ(0U, wasm_func_result_arity(func));
  EXPECT_EQ(0U, wasm_func_param_arity(nullptr));
  EXPECT_EQ(0U, wasm_func_result_arity(nullptr));

  // as_extern / extern_as_func round-trip.
  wasm_extern_t *as_ext = wasm_func_as_extern(func);
  ASSERT_NE(nullptr, as_ext);
  EXPECT_EQ(WASM_EXTERN_FUNC, wasm_extern_kind(as_ext));
  EXPECT_EQ(func, wasm_extern_as_func(as_ext));
  EXPECT_EQ(nullptr, wasm_func_as_extern(nullptr));
  EXPECT_EQ(nullptr, wasm_extern_as_func(nullptr));
  const wasm_extern_t *as_ext_c = wasm_func_as_extern_const(func);
  EXPECT_EQ(func, wasm_extern_as_func_const(as_ext_c));

  WASM_DECLARE_REF_TEST(func, func, func_fin)

  // wasm_func_new_with_env happy path + env + finalizer.
  FinalizerCalled = 0;
  int env_slot = 0;
  EXPECT_EQ(nullptr, wasm_func_new_with_env(nullptr, ftype, nullptr, &env_slot,
                                            recordingFinalizer));
  wasm_func_t *envfunc = wasm_func_new_with_env(
      store, ftype,
      [](void *, const wasm_val_vec_t *, wasm_val_vec_t *) -> wasm_trap_t * {
        return nullptr;
      },
      &env_slot, recordingFinalizer);
  ASSERT_NE(nullptr, envfunc);
  wasm_func_delete(envfunc);
  EXPECT_EQ(1, FinalizerCalled);
  EXPECT_EQ(1, env_slot);

  wasm_functype_delete(ftype);

  // wasm_func_call with data-less args and results vecs.
  wasm_functype_t *ftype11 = wasm_functype_new_1_1(wasm_valtype_new(WASM_I32),
                                                   wasm_valtype_new(WASM_I32));
  wasm_func_t *func11 = wasm_func_new(
      store, ftype11,
      [](const wasm_val_vec_t *args, wasm_val_vec_t *results) -> wasm_trap_t * {
        results->data[0] = args->data[0];
        return nullptr;
      });
  wasm_functype_delete(ftype11);
  ASSERT_NE(nullptr, func11);
  wasm_val_vec_t nodata = {1, nullptr};
  wasm_trap_t *call_trap = wasm_func_call(func11, &nodata, &nodata);
  EXPECT_NE(nullptr, call_trap);
  wasm_trap_delete(call_trap);
  wasm_val_t arg = i32Val(7);
  wasm_val_t res = i32Val(0);
  wasm_val_vec_t args = {1, &arg};
  wasm_val_vec_t results = {1, &res};
  EXPECT_EQ(nullptr, wasm_func_call(func11, &args, &results));
  EXPECT_EQ(7, res.of.i32);
  EXPECT_EQ(nullptr, wasm_func_call(func11, &args, &nodata));
  arg.kind = 77;
  call_trap = wasm_func_call(func11, &args, &results);
  EXPECT_NE(nullptr, call_trap);
  wasm_trap_delete(call_trap);
  wasm_func_delete(func11);

  // wasm-c-api does not define wasm_func_vec_t, so no vec ops here.

  WASM_DECLARE_OWN_TEST(func, func)
  wasm_store_delete(store);
  wasm_engine_delete(engine);
  EXPECT_TRUE(true);
}

TEST(APIWasmCUnitTest, Global) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);

  wasm_globaltype_t *gtype =
      wasm_globaltype_new(wasm_valtype_new(WASM_I32), WASM_VAR);
  wasm_val_t init = i32Val(11);

  // wasm_global_new null guards.
  EXPECT_EQ(nullptr, wasm_global_new(nullptr, gtype, &init));
  EXPECT_EQ(nullptr, wasm_global_new(store, nullptr, &init));
  EXPECT_EQ(nullptr, wasm_global_new(store, gtype, nullptr));

  wasm_global_t *global = wasm_global_new(store, gtype, &init);
  ASSERT_NE(nullptr, global);
  wasm_global_t *global_fin = wasm_global_new(store, gtype, &init);
  ASSERT_NE(nullptr, global_fin);

  // type.
  wasm_globaltype_t *got_type = wasm_global_type(global);
  ASSERT_NE(nullptr, got_type);
  EXPECT_EQ(WASM_I32, wasm_valtype_kind(wasm_globaltype_content(got_type)));
  EXPECT_EQ(WASM_VAR, wasm_globaltype_mutability(got_type));
  wasm_globaltype_delete(got_type);
  EXPECT_EQ(nullptr, wasm_global_type(nullptr));

  // get / set round-trip.
  wasm_val_t got{};
  wasm_global_get(global, &got);
  EXPECT_EQ(WASM_I32, got.kind);
  EXPECT_EQ(11, got.of.i32);
  wasm_val_t newv = i32Val(99);
  wasm_global_set(global, &newv);
  wasm_global_get(global, &got);
  EXPECT_EQ(99, got.of.i32);
  // Null guards on get/set.
  wasm_global_get(nullptr, &got);
  wasm_global_get(global, nullptr);
  wasm_global_set(nullptr, &newv);
  wasm_global_set(global, nullptr);

  // as_extern.
  wasm_extern_t *as_ext = wasm_global_as_extern(global);
  ASSERT_NE(nullptr, as_ext);
  EXPECT_EQ(WASM_EXTERN_GLOBAL, wasm_extern_kind(as_ext));
  EXPECT_EQ(global, wasm_extern_as_global(as_ext));
  EXPECT_EQ(nullptr, wasm_global_as_extern(nullptr));
  EXPECT_EQ(nullptr, wasm_extern_as_global(nullptr));
  const wasm_extern_t *as_ext_c = wasm_global_as_extern_const(global);
  EXPECT_EQ(global, wasm_extern_as_global_const(as_ext_c));

  WASM_DECLARE_REF_TEST(global, global, global_fin)

  wasm_globaltype_delete(gtype);

  // wasm-c-api does not define wasm_global_vec_t, so no vec ops here.

  WASM_DECLARE_OWN_TEST(global, global)
  wasm_store_delete(store);
  wasm_engine_delete(engine);
  EXPECT_TRUE(true);
}

TEST(APIWasmCUnitTest, GlobalSetChecksMutabilityAndKind) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);
  wasm_val_t got{};

  // A const global keeps its value.
  wasm_globaltype_t *const_type =
      wasm_globaltype_new(wasm_valtype_new(WASM_I32), WASM_CONST);
  wasm_val_t init = i32Val(11);
  wasm_global_t *const_global = wasm_global_new(store, const_type, &init);
  ASSERT_NE(nullptr, const_global);
  wasm_val_t newv = i32Val(99);
  wasm_global_set(const_global, &newv);
  wasm_global_get(const_global, &got);
  EXPECT_EQ(WASM_I32, got.kind);
  EXPECT_EQ(11, got.of.i32);

  // A var global ignores a value of another kind.
  wasm_globaltype_t *var_type =
      wasm_globaltype_new(wasm_valtype_new(WASM_I64), WASM_VAR);
  wasm_val_t init64 = i64Val(-5);
  wasm_global_t *var_global = wasm_global_new(store, var_type, &init64);
  ASSERT_NE(nullptr, var_global);
  wasm_val_t wrong_i32 = i32Val(-1);
  wasm_global_set(var_global, &wrong_i32);
  wasm_global_get(var_global, &got);
  EXPECT_EQ(WASM_I64, got.kind);
  EXPECT_EQ(-5, got.of.i64);
  wasm_val_t wrong_f64 = f64Val(1.0);
  wasm_global_set(var_global, &wrong_f64);
  wasm_global_get(var_global, &got);
  EXPECT_EQ(-5, got.of.i64);
  wasm_val_t right = i64Val(42);
  wasm_global_set(var_global, &right);
  wasm_global_get(var_global, &got);
  EXPECT_EQ(42, got.of.i64);

  wasm_global_delete(const_global);
  wasm_global_delete(var_global);
  wasm_globaltype_delete(const_type);
  wasm_globaltype_delete(var_type);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
}

TEST(APIWasmCUnitTest, GlobalNewChecksKind) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);

  wasm_globaltype_t *gtype =
      wasm_globaltype_new(wasm_valtype_new(WASM_I64), WASM_VAR);
  wasm_val_t wrong_f64 = f64Val(1.0);
  wasm_global_t *global = wasm_global_new(store, gtype, &wrong_f64);
  EXPECT_EQ(nullptr, global);
  wasm_global_delete(global);
  wasm_val_t wrong_i32 = i32Val(-1);
  global = wasm_global_new(store, gtype, &wrong_i32);
  EXPECT_EQ(nullptr, global);
  wasm_global_delete(global);

  wasm_val_t right = i64Val(7);
  global = wasm_global_new(store, gtype, &right);
  ASSERT_NE(nullptr, global);
  wasm_val_t got{};
  wasm_global_get(global, &got);
  EXPECT_EQ(WASM_I64, got.kind);
  EXPECT_EQ(7, got.of.i64);

  wasm_global_delete(global);
  wasm_globaltype_delete(gtype);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
}

TEST(APIWasmCUnitTest, FuncCallChecksArguments) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);

  wasm_functype_t *ftype = wasm_functype_new_1_1(wasm_valtype_new(WASM_I64),
                                                 wasm_valtype_new(WASM_I64));
  wasm_func_t *func = wasm_func_new(
      store, ftype,
      [](const wasm_val_vec_t *args, wasm_val_vec_t *results) -> wasm_trap_t * {
        results->data[0] = args->data[0];
        return nullptr;
      });
  wasm_functype_delete(ftype);
  ASSERT_NE(nullptr, func);
  wasm_val_t data[2] = {i32Val(-1), i64Val(2)};
  wasm_val_t res = i64Val(0);
  wasm_val_vec_t args = {1, data};
  wasm_val_vec_t results = {1, &res};

  // An argument of another kind.
  wasm_trap_t *trap = wasm_func_call(func, &args, &results);
  EXPECT_NE(nullptr, trap);
  wasm_trap_delete(trap);
  data[0] = f64Val(1.0);
  trap = wasm_func_call(func, &args, &results);
  EXPECT_NE(nullptr, trap);
  wasm_trap_delete(trap);

  // Too many and too few arguments.
  data[0] = i64Val(1);
  args.size = 2;
  trap = wasm_func_call(func, &args, &results);
  EXPECT_NE(nullptr, trap);
  wasm_trap_delete(trap);
  args.size = 0;
  trap = wasm_func_call(func, &args, &results);
  EXPECT_NE(nullptr, trap);
  wasm_trap_delete(trap);
  trap = wasm_func_call(func, nullptr, &results);
  EXPECT_NE(nullptr, trap);
  wasm_trap_delete(trap);
  EXPECT_EQ(0, res.of.i64);

  data[0] = i64Val(-1);
  args.size = 1;
  EXPECT_EQ(nullptr, wasm_func_call(func, &args, &results));
  EXPECT_EQ(WASM_I64, res.kind);
  EXPECT_EQ(-1, res.of.i64);

  wasm_func_delete(func);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
}

TEST(APIWasmCUnitTest, HostFuncChecksResults) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);

  wasm_functype_t *ftype = wasm_functype_new_0_1(wasm_valtype_new(WASM_I64));
  wasm_func_t *func = wasm_func_new(
      store, ftype,
      [](const wasm_val_vec_t *, wasm_val_vec_t *results) -> wasm_trap_t * {
        results->data[0] = f64Val(1.0);
        return nullptr;
      });
  wasm_functype_delete(ftype);
  ASSERT_NE(nullptr, func);
  wasm_val_vec_t args = WASM_EMPTY_VEC;
  wasm_val_t res = i64Val(0);
  wasm_val_vec_t results = {1, &res};
  wasm_trap_t *trap = wasm_func_call(func, &args, &results);
  EXPECT_NE(nullptr, trap);
  wasm_trap_delete(trap);
  wasm_func_delete(func);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
}

TEST(APIWasmCUnitTest, Table) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);

  wasm_limits_t limits = {1, 5};
  wasm_tabletype_t *ttype =
      wasm_tabletype_new(wasm_valtype_new(WASM_EXTERNREF), &limits);
  wasm_table_t *table = wasm_table_new(store, ttype, nullptr);
  ASSERT_NE(nullptr, table);
  wasm_table_t *table_fin = wasm_table_new(store, ttype, nullptr);
  ASSERT_NE(nullptr, table_fin);

  // type.
  wasm_tabletype_t *got_type = wasm_table_type(table);
  ASSERT_NE(nullptr, got_type);
  EXPECT_EQ(WASM_EXTERNREF,
            wasm_valtype_kind(wasm_tabletype_element(got_type)));
  wasm_tabletype_delete(got_type);
  EXPECT_EQ(nullptr, wasm_table_type(nullptr));

  // size.
  EXPECT_EQ(1U, wasm_table_size(table));
  EXPECT_EQ(0U, wasm_table_size(nullptr));

  // get / set with a foreign ref.
  EXPECT_EQ(nullptr, wasm_table_get(table, 0));
  EXPECT_EQ(nullptr, wasm_table_get(nullptr, 0));
  wasm_foreign_t *foreign = wasm_foreign_new(store);
  ASSERT_NE(nullptr, foreign);
  wasm_ref_t *foreign_ref = wasm_foreign_as_ref(foreign);
  EXPECT_TRUE(wasm_table_set(table, 0, foreign_ref));
  EXPECT_FALSE(wasm_table_set(nullptr, 0, foreign_ref));
  EXPECT_FALSE(wasm_table_set(table, 100, foreign_ref));
  wasm_ref_t *got_ref = wasm_table_get(table, 0);
  EXPECT_NE(nullptr, got_ref);
  wasm_ref_delete(got_ref);

  // grow.
  EXPECT_TRUE(wasm_table_grow(table, 1, nullptr));
  EXPECT_EQ(2U, wasm_table_size(table));
  EXPECT_FALSE(wasm_table_grow(nullptr, 1, nullptr));

  // grow: the table size limit of the engine applies.
  wasm_limits_t limits_nomax = {1, wasm_limits_max_default};
  wasm_tabletype_t *ttype_nomax =
      wasm_tabletype_new(wasm_valtype_new(WASM_EXTERNREF), &limits_nomax);
  wasm_table_t *table_nomax = wasm_table_new(store, ttype_nomax, nullptr);
  ASSERT_NE(nullptr, table_nomax);
  EXPECT_FALSE(wasm_table_grow(table_nomax, 10000000, nullptr));
  EXPECT_EQ(1U, wasm_table_size(table_nomax));
  wasm_table_delete(table_nomax);
  wasm_tabletype_delete(ttype_nomax);

  // A rejected set or grow does not box its reference. A box would take the
  // slot that was released last.
  {
    auto *Heap = WasmEdge::Runtime::RefHeap::getGlobal();
    ASSERT_NE(nullptr, Heap);
    int Before = 0;
    int After = 0;
    auto BoxBefore = Heap->boxExtern(&Before);
    ASSERT_TRUE(BoxBefore);
    Heap->unboxExtern(&Before);
    wasm_foreign_t *unboxed = wasm_foreign_new(store);
    ASSERT_NE(nullptr, unboxed);
    wasm_ref_t *unboxed_ref = wasm_foreign_as_ref(unboxed);
    EXPECT_FALSE(wasm_table_set(table, 100, unboxed_ref));
    EXPECT_TRUE(wasm_table_grow(table, 0, unboxed_ref));
    EXPECT_FALSE(wasm_table_grow(table, 10, unboxed_ref));
    EXPECT_EQ(2U, wasm_table_size(table));
    auto BoxAfter = Heap->boxExtern(&After);
    ASSERT_TRUE(BoxAfter);
    EXPECT_EQ(static_cast<uint32_t>(*BoxAfter),
              static_cast<uint32_t>(*BoxBefore));
    EXPECT_NE(*BoxAfter, *BoxBefore);
    Heap->unboxExtern(&After);
    wasm_foreign_delete(unboxed);
  }

  // as_extern.
  wasm_extern_t *as_ext = wasm_table_as_extern(table);
  ASSERT_NE(nullptr, as_ext);
  EXPECT_EQ(WASM_EXTERN_TABLE, wasm_extern_kind(as_ext));
  EXPECT_EQ(table, wasm_extern_as_table(as_ext));
  EXPECT_EQ(nullptr, wasm_table_as_extern(nullptr));
  EXPECT_EQ(nullptr, wasm_extern_as_table(nullptr));
  const wasm_extern_t *as_ext_c = wasm_table_as_extern_const(table);
  EXPECT_EQ(table, wasm_extern_as_table_const(as_ext_c));

  WASM_DECLARE_REF_TEST(table, table, table_fin)

  // A funcref table takes only a function reference or null.
  wasm_tabletype_t *ftable_type =
      wasm_tabletype_new(wasm_valtype_new(WASM_FUNCREF), &limits);
  wasm_table_t *ftable = wasm_table_new(store, ftable_type, nullptr);
  ASSERT_NE(nullptr, ftable);
  wasm_functype_t *ftype = wasm_functype_new_0_0();
  wasm_func_t *func = wasm_func_new(store, ftype, trivialCallback);
  ASSERT_NE(nullptr, func);
  wasm_memorytype_t *mtype = wasm_memorytype_new(&limits);
  wasm_memory_t *memory = wasm_memory_new(store, mtype);
  ASSERT_NE(nullptr, memory);
  EXPECT_FALSE(wasm_table_set(ftable, 0, foreign_ref));
  EXPECT_FALSE(wasm_table_set(ftable, 0, wasm_memory_as_ref(memory)));
  EXPECT_FALSE(wasm_table_set(ftable, 0, wasm_table_as_ref(table)));
  EXPECT_EQ(nullptr, wasm_table_get(ftable, 0));
  EXPECT_FALSE(wasm_table_grow(ftable, 1, wasm_memory_as_ref(memory)));
  EXPECT_EQ(1U, wasm_table_size(ftable));
  EXPECT_TRUE(wasm_table_set(ftable, 0, wasm_func_as_ref(func)));
  wasm_ref_t *got_func = wasm_table_get(ftable, 0);
  ASSERT_NE(nullptr, got_func);
  EXPECT_NE(nullptr, wasm_ref_as_func(got_func));
  wasm_ref_delete(got_func);
  EXPECT_TRUE(wasm_table_grow(ftable, 1, wasm_func_as_ref(func)));
  EXPECT_EQ(2U, wasm_table_size(ftable));
  wasm_memory_delete(memory);
  wasm_memorytype_delete(mtype);
  wasm_func_delete(func);
  wasm_functype_delete(ftype);
  wasm_table_delete(ftable);
  wasm_tabletype_delete(ftable_type);

  wasm_tabletype_delete(ttype);
  wasm_foreign_delete(foreign);

  // wasm-c-api does not define wasm_table_vec_t, so no vec ops here.

  WASM_DECLARE_OWN_TEST(table, table)
  wasm_store_delete(store);
  wasm_engine_delete(engine);
  EXPECT_TRUE(true);
}

TEST(APIWasmCUnitTest, Memory) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);

  wasm_limits_t limits = {1, 2};
  wasm_memorytype_t *mtype = wasm_memorytype_new(&limits);
  wasm_memory_t *memory = wasm_memory_new(store, mtype);
  ASSERT_NE(nullptr, memory);
  wasm_memory_t *memory_fin = wasm_memory_new(store, mtype);
  ASSERT_NE(nullptr, memory_fin);

  // type.
  wasm_memorytype_t *got_type = wasm_memory_type(memory);
  ASSERT_NE(nullptr, got_type);
  EXPECT_EQ(1U, wasm_memorytype_limits(got_type)->min);
  EXPECT_EQ(2U, wasm_memorytype_limits(got_type)->max);
  wasm_memorytype_delete(got_type);
  EXPECT_EQ(nullptr, wasm_memory_type(nullptr));

  // data / size / data_size.
  EXPECT_NE(nullptr, wasm_memory_data(memory));
  EXPECT_EQ(nullptr, wasm_memory_data(nullptr));
  EXPECT_EQ(1U, wasm_memory_size(memory));
  EXPECT_EQ(0U, wasm_memory_size(nullptr));
  EXPECT_EQ(0x10000U, wasm_memory_data_size(memory));
  EXPECT_EQ(0U, wasm_memory_data_size(nullptr));

  // grow: 1 -> 2 pages succeeds, 2 -> 3 (over max) fails.
  EXPECT_TRUE(wasm_memory_grow(memory, 1));
  EXPECT_EQ(2U, wasm_memory_size(memory));
  EXPECT_EQ(0x20000U, wasm_memory_data_size(memory));
  EXPECT_FALSE(wasm_memory_grow(memory, 1));
  EXPECT_FALSE(wasm_memory_grow(nullptr, 1));

  // as_extern.
  wasm_extern_t *as_ext = wasm_memory_as_extern(memory);
  ASSERT_NE(nullptr, as_ext);
  EXPECT_EQ(WASM_EXTERN_MEMORY, wasm_extern_kind(as_ext));
  EXPECT_EQ(memory, wasm_extern_as_memory(as_ext));
  EXPECT_EQ(nullptr, wasm_memory_as_extern(nullptr));
  EXPECT_EQ(nullptr, wasm_extern_as_memory(nullptr));
  const wasm_extern_t *as_ext_c = wasm_memory_as_extern_const(memory);
  EXPECT_EQ(memory, wasm_extern_as_memory_const(as_ext_c));

  WASM_DECLARE_REF_TEST(memory, memory, memory_fin)

  wasm_memorytype_delete(mtype);

  // wasm-c-api does not define wasm_memory_vec_t, so no vec ops here.

  WASM_DECLARE_OWN_TEST(memory, memory)
  wasm_store_delete(store);
  wasm_engine_delete(engine);
  EXPECT_TRUE(true);
}

TEST(APIWasmCUnitTest, Instance) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);

  wasm_byte_vec_t bin;
  wasm_byte_vec_new(&bin, MinimalModuleBin.size(), MinimalModuleBin.data());
  wasm_module_t *module = wasm_module_new(store, &bin);
  wasm_byte_vec_delete(&bin);
  ASSERT_NE(nullptr, module);

  wasm_extern_vec_t empty_imports = WASM_EMPTY_VEC;

  // wasm_instance_new null guards.
  EXPECT_EQ(nullptr,
            wasm_instance_new(nullptr, module, &empty_imports, nullptr));
  EXPECT_EQ(nullptr,
            wasm_instance_new(store, nullptr, &empty_imports, nullptr));

  wasm_instance_t *instance =
      wasm_instance_new(store, module, &empty_imports, nullptr);
  ASSERT_NE(nullptr, instance);
  wasm_extern_vec_t nodata_imports = {1, nullptr};
  wasm_instance_t *instance_nodata =
      wasm_instance_new(store, module, &nodata_imports, nullptr);
  ASSERT_NE(nullptr, instance_nodata);
  wasm_instance_delete(instance_nodata);
  wasm_instance_t *instance_fin =
      wasm_instance_new(store, module, &empty_imports, nullptr);
  ASSERT_NE(nullptr, instance_fin);

  // exports yields an empty vec for (module).
  wasm_extern_vec_t exports;
  wasm_instance_exports(instance, &exports);
  EXPECT_EQ(0U, exports.size);
  wasm_extern_vec_delete(&exports);
  wasm_instance_exports(nullptr, &exports);
  EXPECT_EQ(0U, exports.size);
  EXPECT_EQ(nullptr, exports.data);
  wasm_instance_exports(instance, nullptr);

  WASM_DECLARE_REF_TEST(instance, instance, instance_fin)

  // wasm-c-api does not define wasm_instance_vec_t, so no vec ops here.

  WASM_DECLARE_OWN_TEST(instance, instance)
  wasm_module_delete(module);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
  EXPECT_TRUE(true);
}

TEST(APIWasmCUnitTest, InstanceExportsTag) {
  // (module
  //   (func (export "f") (result i32) (i32.const 42))
  //   (table (export "tbl") 1 funcref)
  //   (memory (export "mem") 1)
  //   (tag (export "t") (param i32))
  //   (global (export "g") i32 (i32.const 9)))
  const std::array<uint8_t, 82> wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x09, 0x02, 0x60,
      0x00, 0x01, 0x7f, 0x60, 0x01, 0x7f, 0x00, 0x03, 0x02, 0x01, 0x00, 0x04,
      0x04, 0x01, 0x70, 0x00, 0x01, 0x05, 0x03, 0x01, 0x00, 0x01, 0x0d, 0x03,
      0x01, 0x00, 0x01, 0x06, 0x06, 0x01, 0x7f, 0x00, 0x41, 0x09, 0x0b, 0x07,
      0x19, 0x05, 0x01, 0x66, 0x00, 0x00, 0x03, 0x74, 0x62, 0x6c, 0x01, 0x00,
      0x03, 0x6d, 0x65, 0x6d, 0x02, 0x00, 0x01, 0x74, 0x04, 0x00, 0x01, 0x67,
      0x03, 0x00, 0x0a, 0x06, 0x01, 0x04, 0x00, 0x41, 0x2a, 0x0b};

  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);
  wasm_byte_vec_t bin;
  wasm_byte_vec_new(&bin, wasm.size(),
                    reinterpret_cast<const wasm_byte_t *>(wasm.data()));
  wasm_module_t *module = wasm_module_new(store, &bin);
  wasm_byte_vec_delete(&bin);
  ASSERT_NE(nullptr, module);

  wasm_extern_vec_t no_imports = WASM_EMPTY_VEC;
  wasm_instance_t *instance =
      wasm_instance_new(store, module, &no_imports, nullptr);
  ASSERT_NE(nullptr, instance);

  wasm_extern_vec_t exports;
  wasm_instance_exports(instance, &exports);
  ASSERT_EQ(5U, exports.size);
  ASSERT_NE(nullptr, exports.data);

  EXPECT_EQ(WASM_EXTERN_FUNC, wasm_extern_kind(exports.data[0]));
  EXPECT_EQ(WASM_EXTERN_TABLE, wasm_extern_kind(exports.data[1]));
  EXPECT_EQ(WASM_EXTERN_MEMORY, wasm_extern_kind(exports.data[2]));
  EXPECT_EQ(WASM_EXTERN_TAG, wasm_extern_kind(exports.data[3]));
  EXPECT_EQ(WASM_EXTERN_GLOBAL, wasm_extern_kind(exports.data[4]));

  wasm_func_t *func = wasm_extern_as_func(exports.data[0]);
  ASSERT_NE(nullptr, func);
  wasm_val_t func_res = i32Val(0);
  wasm_val_vec_t no_args = WASM_EMPTY_VEC;
  wasm_val_vec_t results = {1, &func_res};
  EXPECT_EQ(nullptr, wasm_func_call(func, &no_args, &results));
  EXPECT_EQ(42, func_res.of.i32);

  EXPECT_NE(nullptr, wasm_extern_as_table(exports.data[1]));
  EXPECT_NE(nullptr, wasm_extern_as_memory(exports.data[2]));

  wasm_extern_t *tag_ext = exports.data[3];

  wasm_externtype_t *tag_ext_type = wasm_extern_type(tag_ext);
  ASSERT_NE(nullptr, tag_ext_type);
  EXPECT_EQ(WASM_EXTERN_TAG, wasm_externtype_kind(tag_ext_type));
  const wasm_tagtype_t *tag_type =
      wasm_externtype_as_tagtype_const(tag_ext_type);
  ASSERT_NE(nullptr, tag_type);
  const wasm_functype_t *tag_ftype = wasm_tagtype_functype(tag_type);
  ASSERT_NE(nullptr, tag_ftype);
  ASSERT_EQ(1U, wasm_functype_params(tag_ftype)->size);
  EXPECT_EQ(WASM_I32,
            wasm_valtype_kind(wasm_functype_params(tag_ftype)->data[0]));
  EXPECT_EQ(0U, wasm_functype_results(tag_ftype)->size);
  wasm_externtype_delete(tag_ext_type);

  wasm_extern_t *tag_copy = wasm_extern_copy(tag_ext);
  ASSERT_NE(nullptr, tag_copy);
  EXPECT_TRUE(wasm_extern_same(tag_ext, tag_copy));
  wasm_ref_t *tag_ref = wasm_extern_as_ref(tag_ext);
  ASSERT_NE(nullptr, tag_ref);
  EXPECT_EQ(tag_ext, wasm_ref_as_extern(tag_ref));
  wasm_extern_delete(tag_copy);

  wasm_global_t *global = wasm_extern_as_global(exports.data[4]);
  ASSERT_NE(nullptr, global);
  wasm_val_t glob_val = i32Val(0);
  wasm_global_get(global, &glob_val);
  EXPECT_EQ(WASM_I32, glob_val.kind);
  EXPECT_EQ(9, glob_val.of.i32);

  wasm_extern_vec_delete(&exports);
  wasm_instance_delete(instance);
  wasm_module_delete(module);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
}

TEST(APIWasmCUnitTest, InstanceImports) {
  // (module
  //   (type $h (func (param f64) (result f64)))
  //   (import "m" "host" (func $host (type $h)))
  //   (import "m" "tab" (table 2 funcref))
  //   (import "m" "mem" (memory 1))
  //   (import "m" "glob" (global f64))
  //   (func (export "call") (param f64) (result f64)
  //     (call $host (local.get 0)))
  //   (func (export "call_tab") (param f64) (result f64)
  //     (call_indirect (type $h) (local.get 0) (i32.const 1)))
  //   (func (export "mem_size") (result i32) (memory.size))
  //   (func (export "glob") (result f64) (global.get 0)))
  const std::array<uint8_t, 163> wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0e, 0x03, 0x60,
      0x01, 0x7c, 0x01, 0x7c, 0x60, 0x00, 0x01, 0x7f, 0x60, 0x00, 0x01, 0x7c,
      0x02, 0x27, 0x04, 0x01, 0x6d, 0x04, 0x68, 0x6f, 0x73, 0x74, 0x00, 0x00,
      0x01, 0x6d, 0x03, 0x74, 0x61, 0x62, 0x01, 0x70, 0x00, 0x02, 0x01, 0x6d,
      0x03, 0x6d, 0x65, 0x6d, 0x02, 0x00, 0x01, 0x01, 0x6d, 0x04, 0x67, 0x6c,
      0x6f, 0x62, 0x03, 0x7c, 0x00, 0x03, 0x05, 0x04, 0x00, 0x00, 0x01, 0x02,
      0x07, 0x25, 0x04, 0x04, 0x63, 0x61, 0x6c, 0x6c, 0x00, 0x01, 0x08, 0x63,
      0x61, 0x6c, 0x6c, 0x5f, 0x74, 0x61, 0x62, 0x00, 0x02, 0x08, 0x6d, 0x65,
      0x6d, 0x5f, 0x73, 0x69, 0x7a, 0x65, 0x00, 0x03, 0x04, 0x67, 0x6c, 0x6f,
      0x62, 0x00, 0x04, 0x0a, 0x1c, 0x04, 0x06, 0x00, 0x20, 0x00, 0x10, 0x00,
      0x0b, 0x09, 0x00, 0x20, 0x00, 0x41, 0x01, 0x11, 0x00, 0x00, 0x0b, 0x04,
      0x00, 0x3f, 0x00, 0x0b, 0x04, 0x00, 0x23, 0x00, 0x0b, 0x00, 0x14, 0x04,
      0x6e, 0x61, 0x6d, 0x65, 0x01, 0x07, 0x01, 0x00, 0x04, 0x68, 0x6f, 0x73,
      0x74, 0x04, 0x04, 0x01, 0x00, 0x01, 0x68};

  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);
  wasm_byte_vec_t bin;
  wasm_byte_vec_new(&bin, wasm.size(),
                    reinterpret_cast<const wasm_byte_t *>(wasm.data()));
  wasm_module_t *module = wasm_module_new(store, &bin);
  wasm_byte_vec_delete(&bin);
  ASSERT_NE(nullptr, module);

  // The host function doubles its argument.
  wasm_functype_t *ftype = wasm_functype_new_1_1(wasm_valtype_new(WASM_F64),
                                                 wasm_valtype_new(WASM_F64));
  wasm_func_t *host = wasm_func_new(
      store, ftype,
      [](const wasm_val_vec_t *args, wasm_val_vec_t *results) -> wasm_trap_t * {
        results->data[0] = f64Val(args->data[0].of.f64 * 2);
        return nullptr;
      });
  wasm_functype_delete(ftype);
  ASSERT_NE(nullptr, host);
  // Every element of the table is the host function.
  wasm_limits_t tab_limits = {2, wasm_limits_max_default};
  wasm_tabletype_t *ttype =
      wasm_tabletype_new(wasm_valtype_new(WASM_FUNCREF), &tab_limits);
  wasm_table_t *table = wasm_table_new(store, ttype, wasm_func_as_ref(host));
  wasm_tabletype_delete(ttype);
  ASSERT_NE(nullptr, table);
  wasm_limits_t mem_limits = {1, wasm_limits_max_default};
  wasm_memorytype_t *mtype = wasm_memorytype_new(&mem_limits);
  wasm_memory_t *memory = wasm_memory_new(store, mtype);
  wasm_memorytype_delete(mtype);
  ASSERT_NE(nullptr, memory);
  wasm_globaltype_t *gtype =
      wasm_globaltype_new(wasm_valtype_new(WASM_F64), WASM_CONST);
  wasm_val_t init = f64Val(2.5);
  wasm_global_t *global = wasm_global_new(store, gtype, &init);
  wasm_globaltype_delete(gtype);
  ASSERT_NE(nullptr, global);

  // Fewer imports than the module has, and an import that is null.
  wasm_extern_t *externs[4] = {
      wasm_func_as_extern(host), wasm_table_as_extern(table),
      wasm_memory_as_extern(memory), wasm_global_as_extern(global)};
  wasm_extern_vec_t few = {3, externs};
  EXPECT_EQ(nullptr, wasm_instance_new(store, module, &few, nullptr));
  wasm_extern_t *holes[4] = {externs[0], nullptr, externs[2], externs[3]};
  wasm_extern_vec_t holed = {4, holes};
  EXPECT_EQ(nullptr, wasm_instance_new(store, module, &holed, nullptr));

  wasm_extern_vec_t imports = {4, externs};
  wasm_instance_t *instance =
      wasm_instance_new(store, module, &imports, nullptr);
  ASSERT_NE(nullptr, instance);
  wasm_extern_vec_t exports;
  wasm_instance_exports(instance, &exports);
  ASSERT_EQ(4U, exports.size);

  // The imported function, called directly and through the table.
  wasm_val_t arg = f64Val(1.5);
  wasm_val_t res = f64Val(0.0);
  wasm_val_vec_t args = {1, &arg};
  wasm_val_vec_t results = {1, &res};
  EXPECT_EQ(nullptr, wasm_func_call(wasm_extern_as_func(exports.data[0]), &args,
                                    &results));
  EXPECT_EQ(WASM_F64, res.kind);
  EXPECT_DOUBLE_EQ(3.0, res.of.f64);
  res = f64Val(0.0);
  EXPECT_EQ(nullptr, wasm_func_call(wasm_extern_as_func(exports.data[1]), &args,
                                    &results));
  EXPECT_EQ(WASM_F64, res.kind);
  EXPECT_DOUBLE_EQ(3.0, res.of.f64);

  // The imported memory and the imported global.
  wasm_val_vec_t none = WASM_EMPTY_VEC;
  res = i32Val(0);
  EXPECT_EQ(nullptr, wasm_func_call(wasm_extern_as_func(exports.data[2]), &none,
                                    &results));
  EXPECT_EQ(WASM_I32, res.kind);
  EXPECT_EQ(1, res.of.i32);
  res = f64Val(0.0);
  EXPECT_EQ(nullptr, wasm_func_call(wasm_extern_as_func(exports.data[3]), &none,
                                    &results));
  EXPECT_EQ(WASM_F64, res.kind);
  EXPECT_DOUBLE_EQ(2.5, res.of.f64);

  wasm_extern_vec_delete(&exports);
  wasm_instance_delete(instance);
  wasm_global_delete(global);
  wasm_memory_delete(memory);
  wasm_table_delete(table);
  wasm_func_delete(host);
  wasm_module_delete(module);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
}

TEST(APIWasmCUnitTest, Extern) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);

  // Build one of each extern kind.
  wasm_functype_t *ftype = wasm_functype_new_0_0();
  wasm_func_t *f = wasm_func_new(store, ftype, trivialCallback);
  wasm_func_t *f_fin = wasm_func_new(store, ftype, trivialCallback);
  wasm_functype_delete(ftype);

  wasm_globaltype_t *gtype =
      wasm_globaltype_new(wasm_valtype_new(WASM_I32), WASM_VAR);
  wasm_val_t initv = i32Val(0);
  wasm_global_t *g = wasm_global_new(store, gtype, &initv);
  wasm_globaltype_delete(gtype);

  wasm_limits_t tlimits = {1, 5};
  wasm_tabletype_t *ttype =
      wasm_tabletype_new(wasm_valtype_new(WASM_EXTERNREF), &tlimits);
  wasm_table_t *t = wasm_table_new(store, ttype, nullptr);
  wasm_tabletype_delete(ttype);

  wasm_limits_t mlimits = {1, 2};
  wasm_memorytype_t *mtype = wasm_memorytype_new(&mlimits);
  wasm_memory_t *m = wasm_memory_new(store, mtype);
  wasm_memorytype_delete(mtype);

  // Cross-conversion grid: kind + round-trip.
  wasm_extern_t *ef = wasm_func_as_extern(f);
  wasm_extern_t *ef_fin = wasm_func_as_extern(f_fin);
  wasm_extern_t *eg = wasm_global_as_extern(g);
  wasm_extern_t *et = wasm_table_as_extern(t);
  wasm_extern_t *em = wasm_memory_as_extern(m);
  EXPECT_EQ(WASM_EXTERN_FUNC, wasm_extern_kind(ef));
  EXPECT_EQ(WASM_EXTERN_GLOBAL, wasm_extern_kind(eg));
  EXPECT_EQ(WASM_EXTERN_TABLE, wasm_extern_kind(et));
  EXPECT_EQ(WASM_EXTERN_MEMORY, wasm_extern_kind(em));
  EXPECT_EQ(WASM_EXTERN_FUNC, wasm_extern_kind(nullptr));
  EXPECT_EQ(f, wasm_extern_as_func(ef));
  EXPECT_EQ(g, wasm_extern_as_global(eg));
  EXPECT_EQ(t, wasm_extern_as_table(et));
  EXPECT_EQ(m, wasm_extern_as_memory(em));

  // Const variants.
  const wasm_extern_t *cef = wasm_func_as_extern_const(f);
  const wasm_extern_t *ceg = wasm_global_as_extern_const(g);
  const wasm_extern_t *cet = wasm_table_as_extern_const(t);
  const wasm_extern_t *cem = wasm_memory_as_extern_const(m);
  EXPECT_EQ(f, wasm_extern_as_func_const(cef));
  EXPECT_EQ(g, wasm_extern_as_global_const(ceg));
  EXPECT_EQ(t, wasm_extern_as_table_const(cet));
  EXPECT_EQ(m, wasm_extern_as_memory_const(cem));

  // Null guards on every cast.
  EXPECT_EQ(nullptr, wasm_func_as_extern(nullptr));
  EXPECT_EQ(nullptr, wasm_global_as_extern(nullptr));
  EXPECT_EQ(nullptr, wasm_table_as_extern(nullptr));
  EXPECT_EQ(nullptr, wasm_memory_as_extern(nullptr));
  EXPECT_EQ(nullptr, wasm_extern_as_func(nullptr));
  EXPECT_EQ(nullptr, wasm_extern_as_global(nullptr));
  EXPECT_EQ(nullptr, wasm_extern_as_table(nullptr));
  EXPECT_EQ(nullptr, wasm_extern_as_memory(nullptr));
  EXPECT_EQ(nullptr, wasm_func_as_extern_const(nullptr));
  EXPECT_EQ(nullptr, wasm_global_as_extern_const(nullptr));
  EXPECT_EQ(nullptr, wasm_table_as_extern_const(nullptr));
  EXPECT_EQ(nullptr, wasm_memory_as_extern_const(nullptr));
  EXPECT_EQ(nullptr, wasm_extern_as_func_const(nullptr));
  EXPECT_EQ(nullptr, wasm_extern_as_global_const(nullptr));
  EXPECT_EQ(nullptr, wasm_extern_as_table_const(nullptr));
  EXPECT_EQ(nullptr, wasm_extern_as_memory_const(nullptr));

  // wasm_extern_type returns the right kind for each.
  wasm_externtype_t *etf = wasm_extern_type(ef);
  wasm_externtype_t *etg = wasm_extern_type(eg);
  wasm_externtype_t *ett = wasm_extern_type(et);
  wasm_externtype_t *etm = wasm_extern_type(em);
  EXPECT_EQ(WASM_EXTERN_FUNC, wasm_externtype_kind(etf));
  EXPECT_EQ(WASM_EXTERN_GLOBAL, wasm_externtype_kind(etg));
  EXPECT_EQ(WASM_EXTERN_TABLE, wasm_externtype_kind(ett));
  EXPECT_EQ(WASM_EXTERN_MEMORY, wasm_externtype_kind(etm));
  wasm_externtype_delete(etf);
  wasm_externtype_delete(etg);
  wasm_externtype_delete(ett);
  wasm_externtype_delete(etm);

  WASM_DECLARE_REF_TEST(extern, ef, ef_fin)
  EXPECT_EQ(nullptr, wasm_extern_type(nullptr));

  // WASM_DECLARE_VEC_TEST takes ownership of vals[i], so pass copies to avoid
  // double-freeing f/g/t/m.
  wasm_extern_t *exts[4] = {wasm_func_as_extern(wasm_func_copy(f)),
                            wasm_global_as_extern(wasm_global_copy(g)),
                            wasm_table_as_extern(wasm_table_copy(t)),
                            wasm_memory_as_extern(wasm_memory_copy(m))};
  wasm_extern_vec_t out, copy;
  WASM_DECLARE_VEC_TEST(extern, 4, exts, out, copy)
  WASM_DECLARE_VEC_DEL_TEST(extern, out, copy)

  // Clean up the originals.
  wasm_memory_delete(m);
  wasm_table_delete(t);
  wasm_global_delete(g);
  wasm_func_delete(f);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
  EXPECT_TRUE(true);
}

TEST(APIWasmCUnitTest, Ref) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);

  // Lift a wasm_foreign_t to a wasm_ref_t and exercise the generic ref API.
  wasm_foreign_t *foreign = wasm_foreign_new(store);
  ASSERT_NE(nullptr, foreign);
  wasm_ref_t *ref = wasm_foreign_as_ref(foreign);
  ASSERT_NE(nullptr, ref);
  wasm_foreign_t *foreign_fin = wasm_foreign_new(store);
  ASSERT_NE(nullptr, foreign_fin);
  wasm_ref_t *ref_fin = wasm_foreign_as_ref(foreign_fin);
  ASSERT_NE(nullptr, ref_fin);

  WASM_DECLARE_REF_BASE_TEST(ref, ref, ref_fin)

  // wasm_ref_delete null guard.
  wasm_ref_delete(nullptr);

  wasm_foreign_delete(foreign);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
  EXPECT_TRUE(true);
}

TEST(APIWasmCUnitTest, UnsupportedType) {
  // (module
  //   (func (export "f") (result v128) (v128.const i64x2 0 0))
  //   (global (export "g") (mut v128) (v128.const i64x2 0 0))
  //   (table (export "t") 1 anyref)
  //   (func (export "ok") (result i32) (i32.const 1))
  //   (tag (export "t_v128") (param v128)))
  const std::array<uint8_t, 121> wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0d, 0x03,
      0x60, 0x00, 0x01, 0x7b, 0x60, 0x00, 0x01, 0x7f, 0x60, 0x01, 0x7b,
      0x00, 0x03, 0x03, 0x02, 0x00, 0x01, 0x04, 0x04, 0x01, 0x6e, 0x00,
      0x01, 0x0d, 0x03, 0x01, 0x00, 0x02, 0x06, 0x16, 0x01, 0x7b, 0x01,
      0xfd, 0x0c, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0b, 0x07, 0x1b, 0x05,
      0x01, 0x66, 0x00, 0x00, 0x01, 0x67, 0x03, 0x00, 0x01, 0x74, 0x01,
      0x00, 0x02, 0x6f, 0x6b, 0x00, 0x01, 0x06, 0x74, 0x5f, 0x76, 0x31,
      0x32, 0x38, 0x04, 0x00, 0x0a, 0x1b, 0x02, 0x14, 0x00, 0xfd, 0x0c,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x0b, 0x04, 0x00, 0x41, 0x01, 0x0b};

  // Kinds outside the wasm C API enums are rejected on construction.
  EXPECT_EQ(nullptr, wasm_valtype_new(77));
  EXPECT_EQ(nullptr, wasm_globaltype_new(wasm_valtype_new(WASM_I32), 5));
  wasm_limits_t limits = {1, 1};
  EXPECT_EQ(nullptr, wasm_tabletype_new(wasm_valtype_new(WASM_I32), &limits));
  wasm_valtype_t *null_types[1] = {nullptr};
  wasm_valtype_vec_t null_elem, no_types;
  wasm_valtype_vec_new(&null_elem, 1, null_types);
  wasm_valtype_vec_new_empty(&no_types);
  EXPECT_EQ(nullptr, wasm_functype_new(&null_elem, &no_types));
  EXPECT_EQ(nullptr, wasm_functype_new(&no_types, &null_elem));
  wasm_valtype_vec_delete(&null_elem);
  wasm_val_t bad_val = i32Val(0);
  bad_val.kind = 77;
  wasm_val_vec_t bad_vec;
  wasm_val_vec_new(&bad_vec, 1, &bad_val);
  ASSERT_EQ(1U, bad_vec.size);
  EXPECT_EQ(WASM_EXTERNREF, bad_vec.data[0].kind);
  EXPECT_EQ(nullptr, bad_vec.data[0].of.ref);
  wasm_val_vec_delete(&bad_vec);

  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);
  wasm_byte_vec_t bin;
  wasm_byte_vec_new(&bin, wasm.size(),
                    reinterpret_cast<const wasm_byte_t *>(wasm.data()));
  wasm_module_t *module = wasm_module_new(store, &bin);
  wasm_byte_vec_delete(&bin);
  ASSERT_NE(nullptr, module);

  // Export types the wasm C API cannot express come back without a type.
  wasm_exporttype_vec_t exptypes, exptypes_copy;
  wasm_module_exports(module, &exptypes);
  ASSERT_EQ(5U, exptypes.size);
  EXPECT_EQ(nullptr, wasm_exporttype_type(exptypes.data[0]));
  EXPECT_EQ(nullptr, wasm_exporttype_type(exptypes.data[1]));
  EXPECT_EQ(nullptr, wasm_exporttype_type(exptypes.data[2]));
  EXPECT_NE(nullptr, wasm_exporttype_type(exptypes.data[3]));
  EXPECT_EQ(nullptr, wasm_exporttype_type(exptypes.data[4]));
  wasm_exporttype_vec_copy(&exptypes_copy, &exptypes);
  ASSERT_EQ(5U, exptypes_copy.size);
  EXPECT_EQ(nullptr, wasm_exporttype_type(exptypes_copy.data[0]));
  EXPECT_NE(nullptr, wasm_exporttype_type(exptypes_copy.data[3]));
  EXPECT_EQ(nullptr, wasm_exporttype_type(exptypes_copy.data[4]));
  wasm_exporttype_vec_delete(&exptypes_copy);
  wasm_exporttype_vec_delete(&exptypes);

  wasm_extern_vec_t no_imports = WASM_EMPTY_VEC;
  wasm_instance_t *instance =
      wasm_instance_new(store, module, &no_imports, nullptr);
  ASSERT_NE(nullptr, instance);
  wasm_extern_vec_t exports;
  wasm_instance_exports(instance, &exports);
  ASSERT_EQ(5U, exports.size);
  wasm_func_t *func = wasm_extern_as_func(exports.data[0]);
  wasm_global_t *global = wasm_extern_as_global(exports.data[1]);
  wasm_table_t *table = wasm_extern_as_table(exports.data[2]);
  wasm_func_t *func_ok = wasm_extern_as_func(exports.data[3]);
  EXPECT_EQ(WASM_EXTERN_TAG, wasm_extern_kind(exports.data[4]));
  EXPECT_EQ(nullptr, wasm_extern_type(exports.data[4]));

  // A function with a v128 result has no type and traps when called.
  EXPECT_EQ(nullptr, wasm_extern_type(exports.data[0]));
  EXPECT_EQ(nullptr, wasm_func_type(func));
  wasm_val_t res = i32Val(0);
  wasm_val_vec_t no_args = WASM_EMPTY_VEC;
  wasm_val_vec_t results = {1, &res};
  wasm_trap_t *trap = wasm_func_call(func, &no_args, &results);
  EXPECT_NE(nullptr, trap);
  wasm_trap_delete(trap);
  EXPECT_EQ(nullptr, wasm_func_call(func_ok, &no_args, &results));
  EXPECT_EQ(WASM_I32, res.kind);
  EXPECT_EQ(1, res.of.i32);

  // A v128 global has no type, reads as a null reference, and ignores writes.
  EXPECT_EQ(nullptr, wasm_global_type(global));
  wasm_val_t got = i32Val(1);
  wasm_global_get(global, &got);
  EXPECT_EQ(WASM_EXTERNREF, got.kind);
  EXPECT_EQ(nullptr, got.of.ref);
  wasm_val_t to_set = i32Val(1);
  wasm_global_set(global, &to_set);

  // An anyref table has no type and hands out no element.
  EXPECT_EQ(nullptr, wasm_table_type(table));
  EXPECT_EQ(nullptr, wasm_table_get(table, 0));
  EXPECT_FALSE(wasm_table_set(table, 0, nullptr));

  wasm_extern_vec_delete(&exports);
  wasm_instance_delete(instance);
  wasm_module_delete(module);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
}

int32_t callFuncRef(const wasm_val_t &val) {
  if (val.kind != WASM_FUNCREF || val.of.ref == nullptr) {
    return -1;
  }
  wasm_val_t res = i32Val(0);
  wasm_val_vec_t no_args = WASM_EMPTY_VEC;
  wasm_val_vec_t results = {1, &res};
  wasm_trap_t *trap =
      wasm_func_call(wasm_ref_as_func(val.of.ref), &no_args, &results);
  if (trap) {
    wasm_trap_delete(trap);
    return -2;
  }
  return res.of.i32;
}

wasm_trap_t *funcRefCallback(void *env, const wasm_val_vec_t *args,
                             wasm_val_vec_t *results) {
  *static_cast<int32_t *>(env) = callFuncRef(args->data[0]);
  wasm_val_copy(&results->data[0], &args->data[0]);
  return nullptr;
}

wasm_trap_t *nineCallback(const wasm_val_vec_t *, wasm_val_vec_t *results) {
  results->data[0] = i32Val(9);
  return nullptr;
}

TEST(APIWasmCUnitTest, FuncRef) {
  // (module
  //   (type $s (struct))
  //   (type $i (func (result i32)))
  //   (type $f (func (param funcref) (result funcref)))
  //   (import "env" "cb" (func $cb (type $f)))
  //   (table $tt 1 (ref null $i))
  //   (table $nt 1 (ref $i) (ref.func $seven))
  //   (global $g (mut funcref) (ref.null func))
  //   (global $tg (mut (ref null $i)) (ref.null $i))
  //   (global $ng (mut (ref $i)) (ref.func $seven))
  //   (func $seven (type $i) (i32.const 7))
  //   (func $get (result funcref) (ref.func $seven))
  //   (func $null (result funcref) (ref.null func))
  //   (func $id (type $f) (local.get 0))
  //   (func $pass (type $f) (call $cb (local.get 0)))
  //   (func $typed (result (ref null $i)) (ref.func $seven))
  //   (func $struct (result (ref null $s)) (struct.new $s))
  //   (func $typed_id (param (ref null $i)) (result (ref null $i))
  //     (local.get 0))
  //   (elem declare func $seven)
  //   (export "seven" (func $seven))
  //   (export "g" (global $g))
  //   (export "get" (func $get))
  //   (export "null" (func $null))
  //   (export "id" (func $id))
  //   (export "pass" (func $pass))
  //   (export "typed" (func $typed))
  //   (export "struct" (func $struct))
  //   (export "typed_id" (func $typed_id))
  //   (export "tt" (table $tt))
  //   (export "nt" (table $nt))
  //   (export "tg" (global $tg))
  //   (export "ng" (global $ng)))
  const std::array<uint8_t, 243> wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x21, 0x07, 0x5f,
      0x00, 0x60, 0x00, 0x01, 0x7f, 0x60, 0x01, 0x70, 0x01, 0x70, 0x60, 0x00,
      0x01, 0x70, 0x60, 0x00, 0x01, 0x63, 0x01, 0x60, 0x00, 0x01, 0x63, 0x00,
      0x60, 0x01, 0x63, 0x01, 0x01, 0x63, 0x01, 0x02, 0x0a, 0x01, 0x03, 0x65,
      0x6e, 0x76, 0x02, 0x63, 0x62, 0x00, 0x02, 0x03, 0x09, 0x08, 0x01, 0x03,
      0x03, 0x02, 0x02, 0x04, 0x05, 0x06, 0x04, 0x0e, 0x02, 0x63, 0x01, 0x00,
      0x01, 0x40, 0x00, 0x64, 0x01, 0x00, 0x01, 0xd2, 0x01, 0x0b, 0x06, 0x12,
      0x03, 0x70, 0x01, 0xd0, 0x70, 0x0b, 0x63, 0x01, 0x01, 0xd0, 0x01, 0x0b,
      0x64, 0x01, 0x01, 0xd2, 0x01, 0x0b, 0x07, 0x56, 0x0d, 0x05, 0x73, 0x65,
      0x76, 0x65, 0x6e, 0x00, 0x01, 0x01, 0x67, 0x03, 0x00, 0x03, 0x67, 0x65,
      0x74, 0x00, 0x02, 0x04, 0x6e, 0x75, 0x6c, 0x6c, 0x00, 0x03, 0x02, 0x69,
      0x64, 0x00, 0x04, 0x04, 0x70, 0x61, 0x73, 0x73, 0x00, 0x05, 0x05, 0x74,
      0x79, 0x70, 0x65, 0x64, 0x00, 0x06, 0x06, 0x73, 0x74, 0x72, 0x75, 0x63,
      0x74, 0x00, 0x07, 0x08, 0x74, 0x79, 0x70, 0x65, 0x64, 0x5f, 0x69, 0x64,
      0x00, 0x08, 0x02, 0x74, 0x74, 0x01, 0x00, 0x02, 0x6e, 0x74, 0x01, 0x01,
      0x02, 0x74, 0x67, 0x03, 0x01, 0x02, 0x6e, 0x67, 0x03, 0x02, 0x09, 0x05,
      0x01, 0x03, 0x00, 0x01, 0x01, 0x0a, 0x2c, 0x08, 0x04, 0x00, 0x41, 0x07,
      0x0b, 0x04, 0x00, 0xd2, 0x01, 0x0b, 0x04, 0x00, 0xd0, 0x70, 0x0b, 0x04,
      0x00, 0x20, 0x00, 0x0b, 0x06, 0x00, 0x20, 0x00, 0x10, 0x00, 0x0b, 0x04,
      0x00, 0xd2, 0x01, 0x0b, 0x05, 0x00, 0xfb, 0x00, 0x00, 0x0b, 0x04, 0x00,
      0x20, 0x00, 0x0b};

  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);
  wasm_byte_vec_t bin;
  wasm_byte_vec_new(&bin, wasm.size(),
                    reinterpret_cast<const wasm_byte_t *>(wasm.data()));
  wasm_module_t *module = wasm_module_new(store, &bin);
  wasm_byte_vec_delete(&bin);
  ASSERT_NE(nullptr, module);

  int32_t seen = 0;
  wasm_functype_t *cb_type = wasm_functype_new_1_1(
      wasm_valtype_new(WASM_FUNCREF), wasm_valtype_new(WASM_FUNCREF));
  wasm_func_t *cb =
      wasm_func_new_with_env(store, cb_type, funcRefCallback, &seen, nullptr);
  wasm_functype_delete(cb_type);
  ASSERT_NE(nullptr, cb);
  wasm_functype_t *nine_type =
      wasm_functype_new_0_1(wasm_valtype_new(WASM_I32));
  wasm_func_t *nine = wasm_func_new(store, nine_type, nineCallback);
  wasm_functype_delete(nine_type);
  ASSERT_NE(nullptr, nine);
  wasm_extern_t *import_data[1] = {wasm_func_as_extern(cb)};
  wasm_extern_vec_t imports = {1, import_data};
  wasm_instance_t *instance =
      wasm_instance_new(store, module, &imports, nullptr);
  ASSERT_NE(nullptr, instance);
  wasm_extern_vec_t exports;
  wasm_instance_exports(instance, &exports);
  ASSERT_EQ(13U, exports.size);
  wasm_func_t *func_seven = wasm_extern_as_func(exports.data[0]);
  wasm_global_t *global = wasm_extern_as_global(exports.data[1]);
  wasm_func_t *func_get = wasm_extern_as_func(exports.data[2]);
  wasm_func_t *func_null = wasm_extern_as_func(exports.data[3]);
  wasm_func_t *func_id = wasm_extern_as_func(exports.data[4]);
  wasm_func_t *func_pass = wasm_extern_as_func(exports.data[5]);
  wasm_func_t *func_typed = wasm_extern_as_func(exports.data[6]);
  wasm_func_t *func_struct = wasm_extern_as_func(exports.data[7]);
  wasm_func_t *func_typed_id = wasm_extern_as_func(exports.data[8]);
  wasm_table_t *table_typed = wasm_extern_as_table(exports.data[9]);
  wasm_table_t *table_nonnull = wasm_extern_as_table(exports.data[10]);
  wasm_global_t *global_typed = wasm_extern_as_global(exports.data[11]);
  wasm_global_t *global_nonnull = wasm_extern_as_global(exports.data[12]);

  wasm_val_t arg = initVal();
  wasm_val_t res = i32Val(0);
  wasm_val_vec_t no_args = WASM_EMPTY_VEC;
  wasm_val_vec_t args = {1, &arg};
  wasm_val_vec_t results = {1, &res};

  // A funcref result is a callable function reference owned by the caller.
  EXPECT_EQ(nullptr, wasm_func_call(func_get, &no_args, &results));
  EXPECT_EQ(WASM_FUNCREF, res.kind);
  ASSERT_NE(nullptr, res.of.ref);
  EXPECT_EQ(7, callFuncRef(res));
  wasm_ref_t *kept = wasm_ref_copy(res.of.ref);
  wasm_val_delete(&res);
  EXPECT_EQ(nullptr,
            wasm_func_call(wasm_ref_as_func(kept), &no_args, &results));
  EXPECT_EQ(7, res.of.i32);
  wasm_ref_delete(kept);

  // A null funcref result keeps the kind.
  res = i32Val(0);
  EXPECT_EQ(nullptr, wasm_func_call(func_null, &no_args, &results));
  EXPECT_EQ(WASM_FUNCREF, res.kind);
  EXPECT_EQ(nullptr, res.of.ref);

  // A typed function reference result is a function reference.
  res = i32Val(0);
  EXPECT_EQ(nullptr, wasm_func_call(func_typed, &no_args, &results));
  EXPECT_EQ(7, callFuncRef(res));
  wasm_val_delete(&res);

  // A struct reference result is not handed out as a function.
  res = i32Val(0);
  EXPECT_EQ(nullptr, wasm_func_call(func_struct, &no_args, &results));
  EXPECT_EQ(WASM_FUNCREF, res.kind);
  EXPECT_EQ(nullptr, res.of.ref);

  // A funcref argument round-trips, whichever reference kind carries it.
  arg.kind = WASM_FUNCREF;
  arg.of.ref = wasm_func_as_ref(func_seven);
  res = i32Val(0);
  EXPECT_EQ(nullptr, wasm_func_call(func_id, &args, &results));
  EXPECT_EQ(7, callFuncRef(res));
  wasm_val_delete(&res);
  arg.kind = WASM_EXTERNREF;
  res = i32Val(0);
  EXPECT_EQ(nullptr, wasm_func_call(func_id, &args, &results));
  EXPECT_EQ(7, callFuncRef(res));
  wasm_val_delete(&res);

  // A reference that is not a function becomes a null funcref.
  arg.kind = WASM_FUNCREF;
  arg.of.ref = wasm_global_as_ref(global);
  res = i32Val(0);
  EXPECT_EQ(nullptr, wasm_func_call(func_id, &args, &results));
  EXPECT_EQ(WASM_FUNCREF, res.kind);
  EXPECT_EQ(nullptr, res.of.ref);
  arg.of.ref = nullptr;
  res = i32Val(0);
  EXPECT_EQ(nullptr, wasm_func_call(func_id, &args, &results));
  EXPECT_EQ(WASM_FUNCREF, res.kind);
  EXPECT_EQ(nullptr, res.of.ref);

  // A typed function reference argument takes a function of a matching type.
  arg.of.ref = wasm_func_as_ref(func_seven);
  res = i32Val(0);
  EXPECT_EQ(nullptr, wasm_func_call(func_typed_id, &args, &results));
  EXPECT_EQ(7, callFuncRef(res));
  wasm_val_delete(&res);
  arg.of.ref = wasm_func_as_ref(nine);
  res = i32Val(0);
  EXPECT_EQ(nullptr, wasm_func_call(func_typed_id, &args, &results));
  EXPECT_EQ(9, callFuncRef(res));
  wasm_val_delete(&res);
  arg.of.ref = wasm_func_as_ref(func_get);
  res = i32Val(0);
  EXPECT_EQ(nullptr, wasm_func_call(func_typed_id, &args, &results));
  EXPECT_EQ(WASM_FUNCREF, res.kind);
  EXPECT_EQ(nullptr, res.of.ref);
  arg.of.ref = wasm_func_as_ref(cb);
  res = i32Val(0);
  EXPECT_EQ(nullptr, wasm_func_call(func_typed_id, &args, &results));
  EXPECT_EQ(WASM_FUNCREF, res.kind);
  EXPECT_EQ(nullptr, res.of.ref);

  // A host function receives the funcref and can return it.
  arg.of.ref = wasm_func_as_ref(func_seven);
  res = i32Val(0);
  EXPECT_EQ(nullptr, wasm_func_call(func_pass, &args, &results));
  EXPECT_EQ(7, seen);
  EXPECT_EQ(7, callFuncRef(res));
  wasm_val_delete(&res);
  arg.of.ref = nullptr;
  res = i32Val(0);
  EXPECT_EQ(nullptr, wasm_func_call(func_pass, &args, &results));
  EXPECT_EQ(-1, seen);
  EXPECT_EQ(WASM_FUNCREF, res.kind);
  EXPECT_EQ(nullptr, res.of.ref);

  // A funcref global reads and writes function references.
  wasm_val_t got = i32Val(0);
  wasm_global_get(global, &got);
  EXPECT_EQ(WASM_FUNCREF, got.kind);
  EXPECT_EQ(nullptr, got.of.ref);
  arg.of.ref = wasm_func_as_ref(func_seven);
  wasm_global_set(global, &arg);
  wasm_global_get(global, &got);
  EXPECT_EQ(7, callFuncRef(got));
  wasm_val_delete(&got);

  // A typed table takes a function of a matching type or null.
  EXPECT_TRUE(wasm_table_set(table_typed, 0, wasm_func_as_ref(nine)));
  EXPECT_FALSE(wasm_table_set(table_typed, 0, wasm_func_as_ref(func_get)));
  EXPECT_FALSE(wasm_table_grow(table_typed, 1, wasm_func_as_ref(func_get)));
  EXPECT_EQ(1U, wasm_table_size(table_typed));
  got.kind = WASM_FUNCREF;
  got.of.ref = wasm_table_get(table_typed, 0);
  EXPECT_EQ(9, callFuncRef(got));
  wasm_val_delete(&got);
  EXPECT_TRUE(wasm_table_set(table_typed, 0, nullptr));
  EXPECT_EQ(nullptr, wasm_table_get(table_typed, 0));

  // A non-nullable table takes no null.
  EXPECT_FALSE(wasm_table_set(table_nonnull, 0, nullptr));
  EXPECT_FALSE(wasm_table_grow(table_nonnull, 1, nullptr));
  EXPECT_EQ(1U, wasm_table_size(table_nonnull));
  got.kind = WASM_FUNCREF;
  got.of.ref = wasm_table_get(table_nonnull, 0);
  EXPECT_EQ(7, callFuncRef(got));
  wasm_val_delete(&got);
  EXPECT_TRUE(wasm_table_grow(table_nonnull, 1, wasm_func_as_ref(nine)));
  EXPECT_EQ(2U, wasm_table_size(table_nonnull));

  // A non-nullable global takes no null, nor a function turned into null.
  arg.of.ref = nullptr;
  wasm_global_set(global_nonnull, &arg);
  wasm_global_get(global_nonnull, &got);
  EXPECT_EQ(7, callFuncRef(got));
  wasm_val_delete(&got);
  arg.of.ref = wasm_func_as_ref(func_get);
  wasm_global_set(global_nonnull, &arg);
  wasm_global_get(global_nonnull, &got);
  EXPECT_EQ(7, callFuncRef(got));
  wasm_val_delete(&got);

  // A typed global takes a function of a matching type.
  arg.of.ref = wasm_func_as_ref(nine);
  wasm_global_set(global_typed, &arg);
  wasm_global_get(global_typed, &got);
  EXPECT_EQ(9, callFuncRef(got));
  wasm_val_delete(&got);
  arg.of.ref = wasm_func_as_ref(func_seven);
  wasm_global_set(global_typed, &arg);
  wasm_global_get(global_typed, &got);
  EXPECT_EQ(7, callFuncRef(got));
  wasm_val_delete(&got);

  // A value vector keeps the funcref kind.
  wasm_val_vec_t vec, vec_copy;
  wasm_val_vec_new(&vec, 1, &arg);
  ASSERT_EQ(1U, vec.size);
  EXPECT_EQ(7, callFuncRef(vec.data[0]));
  wasm_val_vec_copy(&vec_copy, &vec);
  ASSERT_EQ(1U, vec_copy.size);
  EXPECT_EQ(7, callFuncRef(vec_copy.data[0]));
  wasm_val_vec_delete(&vec_copy);
  wasm_val_vec_delete(&vec);

  wasm_extern_vec_delete(&exports);
  wasm_instance_delete(instance);
  wasm_func_delete(nine);
  wasm_func_delete(cb);
  wasm_module_delete(module);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
}

wasm_trap_t *returnEnvCallback(void *env, const wasm_val_vec_t *,
                               wasm_val_vec_t *results) {
  wasm_val_copy(&results->data[0], static_cast<const wasm_val_t *>(env));
  return nullptr;
}

wasm_trap_t *returnArgCallback(const wasm_val_vec_t *args,
                               wasm_val_vec_t *results) {
  wasm_val_copy(&results->data[0], &args->data[0]);
  return nullptr;
}

TEST(APIWasmCUnitTest, RefTypeTakesEitherRefKind) {
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);
  wasm_functype_t *nine_type =
      wasm_functype_new_0_1(wasm_valtype_new(WASM_I32));
  wasm_func_t *nine = wasm_func_new(store, nine_type, nineCallback);
  wasm_functype_delete(nine_type);
  ASSERT_NE(nullptr, nine);

  wasm_val_t val = i32Val(0);
  wasm_val_t res = i32Val(0);
  wasm_val_vec_t no_args = WASM_EMPTY_VEC;
  wasm_val_vec_t args = {1, &val};
  wasm_val_vec_t results = {1, &res};

  // WASM_REF_VAL and WASM_INIT_VAL carry the WASM_EXTERNREF kind.
  const wasm_valkind_t kinds[] = {WASM_FUNCREF, WASM_EXTERNREF};
  wasm_ref_t *const refs[] = {wasm_func_as_ref(nine), nullptr};
  for (wasm_valkind_t type : kinds) {
    wasm_functype_t *id_type =
        wasm_functype_new_1_1(wasm_valtype_new(type), wasm_valtype_new(type));
    wasm_func_t *func_id = wasm_func_new(store, id_type, returnArgCallback);
    wasm_functype_delete(id_type);
    ASSERT_NE(nullptr, func_id);
    wasm_functype_t *get_type = wasm_functype_new_0_1(wasm_valtype_new(type));
    wasm_func_t *func_get = wasm_func_new_with_env(
        store, get_type, returnEnvCallback, &val, nullptr);
    wasm_functype_delete(get_type);
    ASSERT_NE(nullptr, func_get);
    wasm_globaltype_t *gtype =
        wasm_globaltype_new(wasm_valtype_new(type), WASM_VAR);
    val.kind = type;
    val.of.ref = nullptr;
    wasm_global_t *set_global = wasm_global_new(store, gtype, &val);
    ASSERT_NE(nullptr, set_global);

    auto check = [&](wasm_ref_t *ref) {
      EXPECT_EQ(type, res.kind);
      if (!ref) {
        EXPECT_EQ(nullptr, res.of.ref);
      } else if (type == WASM_FUNCREF) {
        EXPECT_EQ(9, callFuncRef(res));
      } else {
        EXPECT_TRUE(wasm_ref_same(ref, res.of.ref));
      }
      wasm_val_delete(&res);
      res = i32Val(0);
    };

    for (wasm_valkind_t kind : kinds) {
      for (wasm_ref_t *ref : refs) {
        val.kind = kind;
        val.of.ref = ref;
        EXPECT_EQ(nullptr, wasm_func_call(func_id, &args, &results));
        check(ref);
        EXPECT_EQ(nullptr, wasm_func_call(func_get, &no_args, &results));
        check(ref);
        wasm_global_t *new_global = wasm_global_new(store, gtype, &val);
        ASSERT_NE(nullptr, new_global);
        wasm_global_get(new_global, &res);
        check(ref);
        wasm_global_delete(new_global);
        // Start from the other value, so an ignored set is seen.
        wasm_val_t other = val;
        other.kind = type;
        other.of.ref = ref ? nullptr : wasm_func_as_ref(nine);
        wasm_global_set(set_global, &other);
        wasm_global_set(set_global, &val);
        wasm_global_get(set_global, &res);
        check(ref);
      }
    }

    // A number is not a reference.
    val.kind = type;
    val.of.ref = wasm_func_as_ref(nine);
    wasm_global_set(set_global, &val);
    val = i64Val(1);
    wasm_trap_t *trap = wasm_func_call(func_id, &args, &results);
    EXPECT_NE(nullptr, trap);
    wasm_trap_delete(trap);
    trap = wasm_func_call(func_get, &no_args, &results);
    EXPECT_NE(nullptr, trap);
    wasm_trap_delete(trap);
    EXPECT_EQ(nullptr, wasm_global_new(store, gtype, &val));
    wasm_global_set(set_global, &val);
    wasm_global_get(set_global, &res);
    check(wasm_func_as_ref(nine));

    wasm_global_delete(set_global);
    wasm_globaltype_delete(gtype);
    wasm_func_delete(func_get);
    wasm_func_delete(func_id);
  }

  wasm_func_delete(nine);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
}

TEST(APIWasmCUnitTest, Val) {
  wasm_val_t vals[4] = {
      i32Val(42),
      i64Val(123456789LL),
      f32Val(3.14f),
      f64Val(2.718281828),
  };

  wasm_val_vec_t in_vec;
  wasm_val_vec_new(&in_vec, 4, vals);
  EXPECT_EQ(4U, in_vec.size);
  ASSERT_NE(nullptr, in_vec.data);

  wasm_val_vec_t copy_vec;
  wasm_val_vec_new_empty(&copy_vec);

  // Null checks.
  wasm_val_vec_copy(nullptr, nullptr);
  wasm_val_vec_copy(nullptr, &in_vec);
  wasm_val_vec_copy(&copy_vec, nullptr);
  EXPECT_EQ(0U, copy_vec.size);
  wasm_val_vec_t nodata_vec = {4, nullptr};
  wasm_val_vec_copy(&copy_vec, &nodata_vec);
  EXPECT_EQ(0U, copy_vec.size);
  EXPECT_EQ(nullptr, copy_vec.data);
  wasm_val_vec_new(&nodata_vec, 4, nullptr);
  EXPECT_EQ(0U, nodata_vec.size);
  EXPECT_EQ(nullptr, nodata_vec.data);

  // Perform copy.
  wasm_val_vec_copy(&copy_vec, &in_vec);
  EXPECT_EQ(in_vec.size, copy_vec.size);
  ASSERT_NE(nullptr, copy_vec.data);

  // Verify input vector is not corrupted.
  EXPECT_EQ(WASM_I32, in_vec.data[0].kind);
  EXPECT_EQ(42, in_vec.data[0].of.i32);
  EXPECT_EQ(WASM_I64, in_vec.data[1].kind);
  EXPECT_EQ(123456789LL, in_vec.data[1].of.i64);
  EXPECT_EQ(WASM_F32, in_vec.data[2].kind);
  EXPECT_FLOAT_EQ(3.14f, in_vec.data[2].of.f32);
  EXPECT_EQ(WASM_F64, in_vec.data[3].kind);
  EXPECT_DOUBLE_EQ(2.718281828, in_vec.data[3].of.f64);

  // Verify copied vector has identical values.
  EXPECT_EQ(WASM_I32, copy_vec.data[0].kind);
  EXPECT_EQ(42, copy_vec.data[0].of.i32);
  EXPECT_EQ(WASM_I64, copy_vec.data[1].kind);
  EXPECT_EQ(123456789LL, copy_vec.data[1].of.i64);
  EXPECT_EQ(WASM_F32, copy_vec.data[2].kind);
  EXPECT_FLOAT_EQ(3.14f, copy_vec.data[2].of.f32);
  EXPECT_EQ(WASM_F64, copy_vec.data[3].kind);
  EXPECT_DOUBLE_EQ(2.718281828, copy_vec.data[3].of.f64);

  wasm_val_vec_delete(&in_vec);
  wasm_val_vec_delete(&copy_vec);

  // Single val copy test.
  wasm_val_t val_src = i32Val(100);
  wasm_val_t val_dst;
  wasm_val_copy(&val_dst, &val_src);
  EXPECT_EQ(WASM_I32, val_dst.kind);
  EXPECT_EQ(100, val_dst.of.i32);
  wasm_val_delete(&val_src);
  wasm_val_delete(&val_dst);
}

TEST(APIWasmCUnitTest, ForeignBoxGivesNull) {
  // Test an external reference that the other API reads. Neither API gets the
  // host pointer of a box of the other one.
  //
  //   1.  The C API reads the box of a wasm_ref_t, also after the store is
  //       gone.
  //   2.  The Wasm C API reads a box with the tag of the C API.
  using WasmEdge::ExternTag;
  using WasmEdge::RefVariant;
  wasm_engine_t *engine = wasm_engine_new();
  wasm_store_t *store = wasm_store_new(engine);
  const wasm_limits_t limits = {1, 2};
  wasm_tabletype_t *type =
      wasm_tabletype_new(wasm_valtype_new(WASM_EXTERNREF), &limits);
  wasm_foreign_t *foreign = wasm_foreign_new(store);
  wasm_ref_t *ref = wasm_foreign_as_ref(foreign);
  wasm_table_t *table = wasm_table_new(store, type, ref);
  ASSERT_NE(nullptr, table);

  // The table has the box with the tag of the Wasm C API.
  const auto Box = RefVariant::tryMakeExtern(ref, ExternTag::WasmCAPI);
  const auto Other = RefVariant::tryMakeExtern(ref);
  ASSERT_TRUE(Box && Other);
  EXPECT_NE(Box->getOffset(), Other->getOffset());
  auto *const Raw = reinterpret_cast<WasmEdge::Runtime::ExternBox *>(
      WasmEdge::Runtime::RefHeap::getGlobal()->getHeader(Box->getOffset()) + 1);
  const auto GetEntry = [table, ref] {
    wasm_ref_t *const got = wasm_table_get(table, 0);
    const bool Same = got != nullptr && wasm_ref_same(got, ref);
    EXPECT_EQ(got != nullptr, Same);
    wasm_ref_delete(got);
    return Same;
  };
  EXPECT_TRUE(GetEntry());

  // 2.
  Raw->Tag = ExternTag::Default;
  EXPECT_FALSE(GetEntry());
  Raw->Tag = ExternTag::WasmCAPI;
  EXPECT_TRUE(GetEntry());

  // 1.
  const auto Read = [](RefVariant Ref) {
    int Object = 0;
    WasmEdge_Value Val = WasmEdge_ValueGenExternRef(&Object);
    EXPECT_EQ(WasmEdge_ValueGetExternRef(Val), &Object);
    const uint64_t Word = Ref.getOffset();
    std::memcpy(&Val.Value, &Word, sizeof(Word));
    return WasmEdge_ValueGetExternRef(Val);
  };
  EXPECT_EQ(Read(*Other), ref);
  EXPECT_EQ(Read(*Box), nullptr);
  EXPECT_EQ(Box->getExternHost(), nullptr);
  const void *const Address = ref;
  wasm_table_delete(table);
  wasm_foreign_delete(foreign);
  wasm_tabletype_delete(type);
  wasm_store_delete(store);
  wasm_engine_delete(engine);
  EXPECT_EQ(Read(*Box), nullptr);
  EXPECT_EQ(Box->getExternHost(ExternTag::WasmCAPI), nullptr);
  EXPECT_EQ(Read(*Other), Address);
  RefVariant::releaseExtern(Address);
  EXPECT_EQ(Read(*Other), nullptr);
}

} // namespace

GTEST_API_ int main(int argc, char **argv) {
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
