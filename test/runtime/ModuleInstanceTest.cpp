// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2019-2026 Second State INC

//===-- wasmedge/test/runtime/ModuleInstanceTest.cpp ----------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Tests for ModuleInstance teardown order (subclass dtor before finalizer),
/// iterative teardown of deep dependency chains, and the registration of the
/// containers of a module with the collector.
///
//===----------------------------------------------------------------------===//

#include "runtime/instance/module.h"

#include "common/defines.h"
#include "gc/controller.h"
#include "runtime/refheap.h"
#include "runtime/storemgr.h"
#include "vm/vm.h"
#if WASMEDGE_OS_LINUX
#include "../common/subprocess.h"
#endif

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <gtest/gtest.h>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace WasmEdge {
// Allocations of this thread, counted in `RefHeapTest.cpp`. It stays 0 in a
// build with ThreadSanitizer.
extern thread_local uint64_t NewCount;
} // namespace WasmEdge

namespace {

using namespace WasmEdge;

// Events recorded by the subclass destructor and the finalizer, in order.
enum class Event {
  DerivedDtor,
  Finalizer,
  MiddleFinalizerEnter,
  MiddleFinalizerAfterTerminate
};

// Test-only subclass that records its destruction and exposes addDependency
// so tests can wire a consumer -> provider edge.
class TestModule final : public Runtime::Instance::ModuleInstance {
public:
  TestModule(std::string_view Name, std::vector<Event> *Events,
             std::function<void(void *)> Finalizer)
      : TestModule(Name, Events, Events, std::move(Finalizer)) {}

  TestModule(std::string_view Name, void *Data, std::vector<Event> *Events,
             std::function<void(void *)> Finalizer)
      : ModuleInstance(Name, Data, std::move(Finalizer)),
        RecordedEvents(Events) {}

  ~TestModule() noexcept override {
    if (RecordedEvents != nullptr) {
      RecordedEvents->push_back(Event::DerivedDtor);
    }
  }

  using ModuleInstance::addDependency;

private:
  std::vector<Event> *RecordedEvents;
};

// Finalizer that recovers the event vector from its HostData argument.
std::function<void(void *)> makeFinalizer() {
  return [](void *Data) {
    auto *Events = static_cast<std::vector<Event> *>(Data);
    if (Events != nullptr) {
      Events->push_back(Event::Finalizer);
    }
  };
}

class NopHost : public Runtime::HostFunction<NopHost> {
public:
  Expect<void> body(const Runtime::CallingFrame &) { return {}; }
};

class HeapModule final : public Runtime::Instance::ModuleInstance {
public:
  using ModuleInstance::addDefinedType;
  using ModuleInstance::addDependency;
  using ModuleInstance::addElem;
  using ModuleInstance::addFunc;
  using ModuleInstance::addGlobal;
  using ModuleInstance::addTable;
  using ModuleInstance::getFunc;
  using ModuleInstance::importGlobal;
  using ModuleInstance::importTable;
  using ModuleInstance::ModuleInstance;
  using ModuleInstance::newException;
};

bool inPart(uint64_t Off, Runtime::HeapKind Kind) {
  return Runtime::RefHeap::getObjectKind(Off) == Kind;
}

const ValType kAnyRef(TypeCode::RefNull, TypeCode::AnyRef);
const AST::GlobalType kAnyGlobal(kAnyRef, ValMut::Var);

/// A container as it is when the heap did not exist at its creation.
template <typename T> void leaveRegistry(T &Inst) {
  Runtime::RefHeap::getGlobal()
      ->getController()
      ->getAllocator()
      .unregisterContainer(Inst.getContainerRecord());
}

struct FinalizerContext {
  TestModule *Provider;
  std::vector<Event> *Events;
};

} // namespace

TEST(ModuleInstanceTest, DeleteDtorBeforeFinalizer) {
  // Test the destructor and the finalizer of a deleted module.
  //
  //   1.  Direct delete.
  //   2.  Cascade delete.

  // Direct delete.
  {
    std::vector<Event> Events;
    {
      auto Mod =
          std::make_unique<TestModule>("direct", &Events, makeFinalizer());
      (void)Mod;
    }
    ASSERT_EQ(Events.size(), 2u) << "expected exactly [DerivedDtor, Finalizer]";
    EXPECT_EQ(Events[0], Event::DerivedDtor);
    EXPECT_EQ(Events[1], Event::Finalizer);
  }

  // Cascade delete.
  {
    std::vector<Event> ProviderEvents;
    auto *Provider =
        new TestModule("provider", &ProviderEvents, makeFinalizer());
    auto Consumer = std::make_unique<TestModule>("consumer", nullptr, nullptr);
    Consumer->addDependency(*Provider);
    Provider->terminate();
    Consumer.reset();
    ASSERT_EQ(ProviderEvents.size(), 2u)
        << "cascade did not run ~TestModule and the finalizer exactly once";
    EXPECT_EQ(ProviderEvents[0], Event::DerivedDtor);
    EXPECT_EQ(ProviderEvents[1], Event::Finalizer);
  }
}

