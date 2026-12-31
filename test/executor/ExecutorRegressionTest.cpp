// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/executor/ExecutorRegressionTest.cpp - Regression ----===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Regression and miscellaneous tests for the executor.
///
//===----------------------------------------------------------------------===//

#include "../common/subprocess.h"
#include "escapehelpers.h"
#include "segmenthelpers.h"

#include "common/filesystem.h"
#include "common/nan.h"
#include "common/spdlog.h"
#include "common/types.h"
#include "experimental/bit.hpp"
#include "gc/allocator.h"
#include "gc/controller.h"
#include "loader/loader.h"
#include "runtime/refheap.h"
#include "runtime/stackmgr.h"
#include "validator/validator.h"
#include "vm/vm.h"
#ifdef WASMEDGE_USE_LLVM
#include "llvm/codegen.h"
#include "llvm/compiler.h"
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <future>
#include <gtest/gtest.h>
#include <initializer_list>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::literals;
using namespace WasmEdge;

// Host function that records i32 values for later inspection.
class Check : public Runtime::HostFunction<Check> {
public:
  Expect<void> body(const Runtime::CallingFrame &, uint32_t Value) {
    Values.push_back(Value);
    return {};
  }
  Span<const uint32_t> getValues() const noexcept { return Values; }

private:
  std::vector<uint32_t> Values;
};

// Module that provides a "check" host function under the "gc" namespace.
class GCCheckModule : public Runtime::Instance::ModuleInstance {
public:
  GCCheckModule() : ModuleInstance("gc") {
    auto CP = std::make_unique<Check>();
    C = CP.get();
    addHostFunc("check", std::move(CP));
  }
  Span<const uint32_t> getValues() const noexcept { return C->getValues(); }

private:
  Check *C = nullptr;
};

// Host function that records its i32 argument and returns it incremented.
class AddOne : public Runtime::HostFunction<AddOne> {
public:
  Expect<uint32_t> body(const Runtime::CallingFrame &, uint32_t Value) {
    Args.push_back(Value);
    return Value + 1;
  }
  Span<const uint32_t> getArgs() const noexcept { return Args; }

private:
  std::vector<uint32_t> Args;
};

// Module that provides the "add_one" host function under the "host" namespace.
class TailCallHostModule : public Runtime::Instance::ModuleInstance {
public:
  TailCallHostModule() : ModuleInstance("host") {
    auto FP = std::make_unique<AddOne>();
    F = FP.get();
    addHostFunc("add_one", std::move(FP));
  }
  Span<const uint32_t> getArgs() const noexcept { return F->getArgs(); }

private:
  AddOne *F = nullptr;
};

// Host function that does nothing.
class Nop : public Runtime::HostFunction<Nop> {
public:
  Expect<void> body(const Runtime::CallingFrame &) { return {}; }
};

// Host function with the parameters `Params` and the results `Returns` that
// runs `Body`.
class RunBody : public Runtime::HostFunctionBase {
public:
  using BodyT = std::function<void(const Runtime::CallingFrame &,
                                   Span<const ValVariant>, Span<ValVariant>)>;
  RunBody(std::vector<ValType> Params, std::vector<ValType> Returns, BodyT F)
      : HostFunctionBase(0), Body(std::move(F)) {
    auto &Type = DefType.getCompositeType().getFuncType();
    Type.getParamTypes() = std::move(Params);
    Type.getReturnTypes() = std::move(Returns);
  }
  Expect<void> run(const Runtime::CallingFrame &Frame,
                   Span<const ValVariant> Args,
                   Span<ValVariant> Rets) override {
    Body(Frame, Args, Rets);
    return {};
  }

private:
  BodyT Body;
};

// Owner of a module that can have a pending importer at its end.
struct Terminate {
  void operator()(Runtime::Instance::ModuleInstance *Mod) const noexcept {
    Mod->terminate();
  }
};
using ModulePtr = std::unique_ptr<Runtime::Instance::ModuleInstance, Terminate>;

// Module that has a tag "t" and can make exceptions.
class TagModule : public Runtime::Instance::ModuleInstance {
public:
  TagModule() : ModuleInstance("tag") {
    addTag(AST::TagType(0, &Type), &Type);
    exportTag("t", 0);
  }
  using ModuleInstance::newException;

private:
  const AST::SubType Type{AST::FunctionType()};
};

// Host function that runs "trap" of a module of its own and fails after that
// module is gone.
class TrapInside : public Runtime::HostFunction<TrapInside> {
public:
  TrapInside(Span<const Byte> Code) noexcept : Wasm(Code) {}
  Expect<void> body(const Runtime::CallingFrame &) {
    {
      Configure Conf;
      VM::VM VM(Conf);
      if (!VM.loadWasm(Wasm) || !VM.validate() || !VM.instantiate() ||
          VM.execute("trap")) {
        return {};
      }
    }
    return Unexpect(ErrCode::Value::HostFuncError);
  }

private:
  Span<const Byte> Wasm;
};

// Host function that invokes the export "run" of its caller again.
class Again : public Runtime::HostFunction<Again> {
public:
  Expect<void> body(const Runtime::CallingFrame &Frame) {
    const auto *Func = Frame.getModule()->findFuncExports("run");
    if (auto Res = Frame.getExecutor()->invoke(Func, {}, {}); !Res) {
      return Unexpect(Res);
    }
    return {};
  }
};

// State of the calling thread in the collector of the process.
std::optional<GC::MutatorState> getThreadState() {
  return Runtime::RefHeap::getGlobal()->getController()->currentMutatorState();
}

// Host function that records the state of its thread.
class RecordState : public Runtime::HostFunction<RecordState> {
public:
  Expect<void> body(const Runtime::CallingFrame &) {
    State = getThreadState();
    return {};
  }
  std::optional<GC::MutatorState> State;
};

// Host function without a result. Records whether its argument has no byte set
// after the value.
class CleanArg : public Runtime::HostFunctionBase {
public:
  CleanArg(const ValType &Param) : HostFunctionBase(0) {
    DefType.getCompositeType().getFuncType().getParamTypes() = {Param};
  }
  Expect<void> run(const Runtime::CallingFrame &, Span<const ValVariant> Args,
                   Span<ValVariant>) override {
    IsClean =
        isZeroAbove(Args[0], getValWidth(getFuncType().getParamTypes()[0]));
    return {};
  }
  bool IsClean = false;
};

// Host function that returns its reference argument, and leaves the bytes after
// the reference dirty.
class DirtyEcho : public CleanArg {
public:
  DirtyEcho() : CleanArg(ValType(TypeCode::RefNull, TypeCode::AnyRef)) {
    auto &Type = DefType.getCompositeType().getFuncType();
    Type.getReturnTypes() = Type.getParamTypes();
  }
  Expect<void> run(const Runtime::CallingFrame &Frame,
                   Span<const ValVariant> Args,
                   Span<ValVariant> Rets) override {
    const auto Ref = Args[0].get<RefVariant>();
    std::memset(static_cast<void *>(&Rets[0]), 0xFF, sizeof(ValVariant));
    Rets[0].emplace<RefVariant>(Ref);
    return CleanArg::run(Frame, Args, Rets);
  }
};

// Module that provides these functions under the "host" namespace.
class CleanHostModule : public Runtime::Instance::ModuleInstance {
public:
  CleanHostModule() : ModuleInstance("host") {
    auto FP = std::make_unique<DirtyEcho>();
    Echo = FP.get();
    addHostFunc("wide", std::make_unique<CleanArg>(ValType(TypeCode::V128)));
    addHostFunc("echo", std::move(FP));
  }
  DirtyEcho *Echo = nullptr;
};

// Host function that counts the scoped roots of the module that calls it. The
// second call fails if `Fails` is set.
class CountInitRoots : public Runtime::HostFunctionBase {
public:
  explicit CountInitRoots(bool F) : HostFunctionBase(0), Fails(F) {
    DefType.getCompositeType().getFuncType().getReturnTypes() = {
        ValType(TypeCode::RefNull, TypeCode::AnyRef)};
  }
  static size_t count(const Runtime::Instance::ModuleInstance *Mod) {
    return Runtime::RefHeap::getGlobal()
        ->getController()
        ->getAllocator()
        .getRootCount(GC::RootKind::Scoped, Mod);
  }
  Expect<void> run(const Runtime::CallingFrame &Frame, Span<const ValVariant>,
                   Span<ValVariant> Rets) override {
    Module = Frame.getModule();
    Counts.push_back(count(Module));
    if (Fails && Counts.size() == 2) {
      return Unexpect(ErrCode::Value::HostFuncError);
    }
    Rets[0] = RefVariant::makeI31(1);
    return {};
  }

  const Runtime::Instance::ModuleInstance *Module = nullptr;
  std::vector<size_t> Counts;

private:
  const bool Fails;
};

// Packs the bit patterns of float lanes into a v128, Wasm lane 0 first.
template <typename T>
uint128_t v128Of(std::initializer_list<FloatBits<T>> Lanes) {
  uint128_t V = 0U;
  unsigned int Shift = 0;
  for (const auto Lane : Lanes) {
    V |= uint128_t(Lane) << Shift;
    Shift += sizeof(T) * 8;
  }
  return V;
}

// Expects each lane of Got to match Want. A NaN in Want accepts only an
// arithmetic NaN, which is a NaN with the quiet bit set.
template <typename T>
void expectLanes(std::string_view Mode, std::string_view Op, uint128_t Got,
                 std::initializer_list<FloatBits<T>> Want) {
  unsigned int Shift = 0;
  for (const auto WantBits : Want) {
    const auto GotBits =
        static_cast<FloatBits<T>>(static_cast<uint64_t>(Got >> Shift));
    if (std::isnan(cxx20::bit_cast<T>(WantBits))) {
      EXPECT_TRUE(std::isnan(cxx20::bit_cast<T>(GotBits)) &&
                  (GotBits & QuietBit<T>) != 0)
          << Mode << ' ' << Op << " lane bits " << std::hex << GotBits;
    } else {
      EXPECT_EQ(GotBits, WantBits) << Mode << ' ' << Op;
    }
    Shift += sizeof(T) * 8;
  }
}

// A tag import must match the type of the exported tag both ways.
TEST(ExecutorRegressionTest, Import) {
  // (module
  //   (type $super (sub (func)))
  //   (type $sub (sub $super (func)))
  //   (tag (export "t") (type $sub)))
  std::array<WasmEdge::Byte, 34> ExportWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0c, 0x02, 0x50,
      0x00, 0x60, 0x00, 0x00, 0x50, 0x01, 0x00, 0x60, 0x00, 0x00, 0x0d, 0x03,
      0x01, 0x00, 0x01, 0x07, 0x05, 0x01, 0x01, 0x74, 0x04, 0x00};

  // The import declares the super type, which must not link.
  // (module
  //   (type $super (sub (func)))
  //   (import "M" "t" (tag (type $super))))
  std::array<WasmEdge::Byte, 26> SuperTypeWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01,
      0x06, 0x01, 0x50, 0x00, 0x60, 0x00, 0x00, 0x02, 0x08,
      0x01, 0x01, 0x4d, 0x01, 0x74, 0x04, 0x00, 0x00};
  {
    Configure Conf;
    VM::VM VM(Conf);
    ASSERT_TRUE(VM.registerModule("M", ExportWasm));
    ASSERT_TRUE(VM.loadWasm(SuperTypeWasm));
    ASSERT_TRUE(VM.validate());
    auto Res = VM.instantiate();
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::IncompatibleImportType);
  }

  // The import declares an equivalent type, which links.
  // (module
  //   (type $super (sub (func)))
  //   (type $sub (sub $super (func)))
  //   (import "M" "t" (tag (type $sub))))
  std::array<WasmEdge::Byte, 32> SubTypeWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0c, 0x02,
      0x50, 0x00, 0x60, 0x00, 0x00, 0x50, 0x01, 0x00, 0x60, 0x00, 0x00,
      0x02, 0x08, 0x01, 0x01, 0x4d, 0x01, 0x74, 0x04, 0x00, 0x01};
  {
    Configure Conf;
    VM::VM VM(Conf);
    ASSERT_TRUE(VM.registerModule("M", ExportWasm));
    ASSERT_TRUE(VM.loadWasm(SubTypeWasm));
    ASSERT_TRUE(VM.validate());
    EXPECT_TRUE(VM.instantiate());
  }

  // The AST module that the VM copied is gone, which must not link either.
  {
    Configure Conf;
    VM::VM VM(Conf);
    ASSERT_TRUE(VM.registerModule("M", ExportWasm));
    auto Mod = VM.getLoader().parseModule(SuperTypeWasm);
    ASSERT_TRUE(Mod);
    ASSERT_TRUE(VM.loadWasm(**Mod));
    Mod->reset();
    ASSERT_TRUE(VM.validate());
    auto Res = VM.instantiate();
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::IncompatibleImportType);
  }
}

TEST(ExecutorRegressionTest, ImportsPinProviderOnce) {
  // Test the import pins of a provider of two functions.
  //
  //   1.  A module that imports both functions adds one pin.
  //   2.  The end of that importer removes the pin.
  //
  // (module
  //   (import "p" "f" (func))
  //   (import "p" "g" (func)))
  std::array<WasmEdge::Byte, 29> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04,
      0x01, 0x60, 0x00, 0x00, 0x02, 0x0d, 0x02, 0x01, 0x70, 0x01,
      0x66, 0x00, 0x00, 0x01, 0x70, 0x01, 0x67, 0x00, 0x00};
  Configure Conf;
  Loader::Loader Loader(Conf);
  Validator::Validator Validator(Conf);
  Executor::Executor Executor(Conf);
  Runtime::Instance::ModuleInstance Provider("p");
  ASSERT_TRUE(Provider.addHostFunc("f", std::make_unique<Nop>()));
  ASSERT_TRUE(Provider.addHostFunc("g", std::make_unique<Nop>()));
  Runtime::StoreManager Store;
  ASSERT_TRUE(Executor.registerModule(Store, Provider));
  auto Mod = Loader.parseModule(Wasm);
  ASSERT_TRUE(Mod);
  ASSERT_TRUE(Validator.validate(**Mod));

  const auto &Word = Provider.getNode()->Word;
  const uint32_t Pins = Word.load().ImportPins;
  auto Importer = Executor.instantiateModule(Store, **Mod);
  ASSERT_TRUE(Importer);
  EXPECT_EQ(Word.load().ImportPins, Pins + 1);
  Importer->reset();
  EXPECT_EQ(Word.load().ImportPins, Pins);
}

TEST(ExecutorRegressionTest, ReleasedProviderIsRefused) {
  // Test imports from a provider that its owner terminated while a holder keeps
  // it. A second store refuses it, so no import finds it and the provider gets
  // no pin. The release of the holder then deletes the provider once.
  //
  //   1.  With a plain name, the instantiation fails with UnknownImport.
  //   2.  With the name of an official plugin, a stand-in serves the import.
  //
  // (module
  //   (import "p" "f" (func)))
  std::array<WasmEdge::Byte, 23> PlainWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
      0x00, 0x00, 0x02, 0x07, 0x01, 0x01, 0x70, 0x01, 0x66, 0x00, 0x00};
  // (module
  //   (import "wasmedge_zlib" "f" (func)))
  std::array<WasmEdge::Byte, 35> PluginWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
      0x00, 0x00, 0x02, 0x13, 0x01, 0x0d, 0x77, 0x61, 0x73, 0x6d, 0x65, 0x64,
      0x67, 0x65, 0x5f, 0x7a, 0x6c, 0x69, 0x62, 0x01, 0x66, 0x00, 0x00};
  Configure Conf;
  Loader::Loader Loader(Conf);
  Validator::Validator Validator(Conf);
  Executor::Executor Executor(Conf);
  Runtime::StoreManager First, Second;
  uint32_t Ends = 0;
  auto Owner = std::make_unique<Runtime::Instance::ModuleInstance>(
      "p", &Ends, [](void *Data) { ++*static_cast<uint32_t *>(Data); });
  ASSERT_TRUE(Owner->addHostFunc("f", std::make_unique<Nop>()));
  ASSERT_TRUE(Executor.registerModule(First, *Owner));
  ASSERT_TRUE(Owner->addHolder());
  auto *const Provider = Owner.release();
  Provider->terminate();
  ASSERT_EQ(Ends, 0U);
  EXPECT_EQ(First.getModuleListSize(), 0U);
  for (const auto Name : {"p"sv, "wasmedge_zlib"sv}) {
    auto Res = Second.registerModule(Provider, Name);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ModuleReleased);
  }
  EXPECT_EQ(Second.getModuleListSize(), 0U);

  const auto &Modules = Runtime::RefHeap::getGlobal()
                            ->getController()
                            ->getAllocator()
                            .getModules();
  const uint64_t Nodes = Modules.getNodeCount();
  // 1. With a plain name, the instantiation fails with UnknownImport.
  {
    auto Mod = Loader.parseModule(PlainWasm);
    ASSERT_TRUE(Mod);
    ASSERT_TRUE(Validator.validate(**Mod));
    auto Res = Executor.registerModule(Second, **Mod, "user");
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::UnknownImport);
    EXPECT_EQ(Provider->getNode()->Word.load().ImportPins, 1U);
    EXPECT_EQ(Second.getModuleListSize(), 0U);
    EXPECT_EQ(Modules.getNodeCount(), Nodes);
  }
  // 2. With the name of an official plugin, a stand-in serves the import.
  {
    auto Mod = Loader.parseModule(PluginWasm);
    ASSERT_TRUE(Mod);
    ASSERT_TRUE(Validator.validate(**Mod));
    auto Res = Executor.registerModule(Second, **Mod, "user");
    ASSERT_TRUE(Res);
    EXPECT_EQ(Provider->getNode()->Word.load().ImportPins, 1U);
  }

  EXPECT_EQ(Ends, 0U);
  Provider->releaseHolder();
  EXPECT_EQ(Ends, 1U);
}

TEST(ExecutorRegressionTest, FailedImportReleasesPins) {
  // Test a module that imports from a live provider first, and then from a
  // released one that a holder keeps, which left the store.
  //
  //   1.  The instantiation fails with UnknownImport.
  //   2.  The pin count of the live provider is as before.
  //
  // (module
  //   (import "a" "f" (func))
  //   (import "p" "f" (func)))
  std::array<WasmEdge::Byte, 29> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04,
      0x01, 0x60, 0x00, 0x00, 0x02, 0x0d, 0x02, 0x01, 0x61, 0x01,
      0x66, 0x00, 0x00, 0x01, 0x70, 0x01, 0x66, 0x00, 0x00};
  Configure Conf;
  Loader::Loader Loader(Conf);
  Validator::Validator Validator(Conf);
  Executor::Executor Executor(Conf);
  Runtime::Instance::ModuleInstance Live("a");
  ASSERT_TRUE(Live.addHostFunc("f", std::make_unique<Nop>()));
  Runtime::StoreManager Store;
  ASSERT_TRUE(Executor.registerModule(Store, Live));
  auto Owner = std::make_unique<Runtime::Instance::ModuleInstance>("p");
  ASSERT_TRUE(Owner->addHostFunc("f", std::make_unique<Nop>()));
  ASSERT_TRUE(Owner->addHolder());
  auto *const Released = Owner.release();
  ASSERT_TRUE(Store.registerModule(Released));
  Released->terminate();
  auto Mod = Loader.parseModule(Wasm);
  ASSERT_TRUE(Mod);
  ASSERT_TRUE(Validator.validate(**Mod));

  // 1. The instantiation fails with UnknownImport.
  const auto &Word = Live.getNode()->Word;
  const uint32_t Pins = Word.load().ImportPins;
  auto Res = Executor.instantiateModule(Store, **Mod);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::UnknownImport);
  // 2. The pin count of the live provider is as before.
  EXPECT_EQ(Word.load().ImportPins, Pins);

  Released->releaseHolder();
}

TEST(ExecutorRegressionTest, Function) {
  // Test functions at the host boundary.
  //
  //   1.  A host function outside any module has the final type `(func)`.
  //   2.  An argument of an invocation matches the parameter type by its value.
  //   3.  A host function that fails keeps no stack trace of an invocation of
  //       its own.
  //   4.  Invocations nested through a host function end before the native
  //       stack overflows.

  // A host function outside any module has the final type `(func)`, which
  // matches `$f` but not the non-final `$g`.
  {
    // (module
    //   (type $f (func))
    //   (type $g (sub (func)))
    //   (table (export "tab") 1 funcref)
    //   (func (export "call_f") (call_indirect (type $f) (i32.const 0)))
    //   (func (export "call_g") (call_indirect (type $g) (i32.const 0)))
    //   (func (export "test_f") (result i32)
    //     (ref.test (ref $f) (table.get 0 (i32.const 0))))
    //   (func (export "test_g") (result i32)
    //     (ref.test (ref $g) (table.get 0 (i32.const 0)))))
    std::array<WasmEdge::Byte, 120> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0d, 0x03, 0x60,
        0x00, 0x00, 0x50, 0x00, 0x60, 0x00, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x03,
        0x05, 0x04, 0x00, 0x00, 0x02, 0x02, 0x04, 0x04, 0x01, 0x70, 0x00, 0x01,
        0x07, 0x2b, 0x05, 0x03, 0x74, 0x61, 0x62, 0x01, 0x00, 0x06, 0x63, 0x61,
        0x6c, 0x6c, 0x5f, 0x66, 0x00, 0x00, 0x06, 0x63, 0x61, 0x6c, 0x6c, 0x5f,
        0x67, 0x00, 0x01, 0x06, 0x74, 0x65, 0x73, 0x74, 0x5f, 0x66, 0x00, 0x02,
        0x06, 0x74, 0x65, 0x73, 0x74, 0x5f, 0x67, 0x00, 0x03, 0x0a, 0x25, 0x04,
        0x07, 0x00, 0x41, 0x00, 0x11, 0x00, 0x00, 0x0b, 0x07, 0x00, 0x41, 0x00,
        0x11, 0x01, 0x00, 0x0b, 0x09, 0x00, 0x41, 0x00, 0x25, 0x00, 0xfb, 0x14,
        0x00, 0x0b, 0x09, 0x00, 0x41, 0x00, 0x25, 0x00, 0xfb, 0x14, 0x01, 0x0b};

    auto HostFunc =
        Runtime::Instance::FunctionInstance::create(std::make_unique<Nop>());
    ASSERT_TRUE(HostFunc);
    Configure Conf;
    VM::VM VM(Conf);
    ASSERT_TRUE(VM.loadWasm(Wasm));
    ASSERT_TRUE(VM.validate());
    ASSERT_TRUE(VM.instantiate());
    auto *TabInst = VM.getActiveModule()->findTableExports("tab");
    ASSERT_NE(TabInst, nullptr);
    ASSERT_TRUE(TabInst->setRefAddr(0, RefVariant::makeFunc(HostFunc->get())));

    EXPECT_TRUE(VM.execute("call_f"));
    auto CallRes = VM.execute("call_g");
    ASSERT_FALSE(CallRes);
    EXPECT_EQ(CallRes.error(), ErrCode::Value::IndirectCallTypeMismatch);

    auto TestRes = VM.execute("test_f");
    ASSERT_TRUE(TestRes);
    ASSERT_EQ(TestRes->size(), 1U);
    EXPECT_EQ(TestRes->at(0).first.get<uint32_t>(), 1U);
    TestRes = VM.execute("test_g");
    ASSERT_TRUE(TestRes);
    ASSERT_EQ(TestRes->size(), 1U);
    EXPECT_EQ(TestRes->at(0).first.get<uint32_t>(), 0U);
  }

  // An argument of an invocation matches the parameter type by its value.
  {
    // (module
    //   (type (struct (field i32)))
    //   (type (array i32))
    //   (type (func (result i32)))
    //   (table (export "tab") 1 externref)
    //   (func (export "one") (type 2)
    //     (i32.const 1))
    //   (func (export "new_struct") (result (ref 0))
    //     (struct.new 0 (i32.const 42)))
    //   (func (export "get_tab") (result externref)
    //     (table.get 0 (i32.const 0)))
    //   (func (export "get_one") (result funcref)
    //     (ref.func 0))
    //   (func (export "get_new") (result funcref)
    //     (ref.func 1))
    //   (func (export "test_struct") (param anyref) (result i32)
    //     (ref.test (ref 0) (local.get 0)))
    //   (func (export "take_extern") (param externref) (result i32)
    //     (ref.is_null (local.get 0)))
    //   (func (export "take_func") (param (ref null 2)) (result i32)
    //     (ref.is_null (local.get 0)))
    //   (func (export "take_non_null") (param (ref extern)))
    //   (func (export "take_array") (param (ref 1))))
    std::array<WasmEdge::Byte, 266> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x33, 0x0b, 0x5f,
        0x01, 0x7f, 0x00, 0x5e, 0x7f, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x60, 0x00,
        0x01, 0x64, 0x00, 0x60, 0x00, 0x01, 0x6f, 0x60, 0x00, 0x01, 0x70, 0x60,
        0x01, 0x6e, 0x01, 0x7f, 0x60, 0x01, 0x6f, 0x01, 0x7f, 0x60, 0x01, 0x63,
        0x02, 0x01, 0x7f, 0x60, 0x01, 0x64, 0x6f, 0x00, 0x60, 0x01, 0x64, 0x01,
        0x00, 0x03, 0x0b, 0x0a, 0x02, 0x03, 0x04, 0x05, 0x05, 0x06, 0x07, 0x08,
        0x09, 0x0a, 0x04, 0x04, 0x01, 0x6f, 0x00, 0x01, 0x07, 0x7d, 0x0b, 0x03,
        0x74, 0x61, 0x62, 0x01, 0x00, 0x03, 0x6f, 0x6e, 0x65, 0x00, 0x00, 0x0a,
        0x6e, 0x65, 0x77, 0x5f, 0x73, 0x74, 0x72, 0x75, 0x63, 0x74, 0x00, 0x01,
        0x07, 0x67, 0x65, 0x74, 0x5f, 0x74, 0x61, 0x62, 0x00, 0x02, 0x07, 0x67,
        0x65, 0x74, 0x5f, 0x6f, 0x6e, 0x65, 0x00, 0x03, 0x07, 0x67, 0x65, 0x74,
        0x5f, 0x6e, 0x65, 0x77, 0x00, 0x04, 0x0b, 0x74, 0x65, 0x73, 0x74, 0x5f,
        0x73, 0x74, 0x72, 0x75, 0x63, 0x74, 0x00, 0x05, 0x0b, 0x74, 0x61, 0x6b,
        0x65, 0x5f, 0x65, 0x78, 0x74, 0x65, 0x72, 0x6e, 0x00, 0x06, 0x09, 0x74,
        0x61, 0x6b, 0x65, 0x5f, 0x66, 0x75, 0x6e, 0x63, 0x00, 0x07, 0x0d, 0x74,
        0x61, 0x6b, 0x65, 0x5f, 0x6e, 0x6f, 0x6e, 0x5f, 0x6e, 0x75, 0x6c, 0x6c,
        0x00, 0x08, 0x0a, 0x74, 0x61, 0x6b, 0x65, 0x5f, 0x61, 0x72, 0x72, 0x61,
        0x79, 0x00, 0x09, 0x0a, 0x39, 0x0a, 0x04, 0x00, 0x41, 0x01, 0x0b, 0x07,
        0x00, 0x41, 0x2a, 0xfb, 0x00, 0x00, 0x0b, 0x06, 0x00, 0x41, 0x00, 0x25,
        0x00, 0x0b, 0x04, 0x00, 0xd2, 0x00, 0x0b, 0x04, 0x00, 0xd2, 0x01, 0x0b,
        0x07, 0x00, 0x20, 0x00, 0xfb, 0x14, 0x00, 0x0b, 0x05, 0x00, 0x20, 0x00,
        0xd1, 0x0b, 0x05, 0x00, 0x20, 0x00, 0xd1, 0x0b, 0x02, 0x00, 0x0b, 0x02,
        0x00, 0x0b};
    std::vector<RunMode> Modes{RunMode::Interpreter};
#ifdef WASMEDGE_USE_LLVM
    Modes.push_back(RunMode::JIT);
