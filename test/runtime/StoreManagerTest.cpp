// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/runtime/StoreManagerTest.cpp - Store tests ----------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains tests for the links between a store manager and its
/// module instances.
///
//===----------------------------------------------------------------------===//

#include "runtime/storemgr.h"

#include "ast/type.h"
#include "common/errcode.h"
#include "common/types.h"
#include "runtime/callingframe.h"
#include "runtime/hostfunc.h"
#include "runtime/instance/module.h"
#include "runtime/refheap.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string_view>
#include <thread>
#include <utility>

namespace {

using namespace WasmEdge;
using namespace std::literals;

// A module that counts its end in `Ends`.
Runtime::Instance::ModuleInstance *makeCounted(uint32_t &Ends) {
  return new Runtime::Instance::ModuleInstance(
      "m", &Ends, [](void *Data) { ++*static_cast<uint32_t *>(Data); });
}

struct Nop : public Runtime::HostFunction<Nop> {
  Expect<void> body(const Runtime::CallingFrame &) { return {}; }
};

// Node index in the slot of a function.
uint32_t getNodeIndex(const Runtime::Instance::FunctionInstance &Func) {
  const auto *Header =
      Runtime::RefHeap::getGlobal()->getHeader(Func.getHeapOffset());
  EXPECT_NE(Header, nullptr);
  return Header != nullptr ? Header->GrayNext.load() : 0;
}

// Runs both functions at the same time, `Second` on the calling thread.
template <typename FirstT, typename SecondT>
void race(FirstT &&First, SecondT &&Second) {
  std::atomic<uint32_t> Arrived{0};
  const auto Meet = [&Arrived]() {
    Arrived.fetch_add(1);
    while (Arrived.load() < 2) {
      std::this_thread::yield();
    }
  };
  std::thread Other([&]() {
    Meet();
    First();
  });
  Meet();
  Second();
  Other.join();
}

TEST(StoreManagerTest, PendingModuleIsRefused) {
  // Test a registration of a module that its owner terminated while a holder
  // keeps it.
  //
  //   1.  A second store refuses the module and makes no entry.
  //   2.  The release of the holder ends the module once.
  uint32_t Ends = 0;
  Runtime::StoreManager First, Second;
  auto *const Mod = makeCounted(Ends);
  ASSERT_TRUE(First.registerModule(Mod));
  ASSERT_TRUE(Mod->addHolder());
  Mod->terminate();

  // 1. A second store refuses the module and makes no entry.
  const auto Res = Second.registerModule(Mod);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::ModuleReleased);
  EXPECT_EQ(Second.getModuleListSize(), 0U);

  // 2. The release of the holder ends the module once.
  EXPECT_EQ(Ends, 0U);
  Mod->releaseHolder();
  EXPECT_EQ(Ends, 1U);
}

TEST(StoreManagerTest, RegistrationRacesRelease) {
  // Test a registration against the release of the owner. This is a
  // best-effort race.
  //
  //   1.  The registration succeeds or gives ModuleReleased.
  //   2.  The store has no entry after both.
  constexpr uint32_t Rounds = 2000;
  uint32_t Ends = 0;
  for (uint32_t Round = 0; Round < Rounds; ++Round) {
    Runtime::StoreManager Store;
    auto *const Mod = makeCounted(Ends);
    ASSERT_TRUE(Mod->addHolder());
    Expect<void> Res;
    race([&]() { Mod->terminate(); },
         [&]() { Res = Store.registerModule(Mod); });
    // 1. The registration succeeds or gives ModuleReleased.
    if (!Res) {
      EXPECT_EQ(Res.error(), ErrCode::Value::ModuleReleased);
    }
    // 2. The store has no entry after both.
    EXPECT_EQ(Store.getModuleListSize(), 0U);
    Mod->releaseHolder();
    if (testing::Test::HasFailure()) {
      return;
    }
  }
  EXPECT_EQ(Ends, Rounds);
}

