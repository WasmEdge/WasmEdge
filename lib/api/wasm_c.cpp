// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include <algorithm>
#include <map>
#include <optional>
#include <type_traits>
#include <unordered_map>

#include "common/configure.h"
#include "common/errcode.h"
#include "common/span.h"

#include "ast/module.h"
#include "executor/executor.h"
#include "loader/loader.h"
#include "runtime/escape.h"
#include "runtime/storemgr.h"
#include "validator/validator.h"

// When building the library on Windows, align WASM_API_EXTERN with
// WASMEDGE_CAPI_EXPORT so that declarations and definitions have
// the same linkage attribute.
#if defined(_WIN32) && !defined(__MINGW32__) &&                                \
    defined(WASMEDGE_COMPILE_LIBRARY)
#define WASM_API_EXTERN __declspec(dllexport)
#endif

// Suppress deprecated-copy-with-dtor warnings from thirdparty headers
// triggered by dllexport forcing instantiation of implicit operators.
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-copy-with-dtor"
#endif

#include "wasm.h"
#include "wasm.hh"

#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#include "wasmedge/wasmedge.h"

#ifndef OWN
#define OWN
#endif

struct wasm_tag_t;

namespace {

// Make wasm::own<wasm::ValType> from WasmEdge::ValType (ref type). Returns
// nullptr for the types the wasm C API cannot express.
wasm::own<wasm::ValType>
make_reftype_from_wasmedge(const WasmEdge::ValType &vt) {
  if (vt.isFuncRefType()) {
    return wasm::ValType::make(wasm::ValKind::FUNCREF);
  } else if (vt.isExternRefType()) {
    return wasm::ValType::make(wasm::ValKind::EXTERNREF);
  }
  return nullptr;
}

// Make wasm::own<wasm::ValType> from WasmEdge::ValType. Returns nullptr for
// the types the wasm C API cannot express.
wasm::own<wasm::ValType>
make_valtype_from_wasmedge(const WasmEdge::ValType &vt) {
  if (vt.isNumType()) {
    switch (vt.getCode()) {
    case WasmEdge::TypeCode::I32:
      return wasm::ValType::make(wasm::ValKind::I32);
    case WasmEdge::TypeCode::I64:
      return wasm::ValType::make(wasm::ValKind::I64);
    case WasmEdge::TypeCode::F32:
      return wasm::ValType::make(wasm::ValKind::F32);
    case WasmEdge::TypeCode::F64:
      return wasm::ValType::make(wasm::ValKind::F64);
    default:
      return nullptr;
    }
  }
  return make_reftype_from_wasmedge(vt);
}

// Whether a value of the kind can be used for the type. A reference type takes
// either reference kind, because WASM_REF_VAL, WASM_INIT_VAL, and the wasm::Val
// constructors only build the EXTERNREF kind.
bool is_valkind_matched(wasm::ValKind type, wasm::ValKind val) {
  if (wasm::is_ref(type)) {
    return val == wasm::ValKind::EXTERNREF || val == wasm::ValKind::FUNCREF;
  }
  return val == type;
}

// WasmEdge::ValMut to wasm::Mutability conversion.
wasm::Mutability conv_valmut_from_wasmedge(WasmEdge::ValMut mut) {
  return mut == WasmEdge::ValMut::Var ? wasm::Mutability::VAR
                                      : wasm::Mutability::CONST;
}

// wasm::ValType to WasmEdge::ValType conversion.
WasmEdge::ValType conv_valtype_to_wasmedge(wasm::ValKind vt) {
  switch (vt) {
  case wasm::ValKind::I32:
    return WasmEdge::ValType(WasmEdge::TypeCode::I32);
  case wasm::ValKind::I64:
    return WasmEdge::ValType(WasmEdge::TypeCode::I64);
  case wasm::ValKind::F32:
    return WasmEdge::ValType(WasmEdge::TypeCode::F32);
  case wasm::ValKind::F64:
    return WasmEdge::ValType(WasmEdge::TypeCode::F64);
  case wasm::ValKind::FUNCREF:
    return WasmEdge::ValType(WasmEdge::TypeCode::FuncRef);
  case wasm::ValKind::EXTERNREF:
    return WasmEdge::ValType(WasmEdge::TypeCode::ExternRef);
  default:
    assumingUnreachable();
  }
}

// wasm::ValKind to WasmEdge::ValType (ref type) conversion.
WasmEdge::ValType conv_reftype_to_wasmedge(wasm::ValKind vt) {
  switch (vt) {
  case wasm::ValKind::FUNCREF:
    return WasmEdge::ValType(WasmEdge::TypeCode::FuncRef);
  case wasm::ValKind::EXTERNREF:
    return WasmEdge::ValType(WasmEdge::TypeCode::ExternRef);
  default:
    assumingUnreachable();
  }
}

// wasm::Mutability to WasmEdge::ValMut conversion.
WasmEdge::ValMut conv_valmut_to_wasmedge(wasm::Mutability mut) {
  return mut == wasm::Mutability::VAR ? WasmEdge::ValMut::Var
                                      : WasmEdge::ValMut::Const;
}

// Make wasm::Limits from WasmEdge::AST::Limit.
wasm::Limits make_limits_from_wasmedge(const WasmEdge::AST::Limit &lm) {
  if (lm.hasMax()) {
    return wasm::Limits(static_cast<uint32_t>(lm.getMin()),
                        static_cast<uint32_t>(lm.getMax()));
  } else {
    return wasm::Limits(static_cast<uint32_t>(lm.getMin()));
  }
}

// Make wasm::own<wasm::FuncType> from WasmEdge::AST::FunctionType.
wasm::own<wasm::FuncType>
make_functype_from_wasmedge(const WasmEdge::AST::FunctionType &ft) {
  auto p = wasm::ownvec<wasm::ValType>::make_uninitialized(
      ft.getParamTypes().size());
  for (size_t i = 0; i < p.size(); ++i) {
    p[i] = make_valtype_from_wasmedge(ft.getParamTypes()[i]);
  }
  auto r = wasm::ownvec<wasm::ValType>::make_uninitialized(
      ft.getReturnTypes().size());
  for (size_t i = 0; i < r.size(); ++i) {
    r[i] = make_valtype_from_wasmedge(ft.getReturnTypes()[i]);
  }
  return wasm::FuncType::make(std::move(p), std::move(r));
}

// Make WasmEdge::AST::FunctionType from wasm::FuncType.
WasmEdge::AST::FunctionType make_functype_from_wasm(const wasm::FuncType &ft) {
  std::vector<WasmEdge::ValType> p(ft.params().size()), r(ft.results().size());
  for (size_t i = 0; i < p.size(); ++i) {
    p[i] = conv_valtype_to_wasmedge(ft.params()[i]->kind());
  }
  for (size_t i = 0; i < r.size(); ++i) {
    r[i] = conv_valtype_to_wasmedge(ft.results()[i]->kind());
  }
  return WasmEdge::AST::FunctionType(p, r);
}

// Make wasm::own<wasm::GlobalType> from WasmEdge::AST::GlobalType.
wasm::own<wasm::GlobalType>
make_globaltype_from_wasmedge(const WasmEdge::AST::GlobalType &gt) {
  return wasm::GlobalType::make(make_valtype_from_wasmedge(gt.getValType()),
                                conv_valmut_from_wasmedge(gt.getValMut()));
}

// Make wasm::own<wasm::TableType> from WasmEdge::AST::TableType.
wasm::own<wasm::TableType>
make_tabletype_from_wasmedge(const WasmEdge::AST::TableType &tt) {
  return wasm::TableType::make(make_reftype_from_wasmedge(tt.getRefType()),
                               make_limits_from_wasmedge(tt.getLimit()));
}

// Make wasm::own<wasm::MemoryType> from WasmEdge::AST::MemoryType.
wasm::own<wasm::MemoryType>
make_memorytype_from_wasmedge(const WasmEdge::AST::MemoryType &mt) {
  return wasm::MemoryType::make(make_limits_from_wasmedge(mt.getLimit()));
}

// Make wasm::own<wasm::TagType> from WasmEdge's tag-defining SubType.
wasm::own<wasm::TagType>
make_tagtype_from_wasmedge(const WasmEdge::AST::SubType &st) {
  if (st.getCompositeType().isFunc()) {
    return wasm::TagType::make(
        make_functype_from_wasmedge(st.getCompositeType().getFuncType()));
  }
  return wasm::TagType::make(wasm::FuncType::make());
}

// Tag of the boxes of this API. Another box does not hold a wasm::Ref.
constexpr auto kExternTag = WasmEdge::ExternTag::WasmCAPI;

// wasm_allocmgr_t: the allocation manager for the runtime objects.
struct wasm_allocmgr_t {
  // Entry for each tracked runtime object, storing refcount, destroyer,
  // and cached host info for type-safe cleanup in the destructor.
  struct ref_entry_t {
    size_t refcount;
    std::function<void(void *)> destroyer;
    void *info;
    void (*finalizer)(void *);
    // Releases the references that the object owns, or null.
    void (*releaser)(void *);
    // Set when an externref to the object has a box in the reference heap.
    bool boxed = false;
  };

  template <typename T, typename = void>
  struct has_release_refs : std::false_type {};
  template <typename T>
  struct has_release_refs<
      T, std::void_t<decltype(std::declval<T &>().release_refs())>>
      : std::true_type {};

  template <typename T>
  void link(
      T *target, void (*dest)(void *) = [](void *target) {
        delete static_cast<T *>(target);
      }) {
    auto it = entries.find(static_cast<void *>(target));
    if (it == entries.end()) {
      void (*releaser)(void *) = nullptr;
      if constexpr (has_release_refs<T>::value) {
        releaser = [](void *obj) { static_cast<T *>(obj)->release_refs(); };
      }
      entries.emplace(
          static_cast<void *>(target),
          ref_entry_t{1, dest, target->info, target->finalizer, releaser});
    } else {
      it->second.refcount += 1;
    }
  }

  // Release the box of `target` when the object is deleted.
  void mark_boxed(const void *target) noexcept {
    if (auto it = entries.find(const_cast<void *>(target));
        it != entries.end()) {
      it->second.boxed = true;
    }
  }

  template <typename T> void unlink(T *target) {
    if (closing) {
      return;
    }
    auto it = entries.find(static_cast<void *>(target));
    if (it != entries.end()) {
      it->second.refcount -= 1;
      if (it->second.refcount == 0) {
        // An externref that is still in use reads as null from here on, so
        // the finalizer cannot get the object back.
        if (it->second.boxed) {
          WasmEdge::RefVariant::releaseExtern(target, kExternTag);
        }
        if (target->finalizer) {
          target->finalizer(target->info);
        }
        // Erase the entry before calling the destroyer to prevent
        // re-entrance if the destructor chain calls unlink() again.
        auto dest = std::move(it->second.destroyer);
        entries.erase(it);
        dest(target);
      }
    }
  }

  ~wasm_allocmgr_t();

private:
  // Set while the destructor deletes the remaining objects. The destructor
  // deletes every object, so a release does nothing while it runs.
  bool closing = false;
  std::unordered_map<void *, ref_entry_t> entries;
  std::unordered_map<const WasmEdge::Runtime::Instance::FunctionInstance *,
                     void *>
      funcmap;
};

// Value conversion forward declaration.
inline wasm_val_t conv_cval_from_wasmedge(wasm::Store *,
                                          const WasmEdge::ValVariant &,
                                          const WasmEdge::ValType &);
inline wasm::Val conv_cppval_from_wasmedge(wasm::Store *,
                                           const WasmEdge::ValVariant &,
                                           const WasmEdge::ValType &);
inline std::optional<WasmEdge::ValVariant>
conv_cval_to_wasmedge(const wasm_val_t &, const WasmEdge::ValType &,
                      const WasmEdge::Runtime::Instance::ModuleInstance *);
inline std::optional<WasmEdge::ValVariant>
conv_cppval_to_wasmedge(const wasm::Val &, const WasmEdge::ValType &,
                        const WasmEdge::Runtime::Instance::ModuleInstance *);
inline wasm::Val conv_val_to_cpp(const wasm_val_t &);
inline wasm_val_t conv_val_to_c(const wasm::Val &);

// wasm_hostfunc_t: the wrapper to host function in wasm C/C++ API.
class wasm_hostfunc_t : public WasmEdge::Runtime::HostFunctionBase {
public:
  wasm_hostfunc_t(wasm::Store *s, const wasm::FuncType &ft,
                  wasm_func_callback_t cb)
      : WasmEdge::Runtime::HostFunctionBase(0), store(s),
        type(api_type_enum::C), env(nullptr), finalizer(nullptr) {
    callback.c = cb;
    DefType = WasmEdge::AST::SubType(make_functype_from_wasm(ft));
  }
  wasm_hostfunc_t(wasm::Store *s, const wasm::FuncType &ft,
                  wasm_func_callback_with_env_t cb, void *e,
                  void (*fin)(void *))
      : WasmEdge::Runtime::HostFunctionBase(0), store(s),
        type(api_type_enum::C_ENV), env(e), finalizer(fin) {
    callback.c_env = cb;
    DefType = WasmEdge::AST::SubType(make_functype_from_wasm(ft));
  }
  wasm_hostfunc_t(wasm::Store *s, const wasm::FuncType &ft,
                  wasm::Func::callback cb)
      : WasmEdge::Runtime::HostFunctionBase(0), store(s),
        type(api_type_enum::CPP), env(nullptr), finalizer(nullptr) {
    callback.cpp = cb;
    DefType = WasmEdge::AST::SubType(make_functype_from_wasm(ft));
  }
  wasm_hostfunc_t(wasm::Store *s, const wasm::FuncType &ft,
                  wasm::Func::callback_with_env cb, void *e,
                  void (*fin)(void *))
      : WasmEdge::Runtime::HostFunctionBase(0), store(s),
        type(api_type_enum::CPP_ENV), env(e), finalizer(fin) {
    callback.cpp_env = cb;
    DefType = WasmEdge::AST::SubType(make_functype_from_wasm(ft));
  }
  // Alias copy: share callback + env without the finalizer, used when
  // importing a host wasm_func_t into another instance.
  explicit wasm_hostfunc_t(const wasm_hostfunc_t &other)
      : WasmEdge::Runtime::HostFunctionBase(0), store(other.store),
        type(other.type), callback(other.callback), env(other.env),
        finalizer(nullptr) {
    DefType = other.DefType;
  }
  ~wasm_hostfunc_t() noexcept override {
    if (finalizer) {
      finalizer(env);
    }
  }