#endif
    Subprocess::runWithPendingModules([&] {
      for (const auto Mode : Modes) {
        SCOPED_TRACE(static_cast<unsigned>(Mode));
        Configure Conf;
        Conf.getRuntimeConfigure().setRunMode(Mode);
        VM::VM VM(Conf);
        ASSERT_TRUE(VM.loadWasm(Wasm));
        ASSERT_TRUE(VM.validate());
        ASSERT_TRUE(VM.instantiate());
        EXPECT_EQ(VM.getActiveModule()
                      ->findFuncExports("test_struct")
                      ->isCompiledFunction(),
                  Mode == RunMode::JIT);

        int Object = 0;
        auto *TabInst = VM.getActiveModule()->findTableExports("tab");
        ASSERT_NE(TabInst, nullptr);
        ASSERT_TRUE(TabInst->setRefAddr(0, RefVariant::makeExtern(&Object)));

        // A result goes back as it was returned, and keeps its own type.
        auto Made = VM.execute("new_struct");
        ASSERT_TRUE(Made);
        ASSERT_EQ(Made->size(), 1U);
        auto Res = VM.execute("test_struct", {Made->at(0).first},
                              {Made->at(0).second});
        ASSERT_TRUE(Res);
        ASSERT_EQ(Res->size(), 1U);
        EXPECT_EQ(Res->at(0).first.get<uint32_t>(), 1U);

        Made = VM.execute("get_tab");
        ASSERT_TRUE(Made);
        ASSERT_EQ(Made->size(), 1U);
        Res = VM.execute("take_extern", {Made->at(0).first},
                         {Made->at(0).second});
        ASSERT_TRUE(Res);
        ASSERT_EQ(Res->size(), 1U);
        EXPECT_EQ(Res->at(0).first.get<uint32_t>(), 0U);

        Made = VM.execute("get_one");
        ASSERT_TRUE(Made);
        ASSERT_EQ(Made->size(), 1U);
        Res =
            VM.execute("take_func", {Made->at(0).first}, {Made->at(0).second});
        ASSERT_TRUE(Res);
        ASSERT_EQ(Res->size(), 1U);
        EXPECT_EQ(Res->at(0).first.get<uint32_t>(), 0U);

        // A null reference fails for a non-null parameter type.
        Res = VM.execute("take_non_null", {ValVariant(RefVariant())},
                         {ValType(TypeCode::ExternRef)});
        ASSERT_FALSE(Res);
        EXPECT_EQ(Res.error(), ErrCode::Value::NonNullRequired);

        // A value out of the parameter type fails under a type that contains
        // it.
        Made = VM.execute("new_struct");
        ASSERT_TRUE(Made);
        ASSERT_EQ(Made->size(), 1U);
        Res = VM.execute("take_array", {Made->at(0).first},
                         {ValType(TypeCode::AnyRef)});
        ASSERT_FALSE(Res);
        EXPECT_EQ(Res.error(), ErrCode::Value::FuncSigMismatch);

        Made = VM.execute("get_new");
        ASSERT_TRUE(Made);
        ASSERT_EQ(Made->size(), 1U);
        Res = VM.execute("take_func", {Made->at(0).first},
                         {ValType(TypeCode::FuncRef)});
        ASSERT_FALSE(Res);
        EXPECT_EQ(Res.error(), ErrCode::Value::FuncSigMismatch);

        // A reference is seen as the type passed with it: an extern reference
        // does not fit an internal parameter, and the same value passed as an
        // any does.
        Made = VM.execute("get_tab");
        ASSERT_TRUE(Made);
        ASSERT_EQ(Made->size(), 1U);
        Res = VM.execute("test_struct", {Made->at(0).first},
                         {Made->at(0).second});
        ASSERT_FALSE(Res);
        EXPECT_EQ(Res.error(), ErrCode::Value::FuncSigMismatch);
        Res = VM.execute("test_struct", {Made->at(0).first},
                         {ValType(TypeCode::AnyRef)});
        ASSERT_TRUE(Res);
        ASSERT_EQ(Res->size(), 1U);
        EXPECT_EQ(Res->at(0).first.get<uint32_t>(), 0U);

        // An internal reference does not fit an extern parameter, and the same
        // value passed as an extern reference does.
        Made = VM.execute("new_struct");
        ASSERT_TRUE(Made);
        ASSERT_EQ(Made->size(), 1U);
        Res = VM.execute("take_extern", {Made->at(0).first},
                         {Made->at(0).second});
        ASSERT_FALSE(Res);
        EXPECT_EQ(Res.error(), ErrCode::Value::FuncSigMismatch);
        Res = VM.execute("take_extern", {Made->at(0).first},
                         {ValType(TypeCode::ExternRef)});
        ASSERT_TRUE(Res);
        ASSERT_EQ(Res->size(), 1U);
        EXPECT_EQ(Res->at(0).first.get<uint32_t>(), 0U);
      }
    });
  }

  // A host function that fails keeps no stack trace of an invocation of its
  // own, whose module is gone by then.
  {
    // (module
    //   (func
    //     unreachable)
    //   (func (export "trap")
    //     call 0))
    std::array<WasmEdge::Byte, 41> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01,
        0x60, 0x00, 0x00, 0x03, 0x03, 0x02, 0x00, 0x00, 0x07, 0x08, 0x01,
        0x04, 0x74, 0x72, 0x61, 0x70, 0x00, 0x01, 0x0a, 0x0a, 0x02, 0x03,
        0x00, 0x00, 0x0b, 0x04, 0x00, 0x10, 0x00, 0x0b};

    auto HostFunc = Runtime::Instance::FunctionInstance::create(
        std::make_unique<TrapInside>(Wasm));
    ASSERT_TRUE(HostFunc);
    Configure Conf;
    Executor::Executor Exec(Conf);
    auto Res = Exec.invoke(HostFunc->get(), {}, {});
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::HostFuncError);
    EXPECT_TRUE(Executor::Executor::getRecordedStackTrace().empty());
  }

  // Invocations nested through a host function end with an error before the
  // native stack overflows.
  {
    // (module
    //   (import "host" "again" (func))
    //   (func (export "run")
    //     call 0))
    std::array<WasmEdge::Byte, 51> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01,
        0x60, 0x00, 0x00, 0x02, 0x0e, 0x01, 0x04, 0x68, 0x6f, 0x73, 0x74,
        0x05, 0x61, 0x67, 0x61, 0x69, 0x6e, 0x00, 0x00, 0x03, 0x02, 0x01,
        0x00, 0x07, 0x07, 0x01, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x01, 0x0a,
        0x06, 0x01, 0x04, 0x00, 0x10, 0x00, 0x0b};
    std::vector<RunMode> Modes{RunMode::Interpreter};
#ifdef WASMEDGE_USE_LLVM
    Modes.push_back(RunMode::JIT);
#endif
    for (const auto Mode : Modes) {
      SCOPED_TRACE(static_cast<unsigned>(Mode));
      Configure Conf;
      Conf.getRuntimeConfigure().setRunMode(Mode);
      Runtime::Instance::ModuleInstance HostMod("host");
      HostMod.addHostFunc("again", std::make_unique<Again>());
      VM::VM VM(Conf);
      VM.registerModule(HostMod);
      ASSERT_TRUE(VM.loadWasm(Wasm));
      ASSERT_TRUE(VM.validate());
      ASSERT_TRUE(VM.instantiate());
      EXPECT_EQ(
          VM.getActiveModule()->findFuncExports("run")->isCompiledFunction(),
          Mode == RunMode::JIT);
      auto Res = VM.execute("run");
      ASSERT_FALSE(Res);
      EXPECT_EQ(Res.error(), ErrCode::Value::CallStackExhausted);
    }
  }
}

TEST(ExecutorRegressionTest, Table) {
  // Test table allocation and the table size limit.
  //
  //   1.  Fail the instantiation when the initial size cannot be allocated.
  //   2.  Return -1 from table.grow when the new size cannot be allocated.
  //   3.  The table size limit of the configuration bounds the initial size and
  //       the growth of a table.
  //   4.  table.init registers a table from before the reference heap.

  // A table whose initial size cannot be allocated fails instantiation, and a
  // table.grow whose new size cannot be allocated returns -1.
  {
    // (module (table i64 0x4000000000000000 funcref))
    std::array<WasmEdge::Byte, 22> InitWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x04, 0x0c, 0x01,
        0x70, 0x04, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x40};
    Configure Conf;
    Conf.getRuntimeConfigure().setMaxTableSize(UINT64_MAX);
    VM::VM InitVM(Conf);
    ASSERT_TRUE(InitVM.loadWasm(InitWasm));
    ASSERT_TRUE(InitVM.validate());
    auto InitRes = InitVM.instantiate();
    ASSERT_FALSE(InitRes);
    EXPECT_EQ(InitRes.error(), ErrCode::Value::AllocationFailed);

    // (module
    //   (table i64 1 funcref)
    //   (func (export "grow") (result i64)
    //     ref.null func
    //     i64.const 0x4000000000000000
    //     table.grow 0))
    std::array<WasmEdge::Byte, 57> GrowWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60,
        0x00, 0x01, 0x7e, 0x03, 0x02, 0x01, 0x00, 0x04, 0x04, 0x01, 0x70, 0x04,
        0x01, 0x07, 0x08, 0x01, 0x04, 0x67, 0x72, 0x6f, 0x77, 0x00, 0x00, 0x0a,
        0x14, 0x01, 0x12, 0x00, 0xd0, 0x70, 0x42, 0x80, 0x80, 0x80, 0x80, 0x80,
        0x80, 0x80, 0x80, 0xc0, 0x00, 0xfc, 0x0f, 0x00, 0x0b};
    VM::VM GrowVM(Conf);
    ASSERT_TRUE(GrowVM.loadWasm(GrowWasm));
    ASSERT_TRUE(GrowVM.validate());
    ASSERT_TRUE(GrowVM.instantiate());
    auto GrowRes = GrowVM.execute("grow");
    ASSERT_TRUE(GrowRes);
    ASSERT_EQ(GrowRes->size(), 1U);
    EXPECT_EQ((*GrowRes)[0].first.get<uint64_t>(), UINT64_MAX);
  }

  // The table size limit of the configuration bounds the initial size and the
  // growth of a table.
  {
    // (module
    //   (table 5 funcref)
    //   (func (export "grow") (param i32) (result i32)
    //     ref.null func
    //     local.get 0
    //     table.grow 0)
    //   (func (export "get") (param i32) (result funcref)
    //     local.get 0
    //     table.get 0))
    std::array<WasmEdge::Byte, 68> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0b, 0x02, 0x60,
        0x01, 0x7f, 0x01, 0x7f, 0x60, 0x01, 0x7f, 0x01, 0x70, 0x03, 0x03, 0x02,
        0x00, 0x01, 0x04, 0x04, 0x01, 0x70, 0x00, 0x05, 0x07, 0x0e, 0x02, 0x04,
        0x67, 0x72, 0x6f, 0x77, 0x00, 0x00, 0x03, 0x67, 0x65, 0x74, 0x00, 0x01,
        0x0a, 0x12, 0x02, 0x09, 0x00, 0xd0, 0x70, 0x20, 0x00, 0xfc, 0x0f, 0x00,
        0x0b, 0x06, 0x00, 0x20, 0x00, 0x25, 0x00, 0x0b};

    const std::vector<ValType> ParamTypes = {ValType(TypeCode::I32)};
    const auto Grow = [&ParamTypes](VM::VM &VM, uint32_t Count) -> uint32_t {
      auto Result = VM.execute("grow", {ValVariant(Count)}, ParamTypes);
      EXPECT_TRUE(Result);
      return Result ? (*Result)[0].first.get<uint32_t>() : 0U;
    };
    std::vector<RunMode> Modes{RunMode::Interpreter};
#ifdef WASMEDGE_USE_LLVM
    Modes.push_back(RunMode::JIT);
#endif
    for (const auto Mode : Modes) {
      SCOPED_TRACE(static_cast<unsigned>(Mode));
      Configure Conf;
      Conf.getRuntimeConfigure().setRunMode(Mode);

      // A minimum above the limit creates the table with the limit as its size.
      Configure ClampConf(Conf);
      ClampConf.getRuntimeConfigure().setMaxTableSize(2);
      VM::VM ClampVM(ClampConf);
      ASSERT_TRUE(ClampVM.loadWasm(Wasm));
      ASSERT_TRUE(ClampVM.validate());
      ASSERT_TRUE(ClampVM.instantiate());
      EXPECT_EQ(ClampVM.getActiveModule()
                    ->findFuncExports("get")
                    ->isCompiledFunction(),
                Conf.getRuntimeConfigure().getRunMode() == RunMode::JIT);
      EXPECT_EQ(Grow(ClampVM, 0U), 2U);
      EXPECT_EQ(Grow(ClampVM, 1U), UINT32_MAX);
      EXPECT_TRUE(
          ClampVM.execute("get", {ValVariant(UINT32_C(1))}, ParamTypes));
      auto Result =
          ClampVM.execute("get", {ValVariant(UINT32_C(2))}, ParamTypes);
      ASSERT_FALSE(Result);
      EXPECT_EQ(Result.error(), ErrCode::Value::TableOutOfBounds);

      // The growth stops at the limit.
      Configure GrowConf(Conf);
      GrowConf.getRuntimeConfigure().setMaxTableSize(8);
      VM::VM GrowVM(GrowConf);
      ASSERT_TRUE(GrowVM.loadWasm(Wasm));
      ASSERT_TRUE(GrowVM.validate());
      ASSERT_TRUE(GrowVM.instantiate());
      EXPECT_EQ(Grow(GrowVM, 3U), 5U);
      EXPECT_EQ(Grow(GrowVM, 1U), UINT32_MAX);
      EXPECT_EQ(Grow(GrowVM, 0U), 8U);
    }
  }

  // table.init registers a table from before the reference heap, also if it
  // copies no heap reference.
  {
    // (module
    //   (table 2 anyref)
    //   (elem $e anyref (ref.null any))
    //   (func (export "init")
    //     (table.init $e (i32.const 0) (i32.const 0) (i32.const 1))))
    std::array<WasmEdge::Byte, 59> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
        0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x04, 0x04, 0x01, 0x6e, 0x00, 0x02,
        0x07, 0x08, 0x01, 0x04, 0x69, 0x6e, 0x69, 0x74, 0x00, 0x00, 0x09, 0x07,
        0x01, 0x05, 0x6e, 0x01, 0xd0, 0x6e, 0x0b, 0x0a, 0x0e, 0x01, 0x0c, 0x00,
        0x41, 0x00, 0x41, 0x00, 0x41, 0x01, 0xfc, 0x0c, 0x00, 0x00, 0x0b};
    Configure Conf;
    VM::VM InitVM(Conf);
    ASSERT_TRUE(InitVM.loadWasm(Wasm));
    ASSERT_TRUE(InitVM.validate());
    ASSERT_TRUE(InitVM.instantiate());
    auto &Record = const_cast<Runtime::Instance::TableInstance *>(
                       InitVM.getActiveModule()->getTableInstances()[0])
                       ->getContainerRecord();
    Runtime::RefHeap::getGlobal()
        ->getController()
        ->getAllocator()
        .unregisterContainer(Record);
    ASSERT_FALSE(Record.isRegistered());
    EXPECT_TRUE(InitVM.execute("init"));
    EXPECT_TRUE(Record.isRegistered());
  }
}

// A memory whose initial size cannot be allocated must fail instantiation.
TEST(ExecutorRegressionTest, Memory) {
  // (module (memory i64 0x10000000000))
  std::array<WasmEdge::Byte, 18> Wasm{0x00, 0x61, 0x73, 0x6d, 0x01, 0x00,
                                      0x00, 0x00, 0x05, 0x08, 0x01, 0x04,
                                      0x80, 0x80, 0x80, 0x80, 0x80, 0x20};
  Configure Conf;
  Conf.getRuntimeConfigure().setMaxMemoryPage(UINT64_C(1) << 40);
  VM::VM VM(Conf);
  ASSERT_TRUE(VM.loadWasm(Wasm));
  ASSERT_TRUE(VM.validate());
  auto Result = VM.instantiate();
  ASSERT_FALSE(Result);
  EXPECT_EQ(Result.error(), ErrCode::Value::AllocationFailed);
}

// A name registered by another party while a named module is being
// instantiated must fail the instantiation instead of being ignored.
TEST(ExecutorRegressionTest, Module) {
  class RegisterOther : public Runtime::HostFunction<RegisterOther> {
  public:
    RegisterOther(Runtime::StoreManager &S,
                  const Runtime::Instance::ModuleInstance &M)
        : Store(S), Other(M) {}
    Expect<void> body(const Runtime::CallingFrame &) {
      return Store.registerModule(&Other, "dup");
    }

  private:
    Runtime::StoreManager &Store;
    const Runtime::Instance::ModuleInstance &Other;
  };

  // (module
  //   (import "host" "f" (func))
  //   (start 0))
  std::array<WasmEdge::Byte, 29> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04,
      0x01, 0x60, 0x00, 0x00, 0x02, 0x0a, 0x01, 0x04, 0x68, 0x6f,
      0x73, 0x74, 0x01, 0x66, 0x00, 0x00, 0x08, 0x01, 0x00};
  Configure Conf;
  Loader::Loader Loader(Conf);
  Validator::Validator Validator(Conf);
  Executor::Executor Executor(Conf);
  Runtime::Instance::ModuleInstance Other("other");
  Runtime::Instance::ModuleInstance HostMod("host");
  Runtime::StoreManager Store;
  HostMod.addHostFunc("f", std::make_unique<RegisterOther>(Store, Other));
  ASSERT_TRUE(Executor.registerModule(Store, HostMod));

  auto Mod = Loader.parseModule(Wasm);
  ASSERT_TRUE(Mod);
  ASSERT_TRUE(Validator.validate(**Mod));
  auto Res = Executor.registerModule(Store, **Mod, "dup");
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::ModuleNameConflict);
  EXPECT_EQ(Store.findModule("dup"), &Other);
}

TEST(ExecutorRegressionTest, CostLimit) {
  // Test the cost limit.
  //
  //   1.  A loop stops when its instructions exceed the limit.
  //   2.  An if that jumps to its else branch is charged for the else.
  //   3.  A host function is charged its cost.

  // Host function with a cost of 10.
  class Costly : public Runtime::HostFunction<Costly> {
  public:
    Costly() : HostFunction(10) {}
    Expect<void> body(const Runtime::CallingFrame &) { return {}; }
  };

  // (module
  //   (import "host" "f" (func))
  //   (func (export "loop") (loop (br 0)))
  //   (func (export "else") (param i32)
  //     (if (local.get 0) (then nop) (else nop)))
  //   (func (export "host") (call 0)))
  std::array<WasmEdge::Byte, 87> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02,
      0x60, 0x00, 0x00, 0x60, 0x01, 0x7f, 0x00, 0x02, 0x0a, 0x01, 0x04,
      0x68, 0x6f, 0x73, 0x74, 0x01, 0x66, 0x00, 0x00, 0x03, 0x04, 0x03,
      0x00, 0x01, 0x00, 0x07, 0x16, 0x03, 0x04, 0x6c, 0x6f, 0x6f, 0x70,
      0x00, 0x01, 0x04, 0x65, 0x6c, 0x73, 0x65, 0x00, 0x02, 0x04, 0x68,
      0x6f, 0x73, 0x74, 0x00, 0x03, 0x0a, 0x19, 0x03, 0x07, 0x00, 0x03,
      0x40, 0x0c, 0x00, 0x0b, 0x0b, 0x0a, 0x00, 0x20, 0x00, 0x04, 0x40,
      0x01, 0x05, 0x01, 0x0b, 0x0b, 0x04, 0x00, 0x10, 0x00, 0x0b};

  // Runs an export under a cost limit, and returns the result and the cost.
  const auto Run = [&Wasm](std::string_view Name, uint64_t Limit,
                           std::vector<ValVariant> Args = {},
                           std::vector<ValType> Types = {}) {
    Configure Conf;
    Conf.getStatisticsConfigure().setCostMeasuring(true);
    Conf.getStatisticsConfigure().setCostLimit(Limit);
    Runtime::Instance::ModuleInstance HostMod("host");
    HostMod.addHostFunc("f", std::make_unique<Costly>());
    VM::VM VM(Conf);
    VM.registerModule(HostMod);
    EXPECT_TRUE(VM.loadWasm(Wasm));
    EXPECT_TRUE(VM.validate());
    EXPECT_TRUE(VM.instantiate());
    auto Res = VM.execute(Name, Args, Types);
    return std::pair(std::move(Res), VM.getStatistics().getTotalCost());
  };

  // A loop must stop once its instructions exceed the limit.
  {
    const auto [Res, Cost] = Run("loop", 100);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::CostLimitExceeded);
    EXPECT_LE(Cost, UINT64_C(100));
  }

  // local.get and if fit in a limit of 2; the else that the if jumps to does
  // not.
  {
    const auto [Res, Cost] =
        Run("else", 2, {ValVariant(UINT32_C(0))}, {ValType(TypeCode::I32)});
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::CostLimitExceeded);
    EXPECT_EQ(Cost, UINT64_C(2));
    const auto [Enough, Total] =
        Run("else", 100, {ValVariant(UINT32_C(0))}, {ValType(TypeCode::I32)});
    EXPECT_TRUE(Enough);
  }

  // The call fits in a limit of 10; the cost of the host function does not.
  {
    const auto [Res, Cost] = Run("host", 10);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::CostLimitExceeded);
    const auto [Enough, Total] = Run("host", 100);
    ASSERT_TRUE(Enough);
    EXPECT_GE(Total, UINT64_C(11));
  }
}