TEST(StoreManagerTest, IdsAreExact) {
  // Test the ids of registrations.
  //
  //   1.  Two registrations have different ids that are not 0.
  //   2.  A removal with a wrong id removes nothing.
  //   3.  A removal with the right id works once.
  //   4.  The other name of the module stays until the module ends.
  uint32_t Ends = 0;
  Runtime::StoreManager Store;
  auto *const Mod = makeCounted(Ends);

  // 1. Two registrations have different ids that are not 0.
  const auto First = Store.addRegistration(Mod, "a"sv);
  const auto Second = Store.addRegistration(Mod, "b"sv);
  ASSERT_TRUE(First);
  ASSERT_TRUE(Second);
  EXPECT_NE(*First, 0U);
  EXPECT_NE(*Second, 0U);
  EXPECT_NE(*First, *Second);

  // 2. A removal with a wrong id removes nothing.
  EXPECT_FALSE(Store.removeRegistration("a"sv, *Second));
  EXPECT_FALSE(Store.removeRegistration("a"sv, 0));
  EXPECT_FALSE(Store.removeRegistration("c"sv, *First));
  EXPECT_EQ(Store.findModule("a"sv), Mod);
  EXPECT_EQ(Store.findModule("b"sv), Mod);

  // 3. A removal with the right id works once.
  EXPECT_TRUE(Store.removeRegistration("a"sv, *First));
  EXPECT_FALSE(Store.removeRegistration("a"sv, *First));
  EXPECT_EQ(Store.findModule("a"sv), nullptr);

  // 4. The other name of the module stays until the module ends.
  EXPECT_EQ(Store.findModule("b"sv), Mod);
  Mod->terminate();
  EXPECT_EQ(Ends, 1U);
  EXPECT_EQ(Store.getModuleListSize(), 0U);
}

TEST(StoreManagerTest, StaleIdKeepsReplacement) {
  // Test an old registration whose name has a new owner.
  //
  //   1.  The end of the old module keeps the new entry.
  //   2.  A removal with the old id keeps the new entry.
  uint32_t Ends = 0;
  Runtime::Instance::ModuleInstance New("new");
  Runtime::StoreManager Store;
  auto *const Old = makeCounted(Ends);
  const auto Id = Store.addRegistration(Old, "n"sv);
  ASSERT_TRUE(Id);
  ASSERT_TRUE(Store.unregisterModule("n"sv));
  ASSERT_TRUE(Store.registerModule(&New, "n"sv));

  // 1. The end of the old module keeps the new entry.
  Old->terminate();
  EXPECT_EQ(Ends, 1U);
  EXPECT_EQ(Store.findModule("n"sv), &New);

  // 2. A removal with the old id keeps the new entry.
  EXPECT_FALSE(Store.removeRegistration("n"sv, *Id));
  EXPECT_EQ(Store.findModule("n"sv), &New);
}

TEST(StoreManagerTest, ReleaseRacesReplacement) {
  // Test the end of a module against the replacement of its entry. This is a
  // best-effort race.
  //
  //   1.  The name has the new module after both.
  constexpr uint32_t Rounds = 2000;
  uint32_t Ends = 0;
  for (uint32_t Round = 0; Round < Rounds; ++Round) {
    Runtime::Instance::ModuleInstance New("new");
    Runtime::StoreManager Store;
    auto *const Old = makeCounted(Ends);
    ASSERT_TRUE(Store.registerModule(Old, "n"sv));
    Expect<void> Res;
    race([&]() { Old->terminate(); },
         [&]() {
           // The release can remove the entry first.
           static_cast<void>(Store.unregisterModule("n"sv));
           Res = Store.registerModule(&New, "n"sv);
         });
    // 1. The name has the new module after both.
    ASSERT_TRUE(Res);
    ASSERT_EQ(Store.findModule("n"sv), &New);
  }
  EXPECT_EQ(Ends, Rounds);
}