  WasmEdge::Expect<void>
  run(const WasmEdge::Runtime::CallingFrame &,
      WasmEdge::Span<const WasmEdge::ValVariant> Args,
      WasmEdge::Span<WasmEdge::ValVariant> Rets) override {
    auto &ptypes = getFuncType().getParamTypes();
    auto &rtypes = getFuncType().getReturnTypes();

    if (type == api_type_enum::C || type == api_type_enum::C_ENV) {
      // Prepare the arguments.
      std::vector<wasm_val_t> pdata(ptypes.size());
      std::vector<wasm_val_t> rdata(rtypes.size());
      wasm_val_vec_t params = {ptypes.size(), pdata.data()};
      wasm_val_vec_t returns = {rtypes.size(), rdata.data()};
      for (size_t i = 0; i < Args.size(); ++i) {
        params.data[i] = conv_cval_from_wasmedge(store, Args[i], ptypes[i]);
      }

      // Invocation.
      wasm_trap_t *trap = nullptr;
      if (callback.c) {
        if (type == api_type_enum::C) {
          trap = callback.c(&params, &returns);
        } else {
          trap = callback.c_env(env, &params, &returns);
        }
      }

      // Get the results.
      bool kinds_match = true;
      bool converted = true;
      if (!trap) {
        for (size_t i = 0; i < Rets.size(); ++i) {
          if (!is_valkind_matched(
                  make_valtype_from_wasmedge(rtypes[i])->kind(),
                  static_cast<wasm::ValKind>(returns.data[i].kind))) {
            kinds_match = false;
            break;
          }
          auto ret = conv_cval_to_wasmedge(returns.data[i], rtypes[i], nullptr);
          if (!ret) {
            converted = false;
            break;
          }
          if (rtypes[i].isRefType()) {
            // The wrapper of the reference can go before the call ends.
            WasmEdge::Runtime::markEscaped(ret->get<WasmEdge::RefVariant>(),
                                           nullptr);
          }
          Rets[i] = std::move(*ret);
        }
      }
      for (auto &param : pdata) {
        wasm_val_delete(&param);
      }
      if (trap) {
        wasm_trap_delete(trap);
        return Unexpect(WasmEdge::ErrCode::Value::HostFuncError);
      }
      if (!kinds_match) {
        return Unexpect(WasmEdge::ErrCode::Value::HostFuncError);
      }
      if (!converted) {
        return Unexpect(WasmEdge::ErrCode::Value::RefHeapFull);
      }
    } else {
      // Prepare the arguments.
      auto params = wasm::vec<wasm::Val>::make_uninitialized(ptypes.size());
      auto returns = wasm::vec<wasm::Val>::make_uninitialized(rtypes.size());
      for (size_t i = 0; i < Args.size(); ++i) {
        params[i] = conv_cppval_from_wasmedge(store, Args[i], ptypes[i]);
      }

      // Invocation.
      wasm::own<wasm::Trap> trap;
      if (callback.cpp) {
        if (type == api_type_enum::CPP) {
          trap = callback.cpp(params, returns);
        } else {
          trap = callback.cpp_env(env, params, returns);
        }
      }

      // Get the results.
      if (trap) {
        return Unexpect(WasmEdge::ErrCode::Value::HostFuncError);
      }
      for (size_t i = 0; i < Rets.size(); ++i) {
        if (!is_valkind_matched(make_valtype_from_wasmedge(rtypes[i])->kind(),
                                returns[i].kind())) {
          return Unexpect(WasmEdge::ErrCode::Value::HostFuncError);
        }
        auto ret = conv_cppval_to_wasmedge(returns[i], rtypes[i], nullptr);
        if (!ret) {
          return Unexpect(WasmEdge::ErrCode::Value::RefHeapFull);
        }
        if (rtypes[i].isRefType()) {
          // The end of `returns` can release the module of the reference.
          WasmEdge::Runtime::markEscaped(ret->get<WasmEdge::RefVariant>(),
                                         nullptr);
        }
        Rets[i] = std::move(*ret);
      }
    }
    return {};
  }

private:
  enum class api_type_enum { C, CPP, C_ENV, CPP_ENV };
  wasm::Store *store;
  api_type_enum type;
  union {
    wasm_func_callback_t c;
    wasm::Func::callback cpp;
    wasm_func_callback_with_env_t c_env;
    wasm::Func::callback_with_env cpp_env;
  } callback;
  void *env;
  void (*finalizer)(void *);
};

// wasm_category_val implementation.
template <class C> struct wasm_externkind_val;
template <> struct wasm_externkind_val<wasm::FuncType> {
  static const auto value = wasm::ExternKind::FUNC;
};
template <> struct wasm_externkind_val<wasm::GlobalType> {
  static const auto value = wasm::ExternKind::GLOBAL;
};
template <> struct wasm_externkind_val<wasm::TableType> {
  static const auto value = wasm::ExternKind::TABLE;
};
template <> struct wasm_externkind_val<wasm::MemoryType> {
  static const auto value = wasm::ExternKind::MEMORY;
};
template <> struct wasm_externkind_val<wasm::TagType> {
  static const auto value = wasm::ExternKind::TAG;
};

// wasm_category_enum for the runtime objects.
enum class wasm_category_enum : uint8_t {
  TRAP,
  FOREIGN,
  MODULE,
  FUNC,
  GLOBAL,
  TABLE,
  MEMORY,
  TAG,
  INSTANCE
};

// wasm_category_val implementation.
template <class C> struct wasm_category_val;
template <> struct wasm_category_val<wasm_trap_t> {
  static const auto value = wasm_category_enum::TRAP;
};
template <> struct wasm_category_val<wasm_foreign_t> {
  static const auto value = wasm_category_enum::FOREIGN;
};
template <> struct wasm_category_val<wasm_module_t> {
  static const auto value = wasm_category_enum::MODULE;
};
template <> struct wasm_category_val<wasm_func_t> {
  static const auto value = wasm_category_enum::FUNC;
};
template <> struct wasm_category_val<wasm_global_t> {
  static const auto value = wasm_category_enum::GLOBAL;
};
template <> struct wasm_category_val<wasm_table_t> {
  static const auto value = wasm_category_enum::TABLE;
};
template <> struct wasm_category_val<wasm_memory_t> {
  static const auto value = wasm_category_enum::MEMORY;
};
template <> struct wasm_category_val<wasm_tag_t> {
  static const auto value = wasm_category_enum::TAG;
};
template <> struct wasm_category_val<wasm_instance_t> {
  static const auto value = wasm_category_enum::INSTANCE;
};

// Imports shim that aliases the user's runtime instances. It keeps a handle
// to each import, so the instances live as long as the shim.
class wasm_import_module_t
    : public WasmEdge::Runtime::Instance::ModuleInstance {
public:
  explicit wasm_import_module_t(std::string_view name)
      : WasmEdge::Runtime::Instance::ModuleInstance(name) {}
  ~wasm_import_module_t() noexcept override { unlink_failed(); }

  // Link the shim of a failed instantiation into the list of its store, so
  // that the store can release the imports before it is deleted.
  void link_failed(wasm_store_t *s) noexcept;
  void unlink_failed() noexcept;

  WasmEdge::Expect<void>
  aliasFunc(std::string_view name,
            WasmEdge::Runtime::Instance::FunctionInstance *fi) {
    // Native/compiled funcs: linker reads the type from fi->getModule().
    // Host funcs have no owner module, so register a copy under this shim.
    if (fi->getModule()) {
      importFunction(fi);
      exportFunction(name, FuncCount++);
      return {};
    }
    const auto &orig = static_cast<wasm_hostfunc_t &>(fi->getHostFunc());
    EXPECTED_TRY(addHostFunc(name, std::make_unique<wasm_hostfunc_t>(orig)));
    FuncCount++;
    return {};
  }
  void aliasGlobal(std::string_view name,
                   WasmEdge::Runtime::Instance::GlobalInstance *gi) {
    importGlobal(gi);
    exportGlobal(name, GlobCount++);
  }
  void aliasTable(std::string_view name,
                  WasmEdge::Runtime::Instance::TableInstance *ti) {
    importTable(ti);
    exportTable(name, TabCount++);
  }
  void aliasMemory(std::string_view name,
                   WasmEdge::Runtime::Instance::MemoryInstance *mi) {
    importMemory(mi);
    exportMemory(name, MemCount++);
  }
  void aliasTag(std::string_view name,
                WasmEdge::Runtime::Instance::TagInstance *ti) {
    importTag(ti);
    exportTag(name, TagCount++);
  }

  std::vector<wasm::own<wasm::Extern>> imports;

private:
  uint32_t FuncCount = 0;
  uint32_t GlobCount = 0;
  uint32_t TabCount = 0;
  uint32_t MemCount = 0;
  uint32_t TagCount = 0;
  wasm_store_t *failedStore = nullptr;
  wasm_import_module_t *failedPrev = nullptr;
  wasm_import_module_t *failedNext = nullptr;
};

// End the roots that the engine made for the results `rets` of a call.
void release_results(
    WasmEdge::Executor::Executor &exec,
    WasmEdge::Span<const std::pair<WasmEdge::ValVariant, WasmEdge::ValType>>
        rets) noexcept {
  for (const auto &[val, type] : rets) {
    if (type.isRefType()) {
      exec.releaseRef(val.get<WasmEdge::RefVariant>());
    }
  }
}

std::optional<WasmEdge::RefVariant>
make_table_value(const WasmEdge::Runtime::Instance::TableInstance &inst,
                 const wasm::Ref *ref);

} // namespace

// wasm_config_t implementation.
struct wasm_config_t : public wasm::Config {
  wasm_config_t() noexcept = default;
  WasmEdge::Configure conf;
};

// wasm_engine_t implementation.
struct wasm_engine_t : public wasm::Engine {
  wasm_engine_t() noexcept
      : mconf(new (std::nothrow) wasm_config_t),
        exec(static_cast<wasm_config_t *>(mconf.get())->conf, nullptr) {}
  wasm_engine_t(wasm::own<wasm::Config> &&c) noexcept
      : mconf(std::move(c)),
        exec(static_cast<wasm_config_t *>(mconf.get())->conf, nullptr) {}
  wasm::own<wasm::Config> mconf;
  WasmEdge::Executor::Executor exec;
};

// wasm_store_t implementation.
struct wasm_store_t : public wasm::Store {
  wasm_store_t(wasm::Engine *e) noexcept
      : engine(static_cast<wasm_engine_t *>(e)),
        load(static_cast<wasm_config_t *>(engine->mconf.get())->conf),
        valid(static_cast<wasm_config_t *>(engine->mconf.get())->conf),
        store() {}
  wasm_engine_t *engine;
  using instance_map_t =
      std::map<const WasmEdge::Runtime::Instance::ModuleInstance *,
               wasm_instance_t *>;
  // The instance that owns each module, so that a function view can keep the
  // owner of its function alive. Instance::make allocates the nodes before
  // the start function runs, so a new instance adds them without allocation.
  instance_map_t instances;
  // Function views made while their instance was not created yet, such as a
  // reference that a start function gives to the host. Each view holds its
  // module until the new instance takes the views of its modules. Instance::
  // make drops the rest from the list when the outermost instantiation ends,
  // and those views keep holding the module of a failed instantiation. The
  // list links the views themselves, so adding a view cannot fail.
  wasm_func_t *pending = nullptr;
  uint32_t instantiating = 0;
  wasm_allocmgr_t allocmgr;
  WasmEdge::Loader::Loader load;
  WasmEdge::Validator::Validator valid;
  WasmEdge::Runtime::StoreManager store;
  // The import shims of failed instantiations that are still alive. The
  // failed module or a function view of it keeps them, and each shim keeps
  // its imports. A shim leaves the list when it is deleted.
  wasm_import_module_t *failedShims = nullptr;

  ~wasm_store_t() noexcept {
    while (failedShims) {
      auto *shim = failedShims;
      shim->unlink_failed();
      auto imports = std::move(shim->imports);
      imports.clear();
    }
  }
};

void wasm_import_module_t::link_failed(wasm_store_t *s) noexcept {
  failedStore = s;
  failedPrev = nullptr;
  failedNext = s->failedShims;
  if (failedNext) {
    failedNext->failedPrev = this;
  }
  s->failedShims = this;
}

void wasm_import_module_t::unlink_failed() noexcept {
  if (!failedStore) {
    return;
  }
  if (failedPrev) {
    failedPrev->failedNext = failedNext;
  } else {
    failedStore->failedShims = failedNext;
  }
  if (failedNext) {
    failedNext->failedPrev = failedPrev;
  }
  failedStore = nullptr;
  failedPrev = nullptr;
  failedNext = nullptr;
}

// wasm_valtype_t implementation.
struct wasm_valtype_t : public wasm::ValType {
  wasm_valtype_t(wasm::ValKind k) noexcept : mkind(k) {}
  wasm::ValKind mkind;
};

// wasm_externtype_base_t implementation.
template <class C> struct wasm_externtype_base_t : public C {
  wasm_externtype_base_t() noexcept : mkind(wasm_externkind_val<C>::value) {}
  wasm::ExternKind mkind;
};

// wasm_externtype_t implementation.
struct wasm_externtype_t : wasm_externtype_base_t<wasm::ExternType> {
  wasm_externtype_t() = delete;
};

// wasm_functype_t implementation.
struct wasm_functype_t : public wasm_externtype_base_t<wasm::FuncType> {
  wasm_functype_t(wasm::ownvec<wasm::ValType> &&vp,
                  wasm::ownvec<wasm::ValType> &&vr) noexcept
      : mparams(std::move(vp)), mresults(std::move(vr)) {}
  wasm::ownvec<wasm::ValType> mparams, mresults;
};

// wasm_globaltype_t implementation.
struct wasm_globaltype_t : public wasm_externtype_base_t<wasm::GlobalType> {
  wasm_globaltype_t(wasm::own<wasm::ValType> &&vt,
                    wasm::Mutability mut) noexcept
      : mcontent(std::move(vt)), mmutability(mut) {}
  wasm::own<wasm::ValType> mcontent;
  wasm::Mutability mmutability;
};

// wasm_tabletype_t implementation.
struct wasm_tabletype_t : public wasm_externtype_base_t<wasm::TableType> {
  wasm_tabletype_t(wasm::own<wasm::ValType> &&vt, wasm::Limits lim) noexcept
      : mvaltype(std::move(vt)), mlimits(lim) {}
  wasm::own<wasm::ValType> mvaltype;
  wasm::Limits mlimits;
};

// wasm_memorytype_t implementation.
struct wasm_memorytype_t : public wasm_externtype_base_t<wasm::MemoryType> {
  wasm_memorytype_t(wasm::Limits lim) noexcept : mlimits(lim) {}
  ~wasm_memorytype_t() noexcept = default;
  wasm::Limits mlimits;
};

// wasm_tagtype_t implementation.
struct wasm_tagtype_t : public wasm_externtype_base_t<wasm::TagType> {
  wasm_tagtype_t(wasm::own<wasm::FuncType> &&ft) noexcept
      : mfunctype(std::move(ft)) {}
  wasm::own<wasm::FuncType> mfunctype;
};

// wasm_importtype_t implementation.
struct wasm_importtype_t : public wasm::ImportType {
  wasm_importtype_t(wasm::Name &&mod, wasm::Name &&n,
                    wasm::own<wasm::ExternType> &&ext) noexcept
      : mmodname(std::move(mod)), mname(std::move(n)), mtype(std::move(ext)) {}
  wasm::Name mmodname, mname;
  wasm::own<wasm::ExternType> mtype;
};

// wasm_exporttype_t implementation.
struct wasm_exporttype_t : public wasm::ExportType {
  wasm_exporttype_t(wasm::Name &&n, wasm::own<wasm::ExternType> &&ext) noexcept
      : mname(std::move(n)), mtype(std::move(ext)) {}
  wasm::Name mname;
  wasm::own<wasm::ExternType> mtype;
};

// wasm_ref_base_t implementation.
template <class C> struct wasm_ref_base_t {
  // `inner` must hold the outer C* address (allocmgr's destroyer calls
  // delete on it); when wasm_ref_base_t is a non-first base, `this` differs.
  wasm_ref_base_t(wasm::Store *s) noexcept
      : store(static_cast<wasm_store_t *>(s)),
        category(wasm_category_val<C>::value), inner(static_cast<C *>(this)),
        info(nullptr), finalizer(nullptr) {
    increase_ref();
  }
  wasm_ref_base_t(wasm::Store *s, const wasm_ref_base_t &ref) noexcept
      : store(static_cast<wasm_store_t *>(s)), category(ref.category),
        inner(ref.inner), info(ref.info), finalizer(ref.finalizer) {
    increase_ref();
  }
  // No unlink() here — destroy() calls decrease_ref() explicitly to avoid
  // recursing through the destructor chain.
  ~wasm_ref_base_t() noexcept = default;
  void decrease_ref() noexcept {
    store->allocmgr.unlink<C>(static_cast<C *>(inner));
  }
  void increase_ref() const noexcept {
    store->allocmgr.link<C>(static_cast<C *>(inner));
  }
  wasm::own<C> copy_ref() const noexcept {
    increase_ref();
    return wasm::make_own<C>(static_cast<C *>(inner));
  }

  wasm_store_t *store;
  wasm_category_enum category;
  void *inner;
  void *info;
  void (*finalizer)(void *);
};

// wasm_ref_t implementation. wasm::X is the first base (EBO'd to size 0)
// in every ref-bearing concrete type, so wasm_ref_base_t<C> lands at offset 0.
struct wasm_ref_t : public wasm::Ref, public wasm_ref_base_t<wasm_ref_t> {
  wasm_ref_t() = delete;
};

// wasm_frame_t implementation. funcoff / moduleoff are kept for the spec
// API surface but stay 0 until the engine exposes address-map info.
struct wasm_frame_t : public wasm::Frame {
  explicit wasm_frame_t(uint32_t idx) noexcept
      : funcidx(idx), funcoff(0), moduleoff(0) {}
  wasm_frame_t(const wasm_frame_t &) noexcept = default;
  wasm_frame_t &operator=(const wasm_frame_t &) noexcept = default;
  uint32_t funcidx;
  size_t funcoff;
  size_t moduleoff;
};

// wasm_trap_t implementation. morigin holds the outermost called funcidx;
// deeper frames and offsets are unavailable from the engine.
struct wasm_trap_t : public wasm::Trap, wasm_ref_base_t<wasm_trap_t> {
  wasm_trap_t(wasm::Store *s, wasm::Message &&m,
              wasm_frame_t origin = wasm_frame_t(0)) noexcept
      : wasm_ref_base_t<wasm_trap_t>(s), mmsg(std::move(m)), morigin(origin) {}
  wasm::Message mmsg;
  wasm_frame_t morigin;
};

// wasm_foreign_t implementation.
// TODO: the foreign object is not supported yet.
struct wasm_foreign_t : public wasm::Foreign, wasm_ref_base_t<wasm_foreign_t> {
  wasm_foreign_t(wasm::Store *s) noexcept
      : wasm_ref_base_t<wasm_foreign_t>(s) {}
};

// wasm_module_t implementation.
struct wasm_module_t : public wasm::Module, wasm_ref_base_t<wasm_module_t> {
  wasm_module_t(wasm::Store *s, std::unique_ptr<WasmEdge::AST::Module> &&mod,
                wasm::vec<byte_t> &&bin) noexcept
      : wasm_ref_base_t<wasm_module_t>(s), ast(std::move(mod)),
        binary(std::move(bin)) {}
  std::unique_ptr<WasmEdge::AST::Module> ast;
  wasm::vec<byte_t> binary;
};

// wasm_shared_module_t implementation.
struct wasm_shared_module_t : public wasm::Shared<wasm::Module> {
  // Currently, the shared object is only used in modules.
  // Therefore we can use the serialize/deserialize mechanism to share and
  // obtain the object here. If there are other types of shared objects in the
  // future, the implementations should be updated.
  wasm_shared_module_t(wasm::vec<byte_t> &&bin) noexcept
      : binary(std::move(bin)) {}
  wasm::vec<byte_t> binary;
};

// wasm_extern_t implementation. Never instantiated; only a layout shim so
// static_cast from wasm::Extern * finds mkind at the same offset as the
// other wasm_X_t extern types.
struct wasm_extern_t : public wasm::Extern,
                       public wasm_ref_base_t<wasm_extern_t> {
  const wasm::ExternKind mkind;
  wasm_extern_t() = delete;
};

// wasm_func_t implementation.
struct wasm_func_t : public wasm::Func, public wasm_ref_base_t<wasm_func_t> {
  wasm_func_t(wasm::Store *s, const wasm::FuncType &ft,
              wasm_func_callback_t cb) noexcept
      : wasm_ref_base_t<wasm_func_t>(s) {
    make_inst(s, ft, cb);
  }
  wasm_func_t(wasm::Store *s, const wasm::FuncType &ft,
              wasm_func_callback_with_env_t cb, void *env,
              void (*fin)(void *)) noexcept
      : wasm_ref_base_t<wasm_func_t>(s) {
    make_inst(s, ft, cb, env, fin);
  }
  wasm_func_t(wasm::Store *s, const wasm::FuncType &ft,
              wasm::Func::callback cb) noexcept
      : wasm_ref_base_t<wasm_func_t>(s) {
    make_inst(s, ft, cb);
  }
  wasm_func_t(wasm::Store *s, const wasm::FuncType &ft,
              wasm::Func::callback_with_env cb, void *env,
              void (*fin)(void *)) noexcept
      : wasm_ref_base_t<wasm_func_t>(s) {
    make_inst(s, ft, cb, env, fin);
  }
  // View of a function that an instance or the caller owns. The view keeps
  // the instance that owns the module of the function alive. Leaves `funcref`
  // null if it cannot, and checked() then drops the view.
  wasm_func_t(wasm::Store *s,
              WasmEdge::Runtime::Instance::FunctionInstance *fi) noexcept;
  ~wasm_func_t() noexcept;
  static wasm_func_t *checked(wasm_func_t *f) noexcept {
    if (f && !f->inst()) {
      f->decrease_ref();
      return nullptr;
    }
    return f;
  }
  const wasm::ExternKind mkind = wasm::ExternKind::FUNC;
  WasmEdge::Runtime::UniqueHeapPtr<
      WasmEdge::Runtime::Instance::FunctionInstance>
      holder;
  // Reference to the function. A view of a released function decodes to null.
  WasmEdge::RefVariant funcref;
  WasmEdge::Runtime::Instance::FunctionInstance *inst() const noexcept {
    return const_cast<WasmEdge::Runtime::Instance::FunctionInstance *>(
        funcref.getFuncInst());
  }
  wasm_instance_t *owner = nullptr;
  WasmEdge::Runtime::Instance::ModuleInstance *held = nullptr;
  wasm_func_t *pendingPrev = nullptr;
  wasm_func_t *pendingNext = nullptr;