TEST(ExecutorRegressionTest, ControlInstruction) {
  // Test control instructions.
  //
  //   1.  return_call to an imported host function returns to the caller of the
  //       caller.
  //   2.  Deep recursion traps with a set and with the default call stack
  //       limit.
  //   3.  throw_ref rethrows the captured payload.
  //   4.  A throw that reaches a pile of stale try_table handlers keeps the
  //       value stack intact.
  //   5.  throw_ref of a null reference traps.

  // return_call to an imported host function must return to the caller's
  // caller; it crashed or looped forever depending on the arity.
  {
    // (module
    //   (import "host" "add_one" (func $h (param i32) (result i32)))
    //   (func $f2 (param i32 i32) (result i32)
    //     local.get 0
    //     return_call $h)
    //   (func $f1 (param i32) (result i32)
    //     local.get 0
    //     return_call $h)
    //   (func (export "run_more") (result i32)
    //     i32.const 41
    //     i32.const 99
    //     call $f2)
    //   (func (export "run_eq") (result i32)
    //     i32.const 7
    //     call $f1))
    std::array<WasmEdge::Byte, 129> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x10, 0x03, 0x60,
        0x01, 0x7f, 0x01, 0x7f, 0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x60, 0x00,
        0x01, 0x7f, 0x02, 0x10, 0x01, 0x04, 0x68, 0x6f, 0x73, 0x74, 0x07, 0x61,
        0x64, 0x64, 0x5f, 0x6f, 0x6e, 0x65, 0x00, 0x00, 0x03, 0x05, 0x04, 0x01,
        0x00, 0x02, 0x02, 0x07, 0x15, 0x02, 0x08, 0x72, 0x75, 0x6e, 0x5f, 0x6d,
        0x6f, 0x72, 0x65, 0x00, 0x03, 0x06, 0x72, 0x75, 0x6e, 0x5f, 0x65, 0x71,
        0x00, 0x04, 0x0a, 0x20, 0x04, 0x06, 0x00, 0x20, 0x00, 0x12, 0x00, 0x0b,
        0x06, 0x00, 0x20, 0x00, 0x12, 0x00, 0x0b, 0x09, 0x00, 0x41, 0x29, 0x41,
        0xe3, 0x00, 0x10, 0x01, 0x0b, 0x06, 0x00, 0x41, 0x07, 0x10, 0x02, 0x0b,
        0x00, 0x13, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x01, 0x0c, 0x03, 0x00, 0x01,
        0x68, 0x01, 0x02, 0x66, 0x32, 0x02, 0x02, 0x66, 0x31};

    // The caller has more params than the callee (was a crash).
    {
      Configure Conf;
      TailCallHostModule HostMod;
      VM::VM VM(Conf);
      VM.registerModule(HostMod);
      ASSERT_TRUE(VM.loadWasm(Wasm));
      ASSERT_TRUE(VM.validate());
      ASSERT_TRUE(VM.instantiate());
      auto Res = VM.execute("run_more");
      ASSERT_TRUE(Res);
      ASSERT_EQ(Res->size(), 1);
      EXPECT_EQ(Res->at(0).first.get<uint32_t>(), 42);
      auto Args = HostMod.getArgs();
      ASSERT_EQ(Args.size(), 1);
      EXPECT_EQ(Args[0], 41);
    }

    // The caller and the callee have equal arity (was an infinite loop).
    {
      Configure Conf;
      TailCallHostModule HostMod;
      VM::VM VM(Conf);
      VM.registerModule(HostMod);
      ASSERT_TRUE(VM.loadWasm(Wasm));
      ASSERT_TRUE(VM.validate());
      ASSERT_TRUE(VM.instantiate());
      auto Res = VM.execute("run_eq");
      ASSERT_TRUE(Res);
      ASSERT_EQ(Res->size(), 1);
      EXPECT_EQ(Res->at(0).first.get<uint32_t>(), 8);
      auto Args = HostMod.getArgs();
      ASSERT_EQ(Args.size(), 1);
      EXPECT_EQ(Args[0], 7);
    }
  }

  // Deep recursion must trap with CallStackExhausted instead of overflowing the
  // host stack, both with MaxStackSize set and with the default limit.
  {
    // f(n) = n ? f(n-1) : 0 without tail calls.
    // (module
    //   (type (;0;) (func (param i64) (result i64)))
    //   (export "f" (func $f))
    //   (func $f (;0;) (type 0) (param $n i64) (result i64)
    //     local.get $n
    //     i64.eqz
    //     if (result i64) ;; label = @1
    //       i64.const 0
    //     else
    //       local.get $n
    //       i64.const 1
    //       i64.sub
    //       call $f
    //     end
    //   )
    // )
    std::array<WasmEdge::Byte, 70> RecurseWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06, 0x01, 0x60,
        0x01, 0x7e, 0x01, 0x7e, 0x03, 0x02, 0x01, 0x00, 0x07, 0x05, 0x01, 0x01,
        0x66, 0x00, 0x00, 0x0a, 0x14, 0x01, 0x12, 0x00, 0x20, 0x00, 0x50, 0x04,
        0x7e, 0x42, 0x00, 0x05, 0x20, 0x00, 0x42, 0x01, 0x7d, 0x10, 0x00, 0x0b,
        0x0b, 0x00, 0x13, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x01, 0x04, 0x01, 0x00,
        0x01, 0x66, 0x02, 0x06, 0x01, 0x00, 0x01, 0x00, 0x01, 0x6e};

    const std::vector<ValType> ParamTypes = {ValType(TypeCode::I64)};
    {
      Configure Conf;
      Conf.getRuntimeConfigure().setMaxStackSize(UINT64_C(64) << 10);
      VM::VM VM(Conf);
      ASSERT_TRUE(VM.loadWasm(RecurseWasm));
      ASSERT_TRUE(VM.validate());
      ASSERT_TRUE(VM.instantiate());
      auto Result = VM.execute("f", {ValVariant(UINT64_C(5000))}, ParamTypes);
      ASSERT_FALSE(Result);
      EXPECT_EQ(Result.error(), ErrCode::Value::CallStackExhausted);
      EXPECT_EQ(Result.error().getErrCodePhase(), WasmPhase::Execution);
    }
    // The default MaxStackSize of 0 recurses deeper than the compiled-code
    // default allows, but runaway recursion still traps.
    {
      Configure Conf;
      VM::VM VM(Conf);
      ASSERT_TRUE(VM.loadWasm(RecurseWasm));
      ASSERT_TRUE(VM.validate());
      ASSERT_TRUE(VM.instantiate());
      EXPECT_TRUE(VM.execute("f", {ValVariant(UINT64_C(20000))}, ParamTypes));
      auto Result =
          VM.execute("f", {ValVariant(UINT64_C(100000000))}, ParamTypes);
      ASSERT_FALSE(Result);
      EXPECT_EQ(Result.error(), ErrCode::Value::CallStackExhausted);
    }
  }

  // throw_ref must rethrow the captured payload, not garbage from the stack.
  {
    // throw_ref of (ref null $point) must trap at struct.get.
    {
      // (module
      //   (type $point (struct (field i32)))
      //   (tag $e (param (ref null $point)))
      //   (func (export "main") (result i32)
      //     (local $exn exnref)
      //     block $h (result (ref null $point) exnref)
      //       try_table (catch_ref $e $h)
      //         ref.null $point
      //         throw $e
      //       end
      //       unreachable
      //     end
      //     local.set $exn
      //     drop
      //     block $h2 (result (ref null $point))
      //       try_table (catch $e $h2)
      //         local.get $exn
      //         throw_ref
      //       end
      //       unreachable
      //     end
      //     struct.get $point 0))
      std::array<WasmEdge::Byte, 139> ThrowRefNullPayloadWasm{
          0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x14, 0x04,
          0x5f, 0x01, 0x7f, 0x00, 0x60, 0x01, 0x63, 0x00, 0x00, 0x60, 0x00,
          0x01, 0x7f, 0x60, 0x00, 0x02, 0x63, 0x00, 0x69, 0x03, 0x02, 0x01,
          0x02, 0x0d, 0x03, 0x01, 0x00, 0x01, 0x07, 0x08, 0x01, 0x04, 0x6d,
          0x61, 0x69, 0x6e, 0x00, 0x00, 0x0a, 0x2b, 0x01, 0x29, 0x01, 0x01,
          0x69, 0x02, 0x03, 0x1f, 0x40, 0x01, 0x01, 0x00, 0x00, 0xd0, 0x00,
          0x08, 0x00, 0x0b, 0x00, 0x0b, 0x21, 0x00, 0x1a, 0x02, 0x63, 0x00,
          0x1f, 0x40, 0x01, 0x00, 0x00, 0x00, 0x20, 0x00, 0x0a, 0x0b, 0x00,
          0x0b, 0xfb, 0x02, 0x00, 0x00, 0x0b, 0x00, 0x2b, 0x04, 0x6e, 0x61,
          0x6d, 0x65, 0x02, 0x08, 0x01, 0x00, 0x01, 0x00, 0x03, 0x65, 0x78,
          0x6e, 0x03, 0x0a, 0x01, 0x00, 0x02, 0x00, 0x01, 0x68, 0x02, 0x02,
          0x68, 0x32, 0x04, 0x08, 0x01, 0x00, 0x05, 0x70, 0x6f, 0x69, 0x6e,
          0x74, 0x0b, 0x04, 0x01, 0x00, 0x01, 0x65};

      Configure Conf;
      VM::VM VM(Conf);
      ASSERT_TRUE(VM.loadWasm(ThrowRefNullPayloadWasm));
      ASSERT_TRUE(VM.validate());
      ASSERT_TRUE(VM.instantiate());
      auto Result = VM.execute("main");
      ASSERT_FALSE(Result);
      EXPECT_EQ(Result.error(), ErrCode::Value::AccessNullStruct);
    }

    // A multi-param (i32 i64) round-trip yields 7 + 1000.
    {
      // (module
      //   (tag $err (param i32 i64))
      //   (func (export "main") (result i32)
      //     (local $exn exnref)
      //     block $h1 (result i32 i64 exnref)
      //       try_table (catch_ref $err $h1)
      //         i32.const 7
      //         i64.const 1000
      //         throw $err
      //       end
      //       unreachable
      //     end
      //     local.set $exn
      //     drop
      //     drop
      //     block $h2 (result i32 i64)
      //       try_table (catch $err $h2)
      //         local.get $exn
      //         throw_ref
      //       end
      //       unreachable
      //     end
      //     i32.wrap_i64
      //     i32.add))
      std::array<WasmEdge::Byte, 134> ThrowRefMultiParamWasm{
          0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x15, 0x04,
          0x60, 0x02, 0x7f, 0x7e, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x60, 0x00,
          0x03, 0x7f, 0x7e, 0x69, 0x60, 0x00, 0x02, 0x7f, 0x7e, 0x03, 0x02,
          0x01, 0x01, 0x0d, 0x03, 0x01, 0x00, 0x00, 0x07, 0x08, 0x01, 0x04,
          0x6d, 0x61, 0x69, 0x6e, 0x00, 0x00, 0x0a, 0x2c, 0x01, 0x2a, 0x01,
          0x01, 0x69, 0x02, 0x02, 0x1f, 0x40, 0x01, 0x01, 0x00, 0x00, 0x41,
          0x07, 0x42, 0xe8, 0x07, 0x08, 0x00, 0x0b, 0x00, 0x0b, 0x21, 0x00,
          0x1a, 0x1a, 0x02, 0x03, 0x1f, 0x40, 0x01, 0x00, 0x00, 0x00, 0x20,
          0x00, 0x0a, 0x0b, 0x00, 0x0b, 0xa7, 0x6a, 0x0b, 0x00, 0x24, 0x04,
          0x6e, 0x61, 0x6d, 0x65, 0x02, 0x08, 0x01, 0x00, 0x01, 0x00, 0x03,
          0x65, 0x78, 0x6e, 0x03, 0x0b, 0x01, 0x00, 0x02, 0x00, 0x02, 0x68,
          0x31, 0x02, 0x02, 0x68, 0x32, 0x0b, 0x06, 0x01, 0x00, 0x03, 0x65,
          0x72, 0x72};

      Configure Conf;
      VM::VM VM(Conf);
      ASSERT_TRUE(VM.loadWasm(ThrowRefMultiParamWasm));
      ASSERT_TRUE(VM.validate());
      ASSERT_TRUE(VM.instantiate());
      auto Result = VM.execute("main");
      ASSERT_TRUE(Result);
      ASSERT_EQ((*Result).size(), 1U);
      EXPECT_EQ((*Result)[0].first.get<uint32_t>(), 1007U);
    }
  }

  // Stale try_table handlers stranded by a loop must not pile up and corrupt
  // the value stack.
  {
    // (module
    //   (tag $tx)
    //   (tag $ty (param i32 i32))
    //   (func (export "go") (local $i i32)
    //     (loop $L
    //       (block $out
    //         ;; raise the stack so try_table $A records a high VPos
    //         (i32.const 1) (i32.const 1) (i32.const 1) (i32.const 1)
    //         (try_table $A (catch $tx $out)
    //           (br $out))          ;; leave $A without running its end: stale
    //         unreachable)
    //       ;; every iteration strands another handler, all sharing one Try
    //       (local.set $i (i32.add (local.get $i) (i32.const 1)))
    //       (br_if $L (i32.lt_u (local.get $i) (i32.const 3))))
    //     (try_table $B (catch $tx 0)
    //       (i32.const 7) (i32.const 8)
    //       (throw $ty))))          ;; uncaught: search reaches the stale pile
    std::array<WasmEdge::Byte, 97> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x09, 0x02,
        0x60, 0x00, 0x00, 0x60, 0x02, 0x7f, 0x7f, 0x00, 0x03, 0x02, 0x01,
        0x00, 0x0d, 0x05, 0x02, 0x00, 0x00, 0x00, 0x01, 0x07, 0x06, 0x01,
        0x02, 0x67, 0x6f, 0x00, 0x00, 0x0a, 0x39, 0x01, 0x37, 0x01, 0x01,
        0x7f, 0x03, 0x40, 0x02, 0x40, 0x41, 0x01, 0x41, 0x01, 0x41, 0x01,
        0x41, 0x01, 0x1f, 0x40, 0x01, 0x00, 0x00, 0x00, 0x0c, 0x01, 0x0b,
        0x00, 0x0b, 0x20, 0x00, 0x41, 0x01, 0x6a, 0x21, 0x00, 0x20, 0x00,
        0x41, 0x03, 0x49, 0x0d, 0x00, 0x0b, 0x1f, 0x40, 0x01, 0x00, 0x00,
        0x00, 0x41, 0x07, 0x41, 0x08, 0x08, 0x01, 0x0b, 0x0b};

    Configure Conf;
    VM::VM VM(Conf);
    ASSERT_TRUE(VM.loadWasm(Wasm));
    ASSERT_TRUE(VM.validate());
    ASSERT_TRUE(VM.instantiate());
    auto Result = VM.execute("go");
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), ErrCode::Value::UncaughtException)
        << "handlers stranded by a loop must not survive to corrupt the stack";
  }

  // throw_ref of a null exception reference must trap.
  {
    // (module (func (export "throw_ref_null") ref.null exn throw_ref))
    std::array<WasmEdge::Byte, 47> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
        0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x07, 0x12, 0x01, 0x0e, 0x74, 0x68,
        0x72, 0x6f, 0x77, 0x5f, 0x72, 0x65, 0x66, 0x5f, 0x6e, 0x75, 0x6c, 0x6c,
        0x00, 0x00, 0x0a, 0x07, 0x01, 0x05, 0x00, 0xd0, 0x69, 0x0a, 0x0b};
    std::vector<RunMode> Modes{RunMode::Interpreter};
#ifdef WASMEDGE_USE_LLVM
    Modes.push_back(RunMode::JIT);
#endif
    for (const auto Mode : Modes) {
      SCOPED_TRACE(static_cast<unsigned>(Mode));
      Configure Conf;
      Conf.getRuntimeConfigure().setRunMode(Mode);
      VM::VM VM(Conf);
      ASSERT_TRUE(VM.loadWasm(Wasm));
      ASSERT_TRUE(VM.validate());
      ASSERT_TRUE(VM.instantiate());
      auto Res = VM.execute("throw_ref_null");
      ASSERT_FALSE(Res);
      EXPECT_EQ(Res.error(), ErrCode::Value::AccessNullException);
    }
  }
}

// call_ref and return_call_ref accept a declared subtype of the expected type,
// also across modules, and trap on a forged reference of another type.
TEST(ExecutorRegressionTest, CallRefTypeCheck) {
  // The callee exports a function of a declared subtype.
  //
  // (module
  //   (type $t (sub (func (param i32) (result i32))))
  //   (type $s (sub $t (func (param i32) (result i32))))
  //   (func (export "sub") (type $s) (i32.add (local.get 0) (i32.const 0))))
  std::array<WasmEdge::Byte, 66> CalleeWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x10, 0x02,
      0x50, 0x00, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x50, 0x01, 0x00, 0x60,
      0x01, 0x7f, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x01, 0x07, 0x07, 0x01,
      0x03, 0x73, 0x75, 0x62, 0x00, 0x00, 0x0a, 0x09, 0x01, 0x07, 0x00,
      0x20, 0x00, 0x41, 0x00, 0x6a, 0x0b, 0x00, 0x0e, 0x04, 0x6e, 0x61,
      0x6d, 0x65, 0x04, 0x07, 0x02, 0x00, 0x01, 0x74, 0x01, 0x01, 0x73};

  // The caller uses call_ref and return_call_ref through a global.
  //
  // (module
  //   (type $t (sub (func (param i32) (result i32))))
  //   (type $s (sub $t (func (param i32) (result i32))))
  //   (type $u (func (param i64 i64 i64 i64) (result i32)))
  //   (import "A" "sub" (func $sub (type $s)))
  //   (global $g (export "g") (mut (ref null $t)) (ref.null $t))
  //   (func $id (type $s) (local.get 0))
  //   (func $wrong (type $u) (i32.const 7))
  //   (elem declare func $id $sub $wrong)
  //   (func (export "call") (param i32) (result i32)
  //     (call_ref $t (local.get 0) (global.get $g)))
  //   (func (export "tail") (param i32) (result i32)
  //     (return_call_ref $t (local.get 0) (global.get $g)))
  //   (func (export "set_local") (global.set $g (ref.func $id)))
  //   (func (export "set_import") (global.set $g (ref.func $sub)))
  //   (func (export "get_wrong") (result funcref) (ref.func $wrong)))
  std::array<WasmEdge::Byte, 232> CallerWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x1f, 0x05, 0x50,
      0x00, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x50, 0x01, 0x00, 0x60, 0x01, 0x7f,
      0x01, 0x7f, 0x60, 0x04, 0x7e, 0x7e, 0x7e, 0x7e, 0x01, 0x7f, 0x60, 0x00,
      0x00, 0x60, 0x00, 0x01, 0x70, 0x02, 0x09, 0x01, 0x01, 0x41, 0x03, 0x73,
      0x75, 0x62, 0x00, 0x01, 0x03, 0x08, 0x07, 0x01, 0x02, 0x00, 0x00, 0x03,
      0x03, 0x04, 0x06, 0x07, 0x01, 0x63, 0x00, 0x01, 0xd0, 0x00, 0x0b, 0x07,
      0x38, 0x06, 0x01, 0x67, 0x03, 0x00, 0x04, 0x63, 0x61, 0x6c, 0x6c, 0x00,
      0x03, 0x04, 0x74, 0x61, 0x69, 0x6c, 0x00, 0x04, 0x09, 0x73, 0x65, 0x74,
      0x5f, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00, 0x05, 0x0a, 0x73, 0x65, 0x74,
      0x5f, 0x69, 0x6d, 0x70, 0x6f, 0x72, 0x74, 0x00, 0x06, 0x09, 0x67, 0x65,
      0x74, 0x5f, 0x77, 0x72, 0x6f, 0x6e, 0x67, 0x00, 0x07, 0x09, 0x07, 0x01,
      0x03, 0x00, 0x03, 0x01, 0x00, 0x02, 0x0a, 0x30, 0x07, 0x04, 0x00, 0x20,
      0x00, 0x0b, 0x04, 0x00, 0x41, 0x07, 0x0b, 0x08, 0x00, 0x20, 0x00, 0x23,
      0x00, 0x14, 0x00, 0x0b, 0x08, 0x00, 0x20, 0x00, 0x23, 0x00, 0x15, 0x00,
      0x0b, 0x06, 0x00, 0xd2, 0x01, 0x24, 0x00, 0x0b, 0x06, 0x00, 0xd2, 0x00,
      0x24, 0x00, 0x0b, 0x04, 0x00, 0xd2, 0x02, 0x0b, 0x00, 0x2a, 0x04, 0x6e,
      0x61, 0x6d, 0x65, 0x01, 0x11, 0x03, 0x00, 0x03, 0x73, 0x75, 0x62, 0x01,
      0x02, 0x69, 0x64, 0x02, 0x05, 0x77, 0x72, 0x6f, 0x6e, 0x67, 0x04, 0x0a,
      0x03, 0x00, 0x01, 0x74, 0x01, 0x01, 0x73, 0x02, 0x01, 0x75, 0x07, 0x04,
      0x01, 0x00, 0x01, 0x67};

  Subprocess::runWithPendingModules([&] {
    std::vector<RunMode> Modes{RunMode::Interpreter};
#ifdef WASMEDGE_USE_LLVM
    Modes.push_back(RunMode::JIT);
    Modes.push_back(RunMode::LazyJIT);
#endif
    for (const auto Mode : Modes) {
      SCOPED_TRACE(static_cast<unsigned>(Mode));
      Configure Conf;
      Conf.getRuntimeConfigure().setRunMode(Mode);
      VM::VM VM(Conf);
      ASSERT_TRUE(VM.registerModule("A"sv, CalleeWasm));
      ASSERT_TRUE(VM.loadWasm(CallerWasm));
      ASSERT_TRUE(VM.validate());
      ASSERT_TRUE(VM.instantiate());

      auto Call = [&](std::string_view Name, uint32_t Arg) {
        return VM.execute(Name, {ValVariant(Arg)}, {ValType(TypeCode::I32)});
      };
      for (const auto &[Setter, Arg] :
           {std::pair{"set_local"sv, UINT32_C(5)},
            std::pair{"set_import"sv, UINT32_C(6)}}) {
        ASSERT_TRUE(VM.execute(Setter)) << Setter;
        for (const auto Name : {"call"sv, "tail"sv}) {
          auto Res = Call(Name, Arg);
          ASSERT_TRUE(Res) << Setter << " " << Name;
          ASSERT_EQ(Res->size(), 1U);
          EXPECT_EQ((*Res)[0].first.get<uint32_t>(), Arg)
              << Setter << " " << Name;
        }
      }

      auto Wrong = VM.execute("get_wrong"sv);
      ASSERT_TRUE(Wrong);
      ASSERT_EQ(Wrong->size(), 1U);
      auto *Global = VM.getActiveModule()->findGlobalExports("g"sv);
      ASSERT_NE(Global, nullptr);
      Global->setValue((*Wrong)[0].first);
      for (const auto Name : {"call"sv, "tail"sv}) {
        auto Res = Call(Name, 8);
        ASSERT_FALSE(Res) << Name;
        EXPECT_EQ(Res.error(), ErrCode::Value::IndirectCallTypeMismatch)
            << Name;
      }
    }
  });
}