TEST(StoreManagerTest, StoreEndRacesRelease) {
  // Test the end and the reset of a store against the end of a module that it
  // lists. This is a best-effort race.
  //
  //   1.  The store ends.
  //   2.  The store is reset, and a new module takes the name.
  constexpr uint32_t Rounds = 2000;

  // 1. The store ends.
  {
    uint32_t Ends = 0;
    for (uint32_t Round = 0; Round < Rounds; ++Round) {
      auto Store = std::make_unique<Runtime::StoreManager>();
      auto *const Mod = makeCounted(Ends);
      ASSERT_TRUE(Store->registerModule(Mod, "a"sv));
      ASSERT_TRUE(Store->registerModule(Mod, "b"sv));
      race([&]() { Mod->terminate(); }, [&]() { Store.reset(); });
    }
    EXPECT_EQ(Ends, Rounds);
  }

  // 2. The store is reset, and a new module takes the name.
  {
    uint32_t Ends = 0;
    for (uint32_t Round = 0; Round < Rounds; ++Round) {
      Runtime::Instance::ModuleInstance New("new");
      Runtime::StoreManager Store;
      auto *const Old = makeCounted(Ends);
      ASSERT_TRUE(Store.registerModule(Old, "n"sv));
      Expect<void> Res;
      race([&]() { Old->terminate(); },
           [&]() {
             Store.reset();
             Res = Store.registerModule(&New, "n"sv);
           });
      ASSERT_TRUE(Res);
      ASSERT_EQ(Store.findModule("n"sv), &New);
      EXPECT_EQ(Store.getModuleListSize(), 1U);
    }
    EXPECT_EQ(Ends, Rounds);
  }
}