  void link_pending() noexcept {
    pendingNext = store->pending;
    if (pendingNext) {
      pendingNext->pendingPrev = this;
    }
    store->pending = this;
  }
  void unlink_pending() noexcept {
    if (pendingPrev) {
      pendingPrev->pendingNext = pendingNext;
    } else if (store->pending == this) {
      store->pending = pendingNext;
    }
    if (pendingNext) {
      pendingNext->pendingPrev = pendingPrev;
    }
    pendingPrev = nullptr;
    pendingNext = nullptr;
  }

private:
  // Leaves `funcref` null if an allocation fails, and checked() then drops the
  // wrapper.
  template <typename... ArgsT> void make_inst(ArgsT &&...args) noexcept {
    try {
      auto hf = std::make_unique<wasm_hostfunc_t>(std::forward<ArgsT>(args)...);
      if (auto res = WasmEdge::Runtime::Instance::FunctionInstance::create(
              std::move(hf))) {
        holder = std::move(*res);
        funcref = WasmEdge::RefVariant::makeFunc(holder->getHeapOffset());
      }
    } catch (const std::bad_alloc &) {
    }
  }
};

// wasm_global_t implementation.
struct wasm_global_t : public wasm::Global,
                       public wasm_ref_base_t<wasm_global_t> {
  // Owning ctor (wasm_global_new).
  wasm_global_t(wasm::Store *s, const wasm::GlobalType &gt,
                const wasm::Val &v) noexcept
      : wasm_ref_base_t<wasm_global_t>(s), owned(true), keepval(v.copy()),
        inst(nullptr) {
    const auto vt = conv_valtype_to_wasmedge(gt.content()->kind());
    if (auto val = conv_cppval_to_wasmedge(v, vt, nullptr)) {
      inst = new WasmEdge::Runtime::Instance::GlobalInstance(
          WasmEdge::AST::GlobalType(vt,
                                    conv_valmut_to_wasmedge(gt.mutability())),
          *val);
    }
  }
  // Non-owning view (wasm_instance_exports).
  wasm_global_t(wasm::Store *s,
                WasmEdge::Runtime::Instance::GlobalInstance *gi) noexcept
      : wasm_ref_base_t<wasm_global_t>(s), owned(false), inst(gi) {}
  ~wasm_global_t() {
    if (owned && inst) {
      delete inst;
    }
  }
  void release_refs() noexcept { keepval = wasm::Val(); }
  const wasm::ExternKind mkind = wasm::ExternKind::GLOBAL;
  bool owned;
  // Copy the init val to keep the reference if the valtype is a ref.
  wasm::Val keepval;
  WasmEdge::Runtime::Instance::GlobalInstance *inst;
};

// wasm_table_t implementation.
struct wasm_table_t : public wasm::Table, public wasm_ref_base_t<wasm_table_t> {
  // Owning ctor (wasm_table_new).
  wasm_table_t(wasm::Store *s, const wasm::TableType &tt,
               const wasm::Ref *r) noexcept
      : wasm_ref_base_t<wasm_table_t>(s), owned(true),
        inst(new WasmEdge::Runtime::Instance::TableInstance(
            WasmEdge::AST::TableType(
                conv_reftype_to_wasmedge(tt.element()->kind()), tt.limits().min,
                tt.limits().max),
            store->engine->exec.getConfigure()
                .getRuntimeConfigure()
                .getMaxTableSize())) {
    if (const auto val = make_table_value(*inst, r)) {
      inst->fillRefs(*val, 0, inst->getSize());
    } else {
      delete inst;
      inst = nullptr;
    }
  }
  // Non-owning view (wasm_instance_exports).
  wasm_table_t(wasm::Store *s,
               WasmEdge::Runtime::Instance::TableInstance *ti) noexcept
      : wasm_ref_base_t<wasm_table_t>(s), owned(false), inst(ti) {}
  ~wasm_table_t() {
    if (owned && inst) {
      delete inst;
    }
  }
  const wasm::ExternKind mkind = wasm::ExternKind::TABLE;
  bool owned;
  WasmEdge::Runtime::Instance::TableInstance *inst;
};

// wasm_memory_t implementation.
struct wasm_memory_t : public wasm::Memory,
                       public wasm_ref_base_t<wasm_memory_t> {
  // Owning ctor (wasm_memory_new).
  wasm_memory_t(wasm::Store *s, const wasm::MemoryType &mt) noexcept
      : wasm_ref_base_t<wasm_memory_t>(s), owned(true),
        inst(new WasmEdge::Runtime::Instance::MemoryInstance(
            WasmEdge::AST::MemoryType(mt.limits().min, mt.limits().max),
            store->engine->exec.getConfigure()
                .getRuntimeConfigure()
                .getMaxMemoryPage())) {}
  // Non-owning view (wasm_instance_exports).
  wasm_memory_t(wasm::Store *s,
                WasmEdge::Runtime::Instance::MemoryInstance *mi) noexcept
      : wasm_ref_base_t<wasm_memory_t>(s), owned(false), inst(mi) {}
  ~wasm_memory_t() {
    if (owned && inst) {
      delete inst;
    }
  }
  const wasm::ExternKind mkind = wasm::ExternKind::MEMORY;
  bool owned;
  WasmEdge::Runtime::Instance::MemoryInstance *inst;
};

// wasm_tag_t implementation. wasm.h declares no wasm_tag_t, so this is a
// non-owning extern view for wasm_instance_exports and tag imports.
struct wasm_tag_t : public wasm::Extern, public wasm_ref_base_t<wasm_tag_t> {
  wasm_tag_t(wasm::Store *s,
             WasmEdge::Runtime::Instance::TagInstance *ti) noexcept
      : wasm_ref_base_t<wasm_tag_t>(s), inst(ti) {}
  const wasm::ExternKind mkind = wasm::ExternKind::TAG;
  WasmEdge::Runtime::Instance::TagInstance *inst;
};

// wasm_instance_t implementation.
struct wasm_instance_t : public wasm::Instance,
                         wasm_ref_base_t<wasm_instance_t> {
  // Captures export order at instantiation (ModuleInstance maps sort by name).
  struct export_entry_t {
    std::string name;
    WasmEdge::ExternalType kind;
  };
  wasm_instance_t(
      wasm::Store *s,
      std::unique_ptr<WasmEdge::Runtime::Instance::ModuleInstance> &&mi,
      std::vector<std::unique_ptr<wasm_import_module_t>> &&imps,
      std::vector<export_entry_t> &&exps,
      wasm_store_t::instance_map_t &&nodes) noexcept
      : wasm_ref_base_t<wasm_instance_t>(s), exportorder(std::move(exps)),
        importmods(std::move(imps)), modinst(std::move(mi)) {
    // Each node has the key of an import module, or a null key for the
    // module instance.
    while (!nodes.empty()) {
      auto node = nodes.extract(nodes.begin());
      if (!node.key()) {
        node.key() = modinst.get();
      }
      if (node.key()) {
        node.mapped() = this;
        store->instances.insert(std::move(node));
      }
    }
    adopt_pending();
  }
  ~wasm_instance_t() noexcept {
    if (modinst) {
      store->instances.erase(modinst.get());
    }
    for (const auto &imp : importmods) {
      store->instances.erase(imp.get());
    }
  }
  std::vector<export_entry_t> exportorder;
  std::vector<std::unique_ptr<wasm_import_module_t>> importmods;
  std::unique_ptr<WasmEdge::Runtime::Instance::ModuleInstance> modinst;

  void release_refs() noexcept {
    for (auto &imp : importmods) {
      imp->imports.clear();
    }
  }

private:
  void adopt_pending() noexcept;
};

wasm_func_t::wasm_func_t(
    wasm::Store *s, WasmEdge::Runtime::Instance::FunctionInstance *fi) noexcept
    : wasm_ref_base_t<wasm_func_t>(s),
      funcref(fi ? WasmEdge::RefVariant::makeFunc(fi->getHeapOffset())
                 : WasmEdge::RefVariant()) {
  if (const auto *mod = fi ? fi->getModule() : nullptr) {
    if (auto it = store->instances.find(mod); it != store->instances.end()) {
      owner = it->second;
      store->allocmgr.link(owner);
    } else {
      auto *const holding =
          const_cast<WasmEdge::Runtime::Instance::ModuleInstance *>(mod);
      if (const auto res = holding->addHolder(); !res) {
        spdlog::error(res.error());
        funcref = WasmEdge::RefVariant();
        return;
      }
      held = holding;
      if (store->instantiating > 0) {
        link_pending();
      }
    }
  }
}

wasm_func_t::~wasm_func_t() noexcept {
  if (owner) {
    store->allocmgr.unlink(owner);
  } else {
    unlink_pending();
  }
  if (held) {
    held->releaseHolder();
  }
}

void wasm_instance_t::adopt_pending() noexcept {
  for (auto *f = store->pending; f;) {
    auto *next = f->pendingNext;
    if (auto found = store->instances.find(f->held);
        found != store->instances.end() && found->second == this) {
      f->unlink_pending();
      f->owner = this;
      store->allocmgr.link(this);
      f->held->releaseHolder();
      f->held = nullptr;
    }
    f = next;
  }
}

namespace {

// Reverse-lookup funcidx within fi's owning module; 0 if fi is a host
// function with no owner module or otherwise unresolvable.
uint32_t
lookupFuncIdx(const WasmEdge::Runtime::Instance::FunctionInstance *fi) {
  if (!fi) {
    return 0;
  }
  const auto *mi = fi->getModule();
  if (!mi) {
    return 0;
  }
  auto funcs = mi->getFunctionInstances();
  for (uint32_t i = 0; i < funcs.size(); ++i) {
    if (funcs[i] == fi) {
      return i;
    }
  }
  return 0;
}

wasm::own<wasm::Trap> buildTrap(wasm::Store *store,
                                const WasmEdge::ErrCode &code,
                                uint32_t originFuncIdx = 0) {
  auto msg = wasm::Message::make_nt(
      fmt::format("{} failed: {}, Code: 0x{:03x}", code.getErrCodePhase(),
                  WasmEdge::ErrCodeStr[code.getEnum()], code.getCode()));
  return wasm::make_own(new (std::nothrow) wasm_trap_t(
      store, std::move(msg), wasm_frame_t(originFuncIdx)));
}

// Global variables to prevent from new/delete.
wasm_valtype_t wasm_valtype_i32(wasm::ValKind::I32);
wasm_valtype_t wasm_valtype_i64(wasm::ValKind::I64);
wasm_valtype_t wasm_valtype_f32(wasm::ValKind::F32);
wasm_valtype_t wasm_valtype_f64(wasm::ValKind::F64);
wasm_valtype_t wasm_valtype_externref(wasm::ValKind::EXTERNREF);
wasm_valtype_t wasm_valtype_funcref(wasm::ValKind::FUNCREF);

// Helper macro for the C APIs to get attributtes.
#define WASM_DECLARE_C_GET_ATTR(name, target, attr, cast_type, def_val,        \
                                is_ref, is_const)                              \
  WASMEDGE_CAPI_EXPORT is_const target wasm_##name##_##attr(                   \
      const wasm_##name##_t *ptr) {                                            \
    if (ptr) {                                                                 \
      return cast_type##_cast<is_const target>(is_ref(ptr->attr()));           \
    }                                                                          \
    return def_val;                                                            \
  }

// Helper macro for the WASM_DECLARE_OWN implementation.
#define WASM_DECLARE_OWN_IMPL(name, Name)                                      \
  WASMEDGE_CAPI_EXPORT void wasm_##name##_delete(OWN wasm_##name##_t *obj) {   \
    wasm::own<Name> ptr(obj);                                                  \
  }

// Helper macro for the base of WASM_DECLARE_VEC implementation.
#define WASM_DECLARE_VEC_BASE_IMPL(name, Name, ownvec, vec, ptr)               \
  WASMEDGE_CAPI_EXPORT void wasm_##name##_vec_new_uninitialized(               \
      OWN wasm_##name##_vec_t *out, size_t size) {                             \
    if (out) {                                                                 \
      if (size < UINT32_MAX) {                                                 \
        auto v = ownvec<Name>::make_uninitialized(size);                       \
        out->size = v.size();                                                  \
        out->data = reinterpret_cast<wasm_##name##_t ptr *>(v.release());      \
      } else {                                                                 \
        out->size = 0;                                                         \
        out->data = nullptr;                                                   \
      }                                                                        \
    }                                                                          \
  }                                                                            \
  WASMEDGE_CAPI_EXPORT void wasm_##name##_vec_new_empty(                       \
      OWN wasm_##name##_vec_t *out) {                                          \
    wasm_##name##_vec_new_uninitialized(out, 0);                               \
  }                                                                            \
  WASMEDGE_CAPI_EXPORT void wasm_##name##_vec_delete(                          \
      OWN wasm_##name##_vec_t *v) {                                            \
    if (v) {                                                                   \
      ownvec<Name>::adopt(                                                     \
          v->size, reinterpret_cast<ownvec<Name>::elem_type *>(v->data));      \
      v->size = 0;                                                             \
      v->data = nullptr;                                                       \
    }                                                                          \
  }

// Helper macro for the parts of WASM_DECLARE_VEC implementation.
#define WASM_DECLARE_VEC_SCALAR_IMPL(name, Name)                               \
  WASM_DECLARE_VEC_BASE_IMPL(name, Name, wasm::vec, wasm::vec, )               \
  WASMEDGE_CAPI_EXPORT void wasm_##name##_vec_new(                             \
      OWN wasm_##name##_vec_t *out, size_t size,                               \
      OWN wasm_##name##_t const vals[]) {                                      \
    if (out) {                                                                 \
      *out = {0, nullptr};                                                     \
      if (size < UINT32_MAX && (size == 0 || vals)) {                          \
        auto v = wasm::vec<Name>::make_uninitialized(size);                    \
        if (v.size() > 0) {                                                    \
          std::copy_n(vals, size, v.get());                                    \
        }                                                                      \
        *out = {v.size(), reinterpret_cast<wasm_##name##_t *>(v.release())};   \
      }                                                                        \
    }                                                                          \
  }                                                                            \
  WASMEDGE_CAPI_EXPORT void wasm_##name##_vec_copy(                            \
      OWN wasm_##name##_vec_t *out, const wasm_##name##_vec_t *in) {           \
    if (out) {                                                                 \
      *out = {0, nullptr};                                                     \
    }                                                                          \
    if (in && out) {                                                           \
      wasm_##name##_vec_new(out, in->size, in->data);                          \
    }                                                                          \
  }

// Helper macro for the parts of WASM_DECLARE_VEC implementation.
#define WASM_DECLARE_VEC_PTR_IMPL(name, Name)                                  \
  WASM_DECLARE_VEC_BASE_IMPL(name, Name, wasm::ownvec, wasm::vec, *)           \
  WASMEDGE_CAPI_EXPORT void wasm_##name##_vec_new(                             \
      OWN wasm_##name##_vec_t *out, size_t size,                               \
      OWN wasm_##name##_t *const data[]) {                                     \
    if (out) {                                                                 \
      *out = {0, nullptr};                                                     \
      if (size < UINT32_MAX && (size == 0 || data)) {                          \
        auto v = wasm::ownvec<Name>::make_uninitialized(size);                 \
        for (size_t i = 0; i < v.size(); ++i) {                                \
          v[i] = wasm::make_own(data[i]);                                      \
        }                                                                      \
        *out = {v.size(), reinterpret_cast<wasm_##name##_t **>(v.release())};  \
      }                                                                        \
    }                                                                          \
  }                                                                            \
  WASMEDGE_CAPI_EXPORT void wasm_##name##_vec_copy(                            \
      OWN wasm_##name##_vec_t *out, const wasm_##name##_vec_t *in) {           \
    if (out) {                                                                 \
      *out = {0, nullptr};                                                     \
    }                                                                          \
    if (in && out && in->size < UINT32_MAX && (in->size == 0 || in->data)) {   \
      auto v = wasm::ownvec<Name>::make_uninitialized(in->size);               \
      for (size_t i = 0; i < v.size(); ++i) {                                  \
        v[i] = wasm::make_own(wasm_##name##_copy(in->data[i]));                \
      }                                                                        \
      *out = {v.size(), reinterpret_cast<wasm_##name##_t **>(v.release())};    \
    }                                                                          \
  }

// Helper macro for the WASM_DECLARE_TYPE implementation.
#define WASM_DECLARE_TYPE_IMPL(name, Name)                                     \
  WASM_DECLARE_OWN_IMPL(name, Name)                                            \
  WASM_DECLARE_VEC_PTR_IMPL(name, Name)                                        \
  WASMEDGE_CAPI_EXPORT wasm_##name##_t OWN *wasm_##name##_copy(                \
      const wasm_##name##_t *inst) {                                           \
    if (inst) {                                                                \
      return static_cast<wasm_##name##_t *>((inst->copy()).release());         \
    }                                                                          \
    return nullptr;                                                            \
  }

// Helper macro for the base of WASM_DECLARE_REF implementation.
#define WASM_DECLARE_REF_BASE_IMPL(name, Name)                                 \
  WASM_DECLARE_OWN_IMPL(name, Name)                                            \
  WASMEDGE_CAPI_EXPORT OWN wasm_##name##_t *wasm_##name##_copy(                \
      const wasm_##name##_t *t) {                                              \
    if (t) {                                                                   \
      return static_cast<wasm_##name##_t *>(t->copy().release());              \
    }                                                                          \
    return nullptr;                                                            \
  }                                                                            \
  WASMEDGE_CAPI_EXPORT bool wasm_##name##_same(const wasm_##name##_t *t1,      \
                                               const wasm_##name##_t *t2) {    \
    if (t1 && t2) {                                                            \
      return t1->same(t2);                                                     \
    }                                                                          \
    return t1 == t2;                                                           \
  }                                                                            \
  WASMEDGE_CAPI_EXPORT void *wasm_##name##_get_host_info(                      \
      const wasm_##name##_t *r) {                                              \
    if (r) {                                                                   \
      return r->get_host_info();                                               \
    }                                                                          \
    return nullptr;                                                            \
  }                                                                            \
  WASMEDGE_CAPI_EXPORT void wasm_##name##_set_host_info(wasm_##name##_t *r,    \
                                                        void *info) {          \
    if (r) {                                                                   \
      r->set_host_info(info);                                                  \
    }                                                                          \
  }                                                                            \
  WASMEDGE_CAPI_EXPORT void wasm_##name##_set_host_info_with_finalizer(        \
      wasm_##name##_t *r, void *info, void (*finalizer)(void *)) {             \
    if (r) {                                                                   \
      r->set_host_info(info, finalizer);                                       \
    }                                                                          \
  }