TEST(ExecutorRegressionTest, ReferenceInstruction) {
  // Test reference instructions.
  //
  //   1.  ref.test on externalized references, null and non-null, against the
  //       nullable and the non-nullable extern targets.
  //   2.  ref.test, ref.cast, and br_on_cast on a null from a concrete-typed
  //       table.
  //   3.  ref.test and ref.cast on null locals and globals of concrete and
  //       abstract types.
  //   4.  ref.test, ref.as_non_null, and br_on_cast on references from the
  //       host, typed by their values.
  //   5.  extern.convert_any and any.convert_extern of a reference handed to
  //       the host and back.
  //   6.  struct.new and ref.func results: only a reference to a function
  //       instance is retrieved as a function.
  //   7.  extern.convert_any results: only a reference to a host object is
  //       retrieved as an external reference.
  //   8.  array.copy of references inside one array, with an overlap in both
  //       directions.

  // ref.test on externalized refs, null and non-null, against the nullable and
  // the non-nullable extern targets.
  {
    // (module
    //   (type (;0;) (func (param anyref) (result i32)))
    //   (type (;1;) (func (param externref) (result i32)))
    //
    //   ;; Func 0: externalize anyref, then ref.test (ref null extern)
    //   (func (;0;) (type 0) (param anyref) (result i32)
    //     local.get 0
    //     extern.convert_any
    //     ref.test (ref null extern)
    //   )
    //
    //   ;; Func 1: externalize anyref, then ref.test (ref extern)
    //   (func (;1;) (type 0) (param anyref) (result i32)
    //     local.get 0
    //     extern.convert_any
    //     ref.test (ref extern)
    //   )
    //
    //   ;; Func 2: internalize externref, externalize, ref.test (ref null
    //   ;; extern)
    //   (func (;2;) (type 1) (param externref) (result i32)
    //     local.get 0
    //     any.convert_extern
    //     extern.convert_any
    //     ref.test (ref null extern)
    //   )
    //
    //   ;; Func 3: internalize externref, externalize, ref.test (ref extern)
    //   (func (;3;) (type 1) (param externref) (result i32)
    //     local.get 0
    //     any.convert_extern
    //     extern.convert_any
    //     ref.test (ref extern)
    //   )
    //
    //   (export "test_nullable" (func 0))
    //   (export "test_nonnull" (func 1))
    //   (export "test_ext_nullable" (func 2))
    //   (export "test_ext_nonnull" (func 3))
    // )
    std::array<WasmEdge::Byte, 148> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0b, 0x02, 0x60,
        0x01, 0x6e, 0x01, 0x7f, 0x60, 0x01, 0x6f, 0x01, 0x7f, 0x03, 0x05, 0x04,
        0x00, 0x00, 0x01, 0x01, 0x07, 0x47, 0x04, 0x0d, 0x74, 0x65, 0x73, 0x74,
        0x5f, 0x6e, 0x75, 0x6c, 0x6c, 0x61, 0x62, 0x6c, 0x65, 0x00, 0x00, 0x0c,
        0x74, 0x65, 0x73, 0x74, 0x5f, 0x6e, 0x6f, 0x6e, 0x6e, 0x75, 0x6c, 0x6c,
        0x00, 0x01, 0x11, 0x74, 0x65, 0x73, 0x74, 0x5f, 0x65, 0x78, 0x74, 0x5f,
        0x6e, 0x75, 0x6c, 0x6c, 0x61, 0x62, 0x6c, 0x65, 0x00, 0x02, 0x10, 0x74,
        0x65, 0x73, 0x74, 0x5f, 0x65, 0x78, 0x74, 0x5f, 0x6e, 0x6f, 0x6e, 0x6e,
        0x75, 0x6c, 0x6c, 0x00, 0x03, 0x0a, 0x2d, 0x04, 0x09, 0x00, 0x20, 0x00,
        0xfb, 0x1b, 0xfb, 0x15, 0x6f, 0x0b, 0x09, 0x00, 0x20, 0x00, 0xfb, 0x1b,
        0xfb, 0x14, 0x6f, 0x0b, 0x0b, 0x00, 0x20, 0x00, 0xfb, 0x1a, 0xfb, 0x1b,
        0xfb, 0x15, 0x6f, 0x0b, 0x0b, 0x00, 0x20, 0x00, 0xfb, 0x1a, 0xfb, 0x1b,
        0xfb, 0x14, 0x6f, 0x0b};

    WasmEdge::Configure Conf;
    WasmEdge::VM::VM VM(Conf);

    ASSERT_TRUE(VM.loadWasm(Wasm));
    ASSERT_TRUE(VM.validate());
    ASSERT_TRUE(VM.instantiate());

    // Non-null anyref: the value stays as it is and is seen as a non-null
    // extern reference, so it matches both targets.
    {
      int DummyObj = 42;
      RefVariant AnyRefVal = RefVariant::makeExtern(&DummyObj);

      std::vector<ValVariant> Params = {ValVariant(AnyRefVal)};
      std::vector<ValType> ParamTypes = {ValType(TypeCode::AnyRef)};

      // extern.convert_any + ref.test (ref null extern)
      {
        auto Result = VM.execute("test_nullable", Params, ParamTypes);
        ASSERT_TRUE(Result);
        ASSERT_EQ((*Result).size(), 1U);
        EXPECT_EQ((*Result)[0].first.get<uint32_t>(), 1U)
            << "Non-null externalized anyref should match (ref null extern)";
      }

      // extern.convert_any + ref.test (ref extern)
      {
        auto Result = VM.execute("test_nonnull", Params, ParamTypes);
        ASSERT_TRUE(Result);
        ASSERT_EQ((*Result).size(), 1U);
        EXPECT_EQ((*Result)[0].first.get<uint32_t>(), 1U)
            << "Non-null externalized anyref should match (ref extern)";
      }
    }

    // Null anyref: externalized, it stays the null reference, so it matches
    // only the nullable target.
    {
      RefVariant NullAnyRef;

      std::vector<ValVariant> Params = {ValVariant(NullAnyRef)};
      std::vector<ValType> ParamTypes = {ValType(TypeCode::AnyRef)};

      // extern.convert_any on null + ref.test (ref null extern)
      {
        auto Result = VM.execute("test_nullable", Params, ParamTypes);
        ASSERT_TRUE(Result);
        ASSERT_EQ((*Result).size(), 1U);
        EXPECT_EQ((*Result)[0].first.get<uint32_t>(), 1U)
            << "Null externalized anyref should match (ref null extern)";
      }

      // extern.convert_any on null + ref.test (ref extern)
      {
        auto Result = VM.execute("test_nonnull", Params, ParamTypes);
        ASSERT_TRUE(Result);
        ASSERT_EQ((*Result).size(), 1U);
        EXPECT_EQ((*Result)[0].first.get<uint32_t>(), 0U)
            << "Null externalized anyref should NOT match (ref extern)";
      }
    }

    // Non-null externref round-trip: internalized and externalized back as it
    // is, so it matches both targets.
    {
      int DummyObj = 42;
      auto ExternRefVal = RefVariant::makeExtern(&DummyObj);

      std::vector<ValVariant> Params = {ValVariant(ExternRefVal)};
      std::vector<ValType> ParamTypes = {ValType(TypeCode::ExternRef)};

      // internalize + externalize + ref.test (ref null extern)
      {
        auto Result = VM.execute("test_ext_nullable", Params, ParamTypes);
        ASSERT_TRUE(Result);
        ASSERT_EQ((*Result).size(), 1U);
        EXPECT_EQ((*Result)[0].first.get<uint32_t>(), 1U)
            << "Round-trip externalized externref should match (ref null "
               "extern)";
      }

      // internalize + externalize + ref.test (ref extern)
      {
        auto Result = VM.execute("test_ext_nonnull", Params, ParamTypes);
        ASSERT_TRUE(Result);
        ASSERT_EQ((*Result).size(), 1U);
        EXPECT_EQ((*Result)[0].first.get<uint32_t>(), 1U)
            << "Round-trip externalized externref should match (ref extern)";
      }
    }

    // Null externref round-trip: it stays the null reference.
    {
      RefVariant NullExternRef;

      std::vector<ValVariant> Params = {ValVariant(NullExternRef)};
      std::vector<ValType> ParamTypes = {ValType(TypeCode::ExternRef)};

      // null externref round-trip + ref.test (ref null extern)
      {
        auto Result = VM.execute("test_ext_nullable", Params, ParamTypes);
        ASSERT_TRUE(Result);
        ASSERT_EQ((*Result).size(), 1U);
        EXPECT_EQ((*Result)[0].first.get<uint32_t>(), 1U)
            << "Null round-trip externref should match (ref null extern)";
      }

      // null externref round-trip + ref.test (ref extern)
      {
        auto Result = VM.execute("test_ext_nonnull", Params, ParamTypes);
        ASSERT_TRUE(Result);
        ASSERT_EQ((*Result).size(), 1U);
        EXPECT_EQ((*Result)[0].first.get<uint32_t>(), 0U)
            << "Null round-trip externref should NOT match (ref extern)";
      }
    }
  }

  // ref.test, ref.cast, and br_on_cast on a null from a concrete-typed table
  // must not dereference the null object (issue #4757).
  {
    // (module
    //   (type $s (struct))
    //   (import "gc" "check" (func $check (param i32)))
    //   (table $t (export "t") 1 (ref null $s))
    //   (table $g 0 (ref null $s))
    //   (func $get_null (result (ref null $s))
    //     i32.const 0
    //     table.get $t)
    //   (func (export "ref_test")
    //     i32.const 0
    //     table.get $t
    //     ref.test eqref
    //     call $check
    //     i32.const 0
    //     table.get $t
    //     ref.test (ref $s)
    //     call $check
    //     call $get_null
    //     ref.test eqref
    //     call $check)
    //   (func (export "ref_cast")
    //     i32.const 0
    //     table.get $t
    //     ref.cast eqref
    //     ref.is_null
    //     call $check
    //     ref.null $s
    //     i32.const 1
    //     table.grow $g
    //     drop
    //     i32.const 0
    //     table.get $g
    //     ref.cast eqref
    //     ref.is_null
    //     call $check)
    //   (func (export "ref_cast_non_null")
    //     i32.const 0
    //     table.get $t
    //     ref.cast (ref eq)
    //     drop)
    //   (func (export "br_on_cast")
    //     (block $taken (result eqref)
    //       i32.const 0
    //       table.get $t
    //       br_on_cast $taken eqref eqref
    //       drop
    //       i32.const 0
    //       call $check
    //       return)
    //     ref.is_null
    //     call $check
    //     (block $fail_taken (result eqref)
    //       i32.const 0
    //       table.get $t
    //       br_on_cast_fail $fail_taken eqref (ref eq)
    //       drop
    //       i32.const 0
    //       call $check
    //       return)
    //     ref.is_null
    //     call $check))
    std::array<WasmEdge::Byte, 247> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0f, 0x04, 0x5f,
        0x00, 0x60, 0x01, 0x7f, 0x00, 0x60, 0x00, 0x01, 0x63, 0x00, 0x60, 0x00,
        0x00, 0x02, 0x0c, 0x01, 0x02, 0x67, 0x63, 0x05, 0x63, 0x68, 0x65, 0x63,
        0x6b, 0x00, 0x01, 0x03, 0x06, 0x05, 0x02, 0x03, 0x03, 0x03, 0x03, 0x04,
        0x09, 0x02, 0x63, 0x00, 0x00, 0x01, 0x63, 0x00, 0x00, 0x00, 0x07, 0x3c,
        0x05, 0x01, 0x74, 0x01, 0x00, 0x08, 0x72, 0x65, 0x66, 0x5f, 0x74, 0x65,
        0x73, 0x74, 0x00, 0x02, 0x08, 0x72, 0x65, 0x66, 0x5f, 0x63, 0x61, 0x73,
        0x74, 0x00, 0x03, 0x11, 0x72, 0x65, 0x66, 0x5f, 0x63, 0x61, 0x73, 0x74,
        0x5f, 0x6e, 0x6f, 0x6e, 0x5f, 0x6e, 0x75, 0x6c, 0x6c, 0x00, 0x04, 0x0a,
        0x62, 0x72, 0x5f, 0x6f, 0x6e, 0x5f, 0x63, 0x61, 0x73, 0x74, 0x00, 0x05,
        0x0a, 0x7d, 0x05, 0x06, 0x00, 0x41, 0x00, 0x25, 0x00, 0x0b, 0x1b, 0x00,
        0x41, 0x00, 0x25, 0x00, 0xfb, 0x15, 0x6d, 0x10, 0x00, 0x41, 0x00, 0x25,
        0x00, 0xfb, 0x14, 0x00, 0x10, 0x00, 0x10, 0x01, 0xfb, 0x15, 0x6d, 0x10,
        0x00, 0x0b, 0x1e, 0x00, 0x41, 0x00, 0x25, 0x00, 0xfb, 0x17, 0x6d, 0xd1,
        0x10, 0x00, 0xd0, 0x00, 0x41, 0x01, 0xfc, 0x0f, 0x01, 0x1a, 0x41, 0x00,
        0x25, 0x01, 0xfb, 0x17, 0x6d, 0xd1, 0x10, 0x00, 0x0b, 0x0a, 0x00, 0x41,
        0x00, 0x25, 0x00, 0xfb, 0x16, 0x6d, 0x1a, 0x0b, 0x2e, 0x00, 0x02, 0x6d,
        0x41, 0x00, 0x25, 0x00, 0xfb, 0x18, 0x03, 0x00, 0x6d, 0x6d, 0x1a, 0x41,
        0x00, 0x10, 0x00, 0x0f, 0x0b, 0xd1, 0x10, 0x00, 0x02, 0x6d, 0x41, 0x00,
        0x25, 0x00, 0xfb, 0x19, 0x01, 0x00, 0x6d, 0x6d, 0x1a, 0x41, 0x00, 0x10,
        0x00, 0x0f, 0x0b, 0xd1, 0x10, 0x00, 0x0b};

    Configure Conf;
    GCCheckModule GCMod;
    VM::VM VM(Conf);
    VM.registerModule(GCMod);
    ASSERT_TRUE(VM.loadWasm(Wasm));
    ASSERT_TRUE(VM.validate());
    ASSERT_TRUE(VM.instantiate());
    // The exported table "t" holds a null (issue #4757).
    const auto *ModInst = VM.getActiveModule();
    ASSERT_NE(ModInst, nullptr);
    auto *TabInst = ModInst->findTableExports("t");
    ASSERT_NE(TabInst, nullptr);
    auto RefRes = TabInst->getRefAddr(0);
    ASSERT_TRUE(RefRes);
    ASSERT_TRUE(RefRes->isNull());

    // The null matches eqref but not (ref $s), also when returned by a call.
    ASSERT_TRUE(VM.execute("ref_test"));
    // ref.cast eqref passes the null through, also from a table.grow slot.
    ASSERT_TRUE(VM.execute("ref_cast"));
    // br_on_cast is taken for eqref, br_on_cast_fail is taken for (ref eq).
    ASSERT_TRUE(VM.execute("br_on_cast"));
    auto Values = GCMod.getValues();
    ASSERT_EQ(Values.size(), 7U);
    EXPECT_EQ(Values[0], 1U);
    EXPECT_EQ(Values[1], 0U);
    EXPECT_EQ(Values[2], 1U);
    EXPECT_EQ(Values[3], 1U);
    EXPECT_EQ(Values[4], 1U);
    EXPECT_EQ(Values[5], 1U);
    EXPECT_EQ(Values[6], 1U);

    // ref.cast (ref eq) on the null traps.
    auto Result = VM.execute("ref_cast_non_null");
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), ErrCode::Value::CastFailed);
  }

  // Null locals and globals of concrete (issue #4768) and abstract (issue
  // #5343) ref types must be bottom-typed so that ref.test and ref.cast match.
  {
    // (module
    //   (type $s (struct))
    //   (type $f (func))
    //   (type $a (array i32))
    //   (import "gc" "check" (func $check (param i32)))
    //   (global $g (ref null $s) ref.null $s)
    //   (func (export "struct_local") (local (ref null $s))
    //     local.get 0
    //     ref.test (ref null $s)
    //     call $check
    //     local.get 0
    //     ref.test eqref
    //     call $check
    //     local.get 0
    //     ref.test (ref $s)
    //     call $check)
    //   (func (export "func_local") (local (ref null $f))
    //     local.get 0
    //     ref.test (ref null func)
    //     call $check
    //     local.get 0
    //     ref.test (ref $f)
    //     call $check)
    //   (func (export "array_local") (local (ref null $a))
    //     local.get 0
    //     ref.test eqref
    //     call $check
    //     local.get 0
    //     ref.test (ref $a)
    //     call $check)
    //   (func (export "struct_global")
    //     global.get $g
    //     ref.test eqref
    //     call $check
    //     global.get $g
    //     ref.test (ref $s)
    //     call $check))
    std::array<WasmEdge::Byte, 201> ConcreteWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0d, 0x04, 0x5f,
        0x00, 0x60, 0x00, 0x00, 0x5e, 0x7f, 0x00, 0x60, 0x01, 0x7f, 0x00, 0x02,
        0x0c, 0x01, 0x02, 0x67, 0x63, 0x05, 0x63, 0x68, 0x65, 0x63, 0x6b, 0x00,
        0x03, 0x03, 0x05, 0x04, 0x01, 0x01, 0x01, 0x01, 0x06, 0x07, 0x01, 0x63,
        0x00, 0x00, 0xd0, 0x00, 0x0b, 0x07, 0x3b, 0x04, 0x0c, 0x73, 0x74, 0x72,
        0x75, 0x63, 0x74, 0x5f, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00, 0x01, 0x0a,
        0x66, 0x75, 0x6e, 0x63, 0x5f, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00, 0x02,
        0x0b, 0x61, 0x72, 0x72, 0x61, 0x79, 0x5f, 0x6c, 0x6f, 0x63, 0x61, 0x6c,
        0x00, 0x03, 0x0d, 0x73, 0x74, 0x72, 0x75, 0x63, 0x74, 0x5f, 0x67, 0x6c,
        0x6f, 0x62, 0x61, 0x6c, 0x00, 0x04, 0x0a, 0x55, 0x04, 0x1a, 0x01, 0x01,
        0x63, 0x00, 0x20, 0x00, 0xfb, 0x15, 0x00, 0x10, 0x00, 0x20, 0x00, 0xfb,
        0x15, 0x6d, 0x10, 0x00, 0x20, 0x00, 0xfb, 0x14, 0x00, 0x10, 0x00, 0x0b,
        0x13, 0x01, 0x01, 0x63, 0x01, 0x20, 0x00, 0xfb, 0x15, 0x70, 0x10, 0x00,
        0x20, 0x00, 0xfb, 0x14, 0x01, 0x10, 0x00, 0x0b, 0x13, 0x01, 0x01, 0x63,
        0x02, 0x20, 0x00, 0xfb, 0x15, 0x6d, 0x10, 0x00, 0x20, 0x00, 0xfb, 0x14,
        0x02, 0x10, 0x00, 0x0b, 0x10, 0x00, 0x23, 0x00, 0xfb, 0x15, 0x6d, 0x10,
        0x00, 0x23, 0x00, 0xfb, 0x14, 0x00, 0x10, 0x00, 0x0b};

    Configure Conf;
    GCCheckModule GCMod;
    VM::VM VM(Conf);
    VM.registerModule(GCMod);
    ASSERT_TRUE(VM.loadWasm(ConcreteWasm));
    ASSERT_TRUE(VM.validate());
    ASSERT_TRUE(VM.instantiate());
    ASSERT_TRUE(VM.execute("struct_local"));
    ASSERT_TRUE(VM.execute("func_local"));
    ASSERT_TRUE(VM.execute("array_local"));
    ASSERT_TRUE(VM.execute("struct_global"));
    // Each null matches the nullable target but not the non-nullable one.
    auto Values = GCMod.getValues();
    const std::vector<uint32_t> Expected = {1, 1, 0, 1, 0, 1, 0, 1, 0};
    EXPECT_EQ(std::vector<uint32_t>(Values.begin(), Values.end()), Expected);

    // (module
    //   (type $t (struct (field (mut structref))))
    //   (type $a (array i32))
    //   (type $f (func))
    //   (type $r (func (result i32)))
    //   (func (export "test_struct") (type $r) (local structref)
    //     local.get 0 ref.test (ref null $t))
    //   (func (export "test_struct_nonnull") (type $r) (local structref)
    //     local.get 0 ref.test (ref $t))
    //   (func (export "cast_struct") (type $r) (local structref)
    //     local.get 0 ref.cast (ref null $t) drop i32.const 7)
    //   (func (export "test_any") (type $r) (local anyref)
    //     local.get 0 ref.test (ref null $t))
    //   (func (export "test_i31") (type $r) (local i31ref)
    //     local.get 0 ref.test (ref null $t))
    //   (func (export "test_array") (type $r) (local arrayref)
    //     local.get 0 ref.test (ref null $a))
    //   (func (export "test_func") (type $r) (local funcref)
    //     local.get 0 ref.test (ref null $f))
    //   (func (export "test_func_nonnull") (type $r) (local funcref)
    //     local.get 0 ref.test (ref $f))
    //   (func (export "cast_func") (type $r) (local funcref)
    //     local.get 0 ref.cast (ref null $f) drop i32.const 7)
    //   (func (export "test_extern") (type $r) (local externref)
    //     local.get 0 ref.test (ref null noextern)))
    std::array<WasmEdge::Byte, 294> AbstractWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0f, 0x04, 0x5f,
        0x01, 0x6b, 0x01, 0x5e, 0x7f, 0x00, 0x60, 0x00, 0x00, 0x60, 0x00, 0x01,
        0x7f, 0x03, 0x0b, 0x0a, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03,
        0x03, 0x03, 0x07, 0x90, 0x01, 0x0a, 0x0b, 0x74, 0x65, 0x73, 0x74, 0x5f,
        0x73, 0x74, 0x72, 0x75, 0x63, 0x74, 0x00, 0x00, 0x13, 0x74, 0x65, 0x73,
        0x74, 0x5f, 0x73, 0x74, 0x72, 0x75, 0x63, 0x74, 0x5f, 0x6e, 0x6f, 0x6e,
        0x6e, 0x75, 0x6c, 0x6c, 0x00, 0x01, 0x0b, 0x63, 0x61, 0x73, 0x74, 0x5f,
        0x73, 0x74, 0x72, 0x75, 0x63, 0x74, 0x00, 0x02, 0x08, 0x74, 0x65, 0x73,
        0x74, 0x5f, 0x61, 0x6e, 0x79, 0x00, 0x03, 0x08, 0x74, 0x65, 0x73, 0x74,
        0x5f, 0x69, 0x33, 0x31, 0x00, 0x04, 0x0a, 0x74, 0x65, 0x73, 0x74, 0x5f,
        0x61, 0x72, 0x72, 0x61, 0x79, 0x00, 0x05, 0x09, 0x74, 0x65, 0x73, 0x74,
        0x5f, 0x66, 0x75, 0x6e, 0x63, 0x00, 0x06, 0x11, 0x74, 0x65, 0x73, 0x74,
        0x5f, 0x66, 0x75, 0x6e, 0x63, 0x5f, 0x6e, 0x6f, 0x6e, 0x6e, 0x75, 0x6c,
        0x6c, 0x00, 0x07, 0x09, 0x63, 0x61, 0x73, 0x74, 0x5f, 0x66, 0x75, 0x6e,
        0x63, 0x00, 0x08, 0x0b, 0x74, 0x65, 0x73, 0x74, 0x5f, 0x65, 0x78, 0x74,
        0x65, 0x72, 0x6e, 0x00, 0x09, 0x0a, 0x6b, 0x0a, 0x09, 0x01, 0x01, 0x6b,
        0x20, 0x00, 0xfb, 0x15, 0x00, 0x0b, 0x09, 0x01, 0x01, 0x6b, 0x20, 0x00,
        0xfb, 0x14, 0x00, 0x0b, 0x0c, 0x01, 0x01, 0x6b, 0x20, 0x00, 0xfb, 0x17,
        0x00, 0x1a, 0x41, 0x07, 0x0b, 0x09, 0x01, 0x01, 0x6e, 0x20, 0x00, 0xfb,
        0x15, 0x00, 0x0b, 0x09, 0x01, 0x01, 0x6c, 0x20, 0x00, 0xfb, 0x15, 0x00,
        0x0b, 0x09, 0x01, 0x01, 0x6a, 0x20, 0x00, 0xfb, 0x15, 0x01, 0x0b, 0x09,
        0x01, 0x01, 0x70, 0x20, 0x00, 0xfb, 0x15, 0x02, 0x0b, 0x09, 0x01, 0x01,
        0x70, 0x20, 0x00, 0xfb, 0x14, 0x02, 0x0b, 0x0c, 0x01, 0x01, 0x70, 0x20,
        0x00, 0xfb, 0x17, 0x02, 0x1a, 0x41, 0x07, 0x0b, 0x09, 0x01, 0x01, 0x6f,
        0x20, 0x00, 0xfb, 0x15, 0x72, 0x0b};

    // A null local bottoms out at none, nofunc, or noextern: it matches the
    // nullable target but not the non-null one, and ref.cast lets it through.
    const std::array<std::pair<std::string_view, uint32_t>, 10> Cases{{
        {"test_struct"sv, 1U},
        {"test_struct_nonnull"sv, 0U},
        {"cast_struct"sv, 7U},
        {"test_any"sv, 1U},
        {"test_i31"sv, 1U},
        {"test_array"sv, 1U},
        {"test_func"sv, 1U},
        {"test_func_nonnull"sv, 0U},
        {"cast_func"sv, 7U},
        {"test_extern"sv, 1U},
    }};
    std::vector<RunMode> Modes{RunMode::Interpreter};
#ifdef WASMEDGE_USE_LLVM
    Modes.push_back(RunMode::JIT);
#endif
    for (const auto Mode : Modes) {
      SCOPED_TRACE(static_cast<unsigned>(Mode));
      Configure AbstractConf;
      AbstractConf.getRuntimeConfigure().setRunMode(Mode);
      VM::VM AbstractVM(AbstractConf);
      ASSERT_TRUE(AbstractVM.loadWasm(AbstractWasm));
      ASSERT_TRUE(AbstractVM.validate());
      ASSERT_TRUE(AbstractVM.instantiate());
      for (const auto &[Name, Want] : Cases) {
        const auto *Func = AbstractVM.getActiveModule()->findFuncExports(Name);
        ASSERT_NE(Func, nullptr) << Name;
        EXPECT_EQ(Func->isCompiledFunction(), Mode == RunMode::JIT) << Name;
        auto Result = AbstractVM.execute(Name);
        ASSERT_TRUE(Result) << Name;
        ASSERT_EQ(Result->size(), 1U) << Name;
        EXPECT_EQ((*Result)[0].first.get<uint32_t>(), Want) << Name;
      }
    }
  }

  // A reference from the host is typed by its value: non-null when it refers
  // to something, and of the bottom type when it is null.
  {
    // (module
    //   (table (export "tab") 2 externref)
    //   (func (export "test") (param i32) (result i32)
    //     (ref.test (ref extern) (table.get 0 (local.get 0))))
    //   (func (export "test_bottom") (param i32) (result i32)
    //     (ref.test (ref null noextern) (table.get 0 (local.get 0))))
    //   (func (export "non_null") (param i32) (result i32)
    //     (ref.test (ref extern)
    //       (ref.as_non_null (table.get 0 (local.get 0)))))
    //   (func (export "branch") (param i32) (result i32)
    //     (block (result (ref extern))
    //       (br_on_cast 0 externref (ref extern) (table.get 0 (local.get 0)))
    //       (drop)
    //       (return (i32.const 0)))
    //     (drop)
    //     (i32.const 1)))
    std::array<WasmEdge::Byte, 137> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06, 0x01, 0x60,
        0x01, 0x7f, 0x01, 0x7f, 0x03, 0x05, 0x04, 0x00, 0x00, 0x00, 0x00, 0x04,
        0x04, 0x01, 0x6f, 0x00, 0x02, 0x07, 0x30, 0x05, 0x03, 0x74, 0x61, 0x62,
        0x01, 0x00, 0x04, 0x74, 0x65, 0x73, 0x74, 0x00, 0x00, 0x0b, 0x74, 0x65,
        0x73, 0x74, 0x5f, 0x62, 0x6f, 0x74, 0x74, 0x6f, 0x6d, 0x00, 0x01, 0x08,
        0x6e, 0x6f, 0x6e, 0x5f, 0x6e, 0x75, 0x6c, 0x6c, 0x00, 0x02, 0x06, 0x62,
        0x72, 0x61, 0x6e, 0x63, 0x68, 0x00, 0x03, 0x0a, 0x38, 0x04, 0x09, 0x00,
        0x20, 0x00, 0x25, 0x00, 0xfb, 0x14, 0x6f, 0x0b, 0x09, 0x00, 0x20, 0x00,
        0x25, 0x00, 0xfb, 0x15, 0x72, 0x0b, 0x0a, 0x00, 0x20, 0x00, 0x25, 0x00,
        0xd4, 0xfb, 0x14, 0x6f, 0x0b, 0x17, 0x00, 0x02, 0x64, 0x6f, 0x20, 0x00,
        0x25, 0x00, 0xfb, 0x18, 0x01, 0x00, 0x6f, 0x6f, 0x1a, 0x41, 0x00, 0x0f,
        0x0b, 0x1a, 0x41, 0x01, 0x0b};
    std::vector<RunMode> Modes{RunMode::Interpreter};
#ifdef WASMEDGE_USE_LLVM
    Modes.push_back(RunMode::JIT);
#endif
    for (const auto Mode : Modes) {
      SCOPED_TRACE(static_cast<unsigned>(Mode));
      Configure Conf;
      Conf.getRuntimeConfigure().setRunMode(Mode);
      VM::VM VM(Conf);
      ASSERT_TRUE(VM.loadWasm(Wasm));
      ASSERT_TRUE(VM.validate());
      ASSERT_TRUE(VM.instantiate());
      EXPECT_EQ(
          VM.getActiveModule()->findFuncExports("test")->isCompiledFunction(),
          Mode == RunMode::JIT);

      // Both references carry the nullable `externref` type of the host.
      int Object = 0;
      auto *TabInst = VM.getActiveModule()->findTableExports("tab");
      ASSERT_NE(TabInst, nullptr);
      ASSERT_TRUE(TabInst->setRefAddr(0, RefVariant::makeExtern(&Object)));
      ASSERT_TRUE(TabInst->setRefAddr(1, RefVariant()));

      const auto Run = [&VM](std::string_view Name,
                             uint32_t Index) -> uint32_t {
        auto Result =
            VM.execute(Name, {ValVariant(Index)}, {ValType(TypeCode::I32)});
        EXPECT_TRUE(Result) << Name;
        return Result ? (*Result)[0].first.get<uint32_t>() : UINT32_MAX;
      };
      EXPECT_EQ(Run("test", 0U), 1U);
      EXPECT_EQ(Run("test", 1U), 0U);
      EXPECT_EQ(Run("test_bottom", 0U), 0U);
      EXPECT_EQ(Run("test_bottom", 1U), 1U);
      EXPECT_EQ(Run("non_null", 0U), 1U);
      EXPECT_EQ(Run("branch", 0U), 1U);
      EXPECT_EQ(Run("branch", 1U), 0U);
    }
  }

  // An externalized reference handed to the host internalizes to itself.
  {
    // (module
    //   (type (struct (field i32)))
    //   (func (export "wrap_struct") (result externref)
    //     (extern.convert_any (struct.new 0 (i32.const 42))))
    //   (func (export "wrap_i31") (result externref)
    //     (extern.convert_any (ref.i31 (i32.const 7))))
    //   (func (export "unwrap_struct") (param externref) (result i32)
    //     (struct.get 0 0
    //       (ref.cast (ref 0) (any.convert_extern (local.get 0)))))
    //   (func (export "unwrap_i31") (param externref) (result i32)
    //     (i31.get_u (ref.cast (ref i31) (any.convert_extern (local.get 0))))))
    std::array<WasmEdge::Byte, 136> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0e, 0x03, 0x5f,
        0x01, 0x7f, 0x00, 0x60, 0x00, 0x01, 0x6f, 0x60, 0x01, 0x6f, 0x01, 0x7f,
        0x03, 0x05, 0x04, 0x01, 0x01, 0x02, 0x02, 0x07, 0x37, 0x04, 0x0b, 0x77,
        0x72, 0x61, 0x70, 0x5f, 0x73, 0x74, 0x72, 0x75, 0x63, 0x74, 0x00, 0x00,
        0x08, 0x77, 0x72, 0x61, 0x70, 0x5f, 0x69, 0x33, 0x31, 0x00, 0x01, 0x0d,
        0x75, 0x6e, 0x77, 0x72, 0x61, 0x70, 0x5f, 0x73, 0x74, 0x72, 0x75, 0x63,
        0x74, 0x00, 0x02, 0x0a, 0x75, 0x6e, 0x77, 0x72, 0x61, 0x70, 0x5f, 0x69,
        0x33, 0x31, 0x00, 0x03, 0x0a, 0x2e, 0x04, 0x09, 0x00, 0x41, 0x2a, 0xfb,
        0x00, 0x00, 0xfb, 0x1b, 0x0b, 0x08, 0x00, 0x41, 0x07, 0xfb, 0x1c, 0xfb,
        0x1b, 0x0b, 0x0d, 0x00, 0x20, 0x00, 0xfb, 0x1a, 0xfb, 0x16, 0x00, 0xfb,
        0x02, 0x00, 0x00, 0x0b, 0x0b, 0x00, 0x20, 0x00, 0xfb, 0x1a, 0xfb, 0x16,
        0x6c, 0xfb, 0x1e, 0x0b};
    std::vector<RunMode> Modes{RunMode::Interpreter};
#ifdef WASMEDGE_USE_LLVM
    Modes.push_back(RunMode::JIT);
#endif
    for (const auto Mode : Modes) {
      SCOPED_TRACE(static_cast<unsigned>(Mode));
      Configure Conf;
      Conf.getRuntimeConfigure().setRunMode(Mode);
      VM::VM VM(Conf);
      ASSERT_TRUE(VM.loadWasm(Wasm));
      ASSERT_TRUE(VM.validate());
      ASSERT_TRUE(VM.instantiate());
      EXPECT_EQ(VM.getActiveModule()
                    ->findFuncExports("wrap_struct")
                    ->isCompiledFunction(),
                Mode == RunMode::JIT);

      // The host gets `(ref extern)` and passes the value back as it is.
      auto Wrapped = VM.execute("wrap_struct");
      ASSERT_TRUE(Wrapped);
      ASSERT_EQ(Wrapped->size(), 1U);
      EXPECT_EQ(Wrapped->at(0).second,
                ValType(TypeCode::Ref, TypeCode::ExternRef));
      auto Res = VM.execute("unwrap_struct", {Wrapped->at(0).first},
                            {Wrapped->at(0).second});
      ASSERT_TRUE(Res);
      ASSERT_EQ(Res->size(), 1U);
      EXPECT_EQ(Res->at(0).first.get<uint32_t>(), 42U);

      Wrapped = VM.execute("wrap_i31");
      ASSERT_TRUE(Wrapped);
      ASSERT_EQ(Wrapped->size(), 1U);
      EXPECT_EQ(Wrapped->at(0).second,
                ValType(TypeCode::Ref, TypeCode::ExternRef));
      Res = VM.execute("unwrap_i31", {Wrapped->at(0).first},
                       {Wrapped->at(0).second});
      ASSERT_TRUE(Res);
      ASSERT_EQ(Res->size(), 1U);
      EXPECT_EQ(Res->at(0).first.get<uint32_t>(), 7U);
    }
  }

  // Only a reference to a function instance is retrieved as a function.
  {
    // (module
    //   (type (struct (field i32)))
    //   (global (export "struct") (mut anyref) (ref.null any))
    //   (global (export "func") (mut funcref) (ref.null func))
    //   (func (export "run")
    //     (global.set 0 (struct.new 0 (i32.const 1)))
    //     (global.set 1 (ref.func 0))))
    std::array<WasmEdge::Byte, 77> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02,
        0x5f, 0x01, 0x7f, 0x00, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x01,
        0x06, 0x0b, 0x02, 0x6e, 0x01, 0xd0, 0x6e, 0x0b, 0x70, 0x01, 0xd0,
        0x70, 0x0b, 0x07, 0x17, 0x03, 0x06, 0x73, 0x74, 0x72, 0x75, 0x63,
        0x74, 0x03, 0x00, 0x04, 0x66, 0x75, 0x6e, 0x63, 0x03, 0x01, 0x03,
        0x72, 0x75, 0x6e, 0x00, 0x00, 0x0a, 0x0f, 0x01, 0x0d, 0x00, 0x41,
        0x01, 0xfb, 0x00, 0x00, 0x24, 0x00, 0xd2, 0x00, 0x24, 0x01, 0x0b};
    std::vector<RunMode> Modes{RunMode::Interpreter};
#ifdef WASMEDGE_USE_LLVM
    Modes.push_back(RunMode::JIT);
#endif
    for (const auto Mode : Modes) {
      SCOPED_TRACE(static_cast<unsigned>(Mode));
      Configure Conf;
      Conf.getRuntimeConfigure().setRunMode(Mode);
      VM::VM VM(Conf);
      ASSERT_TRUE(VM.loadWasm(Wasm));
      ASSERT_TRUE(VM.validate());
      ASSERT_TRUE(VM.instantiate());

      const auto *ModInst = VM.getActiveModule();
      const auto *FuncInst = ModInst->findFuncExports("run");
      ASSERT_NE(FuncInst, nullptr);
      EXPECT_EQ(FuncInst->isCompiledFunction(), Mode == RunMode::JIT);
      ASSERT_TRUE(VM.execute("run"));

      const auto Struct =
          ModInst->findGlobalExports("struct")->getValue().get<RefVariant>();
      EXPECT_FALSE(Struct.isNull());
      EXPECT_EQ(retrieveFuncRef(Struct), nullptr);
      const auto Func =
          ModInst->findGlobalExports("func")->getValue().get<RefVariant>();
      EXPECT_EQ(retrieveFuncRef(Func), FuncInst);
    }
  }

  // Only a reference to a host object is retrieved as an external reference.
  {
    // (module
    //   (type (struct (field i32)))
    //   (global (export "struct") (mut externref) (ref.null extern))
    //   (global (export "i31") (mut externref) (ref.null extern))
    //   (global (export "host") (mut externref) (ref.null extern))
    //   (func (export "run") (param externref)
    //     (global.set 0 (extern.convert_any (struct.new 0 (i32.const 1))))
    //     (global.set 1 (extern.convert_any (ref.i31 (i32.const 1))))
    //     (global.set 2
    //       (extern.convert_any (any.convert_extern (local.get 0))))))
    std::array<WasmEdge::Byte, 103> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x09, 0x02, 0x5f,
        0x01, 0x7f, 0x00, 0x60, 0x01, 0x6f, 0x00, 0x03, 0x02, 0x01, 0x01, 0x06,
        0x10, 0x03, 0x6f, 0x01, 0xd0, 0x6f, 0x0b, 0x6f, 0x01, 0xd0, 0x6f, 0x0b,
        0x6f, 0x01, 0xd0, 0x6f, 0x0b, 0x07, 0x1d, 0x04, 0x06, 0x73, 0x74, 0x72,
        0x75, 0x63, 0x74, 0x03, 0x00, 0x03, 0x69, 0x33, 0x31, 0x03, 0x01, 0x04,
        0x68, 0x6f, 0x73, 0x74, 0x03, 0x02, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x00,
        0x0a, 0x1d, 0x01, 0x1b, 0x00, 0x41, 0x01, 0xfb, 0x00, 0x00, 0xfb, 0x1b,
        0x24, 0x00, 0x41, 0x01, 0xfb, 0x1c, 0xfb, 0x1b, 0x24, 0x01, 0x20, 0x00,
        0xfb, 0x1a, 0xfb, 0x1b, 0x24, 0x02, 0x0b};
    std::vector<RunMode> Modes{RunMode::Interpreter};