TEST(ModuleInstanceTest, Cascade) {
  // Test cascading deletion.
  //
  //   1.  The provider stays pinned until the finalizer ran.
  //   2.  A deep cascade does not overflow the stack.

  // The provider stays pinned until the finalizer ran.
  {
    std::vector<Event> Events;
    auto *Provider = new TestModule("provider", &Events, makeFinalizer());
    FinalizerContext FinalizerCtx{Provider, &Events};
    auto *Middle =
        new TestModule("middle", &FinalizerCtx, nullptr, [](void *Data) {
          auto *Ctx = static_cast<FinalizerContext *>(Data);
          Ctx->Events->push_back(Event::MiddleFinalizerEnter);
          Ctx->Provider->terminate();
          Ctx->Events->push_back(Event::MiddleFinalizerAfterTerminate);
        });
    auto *Consumer = new TestModule("consumer", nullptr, nullptr);
    Middle->addDependency(*Provider);
    Consumer->addDependency(*Middle);
    Middle->terminate();
    Consumer->terminate();
    ASSERT_EQ(Events.size(), 4u)
        << "provider must remain pinned until the importer finalizer completes";
    EXPECT_EQ(Events[0], Event::MiddleFinalizerEnter);
    EXPECT_EQ(Events[1], Event::MiddleFinalizerAfterTerminate);
    EXPECT_EQ(Events[2], Event::DerivedDtor);
    EXPECT_EQ(Events[3], Event::Finalizer);
  }

  // A deep cascade does not overflow the stack.
  {
    constexpr std::size_t N = 50000;
    std::vector<Event> Events;
    Events.reserve(2 * N);
    std::vector<TestModule *> Mods;
    Mods.reserve(N);
    for (std::size_t I = 0; I < N; ++I) {
      Mods.push_back(new TestModule("m", &Events, makeFinalizer()));
    }
    for (std::size_t I = 0; I + 1 < N; ++I) {
      Mods[I]->addDependency(*Mods[I + 1]);
    }
    for (std::size_t I = 1; I < N; ++I) {
      Mods[I]->terminate();
    }
    Mods[0]->terminate();
    EXPECT_EQ(Events.size(), 2 * N)
        << "every module in the chain must run its dtor and finalizer once";
  }
}

TEST(ModuleInstanceTest, EndAllocatesNothing) {
  // Test that the end of a module allocates no memory. The module imports two
  // others, and one of them imports the other. Each has an instance of most
  // kinds and two names in a store. An importer ends before its providers.
  AST::SubType Sub;
  Runtime::Instance::TagInstance Tag(AST::TagType(0, &Sub), &Sub);
  Runtime::StoreManager Store;
  std::vector<int> Ended;
  Ended.reserve(3);
  const auto Make = [&](const std::string &Name, int Id) {
    auto *const Mod = new HeapModule(
        Name, nullptr, [&Ended, Id](void *) { Ended.push_back(Id); });
    EXPECT_TRUE(Mod->addHostFunc("f", std::make_unique<NopHost>()));
    EXPECT_TRUE(Mod->addHostMemory(
        "m", std::make_unique<Runtime::Instance::MemoryInstance>(
                 AST::MemoryType(1))));
    Mod->addTable(AST::TableType(kAnyRef, 1), RefVariant::makeI31(1));
    Mod->addGlobal(kAnyGlobal, ValVariant(RefVariant::makeI31(1)));
    EXPECT_TRUE(Mod->newException(&Tag, std::vector<ValVariant>{}));
    EXPECT_TRUE(Store.registerModule(Mod));
    EXPECT_TRUE(Store.registerModule(Mod, Name + " with one more long name"));
    return Mod;
  };
  auto *const Importer = Make("importer", 0);
  auto *const Middle = Make("middle", 1);
  auto *const Provider = Make("provider", 2);
  Importer->addDependency(*Provider);
  Importer->addDependency(*Middle);
  Middle->addDependency(*Provider);

  const uint64_t Before = NewCount;
  Provider->terminate();
  Middle->terminate();
  const std::size_t EndedEarly = Ended.size();
  Importer->terminate();
  const uint64_t After = NewCount;
  EXPECT_EQ(After - Before, 0U);
  EXPECT_EQ(EndedEarly, 0U);
  EXPECT_EQ(Ended, (std::vector<int>{0, 1, 2}));
  EXPECT_EQ(Store.getModuleListSize(), 0U);
}