TEST(StoreManagerTest, FirstLinkFreezesExports) {
  // Test the exports of a host module after its first registration.
  //
  //   1.  Each function that adds an export gives WrongVMWorkflow, and the
  //       caller keeps the object.
  //   2.  The refused function and table are as before.
  //   3.  The module has the same exports as before.
  //   4.  A second module takes the refused function and table.
  //   5.  Another registration of the frozen module succeeds.
  using Runtime::Instance::FunctionInstance;
  using Runtime::Instance::GlobalInstance;
  using Runtime::Instance::MemoryInstance;
  using Runtime::Instance::TableInstance;
  const AST::TableType TabType(TypeCode::FuncRef, 1);
  Runtime::Instance::ModuleInstance Mod("m"), Other("other");
  ASSERT_NE(Other.getNode(), nullptr);
  ASSERT_TRUE(Mod.addHostFunc("f", std::make_unique<Nop>()));
  ASSERT_TRUE(Mod.addHostTable("t", std::make_unique<TableInstance>(TabType)));
  const auto *const OldFunc = Mod.findFuncExports("f");
  const auto *const OldTab = Mod.findTableExports("t");
  Runtime::StoreManager Store;
  EXPECT_FALSE(Mod.isInstantiateFinalized());
  ASSERT_TRUE(Store.registerModule(&Mod));
  EXPECT_TRUE(Mod.isInstantiateFinalized());

  // 1. Each add gives WrongVMWorkflow, and the caller keeps the object.
  const auto ExpectRefused = [](const Expect<void> &Res, const auto &Object) {
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::WrongVMWorkflow);
    EXPECT_NE(Object.get(), nullptr);
  };
  std::unique_ptr<Runtime::HostFunctionBase> Host = std::make_unique<Nop>();
  auto Func = FunctionInstance::create(std::make_unique<Nop>());
  ASSERT_TRUE(Func);
  const uint32_t TypeIdx = (*Func)->getTypeIndex();
  auto Tab = std::make_unique<TableInstance>(TabType);
  auto Mem = std::make_unique<MemoryInstance>(AST::MemoryType(1));
  auto Glob = std::make_unique<GlobalInstance>(
      AST::GlobalType(TypeCode::I32, ValMut::Const), ValVariant(UINT32_C(7)));
  ExpectRefused(Mod.addHostFunc("f", std::move(Host)), Host);
  ExpectRefused(Mod.addHostFunc("f2", std::move(*Func)), *Func);
  ExpectRefused(Mod.addHostTable("t", std::move(Tab)), Tab);
  ExpectRefused(Mod.addHostMemory("m", std::move(Mem)), Mem);
  ExpectRefused(Mod.addHostGlobal("g", std::move(Glob)), Glob);
  ASSERT_FALSE(HasFatalFailure());

  // 2. The refused function and table are as before.
  EXPECT_EQ((*Func)->getModule(), nullptr);
  EXPECT_EQ((*Func)->getTypeIndex(), TypeIdx);
  EXPECT_EQ(getNodeIndex(**Func), 0U);
  EXPECT_EQ(Tab->getModule(), nullptr);

  // 3. The module has the same exports as before.
  EXPECT_FALSE(Mod.getHostAddError());
  EXPECT_EQ(Mod.getTypeList().size(), 1U);
  EXPECT_EQ(Mod.getFuncExportNum(), 1U);
  EXPECT_EQ(Mod.getTableExportNum(), 1U);
  EXPECT_EQ(Mod.getMemoryExportNum(), 0U);
  EXPECT_EQ(Mod.getGlobalExportNum(), 0U);
  EXPECT_EQ(Mod.findFuncExports("f"), OldFunc);
  EXPECT_EQ(Mod.findTableExports("t"), OldTab);

  // 4. A second module takes the refused function and table.
  const auto *const FuncPtr = Func->get();
  const auto *const TabPtr = Tab.get();
  ASSERT_TRUE(Other.addHostFunc("f", std::move(*Func)));
  ASSERT_TRUE(Other.addHostTable("t", std::move(Tab)));
  EXPECT_EQ(Other.findFuncExports("f"), FuncPtr);
  EXPECT_EQ(FuncPtr->getModule(), &Other);
  EXPECT_EQ(getNodeIndex(*FuncPtr), Other.getNode()->Index);
  EXPECT_EQ(Other.findTableExports("t"), TabPtr);
  EXPECT_EQ(TabPtr->getModule(), &Other);

  // 5. Another registration of the frozen module succeeds.
  EXPECT_TRUE(Store.registerModule(&Mod, "alias"sv));
  EXPECT_EQ(Store.findModule("alias"sv), &Mod);
}

TEST(StoreManagerTest, FailedRegistrationFreezesNothing) {
  // Test the exports of a host module after a failed registration.
  //
  //   1.  A duplicate name freezes nothing, and a later add succeeds.
  //   2.  ModuleReleased freezes nothing.
  Runtime::StoreManager Store;
  Runtime::Instance::ModuleInstance First("m");
  ASSERT_TRUE(Store.registerModule(&First));

  // 1. A duplicate name freezes nothing, and a later add succeeds.
  {
    Runtime::Instance::ModuleInstance Mod("m");
    const auto Res = Store.registerModule(&Mod);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ModuleNameConflict);
    EXPECT_FALSE(Mod.isInstantiateFinalized());
    EXPECT_TRUE(Mod.addHostFunc("f", std::make_unique<Nop>()));
    EXPECT_EQ(Mod.getFuncExportNum(), 1U);
  }

  // 2. ModuleReleased freezes nothing.
  {
    uint32_t Ends = 0;
    auto *const Mod = makeCounted(Ends);
    ASSERT_TRUE(Mod->addHolder());
    Mod->terminate();
    const auto Res = Store.registerModule(Mod, "released"sv);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ModuleReleased);
    EXPECT_FALSE(Mod->isInstantiateFinalized());
    Mod->releaseHolder();
    EXPECT_EQ(Ends, 1U);
  }
}

} // namespace