#ifdef WASMEDGE_USE_LLVM
    Modes.push_back(RunMode::JIT);
#endif
    for (const auto Mode : Modes) {
      SCOPED_TRACE(static_cast<unsigned>(Mode));
      Configure Conf;
      Conf.getRuntimeConfigure().setRunMode(Mode);
      VM::VM VM(Conf);
      ASSERT_TRUE(VM.loadWasm(Wasm));
      ASSERT_TRUE(VM.validate());
      ASSERT_TRUE(VM.instantiate());

      const auto *ModInst = VM.getActiveModule();
      EXPECT_EQ(ModInst->findFuncExports("run")->isCompiledFunction(),
                Mode == RunMode::JIT);
      int Object = 0;
      ASSERT_TRUE(VM.execute("run",
                             {ValVariant(RefVariant::makeExtern(&Object))},
                             {ValType(TypeCode::ExternRef)}));

      const auto Struct =
          ModInst->findGlobalExports("struct")->getValue().get<RefVariant>();
      EXPECT_FALSE(Struct.isNull());
      EXPECT_EQ(retrieveExternRef<int>(Struct), nullptr);
      const auto I31 =
          ModInst->findGlobalExports("i31")->getValue().get<RefVariant>();
      EXPECT_FALSE(I31.isNull());
      EXPECT_EQ(retrieveExternRef<int>(I31), nullptr);
      const auto Host =
          ModInst->findGlobalExports("host")->getValue().get<RefVariant>();
      EXPECT_EQ(retrieveExternRef<int>(Host), &Object);
    }
  }

  // array.copy of references inside one array.
  {
    // (module
    //   (type $A (;0;) (array (mut i31ref)))
    //   (type $F (;1;) (func (param i32 i32) (result i32)))
    //   (func (export "f") (type $F) (local $a (ref null $A))
    //     ;; The elements are 0 to 4.
    //     (local.set $a (array.new_fixed $A 5 (ref.i31 (i32.const 0)) ...))
    //     (array.copy $A $A (local.get $a) (local.get 0)
    //       (local.get $a) (local.get 1) (i32.const 3))
    //     ;; The result has the elements as its decimal digits.
    //     ...))
    std::array<WasmEdge::Byte, 147> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0a, 0x02, 0x5e,
        0x6c, 0x01, 0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x01,
        0x07, 0x05, 0x01, 0x01, 0x66, 0x00, 0x00, 0x0a, 0x72, 0x01, 0x70, 0x01,
        0x01, 0x63, 0x00, 0x41, 0x00, 0xfb, 0x1c, 0x41, 0x01, 0xfb, 0x1c, 0x41,
        0x02, 0xfb, 0x1c, 0x41, 0x03, 0xfb, 0x1c, 0x41, 0x04, 0xfb, 0x1c, 0xfb,
        0x08, 0x00, 0x05, 0x21, 0x02, 0x20, 0x02, 0x20, 0x00, 0x20, 0x02, 0x20,
        0x01, 0x41, 0x03, 0xfb, 0x11, 0x00, 0x00, 0x41, 0x00, 0x41, 0x0a, 0x6c,
        0x20, 0x02, 0x41, 0x00, 0xfb, 0x0b, 0x00, 0xfb, 0x1e, 0x6a, 0x41, 0x0a,
        0x6c, 0x20, 0x02, 0x41, 0x01, 0xfb, 0x0b, 0x00, 0xfb, 0x1e, 0x6a, 0x41,
        0x0a, 0x6c, 0x20, 0x02, 0x41, 0x02, 0xfb, 0x0b, 0x00, 0xfb, 0x1e, 0x6a,
        0x41, 0x0a, 0x6c, 0x20, 0x02, 0x41, 0x03, 0xfb, 0x0b, 0x00, 0xfb, 0x1e,
        0x6a, 0x41, 0x0a, 0x6c, 0x20, 0x02, 0x41, 0x04, 0xfb, 0x0b, 0x00, 0xfb,
        0x1e, 0x6a, 0x0b};
    std::vector<RunMode> Modes{RunMode::Interpreter};
#ifdef WASMEDGE_USE_LLVM
    Modes.push_back(RunMode::JIT);
#endif
    for (const auto Mode : Modes) {
      SCOPED_TRACE(static_cast<unsigned>(Mode));
      Configure Conf;
      Conf.getRuntimeConfigure().setRunMode(Mode);
      VM::VM VM(Conf);
      ASSERT_TRUE(VM.loadWasm(Wasm));
      ASSERT_TRUE(VM.validate());
      ASSERT_TRUE(VM.instantiate());
      const auto Copy = [&](uint32_t Dst, uint32_t Src) {
        const std::vector<ValVariant> Params{Dst, Src};
        const std::vector<ValType> Types(2, ValType(TypeCode::I32));
        const auto Res = VM.execute("f", Params, Types);
        EXPECT_TRUE(Res);
        return Res ? (*Res)[0].first.get<uint32_t>() : 0U;
      };
      EXPECT_EQ(Copy(1, 0), 124U);
      EXPECT_EQ(Copy(0, 1), 12334U);
      EXPECT_EQ(Copy(2, 2), 1234U);
    }
  }
}

TEST(ExecutorRegressionTest, NumericInstruction) {
  // Test numeric instructions.
  //
  //   1.  Wide arithmetic takes its operand pairs from under the rest of the
  //       stack and returns both halves of the result.
  //   2.  Rounding, min, and max return an arithmetic NaN for a NaN operand, in
  //       the SIMD forms and, in JIT mode, the scalar forms.
  //   3.  The relaxed truncations round the lanes in range toward zero.

  // The wide arithmetic instructions take their i64 operand pairs from under
  // the rest of the stack and return the low and the high half of the result.
  {
    // (module
    //   (func (export "add128") (param i64 i64 i64 i64) (result i64 i64 i64)
    //     i64.const 0x9e3779b97f4a7c15
    //     local.get 0 local.get 1 local.get 2 local.get 3
    //     i64.add128)
    //   (func (export "sub128") (param i64 i64 i64 i64) (result i64 i64 i64)
    //     i64.const 0x9e3779b97f4a7c15
    //     local.get 0 local.get 1 local.get 2 local.get 3
    //     i64.sub128)
    //   (func (export "mul_wide_s") (param i64 i64) (result i64 i64 i64)
    //     i64.const 0x9e3779b97f4a7c15
    //     local.get 0 local.get 1
    //     i64.mul_wide_s)
    //   (func (export "mul_wide_u") (param i64 i64) (result i64 i64 i64)
    //     i64.const 0x9e3779b97f4a7c15
    //     local.get 0 local.get 1
    //     i64.mul_wide_u))
    std::array<WasmEdge::Byte, 174> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x13, 0x02, 0x60,
        0x04, 0x7e, 0x7e, 0x7e, 0x7e, 0x03, 0x7e, 0x7e, 0x7e, 0x60, 0x02, 0x7e,
        0x7e, 0x03, 0x7e, 0x7e, 0x7e, 0x03, 0x05, 0x04, 0x00, 0x00, 0x01, 0x01,
        0x07, 0x2d, 0x04, 0x06, 0x61, 0x64, 0x64, 0x31, 0x32, 0x38, 0x00, 0x00,
        0x06, 0x73, 0x75, 0x62, 0x31, 0x32, 0x38, 0x00, 0x01, 0x0a, 0x6d, 0x75,
        0x6c, 0x5f, 0x77, 0x69, 0x64, 0x65, 0x5f, 0x73, 0x00, 0x02, 0x0a, 0x6d,
        0x75, 0x6c, 0x5f, 0x77, 0x69, 0x64, 0x65, 0x5f, 0x75, 0x00, 0x03, 0x0a,
        0x59, 0x04, 0x17, 0x00, 0x42, 0x95, 0xf8, 0xa9, 0xfa, 0x97, 0xb7, 0xde,
        0x9b, 0x9e, 0x7f, 0x20, 0x00, 0x20, 0x01, 0x20, 0x02, 0x20, 0x03, 0xfc,
        0x13, 0x0b, 0x17, 0x00, 0x42, 0x95, 0xf8, 0xa9, 0xfa, 0x97, 0xb7, 0xde,
        0x9b, 0x9e, 0x7f, 0x20, 0x00, 0x20, 0x01, 0x20, 0x02, 0x20, 0x03, 0xfc,
        0x14, 0x0b, 0x13, 0x00, 0x42, 0x95, 0xf8, 0xa9, 0xfa, 0x97, 0xb7, 0xde,
        0x9b, 0x9e, 0x7f, 0x20, 0x00, 0x20, 0x01, 0xfc, 0x15, 0x0b, 0x13, 0x00,
        0x42, 0x95, 0xf8, 0xa9, 0xfa, 0x97, 0xb7, 0xde, 0x9b, 0x9e, 0x7f, 0x20,
        0x00, 0x20, 0x01, 0xfc, 0x16, 0x0b};
    Configure Conf;
    Conf.addProposal(Proposal::WideArithmetic);
    VM::VM VM(Conf);
    ASSERT_TRUE(VM.loadWasm(Wasm));
    ASSERT_TRUE(VM.validate());
    ASSERT_TRUE(VM.instantiate());

    // Each export returns the sentinel it pushed under the operands, then the
    // low and the high half of the result.
    constexpr uint64_t Sentinel = UINT64_C(0x9e3779b97f4a7c15);
    auto Check = [&](std::string_view Name, std::vector<ValVariant> Params,
                     uint64_t Low, uint64_t High) {
      const std::vector<ValType> Types(Params.size(), ValType(TypeCode::I64));
      auto Result = VM.execute(Name, Params, Types);
      ASSERT_TRUE(Result) << Name;
      ASSERT_EQ(Result->size(), 3U) << Name;
      EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Sentinel) << Name;
      EXPECT_EQ((*Result)[1].first.get<uint64_t>(), Low) << Name;
      EXPECT_EQ((*Result)[2].first.get<uint64_t>(), High) << Name;
    };
    constexpr uint64_t Max = UINT64_MAX;
    constexpr uint64_t SignBit = UINT64_C(0x8000000000000000);
    constexpr uint64_t SignedMax = UINT64_C(0x7fffffffffffffff);

    // Carry from the low half.
    Check("add128", {Max, UINT64_C(0), UINT64_C(1), UINT64_C(0)}, UINT64_C(0),
          UINT64_C(1));
    // Carry wraps the full 128-bit result.
    Check("add128", {Max, Max, UINT64_C(1), UINT64_C(0)}, UINT64_C(0),
          UINT64_C(0));
    // Add both halves without a carry.
    Check("add128", {UINT64_C(2), UINT64_C(3), UINT64_C(5), UINT64_C(7)},
          UINT64_C(7), UINT64_C(10));
    // Adding the carry to the rhs high half also wraps.
    Check("add128", {Max, Max, Max, Max}, Max - 1U, Max);
    // The high half wraps without a low-half carry.
    Check("add128", {UINT64_C(0), Max, UINT64_C(0), UINT64_C(1)}, UINT64_C(0),
          UINT64_C(0));
    // Crossing bit 63 does not carry into the high half.
    Check("add128", {SignedMax, UINT64_C(3), UINT64_C(1), UINT64_C(7)}, SignBit,
          UINT64_C(10));

    // Borrow from the high half.
    Check("sub128", {UINT64_C(0), UINT64_C(1), UINT64_C(1), UINT64_C(0)}, Max,
          UINT64_C(0));
    // Borrow wraps the full 128-bit result.
    Check("sub128", {UINT64_C(0), UINT64_C(0), UINT64_C(1), UINT64_C(0)}, Max,
          Max);
    // Subtract both halves without a borrow.
    Check("sub128", {UINT64_C(9), UINT64_C(7), UINT64_C(2), UINT64_C(3)},
          UINT64_C(7), UINT64_C(4));
    // Adding the borrow to the rhs high half also wraps.
    Check("sub128", {UINT64_C(0), UINT64_C(0), Max, Max}, UINT64_C(1),
          UINT64_C(0));
    // The high half wraps without a low-half borrow.
    Check("sub128", {Max, UINT64_C(0), Max, UINT64_C(1)}, UINT64_C(0), Max);
    // Crossing bit 63 does not borrow from the high half.
    Check("sub128", {SignBit, UINT64_C(7), UINT64_C(1), UINT64_C(3)}, SignedMax,
          UINT64_C(4));

    // Multiplying minus one by two preserves the negative high half.
    Check("mul_wide_s", {Max, UINT64_C(2)}, Max - 1U, Max);
    // Multiplying two negative operands produces a positive result.
    Check("mul_wide_s", {Max, Max}, UINT64_C(1), UINT64_C(0));
    // Negating the minimum signed value produces a zero high half.
    Check("mul_wide_s", {SignBit, Max}, SignBit, UINT64_C(0));
    // Multiplying two minimum signed values produces a positive high half.
    Check("mul_wide_s", {SignBit, SignBit}, UINT64_C(0),
          UINT64_C(0x4000000000000000));
    // Zero times a negative operand produces zero.
    Check("mul_wide_s", {UINT64_C(0), SignBit}, UINT64_C(0), UINT64_C(0));
    // The left negative operand is sign-extended.
    Check("mul_wide_s", {SignBit, UINT64_C(1)}, SignBit, Max);
    // The right negative operand is sign-extended.
    Check("mul_wide_s", {UINT64_C(1), SignBit}, SignBit, Max);
    // Doubling the minimum signed value clears the low half.
    Check("mul_wide_s", {SignBit, UINT64_C(2)}, UINT64_C(0), Max);
    // Multiplying two maximum signed values fills both result halves.
    Check("mul_wide_s", {SignedMax, SignedMax}, UINT64_C(1),
          UINT64_C(0x3fffffffffffffff));
    // Multiplying opposite signed extremes produces a negative result.
    Check("mul_wide_s", {SignedMax, SignBit}, SignBit,
          UINT64_C(0xc000000000000000));

    // Multiplying the maximum unsigned value by two carries into the high half.
    Check("mul_wide_u", {Max, UINT64_C(2)}, Max - 1U, UINT64_C(1));
    // Multiplying two maximum unsigned values fills both result halves.
    Check("mul_wide_u", {Max, Max}, UINT64_C(1), Max - 1U);
    // Bit 63 is part of each unsigned operand's magnitude.
    Check("mul_wide_u", {SignBit, SignBit}, UINT64_C(0),
          UINT64_C(0x4000000000000000));
    // Zero times the maximum unsigned value produces zero.
    Check("mul_wide_u", {UINT64_C(0), Max}, UINT64_C(0), UINT64_C(0));
  }

  // Rounding, min, and max must return an arithmetic NaN for a NaN operand,
  // including a signaling one, which the spec tests accept any NaN for.
  {
    // (module
    //   (func (export "f32.ceil") (param i32) (result i32)
    //     (i32.reinterpret_f32 (f32.ceil (f32.reinterpret_i32 (local.get 0)))))
    //   (func (export "f32.floor") (param i32) (result i32)
    //     (i32.reinterpret_f32
    //       (f32.floor (f32.reinterpret_i32 (local.get 0)))))
    //   (func (export "f32.trunc") (param i32) (result i32)
    //     (i32.reinterpret_f32
    //       (f32.trunc (f32.reinterpret_i32 (local.get 0)))))
    //   (func (export "f32.nearest") (param i32) (result i32)
    //     (i32.reinterpret_f32
    //       (f32.nearest (f32.reinterpret_i32 (local.get 0)))))
    //   (func (export "f64.ceil") (param i64) (result i64)
    //     (i64.reinterpret_f64 (f64.ceil (f64.reinterpret_i64 (local.get 0)))))
    //   (func (export "f64.floor") (param i64) (result i64)
    //     (i64.reinterpret_f64
    //       (f64.floor (f64.reinterpret_i64 (local.get 0)))))
    //   (func (export "f64.trunc") (param i64) (result i64)
    //     (i64.reinterpret_f64
    //       (f64.trunc (f64.reinterpret_i64 (local.get 0)))))
    //   (func (export "f64.nearest") (param i64) (result i64)
    //     (i64.reinterpret_f64
    //       (f64.nearest (f64.reinterpret_i64 (local.get 0)))))
    //   (func (export "f32x4.min") (param v128 v128) (result v128)
    //     (f32x4.min (local.get 0) (local.get 1)))
    //   (func (export "f32x4.max") (param v128 v128) (result v128)
    //     (f32x4.max (local.get 0) (local.get 1)))
    //   (func (export "f64x2.min") (param v128 v128) (result v128)
    //     (f64x2.min (local.get 0) (local.get 1)))
    //   (func (export "f64x2.max") (param v128 v128) (result v128)
    //     (f64x2.max (local.get 0) (local.get 1)))
    //   (func (export "f32x4.ceil") (param v128) (result v128)
    //     (f32x4.ceil (local.get 0)))
    //   (func (export "f32x4.floor") (param v128) (result v128)
    //     (f32x4.floor (local.get 0)))
    //   (func (export "f32x4.trunc") (param v128) (result v128)
    //     (f32x4.trunc (local.get 0)))
    //   (func (export "f32x4.nearest") (param v128) (result v128)
    //     (f32x4.nearest (local.get 0)))
    //   (func (export "f64x2.ceil") (param v128) (result v128)
    //     (f64x2.ceil (local.get 0)))
    //   (func (export "f64x2.floor") (param v128) (result v128)
    //     (f64x2.floor (local.get 0)))
    //   (func (export "f64x2.trunc") (param v128) (result v128)
    //     (f64x2.trunc (local.get 0)))
    //   (func (export "f64x2.nearest") (param v128) (result v128)
    //     (f64x2.nearest (local.get 0))))
    std::array<WasmEdge::Byte, 484> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x16, 0x04, 0x60,
        0x01, 0x7f, 0x01, 0x7f, 0x60, 0x01, 0x7e, 0x01, 0x7e, 0x60, 0x02, 0x7b,
        0x7b, 0x01, 0x7b, 0x60, 0x01, 0x7b, 0x01, 0x7b, 0x03, 0x15, 0x14, 0x00,
        0x00, 0x00, 0x00, 0x01, 0x01, 0x01, 0x01, 0x02, 0x02, 0x02, 0x02, 0x03,
        0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x07, 0x85, 0x02, 0x14, 0x08,
        0x66, 0x33, 0x32, 0x2e, 0x63, 0x65, 0x69, 0x6c, 0x00, 0x00, 0x09, 0x66,
        0x33, 0x32, 0x2e, 0x66, 0x6c, 0x6f, 0x6f, 0x72, 0x00, 0x01, 0x09, 0x66,
        0x33, 0x32, 0x2e, 0x74, 0x72, 0x75, 0x6e, 0x63, 0x00, 0x02, 0x0b, 0x66,
        0x33, 0x32, 0x2e, 0x6e, 0x65, 0x61, 0x72, 0x65, 0x73, 0x74, 0x00, 0x03,
        0x08, 0x66, 0x36, 0x34, 0x2e, 0x63, 0x65, 0x69, 0x6c, 0x00, 0x04, 0x09,
        0x66, 0x36, 0x34, 0x2e, 0x66, 0x6c, 0x6f, 0x6f, 0x72, 0x00, 0x05, 0x09,
        0x66, 0x36, 0x34, 0x2e, 0x74, 0x72, 0x75, 0x6e, 0x63, 0x00, 0x06, 0x0b,
        0x66, 0x36, 0x34, 0x2e, 0x6e, 0x65, 0x61, 0x72, 0x65, 0x73, 0x74, 0x00,
        0x07, 0x09, 0x66, 0x33, 0x32, 0x78, 0x34, 0x2e, 0x6d, 0x69, 0x6e, 0x00,
        0x08, 0x09, 0x66, 0x33, 0x32, 0x78, 0x34, 0x2e, 0x6d, 0x61, 0x78, 0x00,
        0x09, 0x09, 0x66, 0x36, 0x34, 0x78, 0x32, 0x2e, 0x6d, 0x69, 0x6e, 0x00,
        0x0a, 0x09, 0x66, 0x36, 0x34, 0x78, 0x32, 0x2e, 0x6d, 0x61, 0x78, 0x00,
        0x0b, 0x0a, 0x66, 0x33, 0x32, 0x78, 0x34, 0x2e, 0x63, 0x65, 0x69, 0x6c,
        0x00, 0x0c, 0x0b, 0x66, 0x33, 0x32, 0x78, 0x34, 0x2e, 0x66, 0x6c, 0x6f,
        0x6f, 0x72, 0x00, 0x0d, 0x0b, 0x66, 0x33, 0x32, 0x78, 0x34, 0x2e, 0x74,
        0x72, 0x75, 0x6e, 0x63, 0x00, 0x0e, 0x0d, 0x66, 0x33, 0x32, 0x78, 0x34,
        0x2e, 0x6e, 0x65, 0x61, 0x72, 0x65, 0x73, 0x74, 0x00, 0x0f, 0x0a, 0x66,
        0x36, 0x34, 0x78, 0x32, 0x2e, 0x63, 0x65, 0x69, 0x6c, 0x00, 0x10, 0x0b,
        0x66, 0x36, 0x34, 0x78, 0x32, 0x2e, 0x66, 0x6c, 0x6f, 0x6f, 0x72, 0x00,
        0x11, 0x0b, 0x66, 0x36, 0x34, 0x78, 0x32, 0x2e, 0x74, 0x72, 0x75, 0x6e,
        0x63, 0x00, 0x12, 0x0d, 0x66, 0x36, 0x34, 0x78, 0x32, 0x2e, 0x6e, 0x65,
        0x61, 0x72, 0x65, 0x73, 0x74, 0x00, 0x13, 0x0a, 0xa2, 0x01, 0x14, 0x07,
        0x00, 0x20, 0x00, 0xbe, 0x8d, 0xbc, 0x0b, 0x07, 0x00, 0x20, 0x00, 0xbe,
        0x8e, 0xbc, 0x0b, 0x07, 0x00, 0x20, 0x00, 0xbe, 0x8f, 0xbc, 0x0b, 0x07,
        0x00, 0x20, 0x00, 0xbe, 0x90, 0xbc, 0x0b, 0x07, 0x00, 0x20, 0x00, 0xbf,
        0x9b, 0xbd, 0x0b, 0x07, 0x00, 0x20, 0x00, 0xbf, 0x9c, 0xbd, 0x0b, 0x07,
        0x00, 0x20, 0x00, 0xbf, 0x9d, 0xbd, 0x0b, 0x07, 0x00, 0x20, 0x00, 0xbf,
        0x9e, 0xbd, 0x0b, 0x09, 0x00, 0x20, 0x00, 0x20, 0x01, 0xfd, 0xe8, 0x01,
        0x0b, 0x09, 0x00, 0x20, 0x00, 0x20, 0x01, 0xfd, 0xe9, 0x01, 0x0b, 0x09,
        0x00, 0x20, 0x00, 0x20, 0x01, 0xfd, 0xf4, 0x01, 0x0b, 0x09, 0x00, 0x20,
        0x00, 0x20, 0x01, 0xfd, 0xf5, 0x01, 0x0b, 0x06, 0x00, 0x20, 0x00, 0xfd,
        0x67, 0x0b, 0x06, 0x00, 0x20, 0x00, 0xfd, 0x68, 0x0b, 0x06, 0x00, 0x20,
        0x00, 0xfd, 0x69, 0x0b, 0x06, 0x00, 0x20, 0x00, 0xfd, 0x6a, 0x0b, 0x06,
        0x00, 0x20, 0x00, 0xfd, 0x74, 0x0b, 0x06, 0x00, 0x20, 0x00, 0xfd, 0x75,
        0x0b, 0x06, 0x00, 0x20, 0x00, 0xfd, 0x7a, 0x0b, 0x07, 0x00, 0x20, 0x00,
        0xfd, 0x94, 0x01, 0x0b};
    std::vector<RunMode> Modes{RunMode::Interpreter};
    // LLVM cannot select the SIMD rounding of 32-bit ARM.
#if defined(WASMEDGE_USE_LLVM) && !defined(__arm__)
    Modes.push_back(RunMode::JIT);