// Helper macro for the WASM_DECLARE_REF implementation.
#define WASM_DECLARE_REF_IMPL(name, Name)                                      \
  WASM_DECLARE_REF_BASE_IMPL(name, Name)                                       \
  WASMEDGE_CAPI_EXPORT wasm_ref_t *wasm_##name##_as_ref(wasm_##name##_t *r) {  \
    return static_cast<wasm_ref_t *>(                                          \
        static_cast<wasm::Ref *>(static_cast<Name *>(r)));                     \
  }                                                                            \
  WASMEDGE_CAPI_EXPORT wasm_##name##_t *wasm_ref_as_##name(wasm_ref_t *r) {    \
    return static_cast<wasm_##name##_t *>(                                     \
        static_cast<Name *>(static_cast<wasm::Ref *>(r)));                     \
  }                                                                            \
  WASMEDGE_CAPI_EXPORT const wasm_ref_t *wasm_##name##_as_ref_const(           \
      const wasm_##name##_t *r) {                                              \
    return static_cast<const wasm_ref_t *>(                                    \
        static_cast<const wasm::Ref *>(static_cast<const Name *>(r)));         \
  }                                                                            \
  WASMEDGE_CAPI_EXPORT const wasm_##name##_t *wasm_ref_as_##name##_const(      \
      const wasm_ref_t *r) {                                                   \
    return static_cast<const wasm_##name##_t *>(                               \
        static_cast<const Name *>(static_cast<const wasm::Ref *>(r)));         \
  }

// Helper macro for the WASM_DECLARE_SHARABLE_REF implementation.
#define WASM_DECLARE_SHARABLE_REF_IMPL(name, Name)                             \
  WASM_DECLARE_REF_IMPL(name, Name)                                            \
  WASM_DECLARE_OWN_IMPL(shared_##name, wasm::Shared<wasm::Module>)

// Helper macro for the wasm_externtype_t and wasm_extern_t conversions.
#define WASM_EXTERNTYPE_C_CONV(in, out, type, Type, connect, const_quant)      \
  WASMEDGE_CAPI_EXPORT const_quant wasm_##out##type##_t *                      \
  wasm_##in##type##_as_##out##type##connect##const_quant(                      \
      const_quant wasm_##in##type##_t *ptr) {                                  \
    return static_cast<const_quant wasm_##out##type##_t *>(                    \
        static_cast<const_quant wasm::Extern##Type *>(ptr));                   \
  }

// Helper macro for the wasm::ExternType and wasm::Extern conversions.
#define WASM_EXTERNTYPE_CPP_CONV(name, Name, Type, enum, const_quant)          \
  const_quant wasm::Name##Type *wasm::Extern##Type::name() const_quant {       \
    if (kind() == wasm::ExternKind::enum) {                                    \
      return static_cast<const_quant wasm::Name##Type *>(this);                \
    }                                                                          \
    return nullptr;                                                            \
  }

// Retrieve the function instance from a reference of a funcref type. Returns
// nullptr for the null references and the non-function objects.
WasmEdge::Runtime::Instance::FunctionInstance *
retrieve_funcinst(const WasmEdge::RefVariant &ref) {
  return const_cast<WasmEdge::Runtime::Instance::FunctionInstance *>(
      ref.getFuncInst());
}

// Wrap a function instance into a non-owning wasm_func_t reference.
wasm::own<wasm::Ref>
make_funcref(wasm::Store *store,
             WasmEdge::Runtime::Instance::FunctionInstance *inst) {
  if (!store || !inst) {
    return nullptr;
  }
  return wasm::own<wasm::Ref>(
      static_cast<wasm::Ref *>(static_cast<wasm::Func *>(
          wasm_func_t::checked(new (std::nothrow) wasm_func_t(store, inst)))));
}

// Retrieve the function instance from a wasm::Ref. Returns nullptr if the
// reference is not a function.
WasmEdge::Runtime::Instance::FunctionInstance *
retrieve_funcinst(const wasm::Ref *ref) {
  if (ref && static_cast<const wasm_ref_t *>(ref)->category ==
                 wasm_category_enum::FUNC) {
    return static_cast<const wasm_func_t *>(
               static_cast<const wasm::Func *>(
                   static_cast<const wasm::Extern *>(ref)))
        ->inst();
  }
  return nullptr;
}

// Make the externref of a wasm::Ref, or nothing if the reference heap cannot
// box a non-null ref. The externref does not keep the object of `ref` alive,
// and it reads as null after the object is deleted.
std::optional<WasmEdge::RefVariant> make_externref(const wasm::Ref *ref) {
  auto val = WasmEdge::RefVariant::tryMakeExtern(ref, kExternTag);
  if (!val) {
    return std::nullopt;
  }
  if (ref) {
    const auto *obj = static_cast<const wasm_ref_t *>(ref);
    obj->store->allocmgr.mark_boxed(obj->inner);
  }
  return *val;
}

// Make the WasmEdge::RefVariant of the reference type from a wasm::Ref. The
// type index of a typed function reference is resolved in the module `mod`,
// and a function whose type does not match becomes a null funcref. A bottom
// type such as nofunc or noextern holds only null, so every reference becomes
// null. Gives nothing if the reference heap cannot box a non-null external
// reference.
std::optional<WasmEdge::RefVariant>
make_refvariant(const wasm::Ref *ref, const WasmEdge::ValType &vt,
                const WasmEdge::Runtime::Instance::ModuleInstance *mod) {
  if (const auto code = vt.getHeapTypeCode();
      code == WasmEdge::TypeCode::NullFuncRef ||
      code == WasmEdge::TypeCode::NullExternRef) {
    return WasmEdge::RefVariant();
  }
  if (vt.isFuncRefType()) {
    auto *inst = retrieve_funcinst(ref);
    if (inst && vt.getHeapTypeCode() == WasmEdge::TypeCode::TypeIndex &&
        !WasmEdge::Runtime::Matcher::matchFunc(mod, vt, *inst)) {
      inst = nullptr;
    }
    if (inst) {
      return WasmEdge::RefVariant::makeFunc(inst->getHeapOffset());
    }
    return WasmEdge::RefVariant();
  }
  return make_externref(ref);
}

// Check that a wasm::Ref can be stored as the reference type `vt` of a table
// or a global in the module `mod`, without boxing it. The type
// must be funcref or externref, null needs a nullable type, a bottom type
// takes only null, and a function must match a typed function reference.
bool is_storable_ref(const WasmEdge::ValType &vt,
                     const WasmEdge::Runtime::Instance::ModuleInstance *mod,
                     const wasm::Ref *ref) {
  if (!vt.isFuncRefType() && !vt.isExternRefType()) {
    return false;
  }
  if (ref == nullptr) {
    return vt.isNullableRefType();
  }
  const auto code = vt.getHeapTypeCode();
  if (code == WasmEdge::TypeCode::NullFuncRef ||
      code == WasmEdge::TypeCode::NullExternRef) {
    return false;
  }
  if (vt.isFuncRefType()) {
    auto *inst = retrieve_funcinst(ref);
    return inst != nullptr &&
           (code != WasmEdge::TypeCode::TypeIndex ||
            WasmEdge::Runtime::Matcher::matchFunc(mod, vt, *inst));
  }
  return true;
}

// Make a value of the reference type `vt` from a wasm::Ref to store in a table
// or a global. Gives nothing if `is_storable_ref` rejects `ref`, or if `ref`
// cannot be boxed.
std::optional<WasmEdge::RefVariant>
make_stored_ref(const WasmEdge::ValType &vt,
                const WasmEdge::Runtime::Instance::ModuleInstance *mod,
                const wasm::Ref *ref) {
  if (!is_storable_ref(vt, mod, ref)) {
    return std::nullopt;
  }
  return make_refvariant(ref, vt, mod);
}

// Make the value of an element of the table `inst` from a wasm::Ref.
std::optional<WasmEdge::RefVariant>
make_table_value(const WasmEdge::Runtime::Instance::TableInstance &inst,
                 const wasm::Ref *ref) {
  return make_stored_ref(inst.getTableType().getRefType(), inst.getModule(),
                         ref);
}

// Make the wasm::Val of a reference. The wasm::Val constructors only build
// the EXTERNREF kind, so the FUNCREF kind is set through the kind, which is
// the first member of the standard-layout wasm::Val.
wasm::Val make_cppval_ref(wasm::ValKind kind, wasm::own<wasm::Ref> &&ref) {
  static_assert(std::is_standard_layout_v<wasm::Val>);
  wasm::Val val(std::move(ref));
  if (kind == wasm::ValKind::FUNCREF) {
    *reinterpret_cast<wasm::ValKind *>(&val) = kind;
  }
  return val;
}

inline wasm::Val conv_val_to_cpp(const wasm_val_t &v) {
  switch (v.kind) {
  case wasm_valkind_enum::WASM_I32:
    return wasm::Val(v.of.i32);
  case wasm_valkind_enum::WASM_I64:
    return wasm::Val(v.of.i64);
  case wasm_valkind_enum::WASM_F32:
    return wasm::Val(v.of.f32);
  case wasm_valkind_enum::WASM_F64:
    return wasm::Val(v.of.f64);
  case wasm_valkind_enum::WASM_EXTERNREF:
  case wasm_valkind_enum::WASM_FUNCREF:
    return make_cppval_ref(static_cast<wasm::ValKind>(v.kind),
                           v.of.ref ? v.of.ref->copy_ref() : nullptr);
  default:
    return wasm::Val();
  }
}

inline wasm_val_t conv_val_to_c(const wasm::Val &v) {
  wasm_val_t r;
  switch (v.kind()) {
  case wasm::ValKind::I32:
    r.kind = wasm_valkind_enum::WASM_I32;
    r.of.i32 = v.i32();
    break;
  case wasm::ValKind::I64:
    r.kind = wasm_valkind_enum::WASM_I64;
    r.of.i64 = v.i64();
    break;
  case wasm::ValKind::F32:
    r.kind = wasm_valkind_enum::WASM_F32;
    r.of.f32 = v.f32();
    break;
  case wasm::ValKind::F64:
    r.kind = wasm_valkind_enum::WASM_F64;
    r.of.f64 = v.f64();
    break;
  case wasm::ValKind::FUNCREF:
    r.kind = wasm_valkind_enum::WASM_FUNCREF;
    r.of.ref = static_cast<wasm_ref_t *>(v.ref());
    break;
  default:
    r.kind = wasm_valkind_enum::WASM_EXTERNREF;
    r.of.ref = v.is_ref() ? static_cast<wasm_ref_t *>(v.ref()) : nullptr;
    break;
  }
  return r;
}

// WasmEdge::ValVariant to wasm_val_t conversion.
wasm_val_t conv_cval_from_wasmedge(wasm::Store *store,
                                   const WasmEdge::ValVariant &v,
                                   const WasmEdge::ValType &vt) {
  // Note: the conversion will add the ref count of wasm_ref_t. The result
  // owns the reference.
  auto val = conv_cppval_from_wasmedge(store, v, vt);
  wasm_val_t r = conv_val_to_c(val);
  if (val.is_ref()) {
    val.release_ref().release();
  }
  return r;
}

// WasmEdge::ValVariant to wasm::Val conversion.
wasm::Val conv_cppval_from_wasmedge(wasm::Store *store,
                                    const WasmEdge::ValVariant &v,
                                    const WasmEdge::ValType &vt) {
  // Note: the conversion will add the ref count of wasm::Ref to make the
  // wasm::Val.
  if (vt.isNumType()) {
    switch (vt.getCode()) {
    case WasmEdge::TypeCode::I32:
      return wasm::Val::i32(static_cast<int32_t>(v.get<uint32_t>()));
    case WasmEdge::TypeCode::I64:
      return wasm::Val::i64(static_cast<int64_t>(v.get<uint64_t>()));
    case WasmEdge::TypeCode::F32:
      return wasm::Val::f32(v.get<float>());
    case WasmEdge::TypeCode::F64:
      return wasm::Val::f64(v.get<double>());
    default:
      break;
    }
  } else if (vt.isFuncRefType()) {
    return make_cppval_ref(
        wasm::ValKind::FUNCREF,
        make_funcref(store, retrieve_funcinst(v.get<WasmEdge::RefVariant>())));
  } else if (vt.isExternRefType()) {
    auto *ref =
        v.get<WasmEdge::RefVariant>().getExternPtr<wasm_ref_t>(kExternTag);
    return wasm::Val::ref(ref ? ref->copy_ref() : wasm::own<wasm_ref_t>());
  }
  // v128 and other types are not supported in wasm C API yet.
  return wasm::Val();
}

// wasm_val_t to WasmEdge::ValVariant conversion. Gives nothing if the
// reference heap cannot box a non-null external reference.
std::optional<WasmEdge::ValVariant>
conv_cval_to_wasmedge(const wasm_val_t &v, const WasmEdge::ValType &vt,
                      const WasmEdge::Runtime::Instance::ModuleInstance *mod) {
  // Note: the conversion will not transfer the ownership of wasm_ref_t*.
  if (vt.isRefType()) {
    if (auto ref = make_refvariant(
            wasm::is_ref(static_cast<wasm::ValKind>(v.kind)) ? v.of.ref
                                                             : nullptr,
            vt, mod)) {
      return WasmEdge::ValVariant(*ref);
    }
    return std::nullopt;
  }
  switch (v.kind) {
  case wasm_valkind_enum::WASM_I32:
    return WasmEdge::ValVariant(v.of.i32);
  case wasm_valkind_enum::WASM_I64:
    return WasmEdge::ValVariant(v.of.i64);
  case wasm_valkind_enum::WASM_F32:
    return WasmEdge::ValVariant(v.of.f32);
  case wasm_valkind_enum::WASM_F64:
    return WasmEdge::ValVariant(v.of.f64);
  default:
    return WasmEdge::ValVariant(WasmEdge::RefVariant());
  }
}

// wasm::Val to WasmEdge::ValVariant conversion. Gives nothing if the
// reference heap cannot box a non-null external reference.
std::optional<WasmEdge::ValVariant> conv_cppval_to_wasmedge(
    const wasm::Val &v, const WasmEdge::ValType &vt,
    const WasmEdge::Runtime::Instance::ModuleInstance *mod) {
  // Note: the conversion will not transfer the ownership of wasm::Ref.
  if (vt.isRefType()) {
    if (auto ref = make_refvariant(v.is_ref() ? v.ref() : nullptr, vt, mod)) {
      return WasmEdge::ValVariant(*ref);
    }
    return std::nullopt;
  }
  switch (v.kind()) {
  case wasm::ValKind::I32:
    return WasmEdge::ValVariant(v.i32());
  case wasm::ValKind::I64:
    return WasmEdge::ValVariant(v.i64());
  case wasm::ValKind::F32:
    return WasmEdge::ValVariant(v.f32());
  case wasm::ValKind::F64:
    return WasmEdge::ValVariant(v.f64());
  default:
    return WasmEdge::ValVariant(WasmEdge::RefVariant());
  }
}

// Whether every param and result type is expressible in the wasm C API.
bool is_functype_supported(const WasmEdge::AST::FunctionType &ft) {
  auto pred = [](const WasmEdge::ValType &vt) {
    return static_cast<bool>(make_valtype_from_wasmedge(vt));
  };
  return std::all_of(ft.getParamTypes().begin(), ft.getParamTypes().end(),
                     pred) &&
         std::all_of(ft.getReturnTypes().begin(), ft.getReturnTypes().end(),
                     pred);
}

// Whether the vec has its data and holds no null element.
bool is_valtype_vec_valid(const wasm_valtype_vec_t *v) {
  if (!v || (v->size > 0 && !v->data)) {
    return false;
  }
  return std::all_of(v->data, v->data + v->size,
                     [](const wasm_valtype_t *t) { return t != nullptr; });
}

// allocmgr destructor backward implementation.
// Uses cached info/finalizer from ref_entry_t to avoid type-unsafe casts.
wasm_allocmgr_t::~wasm_allocmgr_t() {
  closing = true;
  // Release the owned references while every object is alive, then delete
  // the objects in any order.
  for (auto &&[ptr, entry] : entries) {
    if (entry.boxed) {
      WasmEdge::RefVariant::releaseExtern(ptr, kExternTag);
    }
    if (entry.releaser) {
      entry.releaser(ptr);
    }
  }
  for (auto &&[ptr, entry] : entries) {
    if (entry.finalizer) {
      entry.finalizer(entry.info);
    }
    entry.destroyer(ptr);
  }
  entries.clear();
}

} // namespace

