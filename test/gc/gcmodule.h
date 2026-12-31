// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/gc/gcmodule.h - Guest modules of the GC tests -------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the helpers that run a guest module of a GC test in the
/// interpreter, in AOT code, and in JIT code, on the collector of the process.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/configure.h"
#include "common/filesystem.h"
#include "common/span.h"
#include "common/types.h"
#include "executor/executor.h"
#include "gc/controller.h"
#include "gchelpers.h"
#include "loader/loader.h"
#include "runtime/hostfunc.h"
#include "runtime/instance/module.h"
#include "runtime/refheap.h"
#include "runtime/storemgr.h"
#include "validator/validator.h"
#ifdef WASMEDGE_USE_LLVM
#include "llvm/codegen.h"
#include "llvm/compiler.h"
#include "llvm/jit.h"
#endif

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace GCTest {

/// The code that runs a guest function.
enum class Engine : uint8_t { Interpreter, AOT, JIT };

inline const char *getEngineName(Engine E) noexcept {
  switch (E) {
  case Engine::Interpreter:
    return "interpreter";
  case Engine::AOT:
    return "AOT";
  default:
    return "JIT";
  }
}

/// The engines of this build, the interpreter first.
inline std::vector<Engine> getEngines() {
#ifdef WASMEDGE_USE_LLVM
  return {Engine::Interpreter, Engine::AOT, Engine::JIT};
#else
  return {Engine::Interpreter};
#endif
}

/// The compiled engines of this build.
inline std::vector<Engine> getCompiledEngines() {
#ifdef WASMEDGE_USE_LLVM
  return {Engine::AOT, Engine::JIT};
#else
  return {};
#endif
}

/// Call `F` with each engine of this build.
template <typename Fn> void forEachEngine(Fn &&F) {
  for (const auto E : getEngines()) {
    SCOPED_TRACE(getEngineName(E));
    F(E);
  }
}

/// The configuration of a guest module: `Base` with the threads proposal.
inline Configure getEngineConfigure(Engine E, Configure Conf = {}) {
  Conf.addProposal(Proposal::Threads);
  if (E == Engine::AOT) {
    Conf.getCompilerConfigure().setOutputFormat(
        CompilerConfigure::OutputFormat::Wasm);
    Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
  }
  return Conf;
}

/// Load and validate `Wasm`, and compile it for a compiled engine.
inline std::unique_ptr<AST::Module> loadModule(Span<const Byte> Wasm, Engine E,
                                               const Configure &Base = {}) {
  const Configure Conf = getEngineConfigure(E, Base);
  Loader::Loader Load(Conf, &Executor::Executor::Intrinsics);
  auto Mod = Load.parseModule(Wasm);
  EXPECT_TRUE(Mod);
  if (!Mod) {
    return nullptr;
  }
  EXPECT_TRUE(Validator::Validator(Conf).validate(**Mod));
#ifdef WASMEDGE_USE_LLVM
  if (E == Engine::JIT) {
    auto Data =
        LLVM::Compiler(Conf).compile(**Mod, LLVM::Compiler::Consumer::JIT);
    EXPECT_TRUE(Data);
    auto Exec = LLVM::JIT(Conf).load(std::move(*Data));
    EXPECT_TRUE(Exec);
    EXPECT_TRUE(Load.loadExecutable(**Mod, *Exec));
  } else if (E == Engine::AOT) {
    const auto Path =
        std::filesystem::temp_directory_path() /
        u8path("GCModule-" + std::to_string(std::random_device{}()) + ".wasm");
    auto Data =
        LLVM::Compiler(Conf).compile(**Mod, LLVM::Compiler::Consumer::CodeGen);
    EXPECT_TRUE(Data);
    EXPECT_TRUE(LLVM::CodeGen(Conf).codegen(Wasm, std::move(*Data), Path));
    Mod = Load.parseModule(Path);
    std::error_code EC;
    std::filesystem::remove(Path, EC);
    EXPECT_TRUE(Mod);
    if (!Mod) {
      return nullptr;
    }
    EXPECT_TRUE(Validator::Validator(Conf).validate(**Mod));
  }
#endif
  return std::move(*Mod);
}

/// A host function that calls a function of the test.
class HostCall : public Runtime::HostFunctionBase {
public:
  using Body = std::function<Expect<void>(
      const Runtime::CallingFrame &, Span<const ValVariant>, Span<ValVariant>)>;
  HostCall(std::vector<ValType> Params, std::vector<ValType> Results, Body F)
      : HostFunctionBase(0), Func(std::move(F)) {
    auto &Type = DefType.getCompositeType().getFuncType();
    Type.getParamTypes() = std::move(Params);
    Type.getReturnTypes() = std::move(Results);
  }
  Expect<void> run(const Runtime::CallingFrame &Frame,
                   Span<const ValVariant> Args,
                   Span<ValVariant> Rets) override {
    return Func(Frame, Args, Rets);
  }

private:
  Body Func;
};

/// An executor with a store, a host module named "host", and the instances of
/// guest modules.
class GuestRunner {
public:
  explicit GuestRunner(Engine E, const Configure &Base = {})
      : Eng(E), Conf(Base), Ex(getEngineConfigure(E, Base)) {}
  ~GuestRunner() {
    Ex.getProducer().beginTeardown();
    Instances.clear();
    Modules.clear();
  }

  Engine getEngine() const noexcept { return Eng; }
  Executor::Executor &getExecutor() noexcept { return Ex; }
  Runtime::StoreManager &getStore() noexcept { return Store; }
  Runtime::Instance::ModuleInstance &getHost() noexcept { return Host; }

  /// Add a host function to the host module, before the first instance.
  void addHostFunc(std::string_view Name, std::vector<ValType> Params,
                   std::vector<ValType> Results, HostCall::Body F) {
    Host.addHostFunc(Name, std::make_unique<HostCall>(std::move(Params),
                                                      std::move(Results),
                                                      std::move(F)));
  }

  /// Instantiate `Wasm`, and register it under `Name` if it is not empty.
  /// Returns the instance, or null.
  Runtime::Instance::ModuleInstance *instantiate(Span<const Byte> Wasm,
                                                 std::string_view Name = {}) {
    if (!HostRegistered) {
      EXPECT_TRUE(Ex.registerModule(Store, Host));
      HostRegistered = true;
    }
    auto Mod = loadModule(Wasm, Eng, Conf);
    if (!Mod) {
      return nullptr;
    }
    auto Inst = Name.empty() ? Ex.instantiateModule(Store, *Mod)
                             : Ex.registerModule(Store, *Mod, Name);
    EXPECT_TRUE(Inst);
    if (!Inst) {
      return nullptr;
    }
    Modules.push_back(std::move(Mod));
    Instances.push_back(std::move(*Inst));
    return Instances.back().get();
  }

  /// Run the export `Name` of the last instance.
  Expect<std::vector<std::pair<ValVariant, ValType>>>
  invoke(std::string_view Name, std::vector<ValVariant> Args = {},
         std::vector<ValType> Types = {}) {
    return invoke(*Instances.back(), Name, std::move(Args), std::move(Types));
  }
  Expect<std::vector<std::pair<ValVariant, ValType>>>
  invoke(const Runtime::Instance::ModuleInstance &Inst, std::string_view Name,
         std::vector<ValVariant> Args = {}, std::vector<ValType> Types = {}) {
    const auto *Func = Inst.findFuncExports(Name);
    EXPECT_NE(Func, nullptr) << Name;
    if (Func == nullptr) {
      return Unexpect(ErrCode::Value::FuncNotFound);
    }
    EXPECT_EQ(Func->isCompiledFunction(), Eng != Engine::Interpreter) << Name;
    if (Types.empty()) {
      Types.assign(Args.size(), ValType(TypeCode::I32));
    }
    return Ex.invoke(Func, Args, Types);
  }
  /// Run the export `Name`, which returns one i32.
  uint32_t call(std::string_view Name, std::vector<ValVariant> Args = {}) {
    auto Res = invoke(Name, std::move(Args));
    EXPECT_TRUE(Res) << Name;
    return Res && !Res->empty() ? (*Res)[0].first.get<uint32_t>() : 0;
  }

  /// Drop an instance, and its module.
  void drop(const Runtime::Instance::ModuleInstance *Inst) {
    for (size_t I = 0; I < Instances.size(); ++I) {
      if (Instances[I].get() == Inst) {
        Instances.erase(Instances.begin() + static_cast<ptrdiff_t>(I));
        Modules.erase(Modules.begin() + static_cast<ptrdiff_t>(I));
        return;
      }
    }
  }

private:
  const Engine Eng;
  const Configure Conf;
  Executor::Executor Ex;
  Runtime::StoreManager Store;
  Runtime::Instance::ModuleInstance Host{"host"};
  bool HostRegistered = false;
  std::vector<std::unique_ptr<AST::Module>> Modules;
  std::vector<std::unique_ptr<Runtime::Instance::ModuleInstance>> Instances;
};

/// The controller of the process.
inline GC::Controller &getProcessController() {
  return *Runtime::RefHeap::getGlobal()->getController();
}

/// Whether `Word` names a live object of the heap of the process.
inline bool isLiveInProcess(uint64_t Word) {
  return Runtime::RefHeap::getGlobal()->isLiveObject(Word);
}

/// Live bytes of the heap of the process after a collection.
inline uint64_t getSettledBytes() {
  auto &C = getProcessController();
  EXPECT_TRUE(C.collect());
  return C.getAllocator().getLiveBytes();
}

/// A new node of the type `getNodeType` in the heap of the process, or null.
/// No root holds it.
inline RefVariant newProcessNode(uint32_t Value, RefVariant Next = {}) {
  auto &A = getProcessController().getAllocator();
  auto Slot = A.reserve(Runtime::HeapKind::Struct, getNodeType(), 0,
                        2 * sizeof(uint64_t));
  if (!Slot) {
    return {};
  }
  uint8_t *const Payload =
      Slot->getDataView().Slot + sizeof(Runtime::HeapHeader);
  std::memcpy(Payload, &Value, sizeof(Value));
  new (Payload + sizeof(uint64_t)) uint64_t(Next.getOffset());
  return A.publish(std::move(*Slot));
}

/// The 8-byte word `Index` of the payload of a struct or an array in the heap
/// of the process: the word 1 is the reference of a node, and the word `Index`
/// is the element `Index` of an array of references.
inline uint64_t *getProcessWord(RefVariant Obj, uint32_t Index) {
  auto *Header = Runtime::RefHeap::getGlobal()->getHeader(Obj.getOffset());
  return reinterpret_cast<uint64_t *>(reinterpret_cast<uint8_t *>(Header) +
                                      sizeof(Runtime::HeapHeader)) +
         Index;
}

/// The `i32` field of a node in the heap of the process.
inline uint32_t getProcessValue(RefVariant Node) {
  uint32_t Value;
  std::memcpy(&Value, getProcessWord(Node, 0), sizeof(Value));
  return Value;
}

const ValType kAnyRef(TypeCode::RefNull, TypeCode::AnyRef);

/// A cycle of the collector of the process on another thread. From `start` to
/// `finish`, it waits at the first call of a hook, the termination check by
/// default, while the mutators run.
class HeldCycle {
public:
  HeldCycle() = default;
  HeldCycle(const HeldCycle &) = delete;
  HeldCycle &operator=(const HeldCycle &) = delete;
  ~HeldCycle() { finish(); }

  void start(std::function<void()> GC::Allocator::Hooks::*Hook =
                 &GC::Allocator::Hooks::PreTerminationCAS,
             GC::CycleKind Kind = GC::CycleKind::Object) {
    GC::Allocator::Hooks H;
    H.*Hook = [this] {
      if (!Used.exchange(true)) {
        Paused.store(true);
        waitFor([this] { return Resumed.load(); });
      }
    };
    getProcessController().getAllocator().setHooks(std::move(H));
    Driver = std::thread(
        [Kind] { EXPECT_TRUE(getProcessController().collect(Kind)); });
    waitFor([this] { return Paused.load(); });
  }
  void finish() {
    if (Driver.joinable()) {
      Resumed.store(true);
      Driver.join();
      getProcessController().getAllocator().setHooks({});
    }
  }

private:
  std::atomic<bool> Used{false}, Paused{false}, Resumed{false};
  std::thread Driver;
};

/// A guest runner with host functions for the tests of roots. `make` returns
/// `Made`, and `extern` returns it as an externref. `offset` gives the word
/// of `Wide` as an `i64`. `hold` and `release` start and end a held cycle.
/// `collect` runs a cycle and then `AfterCollect`, and `call` returns the
/// result of `Call`.
struct ShadowRunner {
  explicit ShadowRunner(Engine E, const Configure &Base = {}) : R(E, Base) {
    R.addHostFunc("make", {}, {kAnyRef},
                  [this](const Runtime::CallingFrame &, Span<const ValVariant>,
                         Span<ValVariant> Rets) -> Expect<void> {
                    Rets[0] = Made;
                    return {};
                  });
    R.addHostFunc("extern", {},
                  {ValType(TypeCode::RefNull, TypeCode::ExternRef)},
                  [this](const Runtime::CallingFrame &, Span<const ValVariant>,
                         Span<ValVariant> Rets) -> Expect<void> {
                    Rets[0] = Made;
                    return {};
                  });
    R.addHostFunc("call", {}, {kAnyRef},
                  [this](const Runtime::CallingFrame &, Span<const ValVariant>,
                         Span<ValVariant> Rets) -> Expect<void> {
                    Rets[0] = Call();
                    return {};
                  });
    R.addHostFunc("hold", {}, {}, [this](auto &, auto, auto) -> Expect<void> {
      Held.start();
      return {};
    });
    R.addHostFunc("release", {}, {},
                  [this](auto &, auto, auto) -> Expect<void> {
                    Held.finish();
                    return {};
                  });
    R.addHostFunc("collect", {}, {},
                  [this](auto &, auto, auto) -> Expect<void> {
                    EXPECT_TRUE(getProcessController().collect());
                    if (AfterCollect) {
                      AfterCollect();
                    }
                    return {};
                  });
    R.addHostFunc("offset", {}, {ValType(TypeCode::I64)},
                  [this](const Runtime::CallingFrame &, Span<const ValVariant>,
                         Span<ValVariant> Rets) -> Expect<void> {
                    Rets[0] = Wide.getOffset();
                    return {};
                  });
  }

  GuestRunner R;
  std::function<RefVariant()> Call;
  RefVariant Made, Wide;
  HeldCycle Held;
  std::function<void()> AfterCollect;
};

} // namespace GCTest
} // namespace WasmEdge