#endif
    for (const auto Mode : Modes) {
      const std::string_view ModeName =
          Mode == RunMode::JIT ? "JIT"sv : "interpreter"sv;
      Configure Conf;
      Conf.getRuntimeConfigure().setRunMode(Mode);
      VM::VM VM(Conf);
      ASSERT_TRUE(VM.loadWasm(Wasm));
      ASSERT_TRUE(VM.validate());
      ASSERT_TRUE(VM.instantiate());

      // The scalar exports take and return the bit pattern of their float. The
      // spec tests cover them in the interpreter.
      if (Mode == RunMode::JIT) {
        for (const auto Name :
             {"f32.ceil", "f32.floor", "f32.trunc", "f32.nearest"}) {
          for (const uint32_t In :
               {UINT32_C(0x7FA00000), UINT32_C(0xFFA00001)}) {
            auto Result =
                VM.execute(Name, {ValVariant(In)}, {ValType(TypeCode::I32)});
            ASSERT_TRUE(Result) << ModeName << ' ' << Name;
            const auto Got = (*Result)[0].first.get<uint32_t>();
            EXPECT_TRUE(std::isnan(cxx20::bit_cast<float>(Got)) &&
                        (Got & QuietBit<float>) != 0)
                << ModeName << ' ' << Name << " bits " << std::hex << Got;
          }
        }
        for (const auto Name :
             {"f64.ceil", "f64.floor", "f64.trunc", "f64.nearest"}) {
          for (const uint64_t In :
               {UINT64_C(0x7FF4000000000000), UINT64_C(0xFFF0000000000001)}) {
            auto Result =
                VM.execute(Name, {ValVariant(In)}, {ValType(TypeCode::I64)});
            ASSERT_TRUE(Result) << ModeName << ' ' << Name;
            const auto Got = (*Result)[0].first.get<uint64_t>();
            EXPECT_TRUE(std::isnan(cxx20::bit_cast<double>(Got)) &&
                        (Got & QuietBit<double>) != 0)
                << ModeName << ' ' << Name << " bits " << std::hex << Got;
          }
        }
      }

      const auto Run = [&](std::string_view Name,
                           std::vector<ValVariant> Args) -> uint128_t {
        const std::vector<ValType> Types(Args.size(), ValType(TypeCode::V128));
        auto Result = VM.execute(Name, Args, Types);
        EXPECT_TRUE(Result) << ModeName << ' ' << Name;
        return Result ? (*Result)[0].first.get<uint128_t>() : uint128_t(0U);
      };

      constexpr uint32_t NaN32 = UINT32_C(0x7FC00000);
      // Lanes: +sNaN, -1.5, -sNaN, 2.5 and 1.0, +sNaN, -sNaN, 3.0.
      const auto A32 =
          v128Of<float>({UINT32_C(0x7FA00000), UINT32_C(0xBFC00000),
                         UINT32_C(0xFFA00001), UINT32_C(0x40200000)});
      const auto B32 =
          v128Of<float>({UINT32_C(0x3F800000), UINT32_C(0x7F800001),
                         UINT32_C(0xFF800002), UINT32_C(0x40400000)});
      for (const auto &[L, R] : {std::pair{A32, B32}, std::pair{B32, A32}}) {
        expectLanes<float>(ModeName, "f32x4.min", Run("f32x4.min", {L, R}),
                           {NaN32, NaN32, NaN32, UINT32_C(0x40200000)});
        expectLanes<float>(ModeName, "f32x4.max", Run("f32x4.max", {L, R}),
                           {NaN32, NaN32, NaN32, UINT32_C(0x40400000)});
      }
      expectLanes<float>(
          ModeName, "f32x4.ceil", Run("f32x4.ceil", {A32}),
          {NaN32, UINT32_C(0xBF800000), NaN32, UINT32_C(0x40400000)});
      expectLanes<float>(
          ModeName, "f32x4.floor", Run("f32x4.floor", {A32}),
          {NaN32, UINT32_C(0xC0000000), NaN32, UINT32_C(0x40000000)});
      expectLanes<float>(
          ModeName, "f32x4.trunc", Run("f32x4.trunc", {A32}),
          {NaN32, UINT32_C(0xBF800000), NaN32, UINT32_C(0x40000000)});
      expectLanes<float>(
          ModeName, "f32x4.nearest", Run("f32x4.nearest", {A32}),
          {NaN32, UINT32_C(0xC0000000), NaN32, UINT32_C(0x40000000)});

      constexpr uint64_t NaN64 = UINT64_C(0x7FF8000000000000);
      // Lanes: +sNaN, -1.5 and 1.0, -sNaN.
      const auto A64 = v128Of<double>(
          {UINT64_C(0x7FF4000000000000), UINT64_C(0xBFF8000000000000)});
      const auto B64 = v128Of<double>(
          {UINT64_C(0x3FF0000000000000), UINT64_C(0xFFF0000000000001)});
      for (const auto &[L, R] : {std::pair{A64, B64}, std::pair{B64, A64}}) {
        expectLanes<double>(ModeName, "f64x2.min", Run("f64x2.min", {L, R}),
                            {NaN64, NaN64});
        expectLanes<double>(ModeName, "f64x2.max", Run("f64x2.max", {L, R}),
                            {NaN64, NaN64});
      }
      expectLanes<double>(ModeName, "f64x2.ceil", Run("f64x2.ceil", {A64}),
                          {NaN64, UINT64_C(0xBFF0000000000000)});
      expectLanes<double>(ModeName, "f64x2.floor", Run("f64x2.floor", {B64}),
                          {UINT64_C(0x3FF0000000000000), NaN64});
      expectLanes<double>(ModeName, "f64x2.trunc", Run("f64x2.trunc", {A64}),
                          {NaN64, UINT64_C(0xBFF0000000000000)});
      expectLanes<double>(ModeName, "f64x2.nearest",
                          Run("f64x2.nearest", {A64}),
                          {NaN64, UINT64_C(0xC000000000000000)});
    }
  }

  // The relaxed truncations must round the lanes in range toward zero. The
  // spec suite only loads these instructions.
  {
    // (module
    //   (func (export "i32x4.relaxed_trunc_f32x4_s")
    //     (param v128) (result v128)
    //     (i32x4.relaxed_trunc_f32x4_s (local.get 0)))
    //   (func (export "i32x4.relaxed_trunc_f32x4_u")
    //     (param v128) (result v128)
    //     (i32x4.relaxed_trunc_f32x4_u (local.get 0)))
    //   (func (export "i32x4.relaxed_trunc_f64x2_s_zero")
    //     (param v128) (result v128)
    //     (i32x4.relaxed_trunc_f64x2_s_zero (local.get 0)))
    //   (func (export "i32x4.relaxed_trunc_f64x2_u_zero")
    //     (param v128) (result v128)
    //     (i32x4.relaxed_trunc_f64x2_u_zero (local.get 0))))
    std::array<WasmEdge::Byte, 192> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06, 0x01, 0x60,
        0x01, 0x7b, 0x01, 0x7b, 0x03, 0x05, 0x04, 0x00, 0x00, 0x00, 0x00, 0x07,
        0x83, 0x01, 0x04, 0x1b, 0x69, 0x33, 0x32, 0x78, 0x34, 0x2e, 0x72, 0x65,
        0x6c, 0x61, 0x78, 0x65, 0x64, 0x5f, 0x74, 0x72, 0x75, 0x6e, 0x63, 0x5f,
        0x66, 0x33, 0x32, 0x78, 0x34, 0x5f, 0x73, 0x00, 0x00, 0x1b, 0x69, 0x33,
        0x32, 0x78, 0x34, 0x2e, 0x72, 0x65, 0x6c, 0x61, 0x78, 0x65, 0x64, 0x5f,
        0x74, 0x72, 0x75, 0x6e, 0x63, 0x5f, 0x66, 0x33, 0x32, 0x78, 0x34, 0x5f,
        0x75, 0x00, 0x01, 0x20, 0x69, 0x33, 0x32, 0x78, 0x34, 0x2e, 0x72, 0x65,
        0x6c, 0x61, 0x78, 0x65, 0x64, 0x5f, 0x74, 0x72, 0x75, 0x6e, 0x63, 0x5f,
        0x66, 0x36, 0x34, 0x78, 0x32, 0x5f, 0x73, 0x5f, 0x7a, 0x65, 0x72, 0x6f,
        0x00, 0x02, 0x20, 0x69, 0x33, 0x32, 0x78, 0x34, 0x2e, 0x72, 0x65, 0x6c,
        0x61, 0x78, 0x65, 0x64, 0x5f, 0x74, 0x72, 0x75, 0x6e, 0x63, 0x5f, 0x66,
        0x36, 0x34, 0x78, 0x32, 0x5f, 0x75, 0x5f, 0x7a, 0x65, 0x72, 0x6f, 0x00,
        0x03, 0x0a, 0x21, 0x04, 0x07, 0x00, 0x20, 0x00, 0xfd, 0x81, 0x02, 0x0b,
        0x07, 0x00, 0x20, 0x00, 0xfd, 0x82, 0x02, 0x0b, 0x07, 0x00, 0x20, 0x00,
        0xfd, 0x83, 0x02, 0x0b, 0x07, 0x00, 0x20, 0x00, 0xfd, 0x84, 0x02, 0x0b};
    std::vector<RunMode> Modes{RunMode::Interpreter};
#ifdef WASMEDGE_USE_LLVM
    Modes.push_back(RunMode::JIT);
#endif
    for (const auto Mode : Modes) {
      const std::string_view ModeName =
          Mode == RunMode::JIT ? "JIT"sv : "interpreter"sv;
      Configure Conf;
      Conf.getRuntimeConfigure().setRunMode(Mode);
      VM::VM VM(Conf);
      ASSERT_TRUE(VM.loadWasm(Wasm));
      ASSERT_TRUE(VM.validate());
      ASSERT_TRUE(VM.instantiate());

      // Checks the low and the high half of the i32x4 result.
      const auto Check = [&](std::string_view Name, uint128_t In, uint64_t Low,
                             uint64_t High) {
        auto Result =
            VM.execute(Name, {ValVariant(In)}, {ValType(TypeCode::V128)});
        ASSERT_TRUE(Result) << ModeName << ' ' << Name;
        const auto Got = (*Result)[0].first.get<uint128_t>();
        EXPECT_EQ(static_cast<uint64_t>(Got), Low) << ModeName << ' ' << Name;
        EXPECT_EQ(static_cast<uint64_t>(Got >> 64), High)
            << ModeName << ' ' << Name;
      };

      // Lanes 1.5, -1.5, 100.75, -0.5 give 1, -1, 100, 0.
      Check("i32x4.relaxed_trunc_f32x4_s",
            v128Of<float>({UINT32_C(0x3FC00000), UINT32_C(0xBFC00000),
                           UINT32_C(0x42C98000), UINT32_C(0xBF000000)}),
            UINT64_C(0xFFFFFFFF00000001), UINT64_C(0x0000000000000064));
      // Lanes 1.5, 3000000000, 0.75, 65535.5 give 1, 3000000000, 0, 65535.
      Check("i32x4.relaxed_trunc_f32x4_u",
            v128Of<float>({UINT32_C(0x3FC00000), UINT32_C(0x4F32D05E),
                           UINT32_C(0x3F400000), UINT32_C(0x477FFF80)}),
            UINT64_C(0xB2D05E0000000001), UINT64_C(0x0000FFFF00000000));
      // Lanes 1.5, -2.5 give 1, -2, and two zero lanes.
      Check("i32x4.relaxed_trunc_f64x2_s_zero",
            v128Of<double>(
                {UINT64_C(0x3FF8000000000000), UINT64_C(0xC004000000000000)}),
            UINT64_C(0xFFFFFFFE00000001), UINT64_C(0));
      // Lanes 1.5, 4000000000.5 give 1, 4000000000, and two zero lanes.
      Check("i32x4.relaxed_trunc_f64x2_u_zero",
            v128Of<double>(
                {UINT64_C(0x3FF8000000000000), UINT64_C(0x41EDCD6500100000)}),
            UINT64_C(0xEE6B280000000001), UINT64_C(0));
    }
  }
}

// An atomic access must trap when it ends outside the memory.
TEST(ExecutorRegressionTest, AtomicInstruction) {
  // (module
  //   (memory 1 1 shared)
  //   (func (export "i32.atomic.load") (param i32)
  //     (drop (i32.atomic.load (local.get 0))))
  //   (func (export "i32.atomic.store") (param i32)
  //     (i32.atomic.store (local.get 0) (i32.const 0)))
  //   (func (export "i32.atomic.rmw.add") (param i32)
  //     (drop (i32.atomic.rmw.add (local.get 0) (i32.const 0))))
  //   (func (export "i32.atomic.rmw.sub") (param i32)
  //     (drop (i32.atomic.rmw.sub (local.get 0) (i32.const 0))))
  //   (func (export "i32.atomic.rmw.and") (param i32)
  //     (drop (i32.atomic.rmw.and (local.get 0) (i32.const 0))))
  //   (func (export "i32.atomic.rmw.or") (param i32)
  //     (drop (i32.atomic.rmw.or (local.get 0) (i32.const 0))))
  //   (func (export "i32.atomic.rmw.xor") (param i32)
  //     (drop (i32.atomic.rmw.xor (local.get 0) (i32.const 0))))
  //   (func (export "i32.atomic.rmw.xchg") (param i32)
  //     (drop (i32.atomic.rmw.xchg (local.get 0) (i32.const 0))))
  //   (func (export "i32.atomic.rmw.cmpxchg") (param i32)
  //     (drop
  //       (i32.atomic.rmw.cmpxchg (local.get 0) (i32.const 0) (i32.const 0)))))
  std::array<WasmEdge::Byte, 335> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60,
      0x01, 0x7f, 0x00, 0x03, 0x0a, 0x09, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x05, 0x04, 0x01, 0x03, 0x01, 0x01, 0x07, 0xbd, 0x01,
      0x09, 0x0f, 0x69, 0x33, 0x32, 0x2e, 0x61, 0x74, 0x6f, 0x6d, 0x69, 0x63,
      0x2e, 0x6c, 0x6f, 0x61, 0x64, 0x00, 0x00, 0x10, 0x69, 0x33, 0x32, 0x2e,
      0x61, 0x74, 0x6f, 0x6d, 0x69, 0x63, 0x2e, 0x73, 0x74, 0x6f, 0x72, 0x65,
      0x00, 0x01, 0x12, 0x69, 0x33, 0x32, 0x2e, 0x61, 0x74, 0x6f, 0x6d, 0x69,
      0x63, 0x2e, 0x72, 0x6d, 0x77, 0x2e, 0x61, 0x64, 0x64, 0x00, 0x02, 0x12,
      0x69, 0x33, 0x32, 0x2e, 0x61, 0x74, 0x6f, 0x6d, 0x69, 0x63, 0x2e, 0x72,
      0x6d, 0x77, 0x2e, 0x73, 0x75, 0x62, 0x00, 0x03, 0x12, 0x69, 0x33, 0x32,
      0x2e, 0x61, 0x74, 0x6f, 0x6d, 0x69, 0x63, 0x2e, 0x72, 0x6d, 0x77, 0x2e,
      0x61, 0x6e, 0x64, 0x00, 0x04, 0x11, 0x69, 0x33, 0x32, 0x2e, 0x61, 0x74,
      0x6f, 0x6d, 0x69, 0x63, 0x2e, 0x72, 0x6d, 0x77, 0x2e, 0x6f, 0x72, 0x00,
      0x05, 0x12, 0x69, 0x33, 0x32, 0x2e, 0x61, 0x74, 0x6f, 0x6d, 0x69, 0x63,
      0x2e, 0x72, 0x6d, 0x77, 0x2e, 0x78, 0x6f, 0x72, 0x00, 0x06, 0x13, 0x69,
      0x33, 0x32, 0x2e, 0x61, 0x74, 0x6f, 0x6d, 0x69, 0x63, 0x2e, 0x72, 0x6d,
      0x77, 0x2e, 0x78, 0x63, 0x68, 0x67, 0x00, 0x07, 0x16, 0x69, 0x33, 0x32,
      0x2e, 0x61, 0x74, 0x6f, 0x6d, 0x69, 0x63, 0x2e, 0x72, 0x6d, 0x77, 0x2e,
      0x63, 0x6d, 0x70, 0x78, 0x63, 0x68, 0x67, 0x00, 0x08, 0x0a, 0x6c, 0x09,
      0x09, 0x00, 0x20, 0x00, 0xfe, 0x10, 0x02, 0x00, 0x1a, 0x0b, 0x0a, 0x00,
      0x20, 0x00, 0x41, 0x00, 0xfe, 0x17, 0x02, 0x00, 0x0b, 0x0b, 0x00, 0x20,
      0x00, 0x41, 0x00, 0xfe, 0x1e, 0x02, 0x00, 0x1a, 0x0b, 0x0b, 0x00, 0x20,
      0x00, 0x41, 0x00, 0xfe, 0x25, 0x02, 0x00, 0x1a, 0x0b, 0x0b, 0x00, 0x20,
      0x00, 0x41, 0x00, 0xfe, 0x2c, 0x02, 0x00, 0x1a, 0x0b, 0x0b, 0x00, 0x20,
      0x00, 0x41, 0x00, 0xfe, 0x33, 0x02, 0x00, 0x1a, 0x0b, 0x0b, 0x00, 0x20,
      0x00, 0x41, 0x00, 0xfe, 0x3a, 0x02, 0x00, 0x1a, 0x0b, 0x0b, 0x00, 0x20,
      0x00, 0x41, 0x00, 0xfe, 0x41, 0x02, 0x00, 0x1a, 0x0b, 0x0d, 0x00, 0x20,
      0x00, 0x41, 0x00, 0x41, 0x00, 0xfe, 0x48, 0x02, 0x00, 0x1a, 0x0b};
  Configure Conf;
  Conf.addProposal(Proposal::Threads);
  VM::VM VM(Conf);
  ASSERT_TRUE(VM.loadWasm(Wasm));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());
  for (const auto Name :
       {"i32.atomic.load"sv, "i32.atomic.store"sv, "i32.atomic.rmw.add"sv,
        "i32.atomic.rmw.sub"sv, "i32.atomic.rmw.and"sv, "i32.atomic.rmw.or"sv,
        "i32.atomic.rmw.xor"sv, "i32.atomic.rmw.xchg"sv,
        "i32.atomic.rmw.cmpxchg"sv}) {
    // The last 4 bytes of the only page are in bounds, the next 4 are not.
    EXPECT_TRUE(VM.execute(Name, {ValVariant(UINT32_C(65532))},
                           {ValType(TypeCode::I32)}))
        << Name;
    auto Res = VM.execute(Name, {ValVariant(UINT32_C(65536))},
                          {ValType(TypeCode::I32)});
    ASSERT_FALSE(Res) << Name;
    EXPECT_EQ(Res.error(), ErrCode::Value::MemoryOutOfBounds) << Name;
  }
}

// Each instruction must pop its operands in order and leave the deeper slots as
// they are.
TEST(ExecutorRegressionTest, StackOperandOrder) {
  // Test the operand order of the instructions on the value stack.
  //
  //   1.  A call succeeds after array.set trapped in an earlier call.
  //   2.  A v128 operand keeps all 16 bytes under a scalar result.
  //   3.  table.fill, table.copy, and table.init on table64 tables.
  //   4.  memory.atomic.wait32 on a memory64 memory.
  //   5.  array.copy with different source and destination indices.

  // A call succeeds after array.set trapped on a null array.
  {
    // (module
    //   (type $a (array (mut i32)))
    //   (func (export "bad")
    //     (array.set $a (ref.null $a) (i32.const 0) (i32.const 7)))
    //   (func (export "good") (result i32) (i32.const 42)))
    std::array<WasmEdge::Byte, 62> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0b, 0x03,
        0x5e, 0x7f, 0x01, 0x60, 0x00, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x03,
        0x03, 0x02, 0x01, 0x02, 0x07, 0x0e, 0x02, 0x03, 0x62, 0x61, 0x64,
        0x00, 0x00, 0x04, 0x67, 0x6f, 0x6f, 0x64, 0x00, 0x01, 0x0a, 0x12,
        0x02, 0x0b, 0x00, 0xd0, 0x00, 0x41, 0x00, 0x41, 0x07, 0xfb, 0x0e,
        0x00, 0x0b, 0x04, 0x00, 0x41, 0x2a, 0x0b};
    Configure Conf;
    VM::VM VM(Conf);
    ASSERT_TRUE(VM.loadWasm(Wasm));
    ASSERT_TRUE(VM.validate());
    ASSERT_TRUE(VM.instantiate());

    auto BadRes = VM.execute("bad");
    ASSERT_FALSE(BadRes);
    EXPECT_EQ(BadRes.error(), ErrCode::Value::AccessNullArray);

    auto GoodRes = VM.execute("good");
    ASSERT_TRUE(GoodRes);
    ASSERT_EQ(GoodRes->size(), 1U);
    EXPECT_EQ((*GoodRes)[0].first.get<uint32_t>(), 42U);
  }

  // The high lane of a v128 stays intact under a scalar result.
  {
    // (module
    //   (func (export "lane") (result i64)
    //     (v128.const i64x2 1 2)
    //     (drop (i32.add (i32.const 5) (i32.const 6)))
    //     (i64x2.extract_lane 1)))
    std::array<WasmEdge::Byte, 62> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01,
        0x60, 0x00, 0x01, 0x7e, 0x03, 0x02, 0x01, 0x00, 0x07, 0x08, 0x01,
        0x04, 0x6c, 0x61, 0x6e, 0x65, 0x00, 0x00, 0x0a, 0x1f, 0x01, 0x1d,
        0x00, 0xfd, 0x0c, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x41, 0x05, 0x41,
        0x06, 0x6a, 0x1a, 0xfd, 0x1d, 0x01, 0x0b};
    Configure Conf;
    VM::VM VM(Conf);
    ASSERT_TRUE(VM.loadWasm(Wasm));
    ASSERT_TRUE(VM.validate());
    ASSERT_TRUE(VM.instantiate());

    auto Res = VM.execute("lane");
    ASSERT_TRUE(Res);
    ASSERT_EQ(Res->size(), 1U);
    EXPECT_EQ((*Res)[0].first.get<uint64_t>(), 2U);
  }

  // Only the entries in the written ranges of the table64 tables are not null.
  {
    // (module
    //   (table $t i64 4 funcref)
    //   (table $u i64 4 funcref)
    //   (elem $e funcref (ref.null func) (ref.null func) (ref.func $f))
    //   (func $f)
    //   (func (export "run")
    //     (table.fill $t (i64.const 1) (ref.func $f) (i64.const 2))
    //     (table.copy $t $t (i64.const 2) (i64.const 1) (i64.const 2))
    //     (table.init $u $e (i64.const 1) (i32.const 2) (i32.const 1)))
    //   (func (export "t_null") (param i64) (result i32)
    //     (ref.is_null (table.get $t (local.get 0))))
    //   (func (export "u_null") (param i64) (result i32)
    //     (ref.is_null (table.get $u (local.get 0)))))
    std::array<WasmEdge::Byte, 131> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x09, 0x02, 0x60,
        0x00, 0x00, 0x60, 0x01, 0x7e, 0x01, 0x7f, 0x03, 0x05, 0x04, 0x00, 0x00,
        0x01, 0x01, 0x04, 0x07, 0x02, 0x70, 0x04, 0x04, 0x70, 0x04, 0x04, 0x07,
        0x19, 0x03, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x01, 0x06, 0x74, 0x5f, 0x6e,
        0x75, 0x6c, 0x6c, 0x00, 0x02, 0x06, 0x75, 0x5f, 0x6e, 0x75, 0x6c, 0x6c,
        0x00, 0x03, 0x09, 0x0d, 0x01, 0x05, 0x70, 0x03, 0xd0, 0x70, 0x0b, 0xd0,
        0x70, 0x0b, 0xd2, 0x00, 0x0b, 0x0a, 0x34, 0x04, 0x02, 0x00, 0x0b, 0x1f,
        0x00, 0x42, 0x01, 0xd2, 0x00, 0x42, 0x02, 0xfc, 0x11, 0x00, 0x42, 0x02,
        0x42, 0x01, 0x42, 0x02, 0xfc, 0x0e, 0x00, 0x00, 0x42, 0x01, 0x41, 0x02,
        0x41, 0x01, 0xfc, 0x0c, 0x00, 0x01, 0x0b, 0x07, 0x00, 0x20, 0x00, 0x25,
        0x00, 0xd1, 0x0b, 0x07, 0x00, 0x20, 0x00, 0x25, 0x01, 0xd1, 0x0b};
    Configure Conf;
    VM::VM VM(Conf);
    ASSERT_TRUE(VM.loadWasm(Wasm));
    ASSERT_TRUE(VM.validate());
    ASSERT_TRUE(VM.instantiate());

    ASSERT_TRUE(VM.execute("run"));
    auto ExpectNulls = [&VM](std::string_view Name,
                             const std::array<uint32_t, 4> &Want) {
      for (uint64_t I = 0; I < Want.size(); ++I) {
        auto Res = VM.execute(Name, {ValVariant(I)}, {ValType(TypeCode::I64)});
        ASSERT_TRUE(Res) << Name << ' ' << I;
        ASSERT_EQ(Res->size(), 1U);
        EXPECT_EQ((*Res)[0].first.get<uint32_t>(), Want[I]) << Name << ' ' << I;
      }
    };
    ExpectNulls("t_null", {1U, 0U, 0U, 0U});
    ExpectNulls("u_null", {1U, 0U, 1U, 1U});
  }

  // A wait returns 1 when the values differ and 2 when it times out, and traps
  // on an address that is in bounds only in its low 32 bits.
  {
    // (module
    //   (memory i64 1 1 shared)
    //   (data (i64.const 8) "\01\00\00\00")
    //   (func (export "wait") (param i64 i32) (result i32)
    //     (memory.atomic.wait32 (local.get 0) (local.get 1) (i64.const 0))))
    std::array<WasmEdge::Byte, 65> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x07, 0x01,
        0x60, 0x02, 0x7e, 0x7f, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x05,
        0x04, 0x01, 0x07, 0x01, 0x01, 0x07, 0x08, 0x01, 0x04, 0x77, 0x61,
        0x69, 0x74, 0x00, 0x00, 0x0a, 0x0e, 0x01, 0x0c, 0x00, 0x20, 0x00,
        0x20, 0x01, 0x42, 0x00, 0xfe, 0x01, 0x02, 0x00, 0x0b, 0x0b, 0x0a,
        0x01, 0x00, 0x42, 0x08, 0x0b, 0x04, 0x01, 0x00, 0x00, 0x00};
    Configure Conf;
    Conf.addProposal(Proposal::Threads);
    VM::VM VM(Conf);
    ASSERT_TRUE(VM.loadWasm(Wasm));
    ASSERT_TRUE(VM.validate());
    ASSERT_TRUE(VM.instantiate());

    auto Wait = [&VM](uint64_t Address, uint32_t Expected) {
      return VM.execute("wait", {ValVariant(Address), ValVariant(Expected)},
                        {ValType(TypeCode::I64), ValType(TypeCode::I32)});
    };
    auto NotEqualRes = Wait(8U, 0U);
    ASSERT_TRUE(NotEqualRes);
    ASSERT_EQ(NotEqualRes->size(), 1U);
    EXPECT_EQ((*NotEqualRes)[0].first.get<uint32_t>(), 1U);

    auto TimedOutRes = Wait(8U, 1U);
    ASSERT_TRUE(TimedOutRes);
    ASSERT_EQ(TimedOutRes->size(), 1U);
    EXPECT_EQ((*TimedOutRes)[0].first.get<uint32_t>(), 2U);

    auto OutOfBoundsRes = Wait(UINT64_C(0x100000008), 0U);
    ASSERT_FALSE(OutOfBoundsRes);
    EXPECT_EQ(OutOfBoundsRes.error(), ErrCode::Value::MemoryOutOfBounds);
  }

  // The destination holds 0 3 4 0 after the copy.
  {
    // (module
    //   (type $a (array (mut i8)))
    //   (func (export "copy") (param i32) (result i32)
    //     (local $d (ref null $a))
    //     (local.set $d (array.new_default $a (i32.const 4)))
    //     (array.copy $a $a
    //       (local.get $d) (i32.const 1)
    //       (array.new_fixed $a 4
    //         (i32.const 1) (i32.const 2) (i32.const 3) (i32.const 4))
    //       (i32.const 2) (i32.const 2))
    //     (array.get_u $a (local.get $d) (local.get 0))))
    std::array<WasmEdge::Byte, 80> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x09, 0x02, 0x5e,
        0x78, 0x01, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x01, 0x07,
        0x08, 0x01, 0x04, 0x63, 0x6f, 0x70, 0x79, 0x00, 0x00, 0x0a, 0x2d, 0x01,
        0x2b, 0x01, 0x01, 0x63, 0x00, 0x41, 0x04, 0xfb, 0x07, 0x00, 0x21, 0x01,
        0x20, 0x01, 0x41, 0x01, 0x41, 0x01, 0x41, 0x02, 0x41, 0x03, 0x41, 0x04,
        0xfb, 0x08, 0x00, 0x04, 0x41, 0x02, 0x41, 0x02, 0xfb, 0x11, 0x00, 0x00,
        0x20, 0x01, 0x20, 0x00, 0xfb, 0x0d, 0x00, 0x0b};
    Configure Conf;
    VM::VM VM(Conf);
    ASSERT_TRUE(VM.loadWasm(Wasm));
    ASSERT_TRUE(VM.validate());
    ASSERT_TRUE(VM.instantiate());

    const std::array<uint32_t, 4> Want = {0U, 3U, 4U, 0U};
    for (uint32_t I = 0; I < Want.size(); ++I) {
      auto Res = VM.execute("copy", {ValVariant(I)}, {ValType(TypeCode::I32)});
      ASSERT_TRUE(Res) << I;
      ASSERT_EQ(Res->size(), 1U);
      EXPECT_EQ((*Res)[0].first.get<uint32_t>(), Want[I]) << I;
    }
  }
}

// A value stack slot with a reference has zero in the other 12 bytes, so the
// collector can tell it from a part of a v128.
TEST(ExecutorRegressionTest, InPlaceReferenceWriteClearsSlot) {
  // Test references that overwrite a wider value, in the interpreter and in
  // compiled code.
  //
  //   1.  The result of struct.get.
  //   2.  The argument of a host function, and its result, which comes from a
  //       buffer with dirty bytes after the reference.
  //   3.  The same result, if the host function is the entry.

  // (module
  //   (type $box (struct (field anyref)))
  //   (import "host" "wide" (func $wide (param v128)))
  //   (import "host" "echo" (func $echo (param anyref) (result anyref)))
  //   (func (export "get") (result anyref)
  //     (drop (v128.const i64x2 -1 -1))
  //     (struct.get $box 0 (struct.new $box (ref.i31 (i32.const 1)))))
  //   (func (export "call") (result anyref)
  //     (call $wide (v128.const i64x2 -1 -1))
  //     (call $echo (ref.i31 (i32.const 1)))))
  std::array<WasmEdge::Byte, 141> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x12, 0x04, 0x5f,
      0x01, 0x6e, 0x00, 0x60, 0x01, 0x7b, 0x00, 0x60, 0x01, 0x6e, 0x01, 0x6e,
      0x60, 0x00, 0x01, 0x6e, 0x02, 0x19, 0x02, 0x04, 0x68, 0x6f, 0x73, 0x74,
      0x04, 0x77, 0x69, 0x64, 0x65, 0x00, 0x01, 0x04, 0x68, 0x6f, 0x73, 0x74,
      0x04, 0x65, 0x63, 0x68, 0x6f, 0x00, 0x02, 0x03, 0x03, 0x02, 0x03, 0x03,
      0x07, 0x0e, 0x02, 0x03, 0x67, 0x65, 0x74, 0x00, 0x02, 0x04, 0x63, 0x61,
      0x6c, 0x6c, 0x00, 0x03, 0x0a, 0x3f, 0x02, 0x20, 0x00, 0xfd, 0x0c, 0xff,
      0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
      0xff, 0xff, 0xff, 0x1a, 0x41, 0x01, 0xfb, 0x1c, 0xfb, 0x00, 0x00, 0xfb,
      0x02, 0x00, 0x00, 0x0b, 0x1c, 0x00, 0xfd, 0x0c, 0xff, 0xff, 0xff, 0xff,
      0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
      0x10, 0x00, 0x41, 0x01, 0xfb, 0x1c, 0x10, 0x01, 0x0b};
  Configure Conf;
  std::vector<RunMode> Modes{RunMode::Interpreter};