// The following are the C API implementation.
#ifdef __cplusplus
extern "C" {
#endif

// >>>>>>>> wasm_byte_vec_t functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASM_DECLARE_VEC_SCALAR_IMPL(byte, byte_t)

// <<<<<<<< wasm_byte_vec_t functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm_config_t functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASM_DECLARE_OWN_IMPL(config, wasm::Config)

WASMEDGE_CAPI_EXPORT OWN wasm_config_t *wasm_config_new() {
  return new (std::nothrow) wasm_config_t;
}

// <<<<<<<< wasm_config_t functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm_engine_t functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASM_DECLARE_OWN_IMPL(engine, wasm::Engine)

WASMEDGE_CAPI_EXPORT OWN wasm_engine_t *wasm_engine_new() {
  return static_cast<wasm_engine_t *>(
      wasm::Engine::make(wasm::own<wasm::Config>()).release());
}

WASMEDGE_CAPI_EXPORT OWN wasm_engine_t *
wasm_engine_new_with_config(OWN wasm_config_t *conf) {
  return static_cast<wasm_engine_t *>(
      wasm::Engine::make(wasm::make_own<wasm::Config>(conf)).release());
}

// <<<<<<<< wasm_engine_t functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm_store_t functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASM_DECLARE_OWN_IMPL(store, wasm::Store)

WASMEDGE_CAPI_EXPORT OWN wasm_store_t *wasm_store_new(wasm_engine_t *engine) {
  return static_cast<wasm_store_t *>(wasm::Store::make(engine).release());
}

// <<<<<<<< wasm_store_t functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm_valtype_t functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASM_DECLARE_TYPE_IMPL(valtype, wasm::ValType)

WASMEDGE_CAPI_EXPORT OWN wasm_valtype_t *wasm_valtype_new(wasm_valkind_t kind) {
  // Return the pointer to the instances.
  // When delete the `wasm_valtype_t`, the `destroy()` function will do nothing
  // when the unique pointer releases the pointer.
  return static_cast<wasm_valtype_t *>(
      wasm::ValType::make(static_cast<wasm::ValKind>(kind)).release());
}

WASM_DECLARE_C_GET_ATTR(valtype, wasm_valkind_t, kind, static, WASM_I32, , )

// <<<<<<<< wasm_valtype_t functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm_functype_t functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASM_DECLARE_TYPE_IMPL(functype, wasm::FuncType)

WASMEDGE_CAPI_EXPORT OWN wasm_functype_t *
wasm_functype_new(OWN wasm_valtype_vec_t *params,
                  OWN wasm_valtype_vec_t *results) {
  if (is_valtype_vec_valid(params) && is_valtype_vec_valid(results)) {
    return new (std::nothrow) wasm_functype_t(
        wasm::ownvec<wasm::ValType>::adopt(
            params->size,
            reinterpret_cast<wasm::own<wasm::ValType> *>(params->data)),
        wasm::ownvec<wasm::ValType>::adopt(
            results->size,
            reinterpret_cast<wasm::own<wasm::ValType> *>(results->data)));
  }
  return nullptr;
}

WASM_DECLARE_C_GET_ATTR(functype, wasm_valtype_vec_t *, params, reinterpret,
                        nullptr, &, const)
WASM_DECLARE_C_GET_ATTR(functype, wasm_valtype_vec_t *, results, reinterpret,
                        nullptr, &, const)

// <<<<<<<< wasm_functype_t functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm_globaltype_t functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASM_DECLARE_TYPE_IMPL(globaltype, wasm::GlobalType)

WASMEDGE_CAPI_EXPORT OWN wasm_globaltype_t *
wasm_globaltype_new(OWN wasm_valtype_t *valtype, wasm_mutability_t mutability) {
  if (valtype && (mutability == WASM_CONST || mutability == WASM_VAR)) {
    return new (std::nothrow) wasm_globaltype_t(
        wasm::make_own(valtype), static_cast<wasm::Mutability>(mutability));
  }
  return nullptr;
}

WASM_DECLARE_C_GET_ATTR(globaltype, wasm_valtype_t *, content, static, nullptr,
                        , const)
WASM_DECLARE_C_GET_ATTR(globaltype, wasm_mutability_t, mutability, static,
                        WASM_CONST, , )

// <<<<<<<< wasm_globaltype_t functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm_tabletype_t functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASM_DECLARE_TYPE_IMPL(tabletype, wasm::TableType)

WASMEDGE_CAPI_EXPORT OWN wasm_tabletype_t *
wasm_tabletype_new(OWN wasm_valtype_t *valtype, const wasm_limits_t *limits) {
  if (valtype && limits && valtype->is_ref()) {
    return new (std::nothrow) wasm_tabletype_t(
        wasm::make_own(valtype), wasm::Limits(limits->min, limits->max));
  }
  return nullptr;
}

WASM_DECLARE_C_GET_ATTR(tabletype, wasm_valtype_t *, element, static, nullptr, ,
                        const)
WASM_DECLARE_C_GET_ATTR(tabletype, wasm_limits_t *, limits, reinterpret,
                        nullptr, &, const)

// <<<<<<<< wasm_tabletype_t functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm_memorytype_t functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASM_DECLARE_TYPE_IMPL(memorytype, wasm::MemoryType)

WASMEDGE_CAPI_EXPORT OWN wasm_memorytype_t *
wasm_memorytype_new(const wasm_limits_t *limits) {
  if (limits) {
    return new (std::nothrow)
        wasm_memorytype_t(wasm::Limits(limits->min, limits->max));
  }
  return nullptr;
}

WASM_DECLARE_C_GET_ATTR(memorytype, wasm_limits_t *, limits, reinterpret,
                        nullptr, &, const)

// <<<<<<<< wasm_memorytype_t functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm_tagtype_t functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASM_DECLARE_TYPE_IMPL(tagtype, wasm::TagType)

WASMEDGE_CAPI_EXPORT OWN wasm_tagtype_t *
wasm_tagtype_new(OWN wasm_functype_t *functype) {
  if (functype) {
    return new (std::nothrow) wasm_tagtype_t(wasm::make_own(functype));
  }
  return nullptr;
}

WASM_DECLARE_C_GET_ATTR(tagtype, wasm_functype_t *, functype, static, nullptr, ,
                        const)

// <<<<<<<< wasm_tagtype_t functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm_externtype_t functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASM_DECLARE_TYPE_IMPL(externtype, wasm::ExternType)

WASM_DECLARE_C_GET_ATTR(externtype, wasm_externkind_t, kind, static,
                        WASM_EXTERN_FUNC, , )

WASM_EXTERNTYPE_C_CONV(func, extern, type, Type, , )
WASM_EXTERNTYPE_C_CONV(func, extern, type, Type, _, const)
WASM_EXTERNTYPE_C_CONV(global, extern, type, Type, , )
WASM_EXTERNTYPE_C_CONV(global, extern, type, Type, _, const)
WASM_EXTERNTYPE_C_CONV(table, extern, type, Type, , )
WASM_EXTERNTYPE_C_CONV(table, extern, type, Type, _, const)
WASM_EXTERNTYPE_C_CONV(memory, extern, type, Type, , )
WASM_EXTERNTYPE_C_CONV(memory, extern, type, Type, _, const)
WASM_EXTERNTYPE_C_CONV(tag, extern, type, Type, , )
WASM_EXTERNTYPE_C_CONV(tag, extern, type, Type, _, const)
WASM_EXTERNTYPE_C_CONV(extern, func, type, Type, , )
WASM_EXTERNTYPE_C_CONV(extern, func, type, Type, _, const)
WASM_EXTERNTYPE_C_CONV(extern, global, type, Type, , )
WASM_EXTERNTYPE_C_CONV(extern, global, type, Type, _, const)
WASM_EXTERNTYPE_C_CONV(extern, table, type, Type, , )
WASM_EXTERNTYPE_C_CONV(extern, table, type, Type, _, const)
WASM_EXTERNTYPE_C_CONV(extern, memory, type, Type, , )
WASM_EXTERNTYPE_C_CONV(extern, memory, type, Type, _, const)
WASM_EXTERNTYPE_C_CONV(extern, tag, type, Type, , )
WASM_EXTERNTYPE_C_CONV(extern, tag, type, Type, _, const)

// <<<<<<<< wasm_externtype_t functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm_importtype_t functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASM_DECLARE_TYPE_IMPL(importtype, wasm::ImportType)

WASMEDGE_CAPI_EXPORT OWN wasm_importtype_t *
wasm_importtype_new(OWN wasm_name_t *module, OWN wasm_name_t *name,
                    OWN wasm_externtype_t *externtype) {
  if (module && name && externtype && (module->size == 0 || module->data) &&
      (name->size == 0 || name->data)) {
    return new (std::nothrow)
        wasm_importtype_t(wasm::vec<byte_t>::adopt(module->size, module->data),
                          wasm::vec<byte_t>::adopt(name->size, name->data),
                          wasm::make_own(externtype));
  }
  return nullptr;
}

WASM_DECLARE_C_GET_ATTR(importtype, wasm_name_t *, module, reinterpret,
                        nullptr, &, const)
WASM_DECLARE_C_GET_ATTR(importtype, wasm_name_t *, name, reinterpret,
                        nullptr, &, const)
WASM_DECLARE_C_GET_ATTR(importtype, wasm_externtype_t *, type, static, nullptr,
                        , const)

// <<<<<<<< wasm_importtype_t functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm_exporttype_t functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASM_DECLARE_TYPE_IMPL(exporttype, wasm::ExportType)

WASMEDGE_CAPI_EXPORT OWN wasm_exporttype_t *
wasm_exporttype_new(OWN wasm_name_t *name, OWN wasm_externtype_t *externtype) {
  if (name && externtype && (name->size == 0 || name->data)) {
    return new (std::nothrow)
        wasm_exporttype_t(wasm::vec<byte_t>::adopt(name->size, name->data),
                          wasm::make_own(externtype));
  }
  return nullptr;
}

WASM_DECLARE_C_GET_ATTR(exporttype, wasm_name_t *, name, reinterpret,
                        nullptr, &, const)
WASM_DECLARE_C_GET_ATTR(exporttype, wasm_externtype_t *, type, static, nullptr,
                        , const)

// <<<<<<<< wasm_exporttype_t functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

////////////////////////////////////////////////////////////////////////////////

// Runtime Objects

// >>>>>>>> wasm_val_t functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASM_DECLARE_VEC_BASE_IMPL(val, wasm::Val, wasm::vec, wasm::vec, )

WASMEDGE_CAPI_EXPORT void wasm_val_vec_new(OWN wasm_val_vec_t *out, size_t size,
                                           OWN wasm_val_t const data[]) {
  if (out) {
    *out = {0, nullptr};
    if (size < UINT32_MAX && (size == 0 || data)) {
      auto v = wasm::vec<wasm::Val>::make_uninitialized(size);
      for (size_t i = 0; i < v.size(); ++i) {
        v[i] = conv_val_to_cpp(data[i]);
      }
      *out = {v.size(), reinterpret_cast<wasm_val_t *>(v.release())};
    }
  }
}

WASMEDGE_CAPI_EXPORT void wasm_val_vec_copy(OWN wasm_val_vec_t *out,
                                            const wasm_val_vec_t *in) {
  if (out) {
    *out = {0, nullptr};
  }
  if (in && out && in->size < UINT32_MAX && (in->size == 0 || in->data)) {
    auto v = wasm::vec<wasm::Val>::make_uninitialized(in->size);
    for (size_t i = 0; i < v.size(); ++i) {
      v[i] = conv_val_to_cpp(in->data[i]);
    }
    *out = {v.size(), reinterpret_cast<wasm_val_t *>(v.release())};
  }
}

WASMEDGE_CAPI_EXPORT void wasm_val_delete(OWN wasm_val_t *v) {
  if (v && is_ref(static_cast<wasm::ValKind>(v->kind))) {
    wasm::make_own(v->of.ref);
  }
}

WASMEDGE_CAPI_EXPORT void wasm_val_copy(OWN wasm_val_t *out,
                                        const wasm_val_t *in) {
  if (out) {
    if (in) {
      *out = *in;
      if (wasm::is_ref(static_cast<wasm::ValKind>(in->kind)) && in->of.ref) {
        out->of.ref = static_cast<wasm_ref_t *>(in->of.ref->copy().release());
      }
    } else {
      out->kind = WASM_I32;
      out->of.i64 = 0;
    }
  }
}

// <<<<<<<< wasm_val_t functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm_ref_t functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASM_DECLARE_REF_BASE_IMPL(ref, wasm::Ref)

// <<<<<<<< wasm_ref_t functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm_frame_t functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASM_DECLARE_OWN_IMPL(frame, wasm::Frame)
WASM_DECLARE_VEC_PTR_IMPL(frame, wasm::Frame)

WASMEDGE_CAPI_EXPORT OWN wasm_frame_t *
wasm_frame_copy(const wasm_frame_t *frame) {
  if (frame) {
    return static_cast<wasm_frame_t *>(frame->copy().release());
  }
  return nullptr;
}

WASM_DECLARE_C_GET_ATTR(frame, wasm_instance_t *, instance, static, nullptr, , )
WASM_DECLARE_C_GET_ATTR(frame, uint32_t, func_index, static, 0, , )
WASM_DECLARE_C_GET_ATTR(frame, size_t, func_offset, static, 0, , )
WASM_DECLARE_C_GET_ATTR(frame, size_t, module_offset, static, 0, , )

// <<<<<<<< wasm_frame_t functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm_trap_t functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASM_DECLARE_REF_IMPL(trap, wasm::Trap)

WASMEDGE_CAPI_EXPORT OWN wasm_trap_t *
wasm_trap_new(wasm_store_t *store, const wasm_message_t *message) {
  if (store && message) {
    wasm_byte_vec_t v;
    wasm_byte_vec_copy(&v, message);
    return new (std::nothrow)
        wasm_trap_t(store, wasm::vec<byte_t>::adopt(v.size, v.data));
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT void wasm_trap_message(const wasm_trap_t *trap,
                                            OWN wasm_message_t *out) {
  if (out) {
    *out = {0, nullptr};
    if (trap) {
      auto v = trap->message();
      *out = {v.size(), reinterpret_cast<wasm_byte_t *>(v.release())};
    }
  }
}

WASMEDGE_CAPI_EXPORT OWN wasm_frame_t *
wasm_trap_origin(const wasm_trap_t *trap) {
  if (trap) {
    return static_cast<wasm_frame_t *>(trap->origin().release());
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT void wasm_trap_trace(const wasm_trap_t *trap,
                                          OWN wasm_frame_vec_t *out) {
  if (out) {
    *out = {0, nullptr};
    if (trap) {
      auto v = trap->trace();
      *out = {v.size(), reinterpret_cast<wasm_frame_t **>(v.release())};
    }
  }
}

// <<<<<<<< wasm_trap_t functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm_foreign_t functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASM_DECLARE_REF_IMPL(foreign, wasm::Foreign)

WASMEDGE_CAPI_EXPORT OWN wasm_foreign_t *wasm_foreign_new(wasm_store_t *store) {
  return static_cast<wasm_foreign_t *>(wasm::Foreign::make(store).release());
}

// <<<<<<<< wasm_foreign_t functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm_module_t functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASM_DECLARE_SHARABLE_REF_IMPL(module, wasm::Module)

WASMEDGE_CAPI_EXPORT OWN wasm_module_t *
wasm_module_new(wasm_store_t *store, const wasm_byte_vec_t *binary) {
  if (store && binary) {
    wasm_byte_vec_t v;
    wasm_byte_vec_copy(&v, binary);
    auto mod = store->load.parseModule(WasmEdge::Span<const uint8_t>(
        reinterpret_cast<const uint8_t *>(v.data), v.size));
    if (mod && store->valid.validate(*mod->get())) {
      return new (std::nothrow) wasm_module_t(
          store, std::move(*mod), wasm::vec<byte_t>::adopt(v.size, v.data));
    }
    wasm_byte_vec_delete(&v);
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT bool wasm_module_validate(wasm_store_t *store,
                                               const wasm_byte_vec_t *binary) {
  if (store && binary && (binary->size == 0 || binary->data)) {
    auto mod = store->load.parseModule(WasmEdge::Span<const uint8_t>(
        reinterpret_cast<const uint8_t *>(binary->data), binary->size));
    if (!mod) {
      return false;
    }
    auto valid = store->valid.validate(*mod->get());
    if (valid) {
      return true;
    }
  }
  return false;
}

WASMEDGE_CAPI_EXPORT void wasm_module_imports(const wasm_module_t *module,
                                              OWN wasm_importtype_vec_t *out) {
  if (out) {
    *out = {0, nullptr};
    if (module) {
      auto v = module->imports();
      *out = {v.size(), reinterpret_cast<wasm_importtype_t **>(v.release())};
    }
  }
}

WASMEDGE_CAPI_EXPORT void wasm_module_exports(const wasm_module_t *module,
                                              OWN wasm_exporttype_vec_t *out) {
  if (out) {
    *out = {0, nullptr};
    if (module) {
      auto v = module->exports();
      *out = {v.size(), reinterpret_cast<wasm_exporttype_t **>(v.release())};
    }
  }
}

WASMEDGE_CAPI_EXPORT void wasm_module_serialize(const wasm_module_t *module,
                                                OWN wasm_byte_vec_t *out) {
  if (out) {
    *out = {0, nullptr};
    if (module) {
      auto v = module->serialize();
      *out = {v.size(), reinterpret_cast<wasm_byte_t *>(v.release())};
    }
  }
}

WASMEDGE_CAPI_EXPORT OWN wasm_module_t *
wasm_module_deserialize(wasm_store_t *store, const wasm_byte_vec_t *binary) {
  return wasm_module_new(store, binary);
}

WASMEDGE_CAPI_EXPORT OWN wasm_shared_module_t *
wasm_module_share(const wasm_module_t *module) {
  if (module) {
    return static_cast<wasm_shared_module_t *>(module->share().release());
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT OWN wasm_module_t *
wasm_module_obtain(wasm_store_t *store, const wasm_shared_module_t *shared) {
  if (store && shared) {
    return static_cast<wasm_module_t *>(
        wasm::Module::obtain(store, shared).release());
  }
  return nullptr;
}

// <<<<<<<< wasm_module_t functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm_func_t functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASM_DECLARE_REF_IMPL(func, wasm::Func)

WASMEDGE_CAPI_EXPORT OWN wasm_func_t *
wasm_func_new(wasm_store_t *store, const wasm_functype_t *type,
              wasm_func_callback_t callback) {
  if (store && type && callback) {
    return wasm_func_t::checked(new (std::nothrow)
                                    wasm_func_t(store, *type, callback));
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT OWN wasm_func_t *
wasm_func_new_with_env(wasm_store_t *store, const wasm_functype_t *type,
                       wasm_func_callback_with_env_t callback, void *env,
                       void (*finalizer)(void *)) {
  if (store && type && callback) {
    return wasm_func_t::checked(
        new (std::nothrow) wasm_func_t(store, *type, callback, env, finalizer));
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT OWN wasm_functype_t *
wasm_func_type(const wasm_func_t *func) {
  if (func) {
    return static_cast<wasm_functype_t *>(func->type().release());
  }
  return nullptr;
}

WASM_DECLARE_C_GET_ATTR(func, size_t, param_arity, static, 0, , )
WASM_DECLARE_C_GET_ATTR(func, size_t, result_arity, static, 0, , )

WASMEDGE_CAPI_EXPORT OWN wasm_trap_t *wasm_func_call(const wasm_func_t *func,
                                                     const wasm_val_vec_t *args,
                                                     wasm_val_vec_t *results) {
  if (!func) {
    return nullptr;
  }
  const auto *inst = func->inst();
  if (!inst) {
    return static_cast<wasm_trap_t *>(
        buildTrap(func->store, WasmEdge::ErrCode::Value::AccessNullFunc)
            .release());
  }
  const auto &ftype = inst->getFuncType();
  const auto &ptypes = ftype.getParamTypes();
  const auto &rtypes = ftype.getReturnTypes();
  if (!is_functype_supported(ftype)) {
    return static_cast<wasm_trap_t *>(
        buildTrap(func->store, WasmEdge::ErrCode::Value::FuncSigMismatch,
                  lookupFuncIdx(inst))
            .release());
  }

  const size_t args_size = (args && args->data) ? args->size : 0;
  if (args_size != ptypes.size()) {
    return static_cast<wasm_trap_t *>(
        buildTrap(func->store, WasmEdge::ErrCode::Value::FuncSigMismatch,
                  lookupFuncIdx(inst))
            .release());
  }
  for (size_t i = 0; i < ptypes.size(); ++i) {
    if (!is_valkind_matched(make_valtype_from_wasmedge(ptypes[i])->kind(),
                            static_cast<wasm::ValKind>(args->data[i].kind))) {
      return static_cast<wasm_trap_t *>(
          buildTrap(func->store, WasmEdge::ErrCode::Value::FuncSigMismatch,
                    lookupFuncIdx(inst))
              .release());
    }
  }

  std::vector<WasmEdge::ValVariant> params(ptypes.size());
  for (size_t i = 0; i < ptypes.size(); ++i) {
    auto param =
        conv_cval_to_wasmedge(args->data[i], ptypes[i], inst->getModule());
    if (!param) {
      return static_cast<wasm_trap_t *>(
          buildTrap(func->store, WasmEdge::ErrCode::Value::RefHeapFull,
                    lookupFuncIdx(inst))
              .release());
    }
    params[i] = std::move(*param);
  }

  auto res = func->store->engine->exec.invoke(inst, params, ptypes);
  if (!res) {
    return static_cast<wasm_trap_t *>(
        buildTrap(func->store, res.error(), lookupFuncIdx(inst)).release());
  }
  if (results && results->data) {
    for (size_t i = 0; i < rtypes.size() && i < results->size; ++i) {
      // Results from wasm_func_call are owning per the wasm-c-api spec:
      // the caller is expected to wasm_val_delete (or wasm_ref_delete the
      // payload).
      results->data[i] =
          conv_cval_from_wasmedge(func->store, (*res)[i].first, rtypes[i]);
    }
  }
  release_results(func->store->engine->exec, *res);
  return nullptr;
}

// <<<<<<<< wasm_func_t functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm_global_t functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASM_DECLARE_REF_IMPL(global, wasm::Global)

WASMEDGE_CAPI_EXPORT OWN wasm_global_t *
wasm_global_new(wasm_store_t *store, const wasm_globaltype_t *type,
                const wasm_val_t *val) {
  if (store && type && val) {
    return static_cast<wasm_global_t *>(
        wasm::Global::make(store, type, conv_val_to_cpp(*val)).release());
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT OWN wasm_globaltype_t *
wasm_global_type(const wasm_global_t *global) {
  if (global) {
    return static_cast<wasm_globaltype_t *>(global->type().release());
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT void wasm_global_get(const wasm_global_t *global,
                                          OWN wasm_val_t *out) {
  if (global && out) {
    auto val = global->get();
    *out = conv_val_to_c(val);
    // global_get returns an owning wasm_val_t (caller will wasm_val_delete).
    // conv_val_to_c only exposes a borrowed pointer; bump the refcount while
    // val still owns the ref so the net is +1 transferred to the caller.
    if (out->of.ref && wasm::is_ref(static_cast<wasm::ValKind>(out->kind))) {
      out->of.ref->copy_ref().release();
    }
  }
}

WASMEDGE_CAPI_EXPORT void wasm_global_set(wasm_global_t *global,
                                          const wasm_val_t *val) {
  if (global && val) {
    global->set(conv_val_to_cpp(*val));
  }
}

// <<<<<<<< wasm_global_t functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm_table_t functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASM_DECLARE_REF_IMPL(table, wasm::Table)

WASMEDGE_CAPI_EXPORT OWN wasm_table_t *
wasm_table_new(wasm_store_t *store, const wasm_tabletype_t *type,
               wasm_ref_t *ref) {
  return static_cast<wasm_table_t *>(
      wasm::Table::make(store, type, ref).release());
}

WASMEDGE_CAPI_EXPORT OWN wasm_tabletype_t *
wasm_table_type(const wasm_table_t *table) {
  if (table) {
    return static_cast<wasm_tabletype_t *>(table->type().release());
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT OWN wasm_ref_t *wasm_table_get(const wasm_table_t *table,
                                                    wasm_table_size_t index) {
  if (table) {
    return static_cast<wasm_ref_t *>(table->get(index).release());
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT bool
wasm_table_set(wasm_table_t *table, wasm_table_size_t index, wasm_ref_t *ref) {
  if (table) {
    return table->set(index, ref);
  }
  return false;
}

WASM_DECLARE_C_GET_ATTR(table, wasm_table_size_t, size, static, 0, , )

WASMEDGE_CAPI_EXPORT bool
wasm_table_grow(wasm_table_t *table, wasm_table_size_t delta, wasm_ref_t *ref) {
  if (table) {
    return table->grow(delta, ref);
  }
  return false;
}

// <<<<<<<< wasm_table_t functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm_memory_t functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASM_DECLARE_REF_IMPL(memory, wasm::Memory)

WASMEDGE_CAPI_EXPORT OWN wasm_memory_t *
wasm_memory_new(wasm_store_t *store, const wasm_memorytype_t *type) {
  return static_cast<wasm_memory_t *>(
      wasm::Memory::make(store, type).release());
}

WASMEDGE_CAPI_EXPORT OWN wasm_memorytype_t *
wasm_memory_type(const wasm_memory_t *memory) {
  if (memory) {
    return static_cast<wasm_memorytype_t *>(memory->type().release());
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT byte_t *wasm_memory_data(wasm_memory_t *memory) {
  if (memory) {
    return static_cast<byte_t *>(memory->data());
  }
  return nullptr;
}

WASM_DECLARE_C_GET_ATTR(memory, size_t, data_size, static, 0, , )
WASM_DECLARE_C_GET_ATTR(memory, wasm_memory_pages_t, size, static, 0, , )

WASMEDGE_CAPI_EXPORT bool wasm_memory_grow(wasm_memory_t *memory,
                                           wasm_memory_pages_t delta) {
  if (memory) {
    return memory->grow(static_cast<wasm::Memory::pages_t>(delta));
  }
  return false;
}

// <<<<<<<< wasm_memory_t functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm_extern_t functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASM_DECLARE_REF_IMPL(extern, wasm::Extern)
WASM_DECLARE_VEC_PTR_IMPL(extern, wasm::Extern)

WASM_DECLARE_C_GET_ATTR(extern, wasm_externkind_t, kind, static,
                        WASM_EXTERN_FUNC, , )

WASMEDGE_CAPI_EXPORT OWN wasm_externtype_t *
wasm_extern_type(const wasm_extern_t *external) {
  if (external) {
    return reinterpret_cast<wasm_externtype_t *>(external->type().release());
  }
  return nullptr;
}

WASM_EXTERNTYPE_C_CONV(func, extern, , , , )
WASM_EXTERNTYPE_C_CONV(func, extern, , , _, const)
WASM_EXTERNTYPE_C_CONV(global, extern, , , , )
WASM_EXTERNTYPE_C_CONV(global, extern, , , _, const)
WASM_EXTERNTYPE_C_CONV(table, extern, , , , )
WASM_EXTERNTYPE_C_CONV(table, extern, , , _, const)
WASM_EXTERNTYPE_C_CONV(memory, extern, , , , )
WASM_EXTERNTYPE_C_CONV(memory, extern, , , _, const)
WASM_EXTERNTYPE_C_CONV(extern, func, , , , )
WASM_EXTERNTYPE_C_CONV(extern, func, , , _, const)
WASM_EXTERNTYPE_C_CONV(extern, global, , , , )
WASM_EXTERNTYPE_C_CONV(extern, global, , , _, const)
WASM_EXTERNTYPE_C_CONV(extern, table, , , , )
WASM_EXTERNTYPE_C_CONV(extern, table, , , _, const)
WASM_EXTERNTYPE_C_CONV(extern, memory, , , , )
WASM_EXTERNTYPE_C_CONV(extern, memory, , , _, const)

// <<<<<<<< wasm_extern_t functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm_instance_t functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASM_DECLARE_REF_IMPL(instance, wasm::Instance)

WASMEDGE_CAPI_EXPORT OWN wasm_instance_t *
wasm_instance_new(wasm_store_t *store, const wasm_module_t *module,
                  const wasm_extern_vec_t *imports, OWN wasm_trap_t **trap) {
  // Copy the C imports vec into a wasm::vec view; the pointed-to externs are
  // borrowed.
  const size_t count = imports && imports->data ? imports->size : 0;
  auto *externs = count ? new (std::nothrow) wasm::Extern *[count] : nullptr;
  if (count && !externs) {
    if (trap) {
      *trap = nullptr;
    }
    return nullptr;
  }
  for (size_t i = 0; i < count; ++i) {
    externs[i] = static_cast<wasm::Extern *>(imports->data[i]);
  }
  auto imports_vec = wasm::vec<wasm::Extern *>::adopt(count, externs);
  wasm::own<wasm::Trap> error;
  auto *instance = static_cast<wasm_instance_t *>(
      wasm::Instance::make(store, module, imports_vec, &error).release());
  if (trap) {
    *trap = static_cast<wasm_trap_t *>(error.release());
  }
  return instance;
}

WASMEDGE_CAPI_EXPORT void wasm_instance_exports(const wasm_instance_t *instance,
                                                OWN wasm_extern_vec_t *out) {
  if (out) {
    *out = {0, nullptr};
    if (instance) {
      auto exports = instance->exports();
      *out = {exports.size(),
              reinterpret_cast<wasm_extern_t **>(exports.release())};
    }
  }
}

// <<<<<<<< wasm_instance_t functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

#ifdef OWN
#undef OWN
#endif

#ifdef __cplusplus
} // extern "C"
#endif

// The following are the C++ API implementation.

// >>>>>>>> wasm::Config functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

wasm::own<wasm::Config> wasm::Config::make() {
  return wasm::make_own(new (std::nothrow) wasm_config_t);
}

void wasm::Config::destroy() { delete static_cast<wasm_config_t *>(this); }

// <<<<<<<< wasm::Config functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm::Engine functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

wasm::own<wasm::Engine> wasm::Engine::make(wasm::own<wasm::Config> &&config) {
  if (const auto heap = WasmEdge::Runtime::RefHeap::tryGetGlobal(); !heap) {
    spdlog::error(heap.error());
    return nullptr;
  }
  if (config.get()) {
    return wasm::make_own(new (std::nothrow) wasm_engine_t(std::move(config)));
  }
  return wasm::make_own(new (std::nothrow) wasm_engine_t());
}

void wasm::Engine::destroy() { delete static_cast<wasm_engine_t *>(this); }

// <<<<<<<< wasm::Engine functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm::Store functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

wasm::own<wasm::Store> wasm::Store::make(wasm::Engine *engine) {
  if (engine) {
    return wasm::make_own(new (std::nothrow) wasm_store_t(engine));
  }
  return nullptr;
}

void wasm::Store::destroy() { delete static_cast<wasm_store_t *>(this); }

// <<<<<<<< wasm::Store functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm::ValType functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

void wasm::ValType::destroy() {
  // Not to delete the struct because the ValTypes are global variables.
}

wasm::own<wasm::ValType> wasm::ValType::make(wasm::ValKind kind) {
  switch (kind) {
  case ValKind::I32:
    return own<ValType>(&wasm_valtype_i32);
  case ValKind::I64:
    return own<ValType>(&wasm_valtype_i64);
  case ValKind::F32:
    return own<ValType>(&wasm_valtype_f32);
  case ValKind::F64:
    return own<ValType>(&wasm_valtype_f64);
  case ValKind::EXTERNREF:
    return own<ValType>(&wasm_valtype_externref);
  case ValKind::FUNCREF:
    return own<ValType>(&wasm_valtype_funcref);
  default:
    return nullptr;
  }
}

wasm::own<wasm::ValType> wasm::ValType::copy() const { return make(kind()); }

wasm::ValKind wasm::ValType::kind() const {
  return (static_cast<const wasm_valtype_t *>(this))->mkind;
}

// <<<<<<<< wasm::ValType functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm::FuncType functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

void wasm::FuncType::destroy() { delete static_cast<wasm_functype_t *>(this); }

wasm::own<wasm::FuncType>
wasm::FuncType::make(wasm::ownvec<wasm::ValType> &&params,
                     wasm::ownvec<wasm::ValType> &&results) {
  // Check the inputs are valid.
  auto pred = [](const wasm::own<wasm::ValType> &t) {
    return static_cast<bool>(t);
  };
  if (params && results &&
      std::all_of(params.get(), params.get() + params.size(), pred) &&
      std::all_of(results.get(), results.get() + results.size(), pred)) {
    return wasm::make_own(new (std::nothrow) wasm_functype_t(
        std::move(params), std::move(results)));
  }
  return nullptr;
}

wasm::own<wasm::FuncType> wasm::FuncType::copy() const {
  // The `params` and `results` vectors here must be valid.
  return make(params().deep_copy(), results().deep_copy());
}

const wasm::ownvec<wasm::ValType> &wasm::FuncType::params() const {
  return (static_cast<const wasm_functype_t *>(this))->mparams;
}

const wasm::ownvec<wasm::ValType> &wasm::FuncType::results() const {
  return (static_cast<const wasm_functype_t *>(this))->mresults;
}

// <<<<<<<< wasm::FuncType functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm::GlobalType functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

void wasm::GlobalType::destroy() {
  delete static_cast<wasm_globaltype_t *>(this);
}

wasm::own<wasm::GlobalType>
wasm::GlobalType::make(wasm::own<wasm::ValType> &&content,
                       wasm::Mutability mutability) {
  if (content && (mutability == wasm::Mutability::CONST ||
                  mutability == wasm::Mutability::VAR)) {
    return wasm::make_own(
        new (std::nothrow) wasm_globaltype_t(std::move(content), mutability));
  }
  return nullptr;
}

wasm::own<wasm::GlobalType> wasm::GlobalType::copy() const {
  return make(content()->copy(), mutability());
}

const wasm::ValType *wasm::GlobalType::content() const {
  return (static_cast<const wasm_globaltype_t *>(this))->mcontent.get();
}

wasm::Mutability wasm::GlobalType::mutability() const {
  return (static_cast<const wasm_globaltype_t *>(this))->mmutability;
}

// <<<<<<<< wasm::GlobalType functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm::TableType functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

void wasm::TableType::destroy() {
  delete static_cast<wasm_tabletype_t *>(this);
}

wasm::own<wasm::TableType>
wasm::TableType::make(wasm::own<wasm::ValType> &&element, wasm::Limits limits) {
  if (element && element->is_ref()) {
    return wasm::make_own(new (std::nothrow)
                              wasm_tabletype_t(std::move(element), limits));
  }
  return nullptr;
}

wasm::own<wasm::TableType> wasm::TableType::copy() const {
  return make(element()->copy(), limits());
}

const wasm::ValType *wasm::TableType::element() const {
  return (static_cast<const wasm_tabletype_t *>(this))->mvaltype.get();
}

const wasm::Limits &wasm::TableType::limits() const {
  return (static_cast<const wasm_tabletype_t *>(this))->mlimits;
}

// <<<<<<<< wasm::TableType functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm::MemoryType functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

void wasm::MemoryType::destroy() {
  delete static_cast<wasm_memorytype_t *>(this);
}

wasm::own<wasm::MemoryType> wasm::MemoryType::make(wasm::Limits limits) {
  return wasm::make_own(new (std::nothrow) wasm_memorytype_t(limits));
}

wasm::own<wasm::MemoryType> wasm::MemoryType::copy() const {
  return make(limits());
}

const wasm::Limits &wasm::MemoryType::limits() const {
  return (static_cast<const wasm_memorytype_t *>(this))->mlimits;
}

// <<<<<<<< wasm::MemoryType functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm::TagType functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

void wasm::TagType::destroy() { delete static_cast<wasm_tagtype_t *>(this); }

wasm::own<wasm::TagType> wasm::TagType::make(wasm::own<wasm::FuncType> &&ft) {
  if (!ft) {
    return nullptr;
  }
  return wasm::make_own(new (std::nothrow) wasm_tagtype_t(std::move(ft)));
}

wasm::own<wasm::TagType> wasm::TagType::copy() const {
  auto *self = static_cast<const wasm_tagtype_t *>(this);
  return make(self->mfunctype->copy());
}

const wasm::FuncType *wasm::TagType::functype() const {
  return static_cast<const wasm_tagtype_t *>(this)->mfunctype.get();
}

// <<<<<<<< wasm::TagType functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm::ExternType functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

void wasm::ExternType::destroy() {
  switch (kind()) {
  case wasm::ExternKind::FUNC:
    delete static_cast<wasm_functype_t *>(this);
    break;
  case wasm::ExternKind::GLOBAL:
    delete static_cast<wasm_globaltype_t *>(this);
    break;
  case wasm::ExternKind::TABLE:
    delete static_cast<wasm_tabletype_t *>(this);
    break;
  case wasm::ExternKind::MEMORY:
    delete static_cast<wasm_memorytype_t *>(this);
    break;
  case wasm::ExternKind::TAG:
    delete static_cast<wasm_tagtype_t *>(this);
    break;
  default:
    assumingUnreachable();
  }
}

wasm::own<wasm::ExternType> wasm::ExternType::copy() const {
  switch (kind()) {
  case wasm::ExternKind::FUNC:
    return func()->copy();
  case wasm::ExternKind::GLOBAL:
    return global()->copy();
  case wasm::ExternKind::TABLE:
    return table()->copy();
  case wasm::ExternKind::MEMORY:
    return memory()->copy();
  case wasm::ExternKind::TAG:
    return tag()->copy();
  default:
    assumingUnreachable();
  }
}

wasm::ExternKind wasm::ExternType::kind() const {
  return static_cast<const wasm_externtype_t *>(this)->mkind;
}

WASM_EXTERNTYPE_CPP_CONV(func, Func, Type, FUNC, )
WASM_EXTERNTYPE_CPP_CONV(func, Func, Type, FUNC, const)
WASM_EXTERNTYPE_CPP_CONV(global, Global, Type, GLOBAL, )
WASM_EXTERNTYPE_CPP_CONV(global, Global, Type, GLOBAL, const)
WASM_EXTERNTYPE_CPP_CONV(table, Table, Type, TABLE, )
WASM_EXTERNTYPE_CPP_CONV(table, Table, Type, TABLE, const)
WASM_EXTERNTYPE_CPP_CONV(memory, Memory, Type, MEMORY, )
WASM_EXTERNTYPE_CPP_CONV(memory, Memory, Type, MEMORY, const)
WASM_EXTERNTYPE_CPP_CONV(tag, Tag, Type, TAG, )
WASM_EXTERNTYPE_CPP_CONV(tag, Tag, Type, TAG, const)

// <<<<<<<< wasm::ExternType functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm::ImportType functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

void wasm::ImportType::destroy() {
  delete static_cast<wasm_importtype_t *>(this);
}

wasm::own<wasm::ImportType>
wasm::ImportType::make(wasm::Name &&module, wasm::Name &&name,
                       wasm::own<wasm::ExternType> &&type) {
  return wasm::make_own(new (std::nothrow) wasm_importtype_t(
      std::move(module), std::move(name), std::move(type)));
}

wasm::own<wasm::ImportType> wasm::ImportType::copy() const {
  return make(module().copy(), name().copy(),
              type() ? type()->copy() : nullptr);
}

const wasm::Name &wasm::ImportType::module() const {
  return static_cast<const wasm_importtype_t *>(this)->mmodname;
}

const wasm::Name &wasm::ImportType::name() const {
  return static_cast<const wasm_importtype_t *>(this)->mname;
}

const wasm::ExternType *wasm::ImportType::type() const {
  return static_cast<const wasm_importtype_t *>(this)->mtype.get();
}

// <<<<<<<< wasm::ImportType functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm::ExportType functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

void wasm::ExportType::destroy() {
  delete static_cast<wasm_exporttype_t *>(this);
}

wasm::own<wasm::ExportType>
wasm::ExportType::make(wasm::Name &&name, wasm::own<wasm::ExternType> &&type) {
  return wasm::make_own(
      new (std::nothrow) wasm_exporttype_t(std::move(name), std::move(type)));
}

wasm::own<wasm::ExportType> wasm::ExportType::copy() const {
  return make(name().copy(), type() ? type()->copy() : nullptr);
}

const wasm::Name &wasm::ExportType::name() const {
  return static_cast<const wasm_exporttype_t *>(this)->mname;
}

const wasm::ExternType *wasm::ExportType::type() const {
  return static_cast<const wasm_exporttype_t *>(this)->mtype.get();
}

// <<<<<<<< wasm::ExportType functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

////////////////////////////////////////////////////////////////////////////////

// Runtime Objects

// >>>>>>>> wasm::Val functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

// The `wasm::Val` class has been fully implemented in header.

// <<<<<<<< wasm::Val functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm::Ref functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

void wasm::Ref::destroy() { static_cast<wasm_ref_t *>(this)->decrease_ref(); }

wasm::own<wasm::Ref> wasm::Ref::copy() const {
  return static_cast<const wasm_ref_t *>(this)->copy_ref();
}

bool wasm::Ref::same(const wasm::Ref *that) const {
  return static_cast<const wasm_ref_t *>(this)->inner ==
         static_cast<const wasm_ref_t *>(that)->inner;
}

void *wasm::Ref::get_host_info() const {
  return static_cast<const wasm_ref_t *>(this)->info;
}

void wasm::Ref::set_host_info(void *info, void (*finalizer)(void *)) {
  static_cast<wasm_ref_t *>(this)->info = info;
  static_cast<wasm_ref_t *>(this)->finalizer = finalizer;
}

// <<<<<<<< wasm::Ref functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm::Frame functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

void wasm::Frame::destroy() { delete static_cast<wasm_frame_t *>(this); }

wasm::own<wasm::Frame> wasm::Frame::copy() const {
  return wasm::make_own(new (std::nothrow) wasm_frame_t(
      *static_cast<const wasm_frame_t *>(this)));
}

wasm::Instance *wasm::Frame::instance() const {
  // TODO: Not supported yet.
  return nullptr;
}

uint32_t wasm::Frame::func_index() const {
  return static_cast<const wasm_frame_t *>(this)->funcidx;
}

size_t wasm::Frame::func_offset() const {
  // Not implemented yet: stored field is always 0.
  return static_cast<const wasm_frame_t *>(this)->funcoff;
}

size_t wasm::Frame::module_offset() const {
  // Not implemented yet: stored field is always 0.
  return static_cast<const wasm_frame_t *>(this)->moduleoff;
}

// <<<<<<<< wasm::Frame functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm::Trap functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

void wasm::Trap::destroy() { static_cast<wasm_trap_t *>(this)->decrease_ref(); }

wasm::own<wasm::Trap> wasm::Trap::make(wasm::Store *store,
                                       const wasm::Message &msg) {
  if (store) {
    return wasm::make_own(new (std::nothrow) wasm_trap_t(store, msg.copy()));
  }
  return nullptr;
}

wasm::own<wasm::Trap> wasm::Trap::copy() const {
  return static_cast<const wasm_trap_t *>(this)->copy_ref();
}

wasm::Message wasm::Trap::message() const {
  return static_cast<const wasm_trap_t *>(this)->mmsg.copy();
}

wasm::own<wasm::Frame> wasm::Trap::origin() const {
  const auto &slot = static_cast<const wasm_trap_t *>(this)->morigin;
  return wasm::make_own(new (std::nothrow) wasm_frame_t(slot));
}

wasm::ownvec<wasm::Frame> wasm::Trap::trace() const {
  const auto &slot = static_cast<const wasm_trap_t *>(this)->morigin;
  auto v = wasm::ownvec<wasm::Frame>::make_uninitialized(1);
  v[0] = wasm::make_own(new (std::nothrow) wasm_frame_t(slot));
  return v;
}

// <<<<<<<< wasm::Trap functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm::Foreign functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

void wasm::Foreign::destroy() {
  static_cast<wasm_foreign_t *>(this)->decrease_ref();
}

wasm::own<wasm::Foreign> wasm::Foreign::make(wasm::Store *store) {
  if (store) {
    return wasm::make_own(new (std::nothrow) wasm_foreign_t(store));
  }
  return nullptr;
}

wasm::own<wasm::Foreign> wasm::Foreign::copy() const {
  return static_cast<const wasm_foreign_t *>(this)->copy_ref();
}

// <<<<<<<< wasm::Foreign functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm::Modules functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

void wasm::Module::destroy() {
  static_cast<wasm_module_t *>(this)->decrease_ref();
}

bool wasm::Module::validate(wasm::Store *store,
                            const wasm::vec<byte_t> &binary) {
  if (store) {
    auto mod = static_cast<wasm_store_t *>(store)->load.parseModule(
        WasmEdge::Span<const uint8_t>(
            reinterpret_cast<const uint8_t *>(binary.get()), binary.size()));
    if (!mod) {
      return false;
    }
    auto valid =
        static_cast<wasm_store_t *>(store)->valid.validate(*mod->get());
    if (valid) {
      return true;
    }
  }
  return false;
}

wasm::own<wasm::Module> wasm::Module::make(wasm::Store *store,
                                           const wasm::vec<byte_t> &binary) {
  if (store) {
    auto *cstore = static_cast<wasm_store_t *>(store);
    auto mod = cstore->load.parseModule(WasmEdge::Span<const uint8_t>(
        reinterpret_cast<const uint8_t *>(binary.get()), binary.size()));
    if (mod) {
      // The executor requires a validated module before instantiation.
      if (auto valid = cstore->valid.validate(*mod->get()); !valid) {
        return nullptr;
      }
      return wasm::make_own(new (std::nothrow) wasm_module_t(
          store, std::move(*mod), binary.copy()));
    }
  }
  return nullptr;
}

wasm::own<wasm::Module> wasm::Module::copy() const {
  return static_cast<const wasm_module_t *>(this)->copy_ref();
}

wasm::ownvec<wasm::ImportType> wasm::Module::imports() const {
  const auto &importvec = static_cast<const wasm_module_t *>(this)
                              ->ast->getImportSection()
                              .getContent();
  // The size of std::vector is not necessary to be checked.
  auto v = wasm::ownvec<wasm::ImportType>::make_uninitialized(importvec.size());
  for (size_t i = 0; i < v.size(); ++i) {
    auto modname = wasm::Name::make(std::string(importvec[i].getModuleName()));
    auto extname =
        wasm::Name::make(std::string(importvec[i].getExternalName()));
    wasm::own<wasm::ExternType> type;
    switch (importvec[i].getExternalType()) {
    case WasmEdge::ExternalType::Function: {
      auto typeidx = importvec[i].getExternalFuncTypeIdx();
      const auto &functype = static_cast<const wasm_module_t *>(this)
                                 ->ast->getTypeSection()
                                 .getContent()[typeidx]
                                 .getCompositeType()
                                 .getFuncType();
      type = make_functype_from_wasmedge(functype);
      break;
    }
    case WasmEdge::ExternalType::Table: {
      type = make_tabletype_from_wasmedge(importvec[i].getExternalTableType());
      break;
    }
    case WasmEdge::ExternalType::Memory: {
      type =
          make_memorytype_from_wasmedge(importvec[i].getExternalMemoryType());
      break;
    }
    case WasmEdge::ExternalType::Global: {
      type =
          make_globaltype_from_wasmedge(importvec[i].getExternalGlobalType());
      break;
    }
    case WasmEdge::ExternalType::Tag: {
      type = make_tagtype_from_wasmedge(
          importvec[i].getExternalTagType().getDefType());
      break;
    }
    default:
      assumingUnreachable();
    }
    v[i] = wasm::make_own(new (std::nothrow) wasm_importtype_t(
        std::move(modname), std::move(extname), std::move(type)));
  }
  return v;
}

wasm::ownvec<wasm::ExportType> wasm::Module::exports() const {
  // Accumulate the imported instances.
  const auto &importvec = static_cast<const wasm_module_t *>(this)
                              ->ast->getImportSection()
                              .getContent();
  std::vector<const WasmEdge::AST::ImportDesc *> impfuncs;
  std::vector<const WasmEdge::AST::ImportDesc *> imptables;
  std::vector<const WasmEdge::AST::ImportDesc *> impmemories;
  std::vector<const WasmEdge::AST::ImportDesc *> impglobals;
  std::vector<const WasmEdge::AST::ImportDesc *> imptags;
  for (size_t i = 0; i < importvec.size(); ++i) {
    switch (importvec[i].getExternalType()) {
    case WasmEdge::ExternalType::Function:
      impfuncs.push_back(&importvec[i]);
      break;
    case WasmEdge::ExternalType::Table:
      imptables.push_back(&importvec[i]);
      break;
    case WasmEdge::ExternalType::Memory:
      impmemories.push_back(&importvec[i]);
      break;
    case WasmEdge::ExternalType::Global:
      impglobals.push_back(&importvec[i]);
      break;
    case WasmEdge::ExternalType::Tag:
      imptags.push_back(&importvec[i]);
      break;
    default:
      assumingUnreachable();
    }
  }

  const auto &exportvec = static_cast<const wasm_module_t *>(this)
                              ->ast->getExportSection()
                              .getContent();
  // The size of std::vector is not necessary to be checked.
  auto v = wasm::ownvec<wasm::ExportType>::make_uninitialized(exportvec.size());
  for (size_t i = 0; i < v.size(); ++i) {
    auto extname =
        wasm::Name::make(std::string(exportvec[i].getExternalName()));
    auto extidx = exportvec[i].getExternalIndex();
    wasm::own<wasm::ExternType> type;
    switch (exportvec[i].getExternalType()) {
      // For local definitions, the real index = external_index - import_num.
    case WasmEdge::ExternalType::Function: {
      auto typeidx = extidx < impfuncs.size()
                         ? impfuncs[extidx]->getExternalFuncTypeIdx()
                         : static_cast<const wasm_module_t *>(this)
                               ->ast->getFunctionSection()
                               .getContent()[extidx - impfuncs.size()];
      const auto &functype = static_cast<const wasm_module_t *>(this)
                                 ->ast->getTypeSection()
                                 .getContent()[typeidx]
                                 .getCompositeType()
                                 .getFuncType();
      type = make_functype_from_wasmedge(functype);
      break;
    }
    case WasmEdge::ExternalType::Table: {
      const auto &tabletype = extidx < imptables.size()
                                  ? imptables[extidx]->getExternalTableType()
                                  : static_cast<const wasm_module_t *>(this)
                                        ->ast->getTableSection()
                                        .getContent()[extidx - imptables.size()]
                                        .getTableType();
      type = make_tabletype_from_wasmedge(tabletype);
      break;
    }
    case WasmEdge::ExternalType::Memory: {
      const auto &memorytype =
          extidx < impmemories.size()
              ? impmemories[extidx]->getExternalMemoryType()
              : static_cast<const wasm_module_t *>(this)
                    ->ast->getMemorySection()
                    .getContent()[extidx - impmemories.size()];
      type = make_memorytype_from_wasmedge(memorytype);
      break;
    }
    case WasmEdge::ExternalType::Global: {
      const auto &globaltype =
          extidx < impglobals.size()
              ? impglobals[extidx]->getExternalGlobalType()
              : static_cast<const wasm_module_t *>(this)
                    ->ast->getGlobalSection()
                    .getContent()[extidx - impglobals.size()]
                    .getGlobalType();
      type = make_globaltype_from_wasmedge(globaltype);
      break;
    }
    case WasmEdge::ExternalType::Tag: {
      const auto &tag = extidx < imptags.size()
                            ? imptags[extidx]->getExternalTagType()
                            : static_cast<const wasm_module_t *>(this)
                                  ->ast->getTagSection()
                                  .getContent()[extidx - imptags.size()];
      type = make_tagtype_from_wasmedge(tag.getDefType());
      break;
    }
    default:
      assumingUnreachable();
    }
    v[i] = wasm::make_own(new (std::nothrow) wasm_exporttype_t(
        std::move(extname), std::move(type)));
  }
  return v;
}

wasm::own<wasm::Shared<wasm::Module>> wasm::Module::share() const {
  return wasm::make_own(new (std::nothrow) wasm_shared_module_t(
      static_cast<const wasm_module_t *>(this)->binary.copy()));
}

wasm::own<wasm::Module>
wasm::Module::obtain(wasm::Store *store,
                     const wasm::Shared<wasm::Module> *module) {
  return wasm::Module::deserialize(
      store, static_cast<const wasm_shared_module_t *>(module)->binary);
}

wasm::vec<byte_t> wasm::Module::serialize() const {
  // Re-emit the AST as canonical wasm binary via WasmEdge's Serializer. On
  // failure (e.g. unsupported AST feature) fall back to the original binary
  // so the wasm-c-api round-trip contract (serialize → deserialize → equiv
  // module) still holds.
  auto *self = static_cast<const wasm_module_t *>(this);
  if (self->ast && self->store) {
    if (auto bytes = self->store->load.serializeModule(*self->ast)) {
      auto out = wasm::vec<byte_t>::make_uninitialized(bytes->size());
      std::copy(bytes->begin(), bytes->end(), out.get());
      return out;
    }
  }
  return self->binary.copy();
}

wasm::own<wasm::Module>
wasm::Module::deserialize(wasm::Store *store,
                          const wasm::vec<byte_t> &vec_byte) {
  // The serialized form is canonical wasm binary; re-parse via the regular
  // module-loading path.
  return make(store, vec_byte);
}

// <<<<<<<< wasm::Modules functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm::Shared functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

void wasm::Shared<wasm::Module>::destroy() {
  delete static_cast<wasm_shared_module_t *>(this);
}

// <<<<<<<< wasm::Shared functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm::Func functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

void wasm::Func::destroy() { static_cast<wasm_func_t *>(this)->decrease_ref(); }

wasm::own<wasm::Func> wasm::Func::make(wasm::Store *store,
                                       const wasm::FuncType *type,
                                       wasm::Func::callback callback) {
  if (store && type && callback) {
    return wasm::make_own(wasm_func_t::checked(
        new (std::nothrow) wasm_func_t(store, *type, callback)));
  }
  return nullptr;
}

wasm::own<wasm::Func> wasm::Func::make(wasm::Store *store,
                                       const wasm::FuncType *type,
                                       wasm::Func::callback_with_env callback,
                                       void *env, void (*finalizer)(void *)) {
  if (store && type && callback) {
    return wasm::make_own(wasm_func_t::checked(new (std::nothrow) wasm_func_t(
        store, *type, callback, env, finalizer)));
  }
  return nullptr;
}

wasm::own<wasm::Func> wasm::Func::copy() const {
  return static_cast<const wasm_func_t *>(this)->copy_ref();
}

wasm::own<wasm::FuncType> wasm::Func::type() const {
  if (const auto *inst = static_cast<const wasm_func_t *>(this)->inst()) {
    return make_functype_from_wasmedge(inst->getFuncType());
  }
  return wasm::FuncType::make();
}

size_t wasm::Func::param_arity() const {
  const auto *inst = static_cast<const wasm_func_t *>(this)->inst();
  if (inst) {
    return static_cast<size_t>(inst->getFuncType().getParamTypes().size());
  }
  return 0;
}

size_t wasm::Func::result_arity() const {
  const auto *inst = static_cast<const wasm_func_t *>(this)->inst();
  if (inst) {
    return static_cast<size_t>(inst->getFuncType().getReturnTypes().size());
  }
  return 0;
}

wasm::own<wasm::Trap> wasm::Func::call(const wasm::vec<wasm::Val> &args,
                                       wasm::vec<wasm::Val> &results) const {
  auto *self = static_cast<const wasm_func_t *>(this);
  const auto *inst = self->inst();
  if (!inst) {
    return buildTrap(self->store, WasmEdge::ErrCode::Value::AccessNullFunc);
  }
  const auto &ftype = inst->getFuncType();
  const auto &ptypes = ftype.getParamTypes();
  const auto &rtypes = ftype.getReturnTypes();
  if (!is_functype_supported(ftype)) {
    return buildTrap(self->store, WasmEdge::ErrCode::Value::FuncSigMismatch,
                     lookupFuncIdx(inst));
  }

  if (args.size() != ptypes.size()) {
    return buildTrap(self->store, WasmEdge::ErrCode::Value::FuncSigMismatch,
                     lookupFuncIdx(inst));
  }
  for (size_t i = 0; i < ptypes.size(); ++i) {
    if (!is_valkind_matched(make_valtype_from_wasmedge(ptypes[i])->kind(),
                            args[i].kind())) {
      return buildTrap(self->store, WasmEdge::ErrCode::Value::FuncSigMismatch,
                       lookupFuncIdx(inst));
    }
  }

  std::vector<WasmEdge::ValVariant> params(ptypes.size());
  for (size_t i = 0; i < ptypes.size(); ++i) {
    auto param = conv_cppval_to_wasmedge(args[i], ptypes[i], inst->getModule());
    if (!param) {
      return buildTrap(self->store, WasmEdge::ErrCode::Value::RefHeapFull,
                       lookupFuncIdx(inst));
    }
    params[i] = std::move(*param);
  }

  auto res = self->store->engine->exec.invoke(inst, params, ptypes);
  if (!res) {
    return buildTrap(self->store, res.error(), lookupFuncIdx(inst));
  }
  if (results.size() < rtypes.size()) {
    results = wasm::vec<wasm::Val>::make_uninitialized(rtypes.size());
  }
  for (size_t i = 0; i < rtypes.size(); ++i) {
    results[i] =
        conv_cppval_from_wasmedge(self->store, (*res)[i].first, rtypes[i]);
  }
  release_results(self->store->engine->exec, *res);
  return nullptr;
}

// <<<<<<<< wasm::Func functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm::Global functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

void wasm::Global::destroy() {
  static_cast<wasm_global_t *>(this)->decrease_ref();
}

wasm::own<wasm::Global> wasm::Global::make(wasm::Store *store,
                                           const wasm::GlobalType *type,
                                           const wasm::Val &val) {
  if (store && type &&
      is_valkind_matched(type->content()->kind(), val.kind())) {
    auto global =
        wasm::make_own(new (std::nothrow) wasm_global_t(store, *type, val));
    if (global && static_cast<wasm_global_t *>(global.get())->inst == nullptr) {
      return nullptr;
    }
    return global;
  }
  return nullptr;
}

wasm::own<wasm::Global> wasm::Global::copy() const {
  return static_cast<const wasm_global_t *>(this)->copy_ref();
}

wasm::own<wasm::GlobalType> wasm::Global::type() const {
  return make_globaltype_from_wasmedge(
      static_cast<const wasm_global_t *>(this)->inst->getGlobalType());
}

wasm::Val wasm::Global::get() const {
  auto *self = static_cast<const wasm_global_t *>(this);
  const auto &vt = self->inst->getGlobalType().getValType();
  const auto val = self->inst->getValue();
  if (vt.isFuncRefType()) {
    WasmEdge::Runtime::markEscaped(val.get<WasmEdge::RefVariant>(), nullptr);
  }
  return conv_cppval_from_wasmedge(self->store, val, vt);
}

void wasm::Global::set(const wasm::Val &val) {
  // Replace the kept init value here. If the value type is a reference, this
  // will help to keep the reference count.
  auto *global = static_cast<wasm_global_t *>(this);
  const auto &gt = global->inst->getGlobalType();
  if (gt.getValMut() != WasmEdge::ValMut::Var) {
    return;
  }
  auto vt = make_valtype_from_wasmedge(gt.getValType());
  if (!vt || !is_valkind_matched(vt->kind(), val.kind())) {
    return;
  }
  if (gt.getValType().isRefType()) {
    auto ref = make_stored_ref(gt.getValType(), global->inst->getModule(),
                               val.is_ref() ? val.ref() : nullptr);
    if (!ref) {
      return;
    }
    const WasmEdge::GC::MutatorScope mutator(
        WasmEdge::Span<const WasmEdge::RefVariant>(&*ref, 1));
    global->inst->setValue(WasmEdge::ValVariant(*ref));
    global->keepval = val.copy();
    return;
  }
  auto conv = conv_cppval_to_wasmedge(val, gt.getValType(), nullptr);
  if (!conv) {
    return;
  }
  global->inst->setValue(*conv);
}

// <<<<<<<< wasm::Global functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm::Table functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

void wasm::Table::destroy() {
  static_cast<wasm_table_t *>(this)->decrease_ref();
}

wasm::own<wasm::Table> wasm::Table::make(wasm::Store *store,
                                         const wasm::TableType *type,
                                         const wasm::Ref *init) {
  if (store && type) {
    auto table =
        wasm::make_own(new (std::nothrow) wasm_table_t(store, *type, init));
    if (table) {
      const auto *inst = static_cast<wasm_table_t *>(table.get())->inst;
      if (inst == nullptr ||
          inst->getSize() !=
              std::min<uint64_t>(type->limits().min, inst->getSizeLimit())) {
        return nullptr;
      }
    }
    return table;
  }
  return nullptr;
}

wasm::own<wasm::Table> wasm::Table::copy() const {
  return static_cast<const wasm_table_t *>(this)->copy_ref();
}

wasm::own<wasm::TableType> wasm::Table::type() const {
  return make_tabletype_from_wasmedge(
      static_cast<const wasm_table_t *>(this)->inst->getTableType());
}

wasm::own<wasm::Ref> wasm::Table::get(wasm::Table::size_t index) const {
  auto *self = static_cast<const wasm_table_t *>(this);
  auto *inst = self->inst;
  if (auto res = inst->loadRef(static_cast<uint32_t>(index));
      res && !(*res).isNull()) {
    if (inst->getTableType().getRefType().isFuncRefType()) {
      WasmEdge::Runtime::markEscaped(*res, nullptr);
      // Non-owning wrap; the FunctionInstance lives in the table's module.
      return make_funcref(self->store, retrieve_funcinst(*res));
    } else if (inst->getTableType().getRefType().isExternRefType()) {
      auto *ref = (*res).getExternPtr<wasm_ref_t>(kExternTag);
      return ref ? ref->copy_ref() : nullptr;
    }
  }
  return nullptr;
}

bool wasm::Table::set(wasm::Table::size_t index, const wasm::Ref *ref) {
  auto *inst = static_cast<wasm_table_t *>(this)->inst;
  if (index >= inst->getSize()) {
    return false;
  }
  const auto val = make_table_value(*inst, ref);
  if (!val) {
    return false;
  }
  const WasmEdge::GC::MutatorScope mutator(
      WasmEdge::Span<const WasmEdge::RefVariant>(&*val, 1));
  return inst->setRefAddr(index, *val).has_value();
}

wasm::Table::size_t wasm::Table::size() const {
  return static_cast<wasm::Table::size_t>(
      static_cast<const wasm_table_t *>(this)
          ->inst->readLock()
          .getRefs()
          .size());
}

bool wasm::Table::grow(wasm::Table::size_t delta, const wasm::Ref *ref) {
  auto *inst = static_cast<wasm_table_t *>(this)->inst;
  if (delta == 0) {
    return is_storable_ref(inst->getTableType().getRefType(), inst->getModule(),
                           ref);
  }
  if (!inst->canGrow(delta)) {
    return false;
  }
  const auto val = make_table_value(*inst, ref);
  if (!val) {
    return false;
  }
  const WasmEdge::GC::MutatorScope mutator(
      WasmEdge::Span<const WasmEdge::RefVariant>(&*val, 1));
  return inst->growTable(delta, *val).has_value();
}

// <<<<<<<< wasm::Table functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm::Memory functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

void wasm::Memory::destroy() {
  static_cast<wasm_memory_t *>(this)->decrease_ref();
}

wasm::own<wasm::Memory> wasm::Memory::make(wasm::Store *store,
                                           const wasm::MemoryType *type) {
  if (store && type) {
    auto memory =
        wasm::make_own(new (std::nothrow) wasm_memory_t(store, *type));
    if (memory &&
        static_cast<wasm_memory_t *>(memory.get())->inst->getDataPtr() ==
            nullptr) {
      return nullptr;
    }
    return memory;
  }
  return nullptr;
}

wasm::own<wasm::Memory> wasm::Memory::copy() const {
  return static_cast<const wasm_memory_t *>(this)->copy_ref();
}

wasm::own<wasm::MemoryType> wasm::Memory::type() const {
  const auto &type =
      static_cast<const wasm_memory_t *>(this)->inst->getMemoryType();
  return wasm::MemoryType::make(
      type.getLimit().hasMax()
          ? wasm::Limits(static_cast<uint32_t>(type.getLimit().getMin()),
                         static_cast<uint32_t>(type.getLimit().getMax()))
          : wasm::Limits(static_cast<uint32_t>(type.getLimit().getMin())));
}

byte_t *wasm::Memory::data() const {
  return static_cast<const wasm_memory_t *>(this)->inst->getPointer<byte_t *>(
      0);
}

size_t wasm::Memory::data_size() const {
  return static_cast<size_t>(
      static_cast<const wasm_memory_t *>(this)->inst->getPageSize() *
      wasm::Memory::page_size);
}

wasm::Memory::pages_t wasm::Memory::size() const {
  return static_cast<wasm::Memory::pages_t>(
      static_cast<const wasm_memory_t *>(this)->inst->getPageSize());
}

bool wasm::Memory::grow(wasm::Memory::pages_t delta) {
  if (static_cast<wasm_memory_t *>(this)->inst->growPage(
          static_cast<uint32_t>(delta))) {
    return true;
  } else {
    return false;
  }
}

// <<<<<<<< wasm::Memory functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm::Extern functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

void wasm::Extern::destroy() {
  static_cast<wasm_extern_t *>(this)->decrease_ref();
}

wasm::own<wasm::Extern> wasm::Extern::copy() const {
  return static_cast<const wasm_extern_t *>(this)->copy_ref();
}

wasm::ExternKind wasm::Extern::kind() const {
  return static_cast<const wasm_extern_t *>(this)->mkind;
}

wasm::own<wasm::ExternType> wasm::Extern::type() const {
  switch (kind()) {
  case wasm::ExternKind::FUNC:
    return func()->type();
  case wasm::ExternKind::GLOBAL:
    return global()->type();
  case wasm::ExternKind::TABLE:
    return table()->type();
  case wasm::ExternKind::MEMORY:
    return memory()->type();
  case wasm::ExternKind::TAG: {
    const auto *tag = static_cast<const wasm_tag_t *>(this);
    if (!tag->inst || !tag->inst->getTagType().hasDefType()) {
      return nullptr;
    }
    return make_tagtype_from_wasmedge(tag->inst->getTagType().getDefType());
  }
  default:
    assumingUnreachable();
  }
}

WASM_EXTERNTYPE_CPP_CONV(func, Func, , FUNC, )
WASM_EXTERNTYPE_CPP_CONV(func, Func, , FUNC, const)
WASM_EXTERNTYPE_CPP_CONV(global, Global, , GLOBAL, )
WASM_EXTERNTYPE_CPP_CONV(global, Global, , GLOBAL, const)
WASM_EXTERNTYPE_CPP_CONV(table, Table, , TABLE, )
WASM_EXTERNTYPE_CPP_CONV(table, Table, , TABLE, const)
WASM_EXTERNTYPE_CPP_CONV(memory, Memory, , MEMORY, )
WASM_EXTERNTYPE_CPP_CONV(memory, Memory, , MEMORY, const)

// <<<<<<<< wasm::Extern functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> wasm::Instance functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

void wasm::Instance::destroy() {
  static_cast<wasm_instance_t *>(this)->decrease_ref();
}

wasm::own<wasm::Instance>
wasm::Instance::make(wasm::Store *store, const wasm::Module *module,
                     const wasm::vec<wasm::Extern *> &imports,
                     own<wasm::Trap> *trap_out) {
  if (trap_out) {
    *trap_out = nullptr;
  }
  if (!store || !module) {
    return nullptr;
  }
  auto *cstore = static_cast<wasm_store_t *>(store);
  auto *cmodule = static_cast<const wasm_module_t *>(module);

  // The user's imports vec must align positionally with the module's import
  // declarations; reject up front if the sizes don't match.
  const auto &importsec = cmodule->ast->getImportSection().getContent();
  if (imports.size() < importsec.size()) {
    return nullptr;
  }

  // One shim per distinct module-name (executor resolves by name).
  std::unordered_map<std::string, std::unique_ptr<wasm_import_module_t>> modmap;
  try {
    for (size_t i = 0; i < importsec.size(); ++i) {
      auto *ext = imports[i];
      if (!ext) {
        return nullptr;
      }
      auto modname = std::string(importsec[i].getModuleName());
      auto name = std::string(importsec[i].getExternalName());
      auto it = modmap.find(modname);
      if (it == modmap.end()) {
        it = modmap
                 .emplace(modname,
                          std::make_unique<wasm_import_module_t>(modname))
                 .first;
      }
      auto *modinst = it->second.get();
      modinst->imports.push_back(ext->copy());
      switch (ext->kind()) {
      case wasm::ExternKind::FUNC: {
        auto *cfunc = static_cast<wasm_func_t *>(ext->func());
        auto *cinst = cfunc ? cfunc->inst() : nullptr;
        if (!cinst) {
          return nullptr;
        }
        if (auto res = modinst->aliasFunc(name, cinst); !res) {
          if (trap_out) {
            *trap_out = buildTrap(store, res.error());
          }
          return nullptr;
        }
        break;
      }
      case wasm::ExternKind::GLOBAL: {
        auto *cglob = static_cast<wasm_global_t *>(ext->global());
        if (!cglob || !cglob->inst) {
          return nullptr;
        }
        modinst->aliasGlobal(name, cglob->inst);
        break;
      }
      case wasm::ExternKind::TABLE: {
        auto *ctab = static_cast<wasm_table_t *>(ext->table());
        if (!ctab || !ctab->inst) {
          return nullptr;
        }
        modinst->aliasTable(name, ctab->inst);
        break;
      }
      case wasm::ExternKind::MEMORY: {
        auto *cmem = static_cast<wasm_memory_t *>(ext->memory());
        if (!cmem || !cmem->inst) {
          return nullptr;
        }
        modinst->aliasMemory(name, cmem->inst);
        break;
      }
      case wasm::ExternKind::TAG: {
        auto *ctag = static_cast<const wasm_tag_t *>(ext);
        if (!ctag->inst) {
          return nullptr;
        }
        modinst->aliasTag(name, ctag->inst);
        break;
      }
      default:
        return nullptr;
      }
    }
  } catch (const std::bad_alloc &) {
    return nullptr;
  }

  // The nodes of the store's instance map for the new instance: one for each
  // import module, and one with a null key for the module instance.
  wasm_store_t::instance_map_t instanceNodes;
  try {
    instanceNodes.emplace(nullptr, nullptr);
    for (const auto &kv : modmap) {
      instanceNodes.emplace(kv.second.get(), nullptr);
    }
  } catch (const std::bad_alloc &) {
    return nullptr;
  }
  // The failed module keeps the shims that it imports, and each shim keeps
  // its imports until the last holder of the module releases it.
  auto terminate_failed_shims = [&](auto &shims) noexcept {
    for (auto &imp : shims) {
      imp->link_failed(cstore);
      imp.release()->terminate();
    }
  };

  // Capture export order, since ModuleInstance's export maps are alphabetical.
  // Make every list before the shims are registered, so the undo of a
  // registration needs no allocation.
  std::vector<wasm_instance_t::export_entry_t> exportorder;
  std::vector<std::unique_ptr<wasm_import_module_t>> importmods;
  std::vector<std::string_view> registered;
  try {
    for (const auto &exp : cmodule->ast->getExportSection().getContent()) {
      exportorder.push_back(
          {std::string(exp.getExternalName()), exp.getExternalType()});
    }
    importmods.reserve(modmap.size());
    registered.reserve(modmap.size());
  } catch (const std::bad_alloc &) {
    return nullptr;
  }

  // Temporarily register each shim so instantiateModule can resolve imports
  // by name. The names go away before the shims do, also on a failure.
  struct unregister_t {
    wasm_store_t *store;
    std::vector<std::string_view> &names;
    void run() noexcept {
      for (const auto n : names) {
        store->store.unregisterModule(n);
      }
      names.clear();
    }
    ~unregister_t() noexcept { run(); }
  } unregister{cstore, registered};
  try {
    for (auto &kv : modmap) {
      if (!cstore->engine->exec.registerModule(cstore->store, *(kv.second))) {
        return nullptr;
      }
      registered.push_back(kv.first);
      importmods.push_back(std::move(kv.second));
    }
  } catch (const std::bad_alloc &) {
    return nullptr;
  }

  struct instantiating_t {
    wasm_store_t *store;
    explicit instantiating_t(wasm_store_t *s) noexcept : store(s) {
      ++store->instantiating;
    }
    ~instantiating_t() noexcept {
      if (--store->instantiating == 0) {
        while (store->pending) {
          store->pending->unlink_pending();
        }
      }
    }
  } instantiating(cstore);

  // Instantiate, then unregister regardless of outcome.
  auto res =
      cstore->engine->exec.instantiateModule(cstore->store, *cmodule->ast);
  unregister.run();
  if (!res) {
    if (trap_out) {
      *trap_out =
          buildTrap(store, res.error(),
                    cmodule->ast->getStartSection().getContent().value_or(0));
    }
    terminate_failed_shims(importmods);
    return nullptr;
  }

  auto *inst = new (std::nothrow)
      wasm_instance_t(store, std::move(*res), std::move(importmods),
                      std::move(exportorder), std::move(instanceNodes));
  if (!inst) {
    (*res).release()->terminate();
    terminate_failed_shims(importmods);
  }
  return wasm::make_own(inst);
}

wasm::own<wasm::Instance> wasm::Instance::copy() const {
  return static_cast<const wasm_instance_t *>(this)->copy_ref();
}

wasm::ownvec<wasm::Extern> wasm::Instance::exports() const {
  auto *self = static_cast<const wasm_instance_t *>(this);
  if (!self->modinst) {
    return wasm::ownvec<wasm::Extern>::make();
  }
  auto v =
      wasm::ownvec<wasm::Extern>::make_uninitialized(self->exportorder.size());
  for (size_t i = 0; i < self->exportorder.size(); ++i) {
    const auto &entry = self->exportorder[i];
    switch (entry.kind) {
    case WasmEdge::ExternalType::Function: {
      auto *fi = self->modinst->findFuncExports(entry.name);
      if (!fi) {
        return wasm::ownvec<wasm::Extern>::make();
      }
      v[i] = wasm::own<wasm::Extern>(static_cast<wasm::Extern *>(
          static_cast<wasm::Func *>(wasm_func_t::checked(
              new (std::nothrow) wasm_func_t(self->store, fi)))));
      break;
    }
    case WasmEdge::ExternalType::Global: {
      auto *gi = self->modinst->findGlobalExports(entry.name);
      if (!gi) {
        return wasm::ownvec<wasm::Extern>::make();
      }
      v[i] = wasm::own<wasm::Extern>(
          static_cast<wasm::Extern *>(static_cast<wasm::Global *>(
              new (std::nothrow) wasm_global_t(self->store, gi))));
      break;
    }
    case WasmEdge::ExternalType::Table: {
      auto *ti = self->modinst->findTableExports(entry.name);
      if (!ti) {
        return wasm::ownvec<wasm::Extern>::make();
      }
      v[i] = wasm::own<wasm::Extern>(
          static_cast<wasm::Extern *>(static_cast<wasm::Table *>(
              new (std::nothrow) wasm_table_t(self->store, ti))));
      break;
    }
    case WasmEdge::ExternalType::Memory: {
      auto *mi = self->modinst->findMemoryExports(entry.name);
      if (!mi) {
        return wasm::ownvec<wasm::Extern>::make();
      }
      v[i] = wasm::own<wasm::Extern>(
          static_cast<wasm::Extern *>(static_cast<wasm::Memory *>(
              new (std::nothrow) wasm_memory_t(self->store, mi))));
      break;
    }
    case WasmEdge::ExternalType::Tag: {
      auto *ti = self->modinst->findTagExports(entry.name);
      if (!ti) {
        return wasm::ownvec<wasm::Extern>::make();
      }
      v[i] = wasm::own<wasm::Extern>(static_cast<wasm::Extern *>(
          new (std::nothrow) wasm_tag_t(self->store, ti)));
      break;
    }
    default:
      return wasm::ownvec<wasm::Extern>::make();
    }
  }
  return v;
}

// <<<<<<<< wasm::Instance functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<