TEST(ModuleInstanceTest, FunctionsInHeap) {
  auto *Heap = Runtime::RefHeap::getGlobal();
  ASSERT_NE(Heap, nullptr);
  AST::FunctionType FuncType;
  uint64_t DefinedOff = 0;
  uint64_t HostOff = 0;
  {
    HeapModule Mod("m");
    ASSERT_TRUE(Mod.addFunc(UINT32_C(0), FuncType,
                            Span<const std::pair<uint32_t, ValType>>(),
                            AST::InstrView()));
    ASSERT_TRUE(Mod.addHostFunc("h", std::make_unique<NopHost>()));
    auto Defined = Mod.getFunc(0);
    auto Host = Mod.getFunc(1);
    ASSERT_TRUE(Defined);
    ASSERT_TRUE(Host);
    DefinedOff = Heap->getOffset(*Defined);
    HostOff = Heap->getOffset(*Host);
    EXPECT_TRUE(inPart(DefinedOff, Runtime::HeapKind::Function));
    EXPECT_TRUE(inPart(HostOff, Runtime::HeapKind::Function));
    EXPECT_EQ(Heap->decodeObject(Runtime::HeapKind::Function, DefinedOff),
              *Defined);
  }
  EXPECT_EQ(Heap->getHeader(DefinedOff), nullptr);
  EXPECT_EQ(Heap->getHeader(HostOff), nullptr);
}

TEST(ModuleInstanceTest, ExceptionsInHeap) {
  auto *Heap = Runtime::RefHeap::getGlobal();
  ASSERT_NE(Heap, nullptr);
  AST::SubType Sub;
  Runtime::Instance::TagInstance Tag(AST::TagType(0, &Sub), &Sub);
  uint64_t Off = 0;
  {
    HeapModule Mod("m");
    auto Exn = Mod.newException(&Tag, std::vector<ValVariant>{});
    ASSERT_TRUE(Exn);
    Off = Heap->getOffset(*Exn);
    EXPECT_TRUE(inPart(Off, Runtime::HeapKind::Exception));
    EXPECT_EQ((*Exn)->getTag(), &Tag);
  }
  EXPECT_EQ(Heap->getHeader(Off), nullptr);
}

TEST(ModuleInstanceTest, LocalTypeIndexPerModule) {
  // Test that a container resolves a typed reference through its own module.
  // Two modules use the type index 0, one for a struct and one for a function.
  AST::SubType Struct;
  Struct.getCompositeType().setStructType(
      {{ValType(TypeCode::I32), ValMut::Var}});
  const AST::SubType Func{AST::FunctionType()};
  const ValType Typed(TypeCode::RefNull, 0U);
  for (const bool IsStruct : {true, false}) {
    HeapModule Mod("m");
    ASSERT_TRUE(Mod.addDefinedType(IsStruct ? Struct : Func));
    Mod.addTable(AST::TableType(Typed, 1), RefVariant());
    Mod.addGlobal(AST::GlobalType(Typed, ValMut::Var),
                  ValVariant(RefVariant()));
    Mod.addElem(UINT64_C(0), Typed, Span<const RefVariant>());
    for (const auto *R : {&Mod.getTableInstances()[0]->getContainerRecord(),
                          &Mod.getGlobalInstances()[0]->getContainerRecord(),
                          &Mod.getElemInstances()[0]->getContainerRecord()}) {
      EXPECT_EQ(R->scansObjects(), IsStruct);
      EXPECT_EQ(R->isRegistered(), IsStruct);
      EXPECT_EQ(R->getOwner(), &Mod);
    }
  }
}