#ifdef WASMEDGE_USE_LLVM
  Modes.push_back(RunMode::JIT);
#endif
  for (const auto Mode : Modes) {
    SCOPED_TRACE(Mode == RunMode::JIT ? "jit" : "interpreter");
    Conf.getRuntimeConfigure().setRunMode(Mode);
    CleanHostModule Host;
    VM::VM VM(Conf);
    ASSERT_TRUE(VM.registerModule(Host));
    ASSERT_TRUE(VM.loadWasm(Wasm));
    ASSERT_TRUE(VM.validate());
    ASSERT_TRUE(VM.instantiate());
    const auto Check = [](std::string_view Name, const auto &Res) {
      SCOPED_TRACE(Name);
      ASSERT_TRUE(Res);
      ASSERT_EQ(Res->size(), 1U);
      EXPECT_EQ((*Res)[0].first.template get<RefVariant>().getOffset(), 3U);
      EXPECT_TRUE(isZeroAbove((*Res)[0].first, sizeof(RefVariant)));
    };
    const ValVariant Arg = RefVariant::makeI31(1);
    const ValType Type(TypeCode::RefNull, TypeCode::AnyRef);
    Check("echo", VM.execute("host", "echo", {Arg}, {Type}));
    Check("get", VM.execute("get"));
    Check("call", VM.execute("call"));
    EXPECT_TRUE(Host.Echo->IsClean);
  }
}

TEST(ExecutorRegressionTest, StackRewritesKeepReferencesClean) {
  // Test references that move down over old v128 slots: select, br_table, and a
  // return of two values.

  // (module
  //   (func (export "select") (param i32) (result anyref)
  //     (drop (v128.const i64x2 -1 -1))
  //     (select (result anyref)
  //       (ref.i31 (i32.const 1)) (ref.i31 (i32.const 2)) (local.get 0)))
  //   (func (export "br_table") (param i32) (result anyref)
  //     (block (result anyref)
  //       (block (result anyref)
  //         (v128.const i64x2 -1 -1)
  //         (ref.i31 (i32.const 1))
  //         (br_table 0 1 (local.get 0)))))
  //   (func (export "return") (result anyref anyref)
  //     (local v128 v128)
  //     (local.set 0 (v128.const i64x2 -1 -1))
  //     (local.set 1 (v128.const i64x2 -1 -1))
  //     (return (ref.i31 (i32.const 1)) (ref.i31 (i32.const 2)))))
  std::array<WasmEdge::Byte, 188> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0b, 0x02, 0x60,
      0x01, 0x7f, 0x01, 0x6e, 0x60, 0x00, 0x02, 0x6e, 0x6e, 0x03, 0x04, 0x03,
      0x00, 0x00, 0x01, 0x07, 0x1e, 0x03, 0x06, 0x73, 0x65, 0x6c, 0x65, 0x63,
      0x74, 0x00, 0x00, 0x08, 0x62, 0x72, 0x5f, 0x74, 0x61, 0x62, 0x6c, 0x65,
      0x00, 0x01, 0x06, 0x72, 0x65, 0x74, 0x75, 0x72, 0x6e, 0x00, 0x02, 0x0a,
      0x7f, 0x03, 0x22, 0x00, 0xfd, 0x0c, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
      0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x1a, 0x41,
      0x01, 0xfb, 0x1c, 0x41, 0x02, 0xfb, 0x1c, 0x20, 0x00, 0x1c, 0x01, 0x6e,
      0x0b, 0x24, 0x00, 0x02, 0x6e, 0x02, 0x6e, 0xfd, 0x0c, 0xff, 0xff, 0xff,
      0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
      0xff, 0x41, 0x01, 0xfb, 0x1c, 0x20, 0x00, 0x0e, 0x01, 0x00, 0x01, 0x0b,
      0x0b, 0x0b, 0x35, 0x01, 0x02, 0x7b, 0xfd, 0x0c, 0xff, 0xff, 0xff, 0xff,
      0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
      0x21, 0x00, 0xfd, 0x0c, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
      0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x21, 0x01, 0x41, 0x01,
      0xfb, 0x1c, 0x41, 0x02, 0xfb, 0x1c, 0x0f, 0x0b};
  Configure Conf;
  VM::VM VM(Conf);
  ASSERT_TRUE(VM.loadWasm(Wasm));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());
  const auto Expect = [&](std::string_view Name, Span<const ValVariant> Args,
                          std::initializer_list<uint32_t> Want) {
    SCOPED_TRACE(Name);
    const std::vector<ValType> Types(Args.size(), ValType(TypeCode::I32));
    auto Res = VM.execute(Name, Args, Types);
    ASSERT_TRUE(Res);
    ASSERT_EQ(Res->size(), Want.size());
    for (size_t I = 0; I < Want.size(); ++I) {
      EXPECT_EQ((*Res)[I].first.get<RefVariant>().getOffset(), Want.begin()[I]);
      EXPECT_TRUE(isZeroAbove((*Res)[I].first, sizeof(RefVariant)));
    }
  };
  for (const uint32_t Arg : {0U, 1U}) {
    const ValVariant Args[] = {Arg};
    Expect("select", Args, {Arg == 0 ? 5U : 3U});
    Expect("br_table", Args, {3U});
  }
  Expect("return", {}, {3U, 5U});
}

std::unique_ptr<AST::Module> loadSegmentModule() {
  const Configure Conf;
  auto Mod = Loader::Loader(Conf).parseModule(SegmentTest::kWasm);
  return Mod && Validator::Validator(Conf).validate(**Mod) ? std::move(*Mod)
                                                           : nullptr;
}

TEST(ExecutorRegressionTest, DroppedSegmentZeroLength) {
  const auto Mod = loadSegmentModule();
  ASSERT_NE(Mod, nullptr);
  SegmentTest::testDroppedSegmentZeroLength(*Mod);
}

TEST(ExecutorRegressionTest, SegmentTrapBeforeAllocation) {
  const auto Mod = loadSegmentModule();
  ASSERT_NE(Mod, nullptr);
  SegmentTest::testSegmentTrapBeforeAllocation(*Mod);
}

TEST(ExecutorRegressionTest, SegmentReadersRaceDrop) {
  const auto Mod = loadSegmentModule();
  ASSERT_NE(Mod, nullptr);
  SegmentTest::testSegmentReadersRaceDrop(*Mod);
}

TEST(ExecutorRegressionTest, SegmentDropDuringAllocation) {
  const auto Mod = loadSegmentModule();
  ASSERT_NE(Mod, nullptr);
  SegmentTest::testSegmentDropDuringAllocation(*Mod);
}

TEST(ExecutorRegressionTest, ContainerStoresEscape) {
  const Configure Conf;
  auto Mod = Loader::Loader(Conf).parseModule(EscapeTest::kWasm);
  ASSERT_TRUE(Mod);
  ASSERT_TRUE(Validator::Validator(Conf).validate(**Mod));
  EscapeTest::testContainerStoresEscape(**Mod, false);
}

TEST(ExecutorRegressionTest, ObjectWritesEscape) {
  const Configure Conf;
  auto Mod = Loader::Loader(Conf).parseModule(EscapeTest::kObjectWasm);
  ASSERT_TRUE(Mod);
  ASSERT_TRUE(Validator::Validator(Conf).validate(**Mod));
  EscapeTest::testObjectWritesEscape(**Mod, false);
}

TEST(ExecutorRegressionTest, HostEntryEscapes) {
  // Test the flag of a module when the host passes a reference of it to a
  // function of another module.
  //
  //   1.  An argument of invoke sets it before the function runs. A refused
  //       argument does not.
  //   2.  An argument of asyncInvoke sets it before the launch returns.
  //   3.  A result by writeResultRoot sets it before the function returns.
  //   4.  A result in the result span sets it before the post-host hook.
  //   5.  An exnref argument sets the flag of the module of its tag.
  using EscapeTest::isEscaped;
  using Runtime::Instance::ModuleInstance;
  const Configure Conf;
  Executor::Executor Exec(Conf);
  const ValType Func(TypeCode::FuncRef);
  const ValType Exn(TypeCode::ExnRef);
  const auto AddFunc = [](ModuleInstance &Mod) {
    EXPECT_TRUE(Mod.addHostFunc("f", std::make_unique<Nop>()));
    return RefVariant::makeFunc(Mod.findFuncExports("f"));
  };

  // 1. An argument of invoke, and a refused argument.
  {
    ModuleInstance A("a");
    ModuleInstance B("b");
    const ValVariant Arg = AddFunc(A);
    bool InBody = false;
    ASSERT_TRUE(B.addHostFunc(
        "take", std::make_unique<RunBody>(
                    std::vector{Func}, std::vector<ValType>{},
                    [&](const auto &, auto, auto) { InBody = isEscaped(A); })));
    ASSERT_TRUE(B.addHostFunc("nop", std::make_unique<Nop>()));
    EXPECT_FALSE(Exec.invoke(B.findFuncExports("nop"), {&Arg, 1}, {&Func, 1}));
    EXPECT_FALSE(isEscaped(A));
    ASSERT_TRUE(Exec.invoke(B.findFuncExports("take"), {&Arg, 1}, {&Func, 1}));
    EXPECT_TRUE(InBody);
    EXPECT_FALSE(isEscaped(B));
  }

  // 2. An argument of asyncInvoke. The worker refuses the call of "nop", so
  // only the launch can set the flag. The end of the executor waits for it.
  {
    ModuleInstance A("a");
    ModuleInstance B("b");
    Executor::Executor Launcher(Conf);
    const ValVariant Arg = AddFunc(A);
    ASSERT_TRUE(B.addHostFunc("nop", std::make_unique<Nop>()));
    const auto Call =
        Launcher.asyncInvoke(B.findFuncExports("nop"), {&Arg, 1}, {&Func, 1});
    EXPECT_TRUE(isEscaped(A));
    EXPECT_FALSE(Call.get());
    EXPECT_FALSE(isEscaped(B));
  }

  // 3. A result by writeResultRoot.
  {
    ModuleInstance A("a");
    ModuleInstance B("b");
    const auto Ref = AddFunc(A);
    bool InBody = false;
    ASSERT_TRUE(B.addHostFunc(
        "give", std::make_unique<RunBody>(
                    std::vector<ValType>{}, std::vector{Func},
                    [&](const Runtime::CallingFrame &Frame, auto, auto) {
                      EXPECT_FALSE(isEscaped(A));
                      EXPECT_TRUE(Frame.writeResultRoot(0, Ref));
                      InBody = isEscaped(A);
                    })));
    ASSERT_TRUE(Exec.invoke(B.findFuncExports("give"), {}, {}));
    EXPECT_TRUE(InBody);
  }

  // 4. A result in the result span.
  {
    ModuleInstance A("a");
    ModuleInstance B("b");
    const auto Ref = AddFunc(A);
    ASSERT_TRUE(B.addHostFunc(
        "give", std::make_unique<RunBody>(
                    std::vector<ValType>{}, std::vector{Func},
                    [&](const auto &, auto, Span<ValVariant> Rets) {
                      Rets[0] = Ref;
                      EXPECT_FALSE(isEscaped(A));
                    })));
    bool InHook = false;
    ASSERT_TRUE(Exec.registerPostHostFunction(
        nullptr, [&](void *) { InHook = isEscaped(A); }));
    ASSERT_TRUE(Exec.invoke(B.findFuncExports("give"), {}, {}));
    ASSERT_TRUE(Exec.registerPostHostFunction(nullptr, nullptr));
    EXPECT_TRUE(InHook);
  }

  // 5. An exnref argument.
  {
    TagModule A;
    TagModule Maker;
    ModuleInstance B("b");
    const auto Made = Maker.newException(A.findTagExports("t"), {});
    ASSERT_TRUE(Made);
    const ValVariant Arg = RefVariant::makeException(*Made);
    bool InBody = false;
    ASSERT_TRUE(B.addHostFunc(
        "take", std::make_unique<RunBody>(
                    std::vector{Exn}, std::vector<ValType>{},
                    [&](const auto &, auto, auto) { InBody = isEscaped(A); })));
    ASSERT_TRUE(Exec.invoke(B.findFuncExports("take"), {&Arg, 1}, {&Exn, 1}));
    EXPECT_TRUE(InBody);
    EXPECT_FALSE(isEscaped(Maker));
  }
}

TEST(ExecutorRegressionTest, HostResultEscapes) {
  // Test the flag of a module when the host gets a reference of its own
  // function. Each case has an instance of its own.
  //
  //   1.  A result of invoke, of a synchronous and an async call, sets it. A
  //       result that MaxResults cuts off does not.
  //   2.  getRefRetained, getValueRetained, and retainRefs set it. The C++
  //       accessors of the containers do not.
  //
  // (module
  //   (table (export "t") 1 funcref)
  //   (global (export "g") funcref (ref.func $f))
  //   (elem (i32.const 0) func $f)
  //   (func $f (export "f") (result i32 funcref)
  //     (i32.const 7) (ref.func $f)))
  const std::array<Byte, 68> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06, 0x01, 0x60,
      0x00, 0x02, 0x7f, 0x70, 0x03, 0x02, 0x01, 0x00, 0x04, 0x04, 0x01, 0x70,
      0x00, 0x01, 0x06, 0x06, 0x01, 0x70, 0x00, 0xd2, 0x00, 0x0b, 0x07, 0x0d,
      0x03, 0x01, 0x74, 0x01, 0x00, 0x01, 0x67, 0x03, 0x00, 0x01, 0x66, 0x00,
      0x00, 0x09, 0x07, 0x01, 0x00, 0x41, 0x00, 0x0b, 0x01, 0x00, 0x0a, 0x08,
      0x01, 0x06, 0x00, 0x41, 0x07, 0xd2, 0x00, 0x0b};
  using Runtime::Instance::ModuleInstance;
  using CallT = std::function<void(Executor::Executor &, ModuleInstance &)>;
  const auto Invoke = [](uint32_t MaxResults) -> CallT {
    return [MaxResults](Executor::Executor &Exec, ModuleInstance &Inst) {
      const auto Res = Exec.invoke(Inst.findFuncExports("f"), {}, {}, nullptr,
                                   nullptr, MaxResults);
      ASSERT_TRUE(Res);
      EXPECT_EQ(Res->size(), MaxResults);
    };
  };
  struct Case {
    const char *Name;
    bool Escaped;
    CallT Call;
  };
  const std::array<Case, 8> Cases{
      {{"invoke", true, Invoke(2)},
       {"invoke with the reference cut off", false, Invoke(1)},
       {"invoke with no result", false, Invoke(0)},
       {"asyncInvoke", true,
        [](Executor::Executor &Exec, ModuleInstance &Inst) {
          EXPECT_TRUE(
              Exec.asyncInvoke(Inst.findFuncExports("f"), {}, {}).get());
        }},
       {"getRefRetained", true,
        [](Executor::Executor &Exec, ModuleInstance &Inst) {
          EXPECT_TRUE(Exec.getRefRetained(*Inst.findTableExports("t"), 0));
        }},
       {"getValueRetained", true,
        [](Executor::Executor &Exec, ModuleInstance &Inst) {
          EXPECT_TRUE(Exec.getValueRetained(*Inst.findGlobalExports("g")));
        }},
       {"retainRefs", true,
        [](Executor::Executor &Exec, ModuleInstance &Inst) {
          const auto Ref = RefVariant::makeFunc(Inst.findFuncExports("f"));
          EXPECT_TRUE(Exec.retainRefs({&Ref, 1}));
        }},
       {"accessors", false, [](Executor::Executor &, ModuleInstance &Inst) {
          EXPECT_TRUE(Inst.findTableExports("t")->loadRef(0));
          EXPECT_FALSE(Inst.findGlobalExports("g")
                           ->getValue()
                           .get<RefVariant>()
                           .isNull());
        }}}};

  const Configure Conf;
  const auto Mod = Loader::Loader(Conf).parseModule(Wasm);
  ASSERT_TRUE(Mod);
  ASSERT_TRUE(Validator::Validator(Conf).validate(**Mod));
  Executor::Executor Exec(Conf);
  for (const auto &C : Cases) {
    SCOPED_TRACE(C.Name);
    Runtime::StoreManager Store;
    const auto Inst = Exec.instantiateModule(Store, **Mod);
    ASSERT_TRUE(Inst);
    ASSERT_FALSE(EscapeTest::isEscaped(**Inst));
    {
      // The end of the executor waits for the worker of an async call.
      Executor::Executor Caller(Conf);
      C.Call(Caller, **Inst);
    }
    EXPECT_EQ(EscapeTest::isEscaped(**Inst), C.Escaped);
  }
}

TEST(ExecutorRegressionTest, ReleasedModuleStaysCallable) {
  // Test a function of module A that module B calls after the release of A. A
  // stays pending. In each case the reference goes to B in another way.
  //
  //   1.  A stores it in a table of B.
  //   2.  A stores it in a struct that B holds.
  //   3.  A stores it in a global of B.
  //   4.  The host passes it as an argument of invoke.
  //   5.  The host passes it as an argument of asyncInvoke.
  //   6.  A host function returns it to B.
  //
  // In cases 4 to 6, the release comes while B runs.
  // (module
  //   (type $f (func (result i32)))
  //   (type $s (struct (field funcref)))
  //   (import "h" "give" (func $give (result funcref)))
  //   (import "h" "release" (func $release))
  //   (table (export "t") 1 funcref)
  //   (global $g (export "g") (mut funcref) (ref.null func))
  //   (global $s (export "s") (mut anyref) (ref.null none))
  //   (func $call (param funcref) (result i32)
  //     (call_ref $f (ref.cast (ref $f) (local.get 0))))
  //   (func (export "table") (result i32)
  //     (call_indirect (type $f) (i32.const 0)))
  //   (func (export "struct") (result i32)
  //     (call $call
  //       (struct.get $s 0 (ref.cast (ref $s) (global.get $s)))))
  //   (func (export "global") (result i32)
  //     (call $call (global.get $g)))
  //   (func (export "argument") (param funcref) (result i32)
  //     (call $release)
  //     (call $call (local.get 0)))
  //   (func (export "result") (result i32) (local funcref)
  //     (local.set 0 (call $give))
  //     (call $release)
  //     (call $call (local.get 0))))
  const std::array<WasmEdge::Byte, 210> CallerWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x15, 0x05, 0x60,
      0x00, 0x01, 0x7f, 0x5f, 0x01, 0x70, 0x00, 0x60, 0x00, 0x01, 0x70, 0x60,
      0x00, 0x00, 0x60, 0x01, 0x70, 0x01, 0x7f, 0x02, 0x16, 0x02, 0x01, 0x68,
      0x04, 0x67, 0x69, 0x76, 0x65, 0x00, 0x02, 0x01, 0x68, 0x07, 0x72, 0x65,
      0x6c, 0x65, 0x61, 0x73, 0x65, 0x00, 0x03, 0x03, 0x07, 0x06, 0x04, 0x00,
      0x00, 0x00, 0x04, 0x00, 0x04, 0x04, 0x01, 0x70, 0x00, 0x01, 0x06, 0x0b,
      0x02, 0x70, 0x01, 0xd0, 0x70, 0x0b, 0x6e, 0x01, 0xd0, 0x71, 0x0b, 0x07,
      0x3b, 0x08, 0x01, 0x74, 0x01, 0x00, 0x01, 0x67, 0x03, 0x00, 0x01, 0x73,
      0x03, 0x01, 0x05, 0x74, 0x61, 0x62, 0x6c, 0x65, 0x00, 0x03, 0x06, 0x73,
      0x74, 0x72, 0x75, 0x63, 0x74, 0x00, 0x04, 0x06, 0x67, 0x6c, 0x6f, 0x62,
      0x61, 0x6c, 0x00, 0x05, 0x08, 0x61, 0x72, 0x67, 0x75, 0x6d, 0x65, 0x6e,
      0x74, 0x00, 0x06, 0x06, 0x72, 0x65, 0x73, 0x75, 0x6c, 0x74, 0x00, 0x07,
      0x0a, 0x40, 0x06, 0x09, 0x00, 0x20, 0x00, 0xfb, 0x16, 0x00, 0x14, 0x00,
      0x0b, 0x07, 0x00, 0x41, 0x00, 0x11, 0x00, 0x00, 0x0b, 0x0d, 0x00, 0x23,
      0x01, 0xfb, 0x16, 0x01, 0xfb, 0x02, 0x01, 0x00, 0x10, 0x02, 0x0b, 0x06,
      0x00, 0x23, 0x00, 0x10, 0x02, 0x0b, 0x08, 0x00, 0x10, 0x01, 0x20, 0x00,
      0x10, 0x02, 0x0b, 0x0e, 0x01, 0x01, 0x70, 0x10, 0x00, 0x21, 0x00, 0x10,
      0x01, 0x20, 0x00, 0x10, 0x02, 0x0b};
  // (module
  //   (type $s (struct (field funcref)))
  //   (import "b" "t" (table 1 funcref))
  //   (import "b" "g" (global $g (mut funcref)))
  //   (import "b" "s" (global $s (mut anyref)))
  //   (global $v (mut i32) (i32.const 42))
  //   (func $f (export "f") (result i32) (global.get $v))
  //   (func (export "table")
  //     (table.set 0 (i32.const 0) (ref.func $f)))
  //   (func (export "struct")
  //     (global.set $s (struct.new $s (ref.func $f))))
  //   (func (export "global")
  //     (global.set $g (ref.func $f))))
  const std::array<WasmEdge::Byte, 129> ReleasedWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0c, 0x03, 0x5f,
      0x01, 0x70, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x60, 0x00, 0x00, 0x02, 0x17,
      0x03, 0x01, 0x62, 0x01, 0x74, 0x01, 0x70, 0x00, 0x01, 0x01, 0x62, 0x01,
      0x67, 0x03, 0x70, 0x01, 0x01, 0x62, 0x01, 0x73, 0x03, 0x6e, 0x01, 0x03,
      0x05, 0x04, 0x01, 0x02, 0x02, 0x02, 0x06, 0x06, 0x01, 0x7f, 0x01, 0x41,
      0x2a, 0x0b, 0x07, 0x1f, 0x04, 0x01, 0x66, 0x00, 0x00, 0x05, 0x74, 0x61,
      0x62, 0x6c, 0x65, 0x00, 0x01, 0x06, 0x73, 0x74, 0x72, 0x75, 0x63, 0x74,
      0x00, 0x02, 0x06, 0x67, 0x6c, 0x6f, 0x62, 0x61, 0x6c, 0x00, 0x03, 0x0a,
      0x20, 0x04, 0x04, 0x00, 0x23, 0x02, 0x0b, 0x08, 0x00, 0x41, 0x00, 0xd2,
      0x00, 0x26, 0x00, 0x0b, 0x09, 0x00, 0xd2, 0x00, 0xfb, 0x00, 0x00, 0x24,
      0x01, 0x0b, 0x06, 0x00, 0xd2, 0x00, 0x24, 0x00, 0x0b};
  using Runtime::Instance::ModuleInstance;
  struct Case {
    const char *Name;
    const char *Export;
    bool FromHost;
    bool Async;
  };
  constexpr std::array<Case, 6> Cases{
      {{"table", "table", false, false},
       {"struct", "struct", false, false},
       {"global", "global", false, false},
       {"invoke argument", "argument", true, false},
       {"asyncInvoke argument", "argument", true, true},
       {"host function result", "result", true, false}}};
  const ValType FuncType(TypeCode::FuncRef);
  for (const auto &C : Cases) {
    SCOPED_TRACE(C.Name);
    Subprocess::runWithPendingModules([&] {
      const Configure Conf;
      Loader::Loader Load(Conf);
      Validator::Validator Valid(Conf);
      const auto CallerMod = Load.parseModule(CallerWasm);
      const auto ReleasedMod = Load.parseModule(ReleasedWasm);
      ASSERT_TRUE(CallerMod);
      ASSERT_TRUE(ReleasedMod);
      ASSERT_TRUE(Valid.validate(**CallerMod));
      ASSERT_TRUE(Valid.validate(**ReleasedMod));
      const auto &Modules = Runtime::RefHeap::getGlobal()
                                ->getController()
                                ->getAllocator()
                                .getModules();
      const uint64_t Pending = Modules.getPendingCount();

      Runtime::StoreManager Store;
      Executor::Executor Exec(Conf);
      RefVariant Ref;
      std::function<void()> OnRelease;
      const ModulePtr Host(new ModuleInstance("h"));
      ASSERT_TRUE(Host->addHostFunc(
          "give",
          std::make_unique<RunBody>(
              std::vector<ValType>{}, std::vector{FuncType},
              [&Ref](const auto &, auto, auto Rets) { Rets[0] = Ref; })));
      ASSERT_TRUE(Host->addHostFunc(
          "release",
          std::make_unique<RunBody>(
              std::vector<ValType>{}, std::vector<ValType>{},
              [&OnRelease](const auto &, auto, auto) { OnRelease(); })));
      ASSERT_TRUE(Exec.registerModule(Store, *Host));
      auto CallerInst = Exec.registerModule(Store, **CallerMod, "b");
      ASSERT_TRUE(CallerInst);
      const ModulePtr B(CallerInst->release());
      auto ReleasedInst = Exec.instantiateModule(Store, **ReleasedMod);
      ASSERT_TRUE(ReleasedInst);
      ModulePtr A(ReleasedInst->release());
      ASSERT_FALSE(EscapeTest::isEscaped(*A));

      const auto *const Call = B->findFuncExports(C.Export);
      ASSERT_NE(Call, nullptr);
      const auto Expect42 = [](const auto &Res) {
        ASSERT_TRUE(Res);
        EXPECT_EQ((*Res)[0].first.template get<uint32_t>(), 42U);
      };
      if (!C.FromHost) {
        ASSERT_TRUE(Exec.invoke(A->findFuncExports(C.Export), {}, {}));
        A.reset();
        Expect42(Exec.invoke(Call, {}, {}));
      } else {
        Ref = RefVariant::makeFunc(A->findFuncExports("f"));
        const ValVariant Arg = Ref;
        const size_t Count = Call->getFuncType().getParamTypes().size();
        const Span<const ValVariant> Args(&Arg, Count);
        const Span<const ValType> Types(&FuncType, Count);
        if (C.Async) {
          std::promise<void> Released;
          OnRelease = [&Released] { Released.get_future().wait(); };
          const auto Async = Exec.asyncInvoke(Call, Args, Types);
          A.reset();
          Released.set_value();
          Expect42(Async.get());
        } else {
          OnRelease = [&A] { A.reset(); };
          Expect42(Exec.invoke(Call, Args, Types));
        }
      }
      EXPECT_EQ(A, nullptr);
      EXPECT_EQ(Modules.getPendingCount(), Pending + 1);
    });
  }
}