TEST(ModuleInstanceTest, TableOfOwnFunctions) {
  // Test a table whose initial value is a function of the same module, also if
  // the module ends at once.
  for (const auto &Type : {ValType(TypeCode::Ref, TypeCode::FuncRef),
                           ValType(TypeCode::Ref, 0U)}) {
    auto Mod = std::make_unique<HeapModule>("m");
    const AST::SubType Func{AST::FunctionType()};
    ASSERT_TRUE(Mod->addDefinedType(Func));
    ASSERT_TRUE(Mod->addFunc(UINT32_C(0), Func.getCompositeType().getFuncType(),
                             Span<const std::pair<uint32_t, ValType>>(),
                             AST::InstrView()));
    const auto Init = RefVariant::makeFunc(*Mod->getFunc(0));
    Mod->addTable(AST::TableType(Type, 2), Init);
    const auto *Tab = Mod->getTableInstances()[0];
    EXPECT_EQ(Tab->getModule(), Mod.get());
    EXPECT_FALSE(Tab->getContainerRecord().isRegistered());
    EXPECT_TRUE(Tab->getRefAddr(1)->isSameRef(Init));
    Mod.reset();
    EXPECT_EQ(Runtime::RefHeap::getGlobal()->getHeader(Init.getOffset()),
              nullptr);
  }
}

TEST(ModuleInstanceTest, FirstStoreRegistersTable) {
  // Test that each setter registers a container that could not register at its
  // creation, and that the owner stays.
  //
  //   1.  Null and i31 references need no registration.
  //   2.  Each setter of a table.
  //   3.  The setter of a global.
  //   4.  An import.
  int Host = 0;
  const auto Ref = RefVariant::makeExtern(&Host);
  ASSERT_FALSE(Ref.isNull());
  const ValType Extern(TypeCode::RefNull, TypeCode::ExternRef);
  HeapModule Mod("m");
  Mod.addTable(AST::TableType(Extern, 2), RefVariant());
  Mod.addGlobal(AST::GlobalType(Extern, ValMut::Var), ValVariant(RefVariant()));
  auto &Tab = *Mod.getTableInstances()[0];
  auto &Glob = *Mod.getGlobalInstances()[0];

  // Null and i31 references need no registration.
  leaveRegistry(Tab);
  leaveRegistry(Glob);
  EXPECT_TRUE(Tab.setRefAddr(0, {}));
  EXPECT_TRUE(Tab.setRefAddr(0, RefVariant::makeI31(1)));
  EXPECT_TRUE(Tab.growTable(1));
  Glob.setValue(ValVariant(RefVariant::makeI31(1)));
  EXPECT_FALSE(Tab.getContainerRecord().isRegistered());
  EXPECT_FALSE(Glob.getContainerRecord().isRegistered());

  // Each setter of a table.
  const std::array<std::function<bool()>, 4> Setters{
      [&] { return Tab.setRefAddr(0, Ref).has_value(); },
      [&] {
        return Tab.setRefs(Span<const RefVariant>(&Ref, 1), 1, 0, 1)
            .has_value();
      },
      [&] { return Tab.fillRefs(Ref, 0, 2).has_value(); },
      [&] { return Tab.growTable(1, Ref).has_value(); }};
  for (const auto &Set : Setters) {
    EXPECT_TRUE(Set());
    EXPECT_TRUE(Tab.getContainerRecord().isRegistered());
    EXPECT_EQ(Tab.getModule(), &Mod);
    leaveRegistry(Tab);
  }

  // The setter of a global.
  Glob.setValue(ValVariant(Ref));
  EXPECT_TRUE(Glob.getContainerRecord().isRegistered());
  EXPECT_EQ(Glob.getModule(), &Mod);
  leaveRegistry(Glob);

  // An import.
  HeapModule Importer("importer");
  Importer.importTable(&Tab);
  Importer.importGlobal(&Glob);
  EXPECT_TRUE(Tab.getContainerRecord().isRegistered());
  EXPECT_TRUE(Glob.getContainerRecord().isRegistered());
  EXPECT_EQ(Tab.getModule(), &Mod);
  EXPECT_EQ(Glob.getModule(), &Mod);
}

TEST(ModuleInstanceTest, AdoptedTableLeavesRegistryOnce) {
  // Test a container whose host module ends after another module took the
  // container. The neighbors in the registry change on both sides of it.
  const AST::TableType Type(kAnyRef, 1);
  using Runtime::Instance::GlobalInstance;
  using Runtime::Instance::TableInstance;
  auto Host = std::make_unique<HeapModule>("host");
  auto User = std::make_unique<HeapModule>("user");
  Host->addTable(Type, RefVariant());
  auto Tab = std::make_unique<TableInstance>(Host.get(), Type, RefVariant());
  auto Glob = std::make_unique<GlobalInstance>(kAnyGlobal);
  const auto &TabRecord = Tab->getContainerRecord();
  const auto &GlobRecord = Glob->getContainerRecord();
  User->addTable(Type, RefVariant());
  EXPECT_EQ(Tab->getModule(), Host.get());
  EXPECT_EQ(Glob->getModule(), nullptr);

  ASSERT_TRUE(User->addHostTable("t", std::move(Tab)));
  ASSERT_TRUE(User->addHostGlobal("g", std::move(Glob)));
  Host.reset();
  for (const auto *R : {&TabRecord, &GlobRecord}) {
    EXPECT_TRUE(R->isRegistered());
    EXPECT_EQ(R->getOwner(), User.get());
  }
  TableInstance Before(Type);
  User.reset();
  // Each registration and each removal reads the links of its neighbors.
  TableInstance After(Type);
  EXPECT_TRUE(Before.getContainerRecord().isRegistered());
  EXPECT_TRUE(After.getContainerRecord().isRegistered());
}

TEST(ModuleInstanceTest, ModuleWithoutHeapPart) {
  // Test a module and its containers that exist before the reference heap. A
  // container registers at its first heap reference, its owner stays, and the
  // module ends as any other one. An instantiation fails instead.
  // (module (table 1 externref))
#if WASMEDGE_OS_LINUX
  static constexpr std::array<Byte, 14> Wasm{0x00, 0x61, 0x73, 0x6d, 0x01,
                                             0x00, 0x00, 0x00, 0x04, 0x04,
                                             0x01, 0x6f, 0x00, 0x01};
  if (!Subprocess::hasAddressSpaceLimit()) {
    GTEST_SKIP() << "the address space limit does not work here";
  }
  Subprocess::ChildLimits Limits;
  Limits.AddressSpace = 1 << 20;
  const auto Res = Subprocess::runChild(
      [] {
        auto Mod = std::make_unique<HeapModule>("m");
        auto *const Ended = new HeapModule("ended");
        const ValType Extern(TypeCode::RefNull, TypeCode::ExternRef);
        for (auto *M : {Mod.get(), Ended}) {
          M->addTable(AST::TableType(Extern, 1), RefVariant());
          M->addGlobal(AST::GlobalType(Extern, ValMut::Var),
                       ValVariant(RefVariant()));
        }
        EXPECT_FALSE(Runtime::RefHeap::tryGetGlobal());
        auto &Tab = *Mod->getTableInstances()[0];
        auto &Glob = *Mod->getGlobalInstances()[0];
        EXPECT_TRUE(Tab.getContainerRecord().scansObjects());
        EXPECT_FALSE(Tab.getContainerRecord().isRegistered());
        EXPECT_FALSE(Glob.getContainerRecord().isRegistered());
        EXPECT_TRUE(Tab.setRefAddr(0, RefVariant::makeI31(1)));
        EXPECT_FALSE(Tab.getContainerRecord().isRegistered());
        Configure Conf;
        VM::VM TestVM(Conf);
        EXPECT_TRUE(TestVM.loadWasm(Wasm));
        EXPECT_TRUE(TestVM.validate());
        const auto Failed = TestVM.instantiate();
        EXPECT_TRUE(!Failed && Failed.error() == ErrCode::Value::RefHeapFull);

        EXPECT_TRUE(Subprocess::raiseLimit(RLIMIT_AS));
        EXPECT_TRUE(TestVM.instantiate());
        int Host = 0;
        const auto Ref = RefVariant::makeExtern(&Host);
        EXPECT_FALSE(Ref.isNull());
        EXPECT_FALSE(Tab.getContainerRecord().isRegistered());
        EXPECT_TRUE(Tab.setRefAddr(0, Ref));
        EXPECT_TRUE(Tab.getContainerRecord().isRegistered());
        EXPECT_FALSE(Glob.getContainerRecord().isRegistered());
        EXPECT_EQ(Tab.getModule(), Mod.get());
        Mod.reset();
        Ended->terminate();
        return 0;
      },
      std::chrono::seconds(60), Limits);
  EXPECT_FALSE(Res.TimedOut);
  EXPECT_EQ(Res.ExitCode, 0) << Res.Output;
#else
  GTEST_SKIP() << "the address space limit needs Linux";
#endif
}