TEST(ExecutorRegressionTest, UnescapedModuleEnds) {
  // Test that a module ends at its release if no reference to it left it.
  //
  //   1.  It calls an import.
  //   2.  It throws an exception and catches it with its reference.
  //   3.  It stores its function in its own table and calls it.
  // (module
  //   (type $f (func (result i32)))
  //   (import "h" "nop" (func $nop))
  //   (tag $t (param i32))
  //   (table $own 1 funcref)
  //   (func $f (type $f) (i32.const 7))
  //   (elem declare func $f)
  //   (func (export "import") (call $nop))
  //   (func (export "exception") (result i32) (local exnref)
  //     (block $h (result i32 exnref)
  //       (try_table (catch_ref $t $h)
  //         (throw $t (i32.const 7)))
  //       (unreachable))
  //     (local.set 0))
  //   (func (export "table") (result i32)
  //     (table.set $own (i32.const 0) (ref.func $f))
  //     (call_indirect $own (type $f) (i32.const 0))))
  const std::array<WasmEdge::Byte, 144> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x11, 0x04, 0x60,
      0x00, 0x01, 0x7f, 0x60, 0x00, 0x00, 0x60, 0x01, 0x7f, 0x00, 0x60, 0x00,
      0x02, 0x7f, 0x69, 0x02, 0x09, 0x01, 0x01, 0x68, 0x03, 0x6e, 0x6f, 0x70,
      0x00, 0x01, 0x03, 0x05, 0x04, 0x00, 0x01, 0x00, 0x00, 0x04, 0x04, 0x01,
      0x70, 0x00, 0x01, 0x0d, 0x03, 0x01, 0x00, 0x02, 0x07, 0x1e, 0x03, 0x06,
      0x69, 0x6d, 0x70, 0x6f, 0x72, 0x74, 0x00, 0x02, 0x09, 0x65, 0x78, 0x63,
      0x65, 0x70, 0x74, 0x69, 0x6f, 0x6e, 0x00, 0x03, 0x05, 0x74, 0x61, 0x62,
      0x6c, 0x65, 0x00, 0x04, 0x09, 0x05, 0x01, 0x03, 0x00, 0x01, 0x01, 0x0a,
      0x2f, 0x04, 0x04, 0x00, 0x41, 0x07, 0x0b, 0x04, 0x00, 0x10, 0x00, 0x0b,
      0x15, 0x01, 0x01, 0x69, 0x02, 0x03, 0x1f, 0x40, 0x01, 0x01, 0x00, 0x00,
      0x41, 0x07, 0x08, 0x00, 0x0b, 0x00, 0x0b, 0x21, 0x00, 0x0b, 0x0d, 0x00,
      0x41, 0x00, 0xd2, 0x01, 0x26, 0x00, 0x41, 0x00, 0x11, 0x00, 0x00, 0x0b};
  const Configure Conf;
  const auto Mod = Loader::Loader(Conf).parseModule(Wasm);
  ASSERT_TRUE(Mod);
  ASSERT_TRUE(Validator::Validator(Conf).validate(**Mod));
  Executor::Executor Exec(Conf);
  Runtime::StoreManager Store;
  const ModulePtr Host(new Runtime::Instance::ModuleInstance("h"));
  ASSERT_TRUE(Host->addHostFunc("nop", std::make_unique<Nop>()));
  ASSERT_TRUE(Exec.registerModule(Store, *Host));
  const auto &Modules = Runtime::RefHeap::getGlobal()
                            ->getController()
                            ->getAllocator()
                            .getModules();
  const uint64_t Pending = Modules.getPendingCount();
  const uint64_t Nodes = Modules.getNodeCount();
  auto Inst = Exec.instantiateModule(Store, **Mod);
  ASSERT_TRUE(Inst);
  EXPECT_EQ(Modules.getNodeCount(), Nodes + 1);

  // 1. to 3.
  for (const char *Name : {"import", "exception", "table"}) {
    SCOPED_TRACE(Name);
    const auto Res = Exec.invoke((*Inst)->findFuncExports(Name), {}, {});
    ASSERT_TRUE(Res);
    if (!Res->empty()) {
      EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 7U);
    }
    EXPECT_FALSE(EscapeTest::isEscaped(**Inst));
  }
  Inst->release()->terminate();
  EXPECT_EQ(Modules.getPendingCount(), Pending);
  EXPECT_EQ(Modules.getNodeCount(), Nodes);
}

TEST(ExecutorRegressionTest, OverlappingCopies) {
  // Test table.copy and array.copy inside one container of eight i31 values,
  // in each engine. The table copies run through one import of the table, and
  // through two imports of it.
  //
  //   1.  A copy to a lower offset with overlapping ranges.
  //   2.  A copy to a higher offset with overlapping ranges.
  //   3.  Copies of length zero at the end succeed and change nothing. One
  //       past the end traps.
  // (module
  //   (table (export "t") 8 anyref))
  const std::array<Byte, 21> TableWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x04, 0x04, 0x01,
      0x6e, 0x00, 0x08, 0x07, 0x05, 0x01, 0x01, 0x74, 0x01, 0x00};
  // (module
  //   (type $A (array (mut anyref)))
  //   (import "T" "t" (table $a 8 anyref))
  //   (import "T" "t" (table $b 8 anyref))
  //   (global $arr (mut (ref null $A)) (ref.null $A))
  //   (func (export "reset") (local $i i32)
  //     (global.set $arr (array.new_default $A (i32.const 8)))
  //     (block $d
  //       (loop $l
  //         (br_if $d (i32.ge_u (local.get $i) (i32.const 8)))
  //         (table.set $a (local.get $i) (ref.i31 (local.get $i)))
  //         (array.set $A (global.get $arr) (local.get $i) (ref.i31 (local.get
  //         $i))) (local.set $i (i32.add (local.get $i) (i32.const 1))) (br
  //         $l))))
  //   (func (export "same") (param i32 i32 i32)
  //     (table.copy $a $a (local.get 0) (local.get 1) (local.get 2)))
  //   (func (export "two") (param i32 i32 i32)
  //     (table.copy $a $b (local.get 0) (local.get 1) (local.get 2)))
  //   (func (export "array") (param i32 i32 i32)
  //     (array.copy $A $A (global.get $arr) (local.get 0) (global.get $arr)
  //       (local.get 1) (local.get 2)))
  //   (func (export "tget") (param i32) (result i32)
  //     (i31.get_s (ref.cast (ref i31) (table.get $a (local.get 0)))))
  //   (func (export "aget") (param i32) (result i32)
  //     (i31.get_s (ref.cast (ref i31)
  //       (array.get $A (global.get $arr) (local.get 0))))))
  const std::array<Byte, 237> CopyWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x12, 0x04, 0x5e,
      0x6e, 0x01, 0x60, 0x00, 0x00, 0x60, 0x03, 0x7f, 0x7f, 0x7f, 0x00, 0x60,
      0x01, 0x7f, 0x01, 0x7f, 0x02, 0x11, 0x02, 0x01, 0x54, 0x01, 0x74, 0x01,
      0x6e, 0x00, 0x08, 0x01, 0x54, 0x01, 0x74, 0x01, 0x6e, 0x00, 0x08, 0x03,
      0x07, 0x06, 0x01, 0x02, 0x02, 0x02, 0x03, 0x03, 0x06, 0x07, 0x01, 0x63,
      0x00, 0x01, 0xd0, 0x00, 0x0b, 0x07, 0x2c, 0x06, 0x05, 0x72, 0x65, 0x73,
      0x65, 0x74, 0x00, 0x00, 0x04, 0x73, 0x61, 0x6d, 0x65, 0x00, 0x01, 0x03,
      0x74, 0x77, 0x6f, 0x00, 0x02, 0x05, 0x61, 0x72, 0x72, 0x61, 0x79, 0x00,
      0x03, 0x04, 0x74, 0x67, 0x65, 0x74, 0x00, 0x04, 0x04, 0x61, 0x67, 0x65,
      0x74, 0x00, 0x05, 0x0a, 0x7c, 0x06, 0x34, 0x01, 0x01, 0x7f, 0x41, 0x08,
      0xfb, 0x07, 0x00, 0x24, 0x00, 0x02, 0x40, 0x03, 0x40, 0x20, 0x00, 0x41,
      0x08, 0x4f, 0x0d, 0x01, 0x20, 0x00, 0x20, 0x00, 0xfb, 0x1c, 0x26, 0x00,
      0x23, 0x00, 0x20, 0x00, 0x20, 0x00, 0xfb, 0x1c, 0xfb, 0x0e, 0x00, 0x20,
      0x00, 0x41, 0x01, 0x6a, 0x21, 0x00, 0x0c, 0x00, 0x0b, 0x0b, 0x0b, 0x0c,
      0x00, 0x20, 0x00, 0x20, 0x01, 0x20, 0x02, 0xfc, 0x0e, 0x00, 0x00, 0x0b,
      0x0c, 0x00, 0x20, 0x00, 0x20, 0x01, 0x20, 0x02, 0xfc, 0x0e, 0x00, 0x01,
      0x0b, 0x10, 0x00, 0x23, 0x00, 0x20, 0x00, 0x23, 0x00, 0x20, 0x01, 0x20,
      0x02, 0xfb, 0x11, 0x00, 0x00, 0x0b, 0x0b, 0x00, 0x20, 0x00, 0x25, 0x00,
      0xfb, 0x16, 0x6c, 0xfb, 0x1d, 0x0b, 0x0e, 0x00, 0x23, 0x00, 0x20, 0x00,
      0xfb, 0x0b, 0x00, 0xfb, 0x16, 0x6c, 0xfb, 0x1d, 0x0b};
  std::vector<RunMode> Modes{RunMode::Interpreter};
#ifdef WASMEDGE_USE_LLVM
  Modes.push_back(RunMode::AOT);
  Modes.push_back(RunMode::JIT);
#endif
  for (const auto Mode : Modes) {
    SCOPED_TRACE(static_cast<unsigned>(Mode));
    Configure Conf;
    Conf.getRuntimeConfigure().setRunMode(Mode);
    VM::VM Machine(Conf);
    ASSERT_TRUE(Machine.registerModule("T", TableWasm));
#ifdef WASMEDGE_USE_LLVM
    const auto Path = std::filesystem::temp_directory_path() /
                      ("OverlappingCopies" +
                       std::to_string(std::random_device{}()) + ".wasm");
    if (Mode == RunMode::AOT) {
      Conf.getCompilerConfigure().setOutputFormat(
          CompilerConfigure::OutputFormat::Wasm);
      Loader::Loader Load(Conf);
      auto Mod = Load.parseModule(CopyWasm);
      ASSERT_TRUE(Mod);
      ASSERT_TRUE(Validator::Validator(Conf).validate(**Mod));
      auto Data = LLVM::Compiler(Conf).compile(
          **Mod, LLVM::Compiler::Consumer::CodeGen);
      ASSERT_TRUE(Data);
      ASSERT_TRUE(
          LLVM::CodeGen(Conf).codegen(CopyWasm, std::move(*Data), Path));
      ASSERT_TRUE(Machine.loadWasm(Path));
    } else {
      ASSERT_TRUE(Machine.loadWasm(CopyWasm));
    }
#else
    ASSERT_TRUE(Machine.loadWasm(CopyWasm));
#endif
    ASSERT_TRUE(Machine.validate());
    ASSERT_TRUE(Machine.instantiate());
#ifdef WASMEDGE_USE_LLVM
    std::error_code EC;
    std::filesystem::remove(Path, EC);
    EXPECT_EQ(Machine.getActiveModule()
                  ->findFuncExports("same")
                  ->isCompiledFunction(),
              Mode != RunMode::Interpreter);
#endif

    const std::array<ValType, 3> Types{TypeCode::I32, TypeCode::I32,
                                       TypeCode::I32};
    const auto Copy = [&](std::string_view Name, uint32_t Dst, uint32_t Src,
                          uint32_t Len) {
      const std::array<ValVariant, 3> Args{Dst, Src, Len};
      return Machine.execute(Name, Args, Types).has_value();
    };
    const auto Read = [&](std::string_view Name) {
      std::vector<uint32_t> Values;
      for (uint32_t I = 0; I < 8; ++I) {
        const std::array<ValVariant, 1> Args{I};
        const std::array<ValType, 1> ArgTypes{TypeCode::I32};
        const auto Res = Machine.execute(Name, Args, ArgTypes);
        Values.push_back(Res ? (*Res)[0].first.get<uint32_t>() : UINT32_MAX);
      }
      return Values;
    };
    const std::vector<uint32_t> Initial{0, 1, 2, 3, 4, 5, 6, 7};
    for (const auto &[Func, Getter] :
         {std::pair{"same"sv, "tget"sv}, std::pair{"two"sv, "tget"sv},
          std::pair{"array"sv, "aget"sv}}) {
      SCOPED_TRACE(Func);
      // 1.
      ASSERT_TRUE(Machine.execute("reset"));
      EXPECT_TRUE(Copy(Func, 0, 2, 5));
      EXPECT_EQ(Read(Getter), (std::vector<uint32_t>{2, 3, 4, 5, 6, 5, 6, 7}));

      // 2.
      ASSERT_TRUE(Machine.execute("reset"));
      EXPECT_TRUE(Copy(Func, 2, 0, 5));
      EXPECT_EQ(Read(Getter), (std::vector<uint32_t>{0, 1, 0, 1, 2, 3, 4, 7}));

      // 3.
      ASSERT_TRUE(Machine.execute("reset"));
      EXPECT_TRUE(Copy(Func, 8, 0, 0));
      EXPECT_TRUE(Copy(Func, 0, 8, 0));
      EXPECT_TRUE(Copy(Func, 8, 8, 0));
      EXPECT_FALSE(Copy(Func, 9, 0, 0));
      EXPECT_FALSE(Copy(Func, 0, 9, 0));
      EXPECT_EQ(Read(Getter), Initial);
    }
  }
}

TEST(ExecutorRegressionTest, InitializerRangeKeepsStructs) {
  // Test the roots of the results of the element initializers. A later
  // initializer finds one root for each earlier result, and the end of the
  // instantiation ends them.
  //
  //   1.  The instantiation succeeds.
  //   2.  The last initializer fails.

  // The test replaces each `ref.null` with a call of the import, which no valid
  // module can have there.
  // (module
  //   (type $s (struct (field i32)))
  //   (import "host" "count" (func (result anyref)))
  //   (elem anyref
  //     (struct.new $s (i32.const 1)) (ref.null any)
  //     (struct.new_default $s) (ref.null any)))
  std::array<WasmEdge::Byte, 57> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x09, 0x02, 0x5f,
      0x01, 0x7f, 0x00, 0x60, 0x00, 0x01, 0x6e, 0x02, 0x0e, 0x01, 0x04, 0x68,
      0x6f, 0x73, 0x74, 0x05, 0x63, 0x6f, 0x75, 0x6e, 0x74, 0x00, 0x01, 0x09,
      0x14, 0x01, 0x05, 0x6e, 0x04, 0x41, 0x01, 0xfb, 0x00, 0x00, 0x0b, 0xd0,
      0x6e, 0x0b, 0xfb, 0x01, 0x00, 0x0b, 0xd0, 0x6e, 0x0b};

  for (const bool Fails : {false, true}) {
    SCOPED_TRACE(Fails ? "the last initializer fails" : "success");
    const Configure Conf;
    auto Mod = Loader::Loader(Conf).parseModule(Wasm);
    ASSERT_TRUE(Mod);
    ASSERT_TRUE(Validator::Validator(Conf).validate(**Mod));
    auto &Exprs = (*Mod)->getElementSection().getContent()[0].getInitExprs();
    ASSERT_EQ(Exprs.size(), 4U);
    for (const size_t I : std::array<size_t, 2>{1, 3}) {
      auto &Instrs = Exprs[I].getInstrs();
      Instrs.clear();
      Instrs.appendIndex(OpCode::Call, 0);
      Instrs.append(OpCode::End);
      auto End = Instrs.back();
      End.setExprLast();
    }

    auto Func = std::make_unique<CountInitRoots>(Fails);
    const auto &Count = *Func;
    Runtime::Instance::ModuleInstance Host("host");
    Host.addHostFunc("count", std::move(Func));
    Runtime::StoreManager Store;
    Executor::Executor Exec(Conf);
    ASSERT_TRUE(Exec.registerModule(Store, Host));
    const auto Inst = Exec.instantiateModule(Store, **Mod);
    EXPECT_EQ(Inst.has_value(), !Fails);
    EXPECT_EQ(Count.Counts, (std::vector<size_t>{1, 3}));
    EXPECT_EQ(CountInitRoots::count(Count.Module), 0U);
  }
}

TEST(ExecutorRegressionTest, InitializerSurvivesPressure) {
  // Test an active element segment whose second initializer finds the heap
  // at its limit. The cycle that it runs frees the structs of an earlier
  // instance and keeps the struct of the first initializer.
  // (module
  //   (type $s (struct (field i32)))
  //   (table (export "t") 2 anyref)
  //   (elem (i32.const 0) anyref
  //     (struct.new $s (i32.const 7)) (struct.new $s (i32.const 8))))
  const std::array<Byte, 50> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05,
      0x01, 0x5f, 0x01, 0x7f, 0x00, 0x04, 0x04, 0x01, 0x6e, 0x00,
      0x02, 0x07, 0x05, 0x01, 0x01, 0x74, 0x01, 0x00, 0x09, 0x14,
      0x01, 0x06, 0x00, 0x41, 0x00, 0x0b, 0x6e, 0x02, 0x41, 0x07,
      0xfb, 0x00, 0x00, 0x0b, 0x41, 0x08, 0xfb, 0x00, 0x00, 0x0b};
  const Configure Conf;
  auto Mod = Loader::Loader(Conf).parseModule(Wasm);
  ASSERT_TRUE(Mod);
  ASSERT_TRUE(Validator::Validator(Conf).validate(**Mod));
  auto &A = Runtime::RefHeap::getGlobal()->getController()->getAllocator();
  auto &C = A.getController();
  Runtime::StoreManager Store;
  Executor::Executor Exec(Conf);
  const auto getField = [&](const Runtime::Instance::ModuleInstance &Inst,
                            uint32_t Idx) {
    const auto Ref = Inst.findTableExports("t")->loadRef(Idx);
    EXPECT_TRUE(Ref);
    auto *Header = Runtime::RefHeap::getGlobal()->getHeader(Ref->getOffset());
    EXPECT_NE(Header, nullptr);
    uint32_t Value = 0;
    if (Header != nullptr) {
      std::memcpy(&Value,
                  reinterpret_cast<const uint8_t *>(Header) +
                      sizeof(Runtime::HeapHeader),
                  sizeof(Value));
    }
    return Value;
  };
  ASSERT_TRUE(C.collect());
  const uint64_t Start = A.getLiveBytes();
  auto First = Exec.instantiateModule(Store, **Mod);
  ASSERT_TRUE(First);
  ASSERT_TRUE(C.collect());
  const uint64_t Size = (A.getLiveBytes() - Start) / 2;
  ASSERT_GT(Size, 0U);
  First->reset();
  A.setHeapLimit(Start + 3 * Size);
  uint32_t Retries = 0;
  GC::Allocator::Hooks H;
  H.PressureRetry = [&] { ++Retries; };
  A.setHooks(std::move(H));
  auto Second = Exec.instantiateModule(Store, **Mod);
  A.setHooks({});
  A.setHeapLimit(UINT64_MAX);
  ASSERT_TRUE(Second);
  EXPECT_GT(Retries, 0U);
  EXPECT_EQ(getField(**Second, 0), 7U);
  EXPECT_EQ(getField(**Second, 1), 8U);
  ASSERT_TRUE(C.collect());
  EXPECT_EQ(A.getLiveBytes(), Start + 2 * Size);
  Second->reset();
  ASSERT_TRUE(C.collect());
  EXPECT_EQ(A.getLiveBytes(), Start);
}

TEST(ExecutorRegressionTest, GCModuleRefusedWithProposalOff) {
  // Test an executor with the GC proposal off. It refuses a module with a
  // struct type, and it registers its stack during each invocation.

  // (module (type (struct)))
  std::array<WasmEdge::Byte, 13> Wasm{0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00,
                                      0x00, 0x01, 0x03, 0x01, 0x5f, 0x00};
  Configure Conf;
  ASSERT_TRUE(VM::VM(Conf).loadWasm(Wasm));
  Conf.removeProposal(Proposal::GC);
  VM::VM VM(Conf);
  EXPECT_FALSE(VM.loadWasm(Wasm));

  auto Func = std::make_unique<RecordState>();
  const auto &Record = *Func;
  Runtime::Instance::ModuleInstance Host("host");
  Host.addHostFunc("state", std::move(Func));
  ASSERT_TRUE(VM.registerModule(Host));
  EXPECT_EQ(getThreadState(), std::nullopt);
  ASSERT_TRUE(VM.execute("host", "state"));
  EXPECT_EQ(Record.State, GC::MutatorState::NativeRunning);
  EXPECT_EQ(getThreadState(), std::nullopt);
}

TEST(ExecutorRegressionTest, InterpreterPollsSafepoint) {
  // Test that a thread that stops the world can stop a thread that runs guest
  // code in the interpreter. Best-effort race: the guest code can start late.
  //
  //   1.  A loop, which polls at its branch.
  //   2.  Calls with no branch, which poll at their entry.

  // (module
  //   (func (export "loop") (loop (br 0)))
  //   (func $calls (export "calls") (param i32)
  //     (if (local.get 0)
  //       (then
  //         (call $calls (i32.sub (local.get 0) (i32.const 1)))
  //         (call $calls (i32.sub (local.get 0) (i32.const 1)))))))
  std::array<WasmEdge::Byte, 74> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02,
      0x60, 0x00, 0x00, 0x60, 0x01, 0x7f, 0x00, 0x03, 0x03, 0x02, 0x00,
      0x01, 0x07, 0x10, 0x02, 0x04, 0x6c, 0x6f, 0x6f, 0x70, 0x00, 0x00,
      0x05, 0x63, 0x61, 0x6c, 0x6c, 0x73, 0x00, 0x01, 0x0a, 0x1f, 0x02,
      0x07, 0x00, 0x03, 0x40, 0x0c, 0x00, 0x0b, 0x0b, 0x15, 0x00, 0x20,
      0x00, 0x04, 0x40, 0x20, 0x00, 0x41, 0x01, 0x6b, 0x10, 0x01, 0x20,
      0x00, 0x41, 0x01, 0x6b, 0x10, 0x01, 0x0b, 0x0b};
  const Configure Conf;
  VM::VM VM(Conf);
  ASSERT_TRUE(VM.loadWasm(Wasm));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());
  auto &Ctrl = *Runtime::RefHeap::getGlobal()->getController();
  const ValVariant Depth[] = {UINT32_C(60)};
  const ValType Types[] = {ValType(TypeCode::I32)};
  for (const bool IsLoop : {true, false}) {
    SCOPED_TRACE(IsLoop ? "loop" : "calls");
    std::atomic<bool> Started{false};
    std::thread Runner([&] {
      Started.store(true);
      const auto Res =
          IsLoop ? VM.execute("loop") : VM.execute("calls", Depth, Types);
      ASSERT_FALSE(Res);
      EXPECT_EQ(Res.error(), ErrCode::Value::Interrupted);
    });
    while (!Started.load()) {
      std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    for (int I = 0; I < 10; ++I) {
      EXPECT_TRUE(GC::ExclusiveWindow::enter(Ctrl, GC::ExclusiveState::Grow));
    }
    VM.stop();
    Runner.join();
  }
}

// Calls a function when it ends.
struct CallAtEnd {
  ~CallAtEnd() noexcept { Func(); }
  std::function<void()> Func;
};

TEST(ExecutorRegressionTest, HookCaptureDestructorCallsSetter) {
  // Test a pre-host hook whose capture calls the setter of the hook when it
  // ends. The last owner of the capture ends it with no lock held.
  //
  //   1.  The setter replaces the hook with no invocation.
  //   2.  The hook replaces itself, so the invocation has the last copy.
  const Configure Conf;
  Executor::Executor Exec(Conf);
  Runtime::Instance::ModuleInstance Host("host");
  Host.addHostFunc("nop", std::make_unique<Nop>());
  const auto *const Func = Host.findFuncExports("nop");
  std::vector<std::string_view> Events;
  std::optional<GC::MutatorState> State;
  const auto Last = [&Events](void *) { Events.push_back("last"); };
  const auto MakeCapture = [&] {
    return std::shared_ptr<CallAtEnd>(new CallAtEnd{[&] {
      Events.push_back("end");
      State = getThreadState();
      Exec.registerPreHostFunction(nullptr, Last);
    }});
  };

  // 1.
  Exec.registerPreHostFunction(nullptr, [C = MakeCapture()](void *) {});
  Exec.registerPreHostFunction(nullptr, nullptr);
  EXPECT_EQ(Events, (std::vector{"end"sv}));
  ASSERT_TRUE(Exec.invoke(Func, {}, {}));
  EXPECT_EQ(Events, (std::vector{"end"sv, "last"sv}));

  // 2.
  Events.clear();
  Exec.registerPreHostFunction(nullptr, [&, C = MakeCapture()](void *) {
    Exec.registerPreHostFunction(nullptr, nullptr);
    Events.push_back("hook");
  });
  ASSERT_TRUE(Exec.invoke(Func, {}, {}));
  EXPECT_EQ(Events, (std::vector{"hook"sv, "end"sv}));
  EXPECT_EQ(State, GC::MutatorState::NativeRunning);
  ASSERT_TRUE(Exec.invoke(Func, {}, {}));
  EXPECT_EQ(Events, (std::vector{"hook"sv, "end"sv, "last"sv}));
}

TEST(ExecutorRegressionTest, MutableHookRunsOnFreshCopy) {
  // Test a pre-host hook that changes its capture. Each host call runs its own
  // copy of the hook.
  //
  //   1.  Two calls on one thread.
  //   2.  Two calls on two threads. Best-effort race.
  const Configure Conf;
  Executor::Executor Exec(Conf);
  Runtime::Instance::ModuleInstance Host("host");
  Host.addHostFunc("nop", std::make_unique<Nop>());
  const auto *const Func = Host.findFuncExports("nop");
  std::atomic<uint32_t> Calls{0}, Sum{0};
  Exec.registerPreHostFunction(nullptr, [&, Count = 0U](void *) mutable {
    ++Calls;
    Sum += ++Count;
  });

  // 1.
  ASSERT_TRUE(Exec.invoke(Func, {}, {}));
  ASSERT_TRUE(Exec.invoke(Func, {}, {}));
  EXPECT_EQ(Calls.load(), 2U);
  EXPECT_EQ(Sum.load(), 2U);

  // 2.
  for (uint32_t Round = 2; Round <= 100; ++Round) {
    std::atomic<uint32_t> Ready{0};
    const auto Call = [&] {
      ++Ready;
      while (Ready.load() != 2) {
        std::this_thread::yield();
      }
      EXPECT_TRUE(Exec.invoke(Func, {}, {}));
    };
    std::thread Other(Call);
    Call();
    Other.join();
    EXPECT_EQ(Calls.load(), 2 * Round);
    EXPECT_EQ(Sum.load(), 2 * Round);
  }
}

#ifndef NDEBUG
TEST(ExecutorRegressionTest, CopyBackWithDirtyBytesAborts) {
  // Test the debug check of the value stack on a value from a buffer that has a
  // byte set after its first 8 bytes. The value is legal as a v128, but not as
  // a reference.
  std::array<uint64_t, 2> Words{3, 1};
  ValVariant Dirty;
  std::memcpy(static_cast<void *>(&Dirty), Words.data(), sizeof(Dirty));
  Runtime::StackManager Stack;
  Stack.pushTyped(Dirty, ValType(TypeCode::V128));
  Stack.checkWrittenSlots();
  Stack.pushTyped(makeCleanVal(Dirty, ValType(TypeCode::AnyRef)),
                  ValType(TypeCode::AnyRef));
  Stack.checkWrittenSlots();
#if GTEST_HAS_DEATH_TEST
  EXPECT_DEATH(
      {
        Stack.pushTyped(Dirty, ValType(TypeCode::AnyRef));
        Stack.checkWrittenSlots();
      },
      "");
  // A copy keeps the width of its source, and a move of the slot too.
  Stack.reset();
  Stack.pushTyped(Dirty, ValType(TypeCode::V128));
  Stack.pushCopy(1);
  Stack.eraseValueStack(2, 1);
  Stack.checkWrittenSlots();
#endif
}
#endif

} // namespace

GTEST_API_ int main(int argc, char **argv) {
  WasmEdge::Log::setErrorLoggingLevel();
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
