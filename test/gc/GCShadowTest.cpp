// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/gc/GCShadowTest.cpp - Shadow frame tests ------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains tests for the shadow frames: the layout, the list of the
/// frames of a thread and its reset after a fault, and the references that
/// compiled code keeps in them.
///
//===----------------------------------------------------------------------===//

#include "../common/gcaccess.h"
#include "../common/logcapture.h"
#include "gchelpers.h"
#include "gcmodule.h"

#include "common/executable.h"
#include "executor/executor.h"
#include "loader/loader.h"
#include "system/fault.h"
#include "validator/validator.h"
#include "vm/vm.h"
#ifdef WASMEDGE_USE_LLVM
#include "llvm/compiler.h"
#include "llvm/jit.h"
#endif

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using namespace std::literals;
using namespace WasmEdge;
using namespace WasmEdge::GCTest;
using GC::ShadowFrame;
using ShadowHead = std::atomic<ShadowFrame *>;

// A frame with one slot, which is on the list until the scope ends.
class OneSlotFrame {
public:
  OneSlotFrame(ShadowHead &H, RefVariant Ref) noexcept
      : Head(H), Slot(Ref.getOffset()) {
    Frame = {Head.load(std::memory_order_relaxed), 1, &Slot};
    Head.store(&Frame, std::memory_order_release);
  }
  ~OneSlotFrame() noexcept {
    Head.store(Frame.Prev, std::memory_order_release);
  }
  OneSlotFrame(const OneSlotFrame &) = delete;
  OneSlotFrame &operator=(const OneSlotFrame &) = delete;

  ShadowFrame Frame;

private:
  ShadowHead &Head;
  uint64_t Slot;
};

TEST(GCShadowTest, ShadowLayoutAsserts) {
  // Test the slots of a frame as roots.
  //
  //   1.  A slot has 8 bytes, and a frame has the size of three pointers.
  //   2.  Each slot keeps its object until its frame is off the list. A null,
  //       an i31, a slot offset with no generation, and a word that names no
  //       object do nothing.

  // 1.
  static_assert(std::is_same_v<decltype(ShadowFrame::Slots), uint64_t *>);
  static_assert(sizeof(ShadowFrame) == 3 * sizeof(void *));

  // 2.
  GC_TEST_ENV(E);
  std::vector<ValVariant> Stack;
  const auto Reg = E.Ctrl->registerStack(Stack);
  auto &Head = Reg.getShadowHead();
  const auto Outer = newNode(E, 1), Inner = newNode(E, 2), None = newNode(E, 3);
  {
    const OneSlotFrame OuterFrame(Head, Outer);
    {
      std::array<uint64_t, 6> Slots{0,
                                    RefVariant::makeI31(7).getOffset(),
                                    None.getOffset() + 1,
                                    UINT64_MAX,
                                    getSlot(None),
                                    Inner.getOffset()};
      ShadowFrame Frame{Head.load(), static_cast<uint32_t>(Slots.size()),
                        Slots.data()};
      Head.store(&Frame);
      EXPECT_TRUE(E.Ctrl->collect());
      EXPECT_TRUE(E.isLive(Outer));
      EXPECT_TRUE(E.isLive(Inner));
      EXPECT_FALSE(E.isLive(None));
      Head.store(Frame.Prev);
    }
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_TRUE(E.isLive(Outer));
    EXPECT_FALSE(E.isLive(Inner));
  }
  EXPECT_EQ(Head.load(), nullptr);
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_FALSE(E.isLive(Outer));
}

TEST(GCShadowTest, ShadowHeadStableAcrossEntryRelocation) {
  // Test that the list of a thread stays in place while other threads register
  // and leave.
  //
  //   1.  The address of the head stays the same, also for a nested stack.
  //   2.  A cycle of another thread finds the frame, and no longer after it
  //       went off the list.
  GC_TEST_ENV(E);
  std::vector<ValVariant> Stack, NestedStack;
  auto Reg = std::make_optional<GC::Registration>(*E.Ctrl, Stack, nullptr);
  auto *const Head = &Reg->getShadowHead();
  const auto Ref = newNode(E, 1);
  auto Frame = std::make_unique<OneSlotFrame>(*Head, Ref);

  constexpr uint32_t kThreads = 64;
  std::atomic<uint32_t> Registered{0};
  std::atomic<bool> Leave{false};
  const auto Collect = [&E] {
    std::thread([&E] { EXPECT_TRUE(E.Ctrl->collect()); }).join();
  };
  std::vector<std::thread> Threads;
  for (uint32_t I = 0; I < kThreads; ++I) {
    Threads.emplace_back([&] {
      std::vector<ValVariant> Other;
      const auto OtherReg = E.Ctrl->registerStack(Other);
      EXPECT_NE(&OtherReg.getShadowHead(), Head);
      EXPECT_EQ(OtherReg.getShadowHead().load(), nullptr);
      const GC::NativeScope Native(*E.Ctrl);
      ++Registered;
      waitFor([&] { return Leave.load(); });
    });
  }
  const GC::NativeScope Native(*E.Ctrl);
  waitFor([&] { return Registered == kThreads; });

  // 1.
  EXPECT_EQ(&Reg->getShadowHead(), Head);
  EXPECT_EQ(Head->load(), &Frame->Frame);

  // 2.
  Collect();
  EXPECT_TRUE(E.isLive(Ref));
  Leave = true;
  for (auto &Thread : Threads) {
    Thread.join();
  }
  EXPECT_EQ(&Reg->getShadowHead(), Head);
  Collect();
  EXPECT_TRUE(E.isLive(Ref));
  Frame.reset();
  Collect();
  EXPECT_FALSE(E.isLive(Ref));
}

// Code with one C++ function as the body of each type.
class NativeCode : public Executable {
public:
  explicit NativeCode(Wrapper &F) noexcept : Func(F) {}
  Symbol<const IntrinsicsTable *> getIntrinsics() noexcept override {
    return createSymbol(&Table);
  }
  bool isGCCapable() noexcept override { return true; }
  std::vector<Symbol<Wrapper>> getTypes(size_t Size) noexcept override {
    return std::vector<Symbol<Wrapper>>(Size, createSymbol(&Func));
  }
  std::vector<Symbol<void>> getCodes(size_t, size_t Size) noexcept override {
    return std::vector<Symbol<void>>(
        Size, createSymbol(reinterpret_cast<void *>(&Func)));
  }

private:
  Wrapper &Func;
  const IntrinsicsTable *Table = nullptr;
};

// An executor with a module whose export "run" is a C++ function.
struct NativeRunner {
  explicit NativeRunner(Executable::Wrapper &F) {
    // (module (func (export "run")))
    const std::array<Byte, 33> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01,
        0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x07, 0x07, 0x01, 0x03,
        0x72, 0x75, 0x6e, 0x00, 0x00, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b};
    const Configure Conf;
    Loader::Loader Load(Conf, &Executor::Executor::Intrinsics);
    Mod = *Load.parseModule(Wasm);
    EXPECT_TRUE(Validator::Validator(Conf).validate(*Mod));
    EXPECT_TRUE(Load.loadExecutable(*Mod, std::make_shared<NativeCode>(F)));
    Inst = *Ex.instantiateModule(Store, *Mod);
  }
  bool run() {
    const auto *const Func = Inst->findFuncExports("run");
    EXPECT_TRUE(Func->isCompiledFunction());
    return Ex.invoke(Func, {}, {}).has_value();
  }

  Executor::Executor Ex{Configure()};
  Runtime::StoreManager Store;
  std::unique_ptr<AST::Module> Mod;
  std::unique_ptr<Runtime::Instance::ModuleInstance> Inst;
};

GC::Controller &getController() {
  return *Runtime::RefHeap::getGlobal()->getController();
}

// Puts a frame on the list of the calling thread and leaves it there, like
// compiled code that does not get to its end.
void abandonFrame() {
  static thread_local ShadowFrame Frame;
  std::vector<ValVariant> Stack;
  const GC::Registration Reg(getController(), Stack, nullptr);
  auto &Head = Reg.getShadowHead();
  Frame = {Head.load(), 0, nullptr};
  Head.store(&Frame);
}

// Compiled code that returns without its pop.
void leaveFrame(void *, void *, void *, const ValVariant *, ValVariant *) {
  abandonFrame();
}

std::atomic<bool> InNative, HasWindow;

// Compiled code that faults in a host call, while another thread stopped the
// mutators.
void faultInNative(void *, void *, void *, const ValVariant *, ValVariant *) {
  abandonFrame();
  // The jump skips the end of the scope.
  alignas(GC::NativeScope) static std::byte Scope[sizeof(GC::NativeScope)];
  new (Scope) GC::NativeScope(getController());
  InNative = true;
  waitFor([] { return HasWindow.load(); });
  Fault::emitFault(ErrCode::Value::Unreachable);
}

// Fault in compiled code while a window is open, with the list at `Boundary`
// before the entry. The thread leaves its native state before the jump, so the
// list keeps the frames to the end of the window, and is back there before the
// thread runs again. Best-effort race: the fault can come after the window.
void expectFaultResets(ShadowHead &Head, ShadowFrame *Boundary,
                       NativeRunner &Runner) {
  InNative = HasWindow = false;
  std::thread Other([&] {
    waitFor([] { return InNative.load(); });
    const auto Window =
        GC::ExclusiveWindow::enter(getController(), GC::ExclusiveState::Grow);
    EXPECT_TRUE(Window);
    EXPECT_NE(Head.load(), Boundary);
    HasWindow = true;
    std::this_thread::sleep_for(20ms);
    EXPECT_NE(Head.load(), Boundary);
  });
  EXPECT_FALSE(Runner.run());
  Other.join();
  EXPECT_EQ(Head.load(), Boundary);
}

TEST(GCShadowTest, FaultTruncatesShadowHead) {
  // Test the list after compiled code that left its frame there.
  //
  //   1.  A fault empties the list before the thread runs again.
  //   2.  The end of a compiled call empties it without a fault.
  std::vector<ValVariant> Stack;
  const GC::Registration Reg(getController(), Stack, nullptr);
  auto &Head = Reg.getShadowHead();
  ASSERT_EQ(Head.load(), nullptr);

  // 1.
  NativeRunner Faults(faultInNative);
  expectFaultResets(Head, nullptr, Faults);

  // 2.
  NativeRunner Leaves(leaveFrame);
  EXPECT_TRUE(Leaves.run());
  EXPECT_EQ(Head.load(), nullptr);
}

TEST(GCShadowTest, FaultKeepsOuterShadowHead) {
  // Test that the frames of the outer code stay on the list.
  //
  //   1.  A fault resets the list to the frame before the entry.
  //   2.  So does the end of a compiled call. The object of the frame stays
  //       alive until the frame goes off the list.
  std::vector<ValVariant> Stack;
  const GC::Registration Reg(getController(), Stack, nullptr);
  auto &Head = Reg.getShadowHead();
  auto &Alloc = getController().getAllocator();
  auto Slot = Alloc.reserve(Runtime::HeapKind::Struct, getNodeType(), 0,
                            2 * sizeof(uint64_t));
  ASSERT_TRUE(Slot);
  const auto Ref = Alloc.publish(std::move(*Slot));
  const auto IsLive = [Ref] {
    EXPECT_TRUE(GCAccess::runCycle(getController()));
    return Runtime::RefHeap::getGlobal()->isLiveObject(Ref.getOffset());
  };
  {
    OneSlotFrame Outer(Head, Ref);

    // 1.
    NativeRunner Faults(faultInNative);
    expectFaultResets(Head, &Outer.Frame, Faults);
    EXPECT_TRUE(IsLive());

    // 2.
    NativeRunner Leaves(leaveFrame);
    EXPECT_TRUE(Leaves.run());
    EXPECT_EQ(Head.load(), &Outer.Frame);
    EXPECT_TRUE(IsLive());
  }
  EXPECT_EQ(Head.load(), nullptr);
  EXPECT_FALSE(IsLive());
}

#ifdef WASMEDGE_USE_LLVM

using Intrinsics = Executable::Intrinsics;
using OptimizationLevel = CompilerConfigure::OptimizationLevel;

// Each `data.drop $arm` arms the site: the next call of the chosen intrinsic
// runs a cycle.
// (module
//   (type $S (struct (field i32)))
//   (type $A (array (mut anyref)))
//   (type $B (array i8))
//   (type $V (func))
//   (type $T (func (param anyref)))
//   (type $U (func (param anyref)))
//   (type $H (struct (field anyref)))
//   (import "host" "run" (func $run))
//   (import "host" "take" (func $take (type $T)))
//   (table $f funcref (elem $hold $take))
//   (table $g 0 anyref)
//   (table $o 1 anyref)
//   (memory 1 1 shared)
//   (tag $e (type $T))
//   (tag $p (param anyref anyref))
//   (data $arm "")
//   (data $d "a")
//   (elem $n anyref (ref.null any))
//   (func $leaf)
//   (func $hold (type $T))
//   (func $make (result anyref) (struct.new_default $S) (data.drop $arm))
//   (func $throw (struct.new_default $S) (data.drop $arm) (throw $e))
//   (func $throw-pair
//     (throw $p (struct.new $S (i32.const 1)) (struct.new $S (i32.const 2))))
//   (func (export "call") (local $r anyref)
//     (local.set $r (struct.new_default $S))
//     (struct.new_default $S)
//     (struct.new_default $S) (data.drop $arm) (call $hold)
//     (drop))
//   (func (export "indirect") (local $r anyref)
//     (local.set $r (struct.new_default $S))
//     (struct.new_default $S)
//     (struct.new_default $S) (data.drop $arm)
//     (call_indirect $f (type $T) (i32.const 1))
//     (drop))
//   (func (export "ref") (local $r anyref)
//     (local.set $r (struct.new_default $S))
//     (struct.new_default $S)
//     (struct.new_default $S) (data.drop $arm) (call_ref $T (ref.func $take))
//     (drop))
//   (func (export "indirect-local") (local $r anyref)
//     (local.set $r (struct.new_default $S))
//     (struct.new_default $S)
//     (struct.new_default $S) (data.drop $arm)
//     (call_indirect $f (type $T) (i32.const 0))
//     (drop))
//   (func (export "indirect-type") (local $r anyref)
//     (local.set $r (struct.new_default $S))
//     (struct.new_default $S)
//     (struct.new_default $S) (data.drop $arm)
//     (call_indirect $f (type $U) (i32.const 0))
//     (drop))
//   (func (export "ref-local") (local $r anyref)
//     (local.set $r (struct.new_default $S))
//     (struct.new_default $S)
//     (struct.new_default $S) (data.drop $arm) (call_ref $T (ref.func $hold))
//     (drop))
//   (func (export "import") (local $r anyref)
//     (local.set $r (struct.new_default $S))
//     (struct.new_default $S)
//     (struct.new_default $S) (data.drop $arm) (call $take)
//     (drop))
//   (func (export "tail")
//     (struct.new_default $S) (data.drop $arm) (return_call $hold))
//   (func (export "tail-indirect")
//     (struct.new_default $S) (data.drop $arm)
//     (return_call_indirect $f (type $T) (i32.const 0)))
//   (func (export "tail-ref")
//     (struct.new_default $S) (data.drop $arm)
//     (return_call_ref $T (ref.func $hold)))
//   (func (export "tail-import")
//     (struct.new_default $S) (data.drop $arm) (return_call $take))
//   (func (export "loop") (local $r anyref)
//     (local.set $r (struct.new_default $S))
//     (struct.new_default $S)
//     (struct.new_default $S) (data.drop $arm)
//     (loop (param anyref) (drop))
//     (drop))
//   (func (export "result")
//     (call $make) (loop) (drop))
//   (func (export "catch") (local $r anyref) (local $i i32)
//     (local.set $r (struct.new_default $S))
//     (ref.null any)
//     (loop $l (param anyref)
//       (drop)
//       (if (i32.eqz (local.get $i))
//         (then
//           (local.set $i (i32.const 1))
//           (try_table (catch $e $l) (call $throw))))))
//   (func (export "runtime")
//     (struct.new_default $S) (data.drop $arm)
//     (drop (struct.new_default $S))
//     (drop (array.new_default $A (i32.const 1)))
//     (drop (array.new_data $B $d (i32.const 0) (i32.const 1)))
//     (drop (array.new_elem $A $n (i32.const 0) (i32.const 1)))
//     (drop (table.grow $g (ref.null any) (i32.const 1)))
//     (drop (memory.atomic.wait32 (i32.const 0) (i32.const 1) (i64.const 0)))
//     (drop))
//   (func (export "leaf") (local $r anyref)
//     (local anyref anyref anyref anyref anyref anyref anyref anyref
//       anyref anyref anyref anyref anyref anyref anyref anyref anyref
//       anyref anyref anyref anyref anyref anyref anyref anyref anyref
//       anyref anyref anyref anyref anyref anyref anyref anyref anyref
//       anyref anyref anyref anyref anyref anyref anyref anyref anyref
//       anyref anyref anyref anyref anyref anyref anyref anyref anyref
//       anyref anyref anyref anyref anyref anyref anyref anyref anyref)
//       (local $i i32)
//     (local.set $r (struct.new_default $S))
//     (ref.i31 (local.get $i)) (ref.i31 (local.get $i)) (data.drop $arm)
//     (drop (struct.new_default $S))
//     (drop) (drop))
//   (func (export "array-new")
//     (struct.new_default $S) (data.drop $arm)
//     (drop (array.new $A (ref.null any) (i32.const 1)))
//     (drop))
//   (func (export "array-fixed")
//     (struct.new_default $S) (data.drop $arm)
//     (drop (array.new_fixed $A 1 (ref.null any)))
//     (drop))
//   (func (export "origin") (local $h (ref null $H))
//     (select (result anyref)
//       (struct.new_default $S) (ref.null any) (memory.size))
//     (block $l (result (ref $S))
//       (br_on_cast $l anyref (ref $S) (struct.new_default $S))
//       (unreachable))
//     (local.set $h (struct.new $H (struct.new_default $S)))
//     (struct.get $H 0 (local.get $h))
//     (local.set $h (ref.null $H))
//     (table.set $o (i32.const 0) (struct.new_default $S))
//     (table.get $o (i32.const 0))
//     (table.set $o (i32.const 0) (ref.null any))
//     (data.drop $arm) (call $leaf)
//     (drop) (drop) (drop) (drop))
//   (func (export "if-param") (local $z i32)
//     (struct.new_default $S)
//     (if (param anyref) (local.get $z)
//       (then
//         (if (param anyref) (result anyref) (local.get $z)
//           (then (drop) (drop (struct.new_default $S)) (unreachable))
//           (else))
//         (drop))
//       (else (data.drop $arm) (call $leaf) (drop))))
//   (func (export "block-result") (local $z i32)
//     (block $a (result anyref)
//       (drop
//         (block $b (result anyref)
//           (struct.new_default $S)
//           (br_if $a (i32.eqz (local.get $z)))
//           (br_if $b (local.get $z))
//           (drop) (drop (struct.new_default $S)) (unreachable)))
//       (unreachable))
//     (data.drop $arm) (call $leaf) (drop))
//   (func (export "merge-branch") (local $r anyref) (local $z i32)
//     (local.set $r (struct.new_default $S))
//     (local.set $z (i32.const 1))
//     (block (result anyref)
//       (br_if 0 (struct.new_default $S) (local.get $z))
//       (drop) (local.get $r))
//     (data.drop $arm) (call $leaf) (drop))
//   (func (export "merge-end") (local $r anyref) (local $z i32)
//     (local.set $r (struct.new_default $S))
//     (block (result anyref)
//       (br_if 0 (local.get $r) (local.get $z))
//       (drop) (struct.new_default $S))
//     (data.drop $arm) (call $leaf) (drop))
//   (func (export "catch-pair") (local $r anyref)
//     (local.tee $r (struct.new_default $S))
//     (block $h (param anyref) (result anyref anyref)
//       (try_table (param anyref) (catch $p $h)
//         (call $leaf) (drop) (call $throw-pair))
//       (unreachable))
//     (data.drop $arm) (call $leaf)
//     (ref.cast (ref $S)) (struct.get $S 0) (i32.const 2) (i32.ne)
//     (if (then (unreachable)))
//     (drop))
//   (func (export "dropped") (local $r anyref)
//     (local.set $r (struct.new_default $S))
//     (local.set $r (ref.null any))
//     (data.drop $arm) (call $leaf))
//   (func (export "nested")
//     (struct.new_default $S) (call $run) (drop))
//   (func (export "trap")
//     (struct.new_default $S) (data.drop $arm) (call $abort) (drop))
//   (func $abort (unreachable)))
const std::array<Byte, 1225> SiteWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x2e, 0x0b, 0x5f,
    0x01, 0x7f, 0x00, 0x5e, 0x6e, 0x01, 0x5e, 0x78, 0x00, 0x60, 0x00, 0x00,
    0x60, 0x01, 0x6e, 0x00, 0x60, 0x01, 0x6e, 0x00, 0x5f, 0x01, 0x6e, 0x00,
    0x60, 0x02, 0x6e, 0x6e, 0x00, 0x60, 0x00, 0x01, 0x6e, 0x60, 0x01, 0x6e,
    0x01, 0x6e, 0x60, 0x01, 0x6e, 0x02, 0x6e, 0x6e, 0x02, 0x18, 0x02, 0x04,
    0x68, 0x6f, 0x73, 0x74, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x03, 0x04, 0x68,
    0x6f, 0x73, 0x74, 0x04, 0x74, 0x61, 0x6b, 0x65, 0x00, 0x04, 0x03, 0x22,
    0x21, 0x03, 0x04, 0x08, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03,
    0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03,
    0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x04, 0x0b,
    0x03, 0x70, 0x01, 0x02, 0x02, 0x6e, 0x00, 0x00, 0x6e, 0x00, 0x01, 0x05,
    0x04, 0x01, 0x03, 0x01, 0x01, 0x0d, 0x05, 0x02, 0x00, 0x04, 0x00, 0x07,
    0x07, 0xa7, 0x02, 0x1b, 0x04, 0x63, 0x61, 0x6c, 0x6c, 0x00, 0x07, 0x08,
    0x69, 0x6e, 0x64, 0x69, 0x72, 0x65, 0x63, 0x74, 0x00, 0x08, 0x03, 0x72,
    0x65, 0x66, 0x00, 0x09, 0x0e, 0x69, 0x6e, 0x64, 0x69, 0x72, 0x65, 0x63,
    0x74, 0x2d, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00, 0x0a, 0x0d, 0x69, 0x6e,
    0x64, 0x69, 0x72, 0x65, 0x63, 0x74, 0x2d, 0x74, 0x79, 0x70, 0x65, 0x00,
    0x0b, 0x09, 0x72, 0x65, 0x66, 0x2d, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00,
    0x0c, 0x06, 0x69, 0x6d, 0x70, 0x6f, 0x72, 0x74, 0x00, 0x0d, 0x04, 0x74,
    0x61, 0x69, 0x6c, 0x00, 0x0e, 0x0d, 0x74, 0x61, 0x69, 0x6c, 0x2d, 0x69,
    0x6e, 0x64, 0x69, 0x72, 0x65, 0x63, 0x74, 0x00, 0x0f, 0x08, 0x74, 0x61,
    0x69, 0x6c, 0x2d, 0x72, 0x65, 0x66, 0x00, 0x10, 0x0b, 0x74, 0x61, 0x69,
    0x6c, 0x2d, 0x69, 0x6d, 0x70, 0x6f, 0x72, 0x74, 0x00, 0x11, 0x04, 0x6c,
    0x6f, 0x6f, 0x70, 0x00, 0x12, 0x06, 0x72, 0x65, 0x73, 0x75, 0x6c, 0x74,
    0x00, 0x13, 0x05, 0x63, 0x61, 0x74, 0x63, 0x68, 0x00, 0x14, 0x07, 0x72,
    0x75, 0x6e, 0x74, 0x69, 0x6d, 0x65, 0x00, 0x15, 0x04, 0x6c, 0x65, 0x61,
    0x66, 0x00, 0x16, 0x09, 0x61, 0x72, 0x72, 0x61, 0x79, 0x2d, 0x6e, 0x65,
    0x77, 0x00, 0x17, 0x0b, 0x61, 0x72, 0x72, 0x61, 0x79, 0x2d, 0x66, 0x69,
    0x78, 0x65, 0x64, 0x00, 0x18, 0x06, 0x6f, 0x72, 0x69, 0x67, 0x69, 0x6e,
    0x00, 0x19, 0x08, 0x69, 0x66, 0x2d, 0x70, 0x61, 0x72, 0x61, 0x6d, 0x00,
    0x1a, 0x0c, 0x62, 0x6c, 0x6f, 0x63, 0x6b, 0x2d, 0x72, 0x65, 0x73, 0x75,
    0x6c, 0x74, 0x00, 0x1b, 0x0c, 0x6d, 0x65, 0x72, 0x67, 0x65, 0x2d, 0x62,
    0x72, 0x61, 0x6e, 0x63, 0x68, 0x00, 0x1c, 0x09, 0x6d, 0x65, 0x72, 0x67,
    0x65, 0x2d, 0x65, 0x6e, 0x64, 0x00, 0x1d, 0x0a, 0x63, 0x61, 0x74, 0x63,
    0x68, 0x2d, 0x70, 0x61, 0x69, 0x72, 0x00, 0x1e, 0x07, 0x64, 0x72, 0x6f,
    0x70, 0x70, 0x65, 0x64, 0x00, 0x1f, 0x06, 0x6e, 0x65, 0x73, 0x74, 0x65,
    0x64, 0x00, 0x20, 0x04, 0x74, 0x72, 0x61, 0x70, 0x00, 0x21, 0x09, 0x12,
    0x02, 0x04, 0x41, 0x00, 0x0b, 0x02, 0xd2, 0x03, 0x0b, 0xd2, 0x01, 0x0b,
    0x05, 0x6e, 0x01, 0xd0, 0x6e, 0x0b, 0x0c, 0x01, 0x02, 0x0a, 0xed, 0x05,
    0x21, 0x02, 0x00, 0x0b, 0x02, 0x00, 0x0b, 0x08, 0x00, 0xfb, 0x01, 0x00,
    0xfc, 0x09, 0x00, 0x0b, 0x0a, 0x00, 0xfb, 0x01, 0x00, 0xfc, 0x09, 0x00,
    0x08, 0x00, 0x0b, 0x0e, 0x00, 0x41, 0x01, 0xfb, 0x00, 0x00, 0x41, 0x02,
    0xfb, 0x00, 0x00, 0x08, 0x01, 0x0b, 0x15, 0x01, 0x01, 0x6e, 0xfb, 0x01,
    0x00, 0x21, 0x00, 0xfb, 0x01, 0x00, 0xfb, 0x01, 0x00, 0xfc, 0x09, 0x00,
    0x10, 0x03, 0x1a, 0x0b, 0x18, 0x01, 0x01, 0x6e, 0xfb, 0x01, 0x00, 0x21,
    0x00, 0xfb, 0x01, 0x00, 0xfb, 0x01, 0x00, 0xfc, 0x09, 0x00, 0x41, 0x01,
    0x11, 0x04, 0x00, 0x1a, 0x0b, 0x17, 0x01, 0x01, 0x6e, 0xfb, 0x01, 0x00,
    0x21, 0x00, 0xfb, 0x01, 0x00, 0xfb, 0x01, 0x00, 0xfc, 0x09, 0x00, 0xd2,
    0x01, 0x14, 0x04, 0x1a, 0x0b, 0x18, 0x01, 0x01, 0x6e, 0xfb, 0x01, 0x00,
    0x21, 0x00, 0xfb, 0x01, 0x00, 0xfb, 0x01, 0x00, 0xfc, 0x09, 0x00, 0x41,
    0x00, 0x11, 0x04, 0x00, 0x1a, 0x0b, 0x18, 0x01, 0x01, 0x6e, 0xfb, 0x01,
    0x00, 0x21, 0x00, 0xfb, 0x01, 0x00, 0xfb, 0x01, 0x00, 0xfc, 0x09, 0x00,
    0x41, 0x00, 0x11, 0x05, 0x00, 0x1a, 0x0b, 0x17, 0x01, 0x01, 0x6e, 0xfb,
    0x01, 0x00, 0x21, 0x00, 0xfb, 0x01, 0x00, 0xfb, 0x01, 0x00, 0xfc, 0x09,
    0x00, 0xd2, 0x03, 0x14, 0x04, 0x1a, 0x0b, 0x15, 0x01, 0x01, 0x6e, 0xfb,
    0x01, 0x00, 0x21, 0x00, 0xfb, 0x01, 0x00, 0xfb, 0x01, 0x00, 0xfc, 0x09,
    0x00, 0x10, 0x01, 0x1a, 0x0b, 0x0a, 0x00, 0xfb, 0x01, 0x00, 0xfc, 0x09,
    0x00, 0x12, 0x03, 0x0b, 0x0d, 0x00, 0xfb, 0x01, 0x00, 0xfc, 0x09, 0x00,
    0x41, 0x00, 0x13, 0x04, 0x00, 0x0b, 0x0c, 0x00, 0xfb, 0x01, 0x00, 0xfc,
    0x09, 0x00, 0xd2, 0x03, 0x15, 0x04, 0x0b, 0x0a, 0x00, 0xfb, 0x01, 0x00,
    0xfc, 0x09, 0x00, 0x12, 0x01, 0x0b, 0x17, 0x01, 0x01, 0x6e, 0xfb, 0x01,
    0x00, 0x21, 0x00, 0xfb, 0x01, 0x00, 0xfb, 0x01, 0x00, 0xfc, 0x09, 0x00,
    0x03, 0x04, 0x1a, 0x0b, 0x1a, 0x0b, 0x08, 0x00, 0x10, 0x04, 0x03, 0x40,
    0x0b, 0x1a, 0x0b, 0x24, 0x02, 0x01, 0x6e, 0x01, 0x7f, 0xfb, 0x01, 0x00,
    0x21, 0x00, 0xd0, 0x6e, 0x03, 0x04, 0x1a, 0x20, 0x01, 0x45, 0x04, 0x40,
    0x41, 0x01, 0x21, 0x01, 0x1f, 0x40, 0x01, 0x00, 0x00, 0x01, 0x10, 0x05,
    0x0b, 0x0b, 0x0b, 0x0b, 0x38, 0x00, 0xfb, 0x01, 0x00, 0xfc, 0x09, 0x00,
    0xfb, 0x01, 0x00, 0x1a, 0x41, 0x01, 0xfb, 0x07, 0x01, 0x1a, 0x41, 0x00,
    0x41, 0x01, 0xfb, 0x09, 0x02, 0x01, 0x1a, 0x41, 0x00, 0x41, 0x01, 0xfb,
    0x0a, 0x01, 0x01, 0x1a, 0xd0, 0x6e, 0x41, 0x01, 0xfc, 0x0f, 0x01, 0x1a,
    0x41, 0x00, 0x41, 0x01, 0x42, 0x00, 0xfe, 0x01, 0x02, 0x00, 0x1a, 0x1a,
    0x0b, 0x1c, 0x02, 0x3f, 0x6e, 0x01, 0x7f, 0xfb, 0x01, 0x00, 0x21, 0x00,
    0x20, 0x3f, 0xfb, 0x1c, 0x20, 0x3f, 0xfb, 0x1c, 0xfc, 0x09, 0x00, 0xfb,
    0x01, 0x00, 0x1a, 0x1a, 0x1a, 0x0b, 0x11, 0x00, 0xfb, 0x01, 0x00, 0xfc,
    0x09, 0x00, 0xd0, 0x6e, 0x41, 0x01, 0xfb, 0x06, 0x01, 0x1a, 0x1a, 0x0b,
    0x10, 0x00, 0xfb, 0x01, 0x00, 0xfc, 0x09, 0x00, 0xd0, 0x6e, 0xfb, 0x08,
    0x01, 0x01, 0x1a, 0x1a, 0x0b, 0x49, 0x01, 0x01, 0x63, 0x06, 0xfb, 0x01,
    0x00, 0xd0, 0x6e, 0x3f, 0x00, 0x1c, 0x01, 0x6e, 0x02, 0x64, 0x00, 0xfb,
    0x01, 0x00, 0xfb, 0x18, 0x01, 0x00, 0x6e, 0x00, 0x00, 0x0b, 0xfb, 0x01,
    0x00, 0xfb, 0x00, 0x06, 0x21, 0x00, 0x20, 0x00, 0xfb, 0x02, 0x06, 0x00,
    0xd0, 0x06, 0x21, 0x00, 0x41, 0x00, 0xfb, 0x01, 0x00, 0x26, 0x02, 0x41,
    0x00, 0x25, 0x02, 0x41, 0x00, 0xd0, 0x6e, 0x26, 0x02, 0xfc, 0x09, 0x00,
    0x10, 0x02, 0x1a, 0x1a, 0x1a, 0x1a, 0x0b, 0x20, 0x01, 0x01, 0x7f, 0xfb,
    0x01, 0x00, 0x20, 0x00, 0x04, 0x04, 0x20, 0x00, 0x04, 0x09, 0x1a, 0xfb,
    0x01, 0x00, 0x1a, 0x00, 0x05, 0x0b, 0x1a, 0x05, 0xfc, 0x09, 0x00, 0x10,
    0x02, 0x1a, 0x0b, 0x0b, 0x24, 0x01, 0x01, 0x7f, 0x02, 0x6e, 0x02, 0x6e,
    0xfb, 0x01, 0x00, 0x20, 0x00, 0x45, 0x0d, 0x01, 0x20, 0x00, 0x0d, 0x00,
    0x1a, 0xfb, 0x01, 0x00, 0x1a, 0x00, 0x0b, 0x1a, 0x00, 0x0b, 0xfc, 0x09,
    0x00, 0x10, 0x02, 0x1a, 0x0b, 0x22, 0x02, 0x01, 0x6e, 0x01, 0x7f, 0xfb,
    0x01, 0x00, 0x21, 0x00, 0x41, 0x01, 0x21, 0x01, 0x02, 0x6e, 0xfb, 0x01,
    0x00, 0x20, 0x01, 0x0d, 0x00, 0x1a, 0x20, 0x00, 0x0b, 0xfc, 0x09, 0x00,
    0x10, 0x02, 0x1a, 0x0b, 0x1e, 0x02, 0x01, 0x6e, 0x01, 0x7f, 0xfb, 0x01,
    0x00, 0x21, 0x00, 0x02, 0x6e, 0x20, 0x00, 0x20, 0x01, 0x0d, 0x00, 0x1a,
    0xfb, 0x01, 0x00, 0x0b, 0xfc, 0x09, 0x00, 0x10, 0x02, 0x1a, 0x0b, 0x2d,
    0x01, 0x01, 0x6e, 0xfb, 0x01, 0x00, 0x22, 0x00, 0x02, 0x0a, 0x1f, 0x04,
    0x01, 0x00, 0x01, 0x00, 0x10, 0x02, 0x1a, 0x10, 0x06, 0x0b, 0x00, 0x0b,
    0xfc, 0x09, 0x00, 0x10, 0x02, 0xfb, 0x16, 0x00, 0xfb, 0x02, 0x00, 0x00,
    0x41, 0x02, 0x47, 0x04, 0x40, 0x00, 0x0b, 0x1a, 0x0b, 0x12, 0x01, 0x01,
    0x6e, 0xfb, 0x01, 0x00, 0x21, 0x00, 0xd0, 0x6e, 0x21, 0x00, 0xfc, 0x09,
    0x00, 0x10, 0x02, 0x0b, 0x08, 0x00, 0xfb, 0x01, 0x00, 0x10, 0x00, 0x1a,
    0x0b, 0x0b, 0x00, 0xfb, 0x01, 0x00, 0xfc, 0x09, 0x00, 0x10, 0x22, 0x1a,
    0x0b, 0x03, 0x00, 0x00, 0x0b, 0x0b, 0x06, 0x02, 0x01, 0x00, 0x01, 0x01,
    0x61};

// Runs one cycle at a site of compiled code, and then looks at the objects that
// compiled code made.
struct Site {
  // The intrinsic of the site, or `kIntrinsicMax` for the host function.
  Intrinsics Target;
  ShadowHead *Head = nullptr;
  bool IsArmed = false;
  // The objects before the cycle, in their order.
  std::vector<uint64_t> Objects;
  // Number of the cycles.
  uint32_t Cycles = 0;
  // Number of the live objects and of the frames on the list at the cycle.
  size_t Live = 0, Frames = 0;

  void arm() {
    IsArmed = true;
    if (Target == Intrinsics::kGCSafepoint) {
      GCAccess::requestCycle(getController());
    }
  }
  size_t countLive() const {
    return static_cast<size_t>(
        std::count_if(Objects.begin(), Objects.end(), [](uint64_t Word) {
          return Runtime::RefHeap::getGlobal()->isLiveObject(Word);
        }));
  }
  void enter(Intrinsics Index) {
    if (!IsArmed || Index != Target) {
      return;
    }
    if (Target != Intrinsics::kGCSafepoint) {
      EXPECT_TRUE(GCAccess::runCycle(getController()));
      leave(Index);
    }
  }
  // The safepoint itself runs the requested cycle.
  void leave(Intrinsics Index) {
    if (!IsArmed || Index != Target) {
      return;
    }
    IsArmed = false;
    ++Cycles;
    EXPECT_FALSE(getController().isCycleRequested());
    Live = countLive();
    Frames = 0;
    for (const auto *F = Head->load(); F != nullptr; F = F->Prev) {
      ++Frames;
    }
  }
};
Site *CurrentSite = nullptr;

// Puts the site before an intrinsic.
template <Intrinsics Index, typename T> struct SiteProxy;
template <Intrinsics Index, typename RetT, typename... ArgsT>
struct SiteProxy<Index, RetT(ArgsT...)> {
  static RetT call(ArgsT... Args) {
    auto *const Proxy = reinterpret_cast<RetT (*)(ArgsT...)>(
        Executor::Executor::Intrinsics[static_cast<uint32_t>(Index)]);
    CurrentSite->enter(Index);
    if constexpr (Index == Intrinsics::kGCSafepoint) {
      Proxy(Args...);
      CurrentSite->leave(Index);
    } else if constexpr (Index == Intrinsics::kStructNew) {
      const uint64_t Word = Proxy(Args...);
      if (!CurrentSite->IsArmed && CurrentSite->Cycles == 0) {
        CurrentSite->Objects.push_back(Word);
      }
      return Word;
    } else if constexpr (Index == Intrinsics::kDataDrop) {
      CurrentSite->arm();
    } else {
      return Proxy(Args...);
    }
  }
};

const Executable::IntrinsicsTable &getSiteTable() {
  static Executable::IntrinsicsTable Table;
  std::copy(std::begin(Executor::Executor::Intrinsics),
            std::end(Executor::Executor::Intrinsics), std::begin(Table));
#define SITE(NAME, ...)                                                        \
  Table[static_cast<uint32_t>(Intrinsics::NAME)] = reinterpret_cast<void *>(   \
      &SiteProxy<Intrinsics::NAME, __VA_ARGS__>::call)
  SITE(kCall, void(void *, uint32_t, void *, void *));
  SITE(kCallIndirect,
       void(void *, uint32_t, uint32_t, uint64_t, void *, void *));
  SITE(kCallRef, void(void *, uint32_t, uint64_t, void *, void *));
  SITE(kStructNew, uint64_t(void *, uint32_t, void *, uint32_t));
  SITE(kArrayNew, uint64_t(void *, uint32_t, uint32_t, void *, uint32_t));
  SITE(kArrayNewData, uint64_t(void *, uint32_t, uint32_t, uint32_t, uint32_t));
  SITE(kArrayNewElem, uint64_t(void *, uint32_t, uint32_t, uint32_t, uint32_t));
  SITE(kTableGrow, uint64_t(void *, uint32_t, uint64_t, uint64_t));
  SITE(kDataDrop, void(void *, uint32_t));
  SITE(kMemAtomicWait,
       uint64_t(void *, uint32_t, uint64_t, uint64_t, int64_t, uint32_t));
  SITE(kTableGetFuncSymbol,
       void *(void *, uint32_t, uint32_t, uint64_t, void *));
  SITE(kRefGetFuncSymbol, void *(void *, uint32_t, uint64_t, void *));
  SITE(kFuncGetFuncSymbol, void *(void *, uint32_t));
  SITE(kCatchPop, void(void *, void *, uint32_t, uint32_t, void *));
  SITE(kGCSafepoint, void());
#undef SITE
  return Table;
}

// Host function that calls a function of the test.
class CallTest : public Runtime::HostFunctionBase {
public:
  CallTest(std::vector<ValType> Params, std::function<void()> F)
      : HostFunctionBase(0), Func(std::move(F)) {
    DefType.getCompositeType().getFuncType().getParamTypes() =
        std::move(Params);
  }
  Expect<void> run(const Runtime::CallingFrame &, Span<const ValVariant>,
                   Span<ValVariant>) override {
    Func();
    return {};
  }

private:
  std::function<void()> Func;
};

// An executor with a compiled instance of `SiteWasm`. Each function has
// `Unused` more locals with a reference type.
class SiteRunner {
public:
  SiteRunner(OptimizationLevel Level, bool IsLazy, uint32_t Unused = 0) {
    Configure Conf;
    Conf.addProposal(Proposal::Threads);
    Conf.getCompilerConfigure().setOptimizationLevel(Level);
    if (IsLazy) {
      Conf.getRuntimeConfigure().setRunMode(RunMode::LazyJIT);
    }
    Loader::Loader Load(Conf, &Executor::Executor::Intrinsics);
    Mod = *Load.parseModule(SiteWasm);
    if (Unused > 0) {
      for (auto &Code : Mod->getCodeSection().getContent()) {
        Code.getLocals().emplace_back(
            Unused, ValType(TypeCode::RefNull, TypeCode::AnyRef));
      }
    }
    EXPECT_TRUE(Validator::Validator(Conf).validate(*Mod));
    EXPECT_TRUE(Load.loadExecutable(
        *Mod, *LLVM::JIT(Conf).load(*LLVM::Compiler(Conf).compile(
                  *Mod, LLVM::Compiler::Consumer::JIT))));
    // The loader binds the image to the table of the process, so the sites go
    // in after the load.
    *Mod->getSymbol() = &getSiteTable();
    Host.addHostFunc("run", std::make_unique<CallTest>(std::vector<ValType>{},
                                                       [this] { Run(); }));
    Host.addHostFunc(
        "take",
        std::make_unique<CallTest>(
            std::vector<ValType>{ValType(TypeCode::RefNull, TypeCode::AnyRef)},
            [] { CurrentSite->enter(Intrinsics::kIntrinsicMax); }));
    EXPECT_TRUE(Ex.registerModule(Store, Host));
    Inst = *Ex.instantiateModule(Store, *Mod);
  }

  bool invoke(std::string_view Name) {
    const auto *const Func = Inst->findFuncExports(Name);
    EXPECT_TRUE(Func->isCompiledFunction());
    return Ex.invoke(Func, {}, {}).has_value();
  }

  // Run an export with a cycle at `Target`. The cycle finds `Live` of the
  // objects and `Frames` frames. After the call, nothing keeps the objects.
  void expectSite(std::string_view Name, Intrinsics Target, size_t Live,
                  size_t Frames, bool Returns = true) {
    SCOPED_TRACE(std::string(Name) + " " +
                 std::to_string(static_cast<uint32_t>(Target)));
    std::vector<ValVariant> Stack;
    const GC::Registration Reg(getController(), Stack, nullptr);
    Site Here;
    Here.Target = Target;
    Here.Head = &Reg.getShadowHead();
    CurrentSite = &Here;
    EXPECT_EQ(invoke(Name), Returns);
    EXPECT_EQ(Here.Cycles, 1U);
    EXPECT_EQ(Here.Live, Live);
    EXPECT_EQ(Here.Frames, Frames);
    EXPECT_EQ(Here.Head->load(), nullptr);
    EXPECT_TRUE(GCAccess::runCycle(getController()));
    EXPECT_EQ(Here.countLive(), 0U);
    CurrentSite = nullptr;
  }

  std::function<void()> Run = [] {};

private:
  Executor::Executor Ex{Configure()};
  Runtime::StoreManager Store;
  std::unique_ptr<AST::Module> Mod;
  Runtime::Instance::ModuleInstance Host{"host"};
  std::unique_ptr<Runtime::Instance::ModuleInstance> Inst;
};

// Call `F` with a runner for each kind of code. With many reference locals, the
// code writes each reference to its slot once, and not before each call. The
// second number of locals lets the first frames of a function store them.
template <typename Fn> void forEachCode(Fn &&F) {
  for (const uint32_t Unused : {0U, 100U, 1000U}) {
    SCOPED_TRACE(Unused);
    for (const auto Level : {OptimizationLevel::O0, OptimizationLevel::O2,
                             OptimizationLevel::O3}) {
      SCOPED_TRACE(static_cast<uint32_t>(Level));
      SiteRunner Runner(Level, false, Unused);
      F(Runner);
    }
    SCOPED_TRACE("lazy");
    SiteRunner Runner(OptimizationLevel::O2, true, Unused);
    F(Runner);
  }
}

TEST(GCShadowTest, PollKeepsReferences) {
  // Test a cycle at a safepoint poll of compiled code.
  //
  //   1.  At the entry of the callee of each kind of call: a local and an
  //       operand of the caller, and the parameter of the callee. A call with
  //       another index for the type of the callee takes the slow path.
  //   2.  At the entry of the callee of each kind of return call: the
  //       parameter. The frame of the caller is gone.
  //   3.  At a loop: a local, an operand outside of the loop, and the
  //       parameter of the loop.
  //   4.  At a loop: the result of a call.
  //   5.  At a loop that is the label of a catch clause: a local and the
  //       payload. The frame of the callee that threw is gone.
  //   6.  A local that code set to null keeps nothing.
  //   7.  The argument of an else arm, and a block result that only one branch
  //       gives. Code before, which does not run, puts another reference and
  //       then the same one at that place on the stack.
  //   8.  The two references of a catch. The body of the try_table first gives
  //       its argument a root.
  //   9.  The results of select, br_on_cast, struct.get, and table.get, when
  //       nothing else keeps the objects.
  //   10. A block result from a branch and from the end of the block, when
  //       only the result keeps the object. One export takes each edge.
  static constexpr auto Poll = Intrinsics::kGCSafepoint;
  forEachCode([](SiteRunner &R) {
    // 1.
    R.expectSite("call", Poll, 3, 2);
    R.expectSite("indirect-local", Poll, 3, 2);
    R.expectSite("indirect-type", Poll, 3, 2);
    R.expectSite("ref-local", Poll, 3, 2);
    // 2.
    R.expectSite("tail", Poll, 1, 1);
    R.expectSite("tail-indirect", Poll, 1, 1);
    R.expectSite("tail-ref", Poll, 1, 1);
    // 3.
    R.expectSite("loop", Poll, 3, 1);
    // 4.
    R.expectSite("result", Poll, 1, 1);
    // 5.
    R.expectSite("catch", Poll, 2, 1);
    // 6.
    R.expectSite("dropped", Poll, 0, 1);
    // 7.
    R.expectSite("if-param", Poll, 1, 1);
    R.expectSite("block-result", Poll, 1, 1);
    // 8.
    R.expectSite("catch-pair", Poll, 3, 1);
    // 9.
    R.expectSite("origin", Poll, 4, 1);
    // 10.
    R.expectSite("merge-branch", Poll, 2, 1);
    R.expectSite("merge-end", Poll, 2, 1);
  });
}

TEST(GCShadowTest, RuntimeCallKeepsReferences) {
  // Test a cycle in the runtime functions that compiled code calls.
  //
  //   1.  In an allocation, a table.grow, an atomic wait, and the start of a
  //       catch clause: the references of the caller. Also in a function
  //       without a stack check, for a local that it set before its frames
  //       gave each reference a slot.
  //   2.  In the search for the code of a callee: also the arguments.
  //   3.  In the call of a callee with no code: the references of the caller.
  //       The runtime function keeps the arguments before its own safepoints.
  forEachCode([](SiteRunner &R) {
    // 1.
    for (const auto Target :
         {Intrinsics::kStructNew, Intrinsics::kArrayNew,
          Intrinsics::kArrayNewData, Intrinsics::kArrayNewElem,
          Intrinsics::kTableGrow, Intrinsics::kMemAtomicWait}) {
      R.expectSite("runtime", Target, 1, 1);
    }
    R.expectSite("array-new", Intrinsics::kArrayNew, 1, 1);
    R.expectSite("array-fixed", Intrinsics::kArrayNew, 1, 1);
    R.expectSite("catch", Intrinsics::kCatchPop, 2, 1);
    R.expectSite("leaf", Intrinsics::kStructNew, 1, 1);

    // 2.
    R.expectSite("indirect", Intrinsics::kTableGetFuncSymbol, 3, 1);
    R.expectSite("ref", Intrinsics::kRefGetFuncSymbol, 3, 1);
    R.expectSite("tail-indirect", Intrinsics::kTableGetFuncSymbol, 1, 1);
    R.expectSite("tail-ref", Intrinsics::kRefGetFuncSymbol, 1, 1);
    R.expectSite("tail-import", Intrinsics::kRefGetFuncSymbol, 1, 1);

    // 3.
    R.expectSite("indirect", Intrinsics::kCallIndirect, 2, 1);
    R.expectSite("ref", Intrinsics::kCallRef, 2, 1);
    R.expectSite("import", Intrinsics::kCall, 2, 1);
  });

  // 2. The code that asks for a local function has the lazy mode. It keeps the
  // answer.
  for (const auto &[Name, Live] :
       {std::pair{"call"sv, 3U}, std::pair{"tail"sv, 1U}}) {
    SiteRunner R(OptimizationLevel::O2, true);
    R.expectSite(Name, Intrinsics::kFuncGetFuncSymbol, Live, 1);
  }
}

TEST(GCShadowTest, HostCallKeepsReferences) {
  // Test a cycle in a host function that compiled code called.
  //
  //   1.  A local, an operand, and the argument stay for each kind of call,
  //       and the argument for a return call.
  //   2.  Both calls keep their references if the host function calls compiled
  //       code again.
  //   3.  A trap in an inner call takes the frame of the caller off the list.
  static constexpr auto Host = Intrinsics::kIntrinsicMax;
  forEachCode([](SiteRunner &R) {
    // 1.
    for (const auto Name : {"import"sv, "indirect"sv, "ref"sv}) {
      R.expectSite(Name, Host, 3, 1);
    }
    R.expectSite("tail-import", Host, 1, 0);

    // 2.
    R.Run = [&R] { EXPECT_TRUE(R.invoke("call")); };
    R.expectSite("nested", Intrinsics::kGCSafepoint, 4, 3);

    // 3.
    R.expectSite("trap", Intrinsics::kGCSafepoint, 1, 1, false);
  });
}

#endif

// (module
//   (type $Node (struct (field (mut i32)) (field (mut anyref))))
//   (import "host" "make" (func $make (result anyref)))
//   (import "host" "hold" (func $hold))
//   (import "host" "release" (func $release))
//   (import "host" "collect" (func $collect))
//   (import "host" "offset" (func $offset (result i64)))
//   (func (export "is-null") (result i32)
//     (call $make) (call $hold) (ref.is_null) (call $release))
//   (func (export "test") (result i32)
//     (call $make) (call $hold) (ref.test (ref $Node)) (call $release))
//   (func (export "wide") (result i32)
//     (i64x2.replace_lane 1 (i64x2.splat (call $offset)) (i64.const 1))
//     (call $collect)
//     (i32x4.extract_lane 2))
//   (func (export "narrow") (result i64)
//     (call $offset) (call $collect))
//   (func (export "operand") (result i32)
//     (struct.new $Node (i32.const 5) (ref.null any))
//     (call $collect)
//     (struct.get $Node 0)))
const std::array<Byte, 222> ShadowWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x16, 0x05, 0x5f,
    0x02, 0x7f, 0x01, 0x6e, 0x01, 0x60, 0x00, 0x01, 0x6e, 0x60, 0x00, 0x00,
    0x60, 0x00, 0x01, 0x7f, 0x60, 0x00, 0x01, 0x7e, 0x02, 0x45, 0x05, 0x04,
    0x68, 0x6f, 0x73, 0x74, 0x04, 0x6d, 0x61, 0x6b, 0x65, 0x00, 0x01, 0x04,
    0x68, 0x6f, 0x73, 0x74, 0x04, 0x68, 0x6f, 0x6c, 0x64, 0x00, 0x02, 0x04,
    0x68, 0x6f, 0x73, 0x74, 0x07, 0x72, 0x65, 0x6c, 0x65, 0x61, 0x73, 0x65,
    0x00, 0x02, 0x04, 0x68, 0x6f, 0x73, 0x74, 0x07, 0x63, 0x6f, 0x6c, 0x6c,
    0x65, 0x63, 0x74, 0x00, 0x02, 0x04, 0x68, 0x6f, 0x73, 0x74, 0x06, 0x6f,
    0x66, 0x66, 0x73, 0x65, 0x74, 0x00, 0x04, 0x03, 0x06, 0x05, 0x03, 0x03,
    0x03, 0x04, 0x03, 0x07, 0x2c, 0x05, 0x07, 0x69, 0x73, 0x2d, 0x6e, 0x75,
    0x6c, 0x6c, 0x00, 0x05, 0x04, 0x74, 0x65, 0x73, 0x74, 0x00, 0x06, 0x04,
    0x77, 0x69, 0x64, 0x65, 0x00, 0x07, 0x06, 0x6e, 0x61, 0x72, 0x72, 0x6f,
    0x77, 0x00, 0x08, 0x07, 0x6f, 0x70, 0x65, 0x72, 0x61, 0x6e, 0x64, 0x00,
    0x09, 0x0a, 0x3f, 0x05, 0x09, 0x00, 0x10, 0x00, 0x10, 0x01, 0xd1, 0x10,
    0x02, 0x0b, 0x0b, 0x00, 0x10, 0x00, 0x10, 0x01, 0xfb, 0x14, 0x00, 0x10,
    0x02, 0x0b, 0x10, 0x00, 0x10, 0x04, 0xfd, 0x12, 0x42, 0x01, 0xfd, 0x1e,
    0x01, 0x10, 0x03, 0xfd, 0x1b, 0x02, 0x0b, 0x06, 0x00, 0x10, 0x04, 0x10,
    0x03, 0x0b, 0x0f, 0x00, 0x41, 0x05, 0xd0, 0x6e, 0xfb, 0x00, 0x00, 0x10,
    0x03, 0xfb, 0x02, 0x00, 0x00, 0x0b};

TEST(GCShadowTest, NumericConversionDuringMarking) {
  // Test a reference that `ref.is_null` or `ref.test` turns into an `i32` in
  // place while a cycle marks. That cycle keeps the struct, which was a root
  // when it started, and the next one frees it.
  forEachEngine([](Engine E) {
    for (const auto Name : {"is-null"sv, "test"sv}) {
      SCOPED_TRACE(Name);
      ShadowRunner S(E);
      ASSERT_NE(S.R.instantiate(ShadowWasm), nullptr);
      const uint64_t Start = getSettledBytes();
      S.Made = newProcessNode(1);
      EXPECT_EQ(S.R.call(Name), Name == "test"sv ? 1U : 0U);
      EXPECT_TRUE(isLiveInProcess(S.Made.getOffset()));
      EXPECT_EQ(getSettledBytes(), Start);
    }
  });
}

TEST(GCShadowTest, WideValueIsNoRoot) {
  // Test a number that holds the word of a struct that nothing else reaches, as
  // an operand across a call that collects.
  //
  //   1.  A `v128` with the word in bytes 0 to 7 and a nonzero byte above them
  //       keeps nothing, on the value stack and in compiled code.
  //   2.  An `i64` with the word keeps the struct on the value stack of the
  //       interpreter, by the candidate rule, and nothing in compiled code.
  forEachEngine([](Engine E) {
    ShadowRunner S(E);
    ASSERT_NE(S.R.instantiate(ShadowWasm), nullptr);
    std::optional<bool> Kept;
    S.AfterCollect = [&] { Kept = isLiveInProcess(S.Wide.getOffset()); };

    // 1.
    S.Wide = newProcessNode(1);
    EXPECT_EQ(S.R.call("wide"), 1U);
    ASSERT_TRUE(Kept.has_value());
    EXPECT_FALSE(*Kept);

    // 2.
    Kept.reset();
    S.Wide = newProcessNode(2);
    const auto Res = S.R.invoke("narrow");
    ASSERT_TRUE(Res);
    EXPECT_EQ((*Res)[0].first.get<uint64_t>(), S.Wide.getOffset());
    ASSERT_TRUE(Kept.has_value());
    EXPECT_EQ(*Kept, E == Engine::Interpreter);
    EXPECT_TRUE(getProcessController().collect());
    EXPECT_FALSE(isLiveInProcess(S.Wide.getOffset()));
  });
}

TEST(GCShadowTest, OperandSurvivesCompiledCall) {
  // Test a new struct whose only reference is an operand across a call that
  // collects. It survives, and is freed after the function returns.
  forEachEngine([](Engine E) {
    ShadowRunner S(E);
    ASSERT_NE(S.R.instantiate(ShadowWasm), nullptr);
    const uint64_t Start = getSettledBytes();
    std::optional<uint64_t> During;
    S.AfterCollect = [&] {
      During = getProcessController().getAllocator().getLiveBytes();
    };
    EXPECT_EQ(S.R.call("operand"), 5U);
    ASSERT_TRUE(During.has_value());
    EXPECT_EQ(*During, Start + 64U);
    EXPECT_EQ(getSettledBytes(), Start);
  });
}

TEST(GCShadowTest, CompiledStoreRunsBarrier) {
  // Test `global.set` and `table.set` of guest code while a cycle marks. The
  // old values come to the slots after the cycle took the roots, so only the
  // barrier marks them, and the next cycle frees them.
  // (module
  //   (type $Node (struct (field i32) (field (mut anyref))))
  //   (type $Arr (array (mut anyref)))
  //   (global $g (export "g") (mut anyref) (ref.null any))
  //   (table $t (export "t") 1 anyref)
  //   (global $n (mut (ref null $Node)) (ref.null $Node))
  //   (global $a (mut (ref null $Arr)) (ref.null $Arr))
  //   (global $src (mut (ref null $Arr)) (ref.null $Arr))
  //   (elem $e anyref (ref.null any) (ref.null any) (ref.null any) (ref.null
  //   any)) (func (export "setup") (result anyref anyref)
  //     (global.set $n (struct.new $Node (i32.const 0) (ref.null any)))
  //     (global.set $a (array.new_default $Arr (i32.const 4)))
  //     (global.set $src (array.new_default $Arr (i32.const 4)))
  //     (global.get $n) (global.get $a))
  //   (func (export "global.set") (global.set $g (ref.null any)))
  //   (func (export "table.set") (table.set $t (i32.const 0) (ref.null any)))
  //   (func (export "struct.set")
  //     (struct.set $Node 1 (global.get $n) (ref.null any)))
  //   (func (export "array.set")
  //     (array.set $Arr (global.get $a) (i32.const 0) (ref.null any)))
  //   (func (export "array.fill")
  //     (array.fill $Arr (global.get $a) (i32.const 0) (ref.null any)
  //     (i32.const 4)))
  //   (func (export "array.copy")
  //     (array.copy $Arr $Arr (global.get $a) (i32.const 0) (global.get $src)
  //       (i32.const 0) (i32.const 4)))
  //   (func (export "array.init_elem")
  //     (array.init_elem $Arr $e (global.get $a) (i32.const 0) (i32.const 0)
  //       (i32.const 4))))
  const std::array<Byte, 320> BarrierWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x12, 0x04, 0x5f,
      0x02, 0x7f, 0x00, 0x6e, 0x01, 0x5e, 0x6e, 0x01, 0x60, 0x00, 0x02, 0x6e,
      0x6e, 0x60, 0x00, 0x00, 0x03, 0x09, 0x08, 0x02, 0x03, 0x03, 0x03, 0x03,
      0x03, 0x03, 0x03, 0x04, 0x04, 0x01, 0x6e, 0x00, 0x01, 0x06, 0x18, 0x04,
      0x6e, 0x01, 0xd0, 0x6e, 0x0b, 0x63, 0x00, 0x01, 0xd0, 0x00, 0x0b, 0x63,
      0x01, 0x01, 0xd0, 0x01, 0x0b, 0x63, 0x01, 0x01, 0xd0, 0x01, 0x0b, 0x07,
      0x6f, 0x0a, 0x01, 0x67, 0x03, 0x00, 0x01, 0x74, 0x01, 0x00, 0x05, 0x73,
      0x65, 0x74, 0x75, 0x70, 0x00, 0x00, 0x0a, 0x67, 0x6c, 0x6f, 0x62, 0x61,
      0x6c, 0x2e, 0x73, 0x65, 0x74, 0x00, 0x01, 0x09, 0x74, 0x61, 0x62, 0x6c,
      0x65, 0x2e, 0x73, 0x65, 0x74, 0x00, 0x02, 0x0a, 0x73, 0x74, 0x72, 0x75,
      0x63, 0x74, 0x2e, 0x73, 0x65, 0x74, 0x00, 0x03, 0x09, 0x61, 0x72, 0x72,
      0x61, 0x79, 0x2e, 0x73, 0x65, 0x74, 0x00, 0x04, 0x0a, 0x61, 0x72, 0x72,
      0x61, 0x79, 0x2e, 0x66, 0x69, 0x6c, 0x6c, 0x00, 0x05, 0x0a, 0x61, 0x72,
      0x72, 0x61, 0x79, 0x2e, 0x63, 0x6f, 0x70, 0x79, 0x00, 0x06, 0x0f, 0x61,
      0x72, 0x72, 0x61, 0x79, 0x2e, 0x69, 0x6e, 0x69, 0x74, 0x5f, 0x65, 0x6c,
      0x65, 0x6d, 0x00, 0x07, 0x09, 0x10, 0x01, 0x05, 0x6e, 0x04, 0xd0, 0x6e,
      0x0b, 0xd0, 0x6e, 0x0b, 0xd0, 0x6e, 0x0b, 0xd0, 0x6e, 0x0b, 0x0a, 0x74,
      0x08, 0x1d, 0x00, 0x41, 0x00, 0xd0, 0x6e, 0xfb, 0x00, 0x00, 0x24, 0x01,
      0x41, 0x04, 0xfb, 0x07, 0x01, 0x24, 0x02, 0x41, 0x04, 0xfb, 0x07, 0x01,
      0x24, 0x03, 0x23, 0x01, 0x23, 0x02, 0x0b, 0x06, 0x00, 0xd0, 0x6e, 0x24,
      0x00, 0x0b, 0x08, 0x00, 0x41, 0x00, 0xd0, 0x6e, 0x26, 0x00, 0x0b, 0x0a,
      0x00, 0x23, 0x01, 0xd0, 0x6e, 0xfb, 0x05, 0x00, 0x01, 0x0b, 0x0b, 0x00,
      0x23, 0x02, 0x41, 0x00, 0xd0, 0x6e, 0xfb, 0x0e, 0x01, 0x0b, 0x0d, 0x00,
      0x23, 0x02, 0x41, 0x00, 0xd0, 0x6e, 0x41, 0x04, 0xfb, 0x10, 0x01, 0x0b,
      0x10, 0x00, 0x23, 0x02, 0x41, 0x00, 0x23, 0x03, 0x41, 0x00, 0x41, 0x04,
      0xfb, 0x11, 0x01, 0x01, 0x0b, 0x0e, 0x00, 0x23, 0x02, 0x41, 0x00, 0x41,
      0x00, 0x41, 0x04, 0xfb, 0x13, 0x01, 0x00, 0x0b};
  forEachEngine([&](Engine E) {
    GuestRunner R(E);
    auto *Inst = R.instantiate(BarrierWasm);
    ASSERT_NE(Inst, nullptr);
    auto *Glob = Inst->findGlobalExports("g");
    auto *Tab = Inst->findTableExports("t");
    ASSERT_NE(Glob, nullptr);
    ASSERT_NE(Tab, nullptr);
    const uint64_t Start = getSettledBytes();
    for (const auto &[Op, Slot] :
         {std::pair{
              "global.set"sv,
              Runtime::RefSlot::word(Glob->getValueAddr()->get<RefVariant>())},
          std::pair{"table.set"sv,
                    Runtime::RefSlot::word((*Tab->getDataAddr())[0])}}) {
      SCOPED_TRACE(Op);
      const auto Old = newProcessNode(1);
      {
        HeldCycle Held;
        Held.start();
        Runtime::RefSlot::exchange(Slot, Old.getOffset());
        EXPECT_TRUE(R.invoke(Op));
      }
      EXPECT_TRUE(isLiveInProcess(Old.getOffset()));
      EXPECT_EQ(getSettledBytes(), Start);
    }
  });
}

TEST(GCShadowTest, LazyMissKeepsArguments) {
  // Test calls of lazy JIT code that miss their callee, through
  // `call_indirect` and `call_ref`. The only reference to a new struct is the
  // argument, while another thread collects in a loop. The callee reads the
  // struct. Best-effort race: no seam holds a cycle in the compilation of the
  // callee.
#ifdef WASMEDGE_USE_LLVM
  // (module
  //   (type $Node (struct (field i32) (field (mut anyref))))
  //   (type $F (func (param anyref) (result i32)))
  //   (table $t 1 funcref)
  //   (elem (i32.const 0) func $first)
  //   (elem declare func $second)
  //   (func $first (type $F)
  //     (struct.get $Node 0 (ref.cast (ref $Node) (local.get 0))))
  //   (func $second (type $F)
  //     (struct.get $Node 0 (ref.cast (ref $Node) (local.get 0))))
  //   (func (export "indirect") (param $v i32) (result i32)
  //     (call_indirect (type $F)
  //       (struct.new $Node (local.get $v) (ref.null any)) (i32.const 0)))
  //   (func (export "ref") (param $v i32) (result i32)
  //     (call_ref $F (struct.new $Node (local.get $v) (ref.null any))
  //       (ref.func $second))))
  const std::array<Byte, 129> LazyWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x11, 0x03, 0x5f,
      0x02, 0x7f, 0x00, 0x6e, 0x01, 0x60, 0x01, 0x6e, 0x01, 0x7f, 0x60, 0x01,
      0x7f, 0x01, 0x7f, 0x03, 0x05, 0x04, 0x01, 0x01, 0x02, 0x02, 0x04, 0x04,
      0x01, 0x70, 0x00, 0x01, 0x07, 0x12, 0x02, 0x08, 0x69, 0x6e, 0x64, 0x69,
      0x72, 0x65, 0x63, 0x74, 0x00, 0x02, 0x03, 0x72, 0x65, 0x66, 0x00, 0x03,
      0x09, 0x0b, 0x02, 0x00, 0x41, 0x00, 0x0b, 0x01, 0x00, 0x03, 0x00, 0x01,
      0x01, 0x0a, 0x36, 0x04, 0x0b, 0x00, 0x20, 0x00, 0xfb, 0x16, 0x00, 0xfb,
      0x02, 0x00, 0x00, 0x0b, 0x0b, 0x00, 0x20, 0x00, 0xfb, 0x16, 0x00, 0xfb,
      0x02, 0x00, 0x00, 0x0b, 0x0e, 0x00, 0x20, 0x00, 0xd0, 0x6e, 0xfb, 0x00,
      0x00, 0x41, 0x00, 0x11, 0x01, 0x00, 0x0b, 0x0d, 0x00, 0x20, 0x00, 0xd0,
      0x6e, 0xfb, 0x00, 0x00, 0xd2, 0x01, 0x14, 0x01, 0x0b};
  std::atomic<bool> Done{false};
  std::thread Collector([&] {
    while (!Done.load()) {
      EXPECT_TRUE(getProcessController().collect());
    }
  });
  const ThreadGuard Guard(Collector, &Done);
  for (uint32_t Run = 0; Run < 10; ++Run) {
    Configure Conf;
    Conf.getRuntimeConfigure().setRunMode(RunMode::LazyJIT);
    VM::VM Machine(Conf);
    ASSERT_TRUE(Machine.loadWasm(LazyWasm));
    ASSERT_TRUE(Machine.validate());
    ASSERT_TRUE(Machine.instantiate());
    for (const auto Name : {"indirect"sv, "ref"sv}) {
      const auto Res =
          Machine.execute(Name, std::vector<ValVariant>{ValVariant(Run + 100)},
                          std::vector<ValType>{ValType(TypeCode::I32)});
      ASSERT_TRUE(Res) << Name;
      EXPECT_EQ((*Res)[0].first.get<uint32_t>(), Run + 100);
    }
    EXPECT_GT(Machine.getLazyCompiledFuncCount(), 2U);
  }
#else
  GTEST_SKIP() << "the lazy JIT needs LLVM";
#endif
}

TEST(GCShadowTest, LazyMissLetsOthersCollect) {
  // Test a miss of the lazy JIT while another thread runs a whole cycle. The
  // compilation waits for the end of the cycle, with a time limit. The only
  // reference to a new struct is the argument of the call, and the callee reads
  // the struct.
  //
  //   1.  Each way to call a function without code. The compiled code asks for
  //       the code, gets none, and calls the runtime, which asks again.
  //   2.  The entry of a VM on a registered thread.
#ifdef WASMEDGE_USE_LLVM
  // (module
  //   (type $Node (struct (field i32)))
  //   (type $F (func (param anyref) (result i32)))
  //   (table $t 1 funcref)
  //   (elem (i32.const 0) func $f)
  //   (func $f (type $F)
  //     (struct.get $Node 0 (ref.cast (ref $Node) (local.get 0))))
  //   (func (export "call") (param i32) (result i32)
  //     (call $f (struct.new $Node (local.get 0))))
  //   (func (export "tail") (param i32) (result i32)
  //     (return_call $f (struct.new $Node (local.get 0))))
  //   (func (export "indirect") (param i32) (result i32)
  //     (call_indirect (type $F)
  //       (struct.new $Node (local.get 0)) (i32.const 0)))
  //   (func (export "tail_indirect") (param i32) (result i32)
  //     (return_call_indirect (type $F)
  //       (struct.new $Node (local.get 0)) (i32.const 0)))
  //   (func (export "ref") (param i32) (result i32)
  //     (call_ref $F (struct.new $Node (local.get 0)) (ref.func $f)))
  //   (func (export "tail_ref") (param i32) (result i32)
  //     (return_call_ref $F (struct.new $Node (local.get 0)) (ref.func $f))))
  const std::array<Byte, 196> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0f, 0x03, 0x5f,
      0x01, 0x7f, 0x00, 0x60, 0x01, 0x6e, 0x01, 0x7f, 0x60, 0x01, 0x7f, 0x01,
      0x7f, 0x03, 0x08, 0x07, 0x01, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x04,
      0x04, 0x01, 0x70, 0x00, 0x01, 0x07, 0x3b, 0x06, 0x04, 0x63, 0x61, 0x6c,
      0x6c, 0x00, 0x01, 0x04, 0x74, 0x61, 0x69, 0x6c, 0x00, 0x02, 0x08, 0x69,
      0x6e, 0x64, 0x69, 0x72, 0x65, 0x63, 0x74, 0x00, 0x03, 0x0d, 0x74, 0x61,
      0x69, 0x6c, 0x5f, 0x69, 0x6e, 0x64, 0x69, 0x72, 0x65, 0x63, 0x74, 0x00,
      0x04, 0x03, 0x72, 0x65, 0x66, 0x00, 0x05, 0x08, 0x74, 0x61, 0x69, 0x6c,
      0x5f, 0x72, 0x65, 0x66, 0x00, 0x06, 0x09, 0x07, 0x01, 0x00, 0x41, 0x00,
      0x0b, 0x01, 0x00, 0x0a, 0x53, 0x07, 0x0b, 0x00, 0x20, 0x00, 0xfb, 0x16,
      0x00, 0xfb, 0x02, 0x00, 0x00, 0x0b, 0x09, 0x00, 0x20, 0x00, 0xfb, 0x00,
      0x00, 0x10, 0x00, 0x0b, 0x09, 0x00, 0x20, 0x00, 0xfb, 0x00, 0x00, 0x12,
      0x00, 0x0b, 0x0c, 0x00, 0x20, 0x00, 0xfb, 0x00, 0x00, 0x41, 0x00, 0x11,
      0x01, 0x00, 0x0b, 0x0c, 0x00, 0x20, 0x00, 0xfb, 0x00, 0x00, 0x41, 0x00,
      0x13, 0x01, 0x00, 0x0b, 0x0b, 0x00, 0x20, 0x00, 0xfb, 0x00, 0x00, 0xd2,
      0x00, 0x14, 0x01, 0x0b, 0x0b, 0x00, 0x20, 0x00, 0xfb, 0x00, 0x00, 0xd2,
      0x00, 0x15, 0x01, 0x0b};
  std::vector<std::future<bool>> Cycles;
  bool AllEnded = true;
  // After a cycle that did not end in time, the later calls do not wait.
  const auto RunCycle = [&] {
    if (AllEnded) {
      Cycles.push_back(std::async(
          std::launch::async, [] { return getProcessController().collect(); }));
      AllEnded = Cycles.back().wait_for(10s) == std::future_status::ready;
    }
  };
  Configure Conf;
  Conf.getRuntimeConfigure().setRunMode(RunMode::LazyJIT);
  const std::vector<ValType> Types{ValType(TypeCode::I32)};

  // 1.
  {
    Loader::Loader Load(Conf, &Executor::Executor::Intrinsics);
    auto Mod = Load.parseModule(Wasm);
    ASSERT_TRUE(Mod);
    ASSERT_TRUE(Validator::Validator(Conf).validate(**Mod));
    LLVM::Compiler Compiler(Conf);
    ASSERT_TRUE(Compiler.checkConfigure());
    auto Infra = Compiler.compileInfrastructure(**Mod);
    ASSERT_TRUE(Infra);
    LLVM::JIT JIT(Conf);
    auto Exec = JIT.loadLazy(*Infra);
    ASSERT_TRUE(Exec);
    const auto Lib = std::static_pointer_cast<LLVM::JITLibrary>(*Exec);
    ASSERT_TRUE(Load.loadExecutable(**Mod, *Exec));
    // Only the callers have code.
    const std::vector<uint32_t> Callers{1, 2, 3, 4, 5, 6};
    auto Batch = Compiler.compileFunctions(std::move(*Infra), **Mod, Callers);
    ASSERT_TRUE(Batch);
    const auto Addresses = JIT.add(*Lib, *Batch, Callers);
    ASSERT_TRUE(Addresses);

    Executor::Executor Ex(Conf);
    uint32_t Misses = 0;
    Ex.registerLazyCompilationCallback(
        [&](const Runtime::Instance::FunctionInstance *) -> Expect<void> {
          ++Misses;
          RunCycle();
          return {};
        });
    Runtime::StoreManager Store;
    const auto Inst = Ex.instantiateModule(Store, **Mod);
    ASSERT_TRUE(Inst);
    const auto Funcs = (*Inst)->getFunctionInstances();
    for (size_t I = 0; I < Callers.size(); ++I) {
      const_cast<Runtime::Instance::FunctionInstance *>(Funcs[Callers[I]])
          ->publishCompiled(Lib->createCodeSymbol((*Addresses)[I]));
    }
    uint32_t Value = 100;
    for (const auto Name : {"call"sv, "tail"sv, "indirect"sv, "tail_indirect"sv,
                            "ref"sv, "tail_ref"sv}) {
      SCOPED_TRACE(Name);
      const uint32_t Before = Misses;
      const auto Res = Ex.invoke((*Inst)->findFuncExports(Name),
                                 std::vector<ValVariant>{++Value}, Types);
      ASSERT_TRUE(Res);
      EXPECT_EQ((*Res)[0].first.get<uint32_t>(), Value);
      EXPECT_EQ(Misses, Before + 2);
      EXPECT_TRUE(AllEnded) << "the miss blocks the cycle";
    }
  }

  // 2.
  {
    AllEnded = true;
    VM::VM Machine(Conf);
    ASSERT_TRUE(Machine.loadWasm(Wasm));
    ASSERT_TRUE(Machine.validate());
    ASSERT_TRUE(Machine.instantiate());
    std::vector<ValVariant> Stack;
    const auto Reg = getProcessController().registerStack(Stack);
    uint32_t Compilations = 0;
    // The engine logs the start of a compilation under its mutex.
    const LogCapture Restore;
    Log::setLoggingCallback([&](const spdlog::details::log_msg &Msg) {
      const std::string_view Text(Msg.payload.data(), Msg.payload.size());
      if (Text.find("lazy compiling batch"sv) != std::string_view::npos) {
        ++Compilations;
        RunCycle();
      }
    });
    Log::setDebugLoggingLevel();
    const auto Res =
        Machine.execute("call", std::vector<ValVariant>{UINT32_C(7)}, Types);
    ASSERT_TRUE(Res);
    EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 7U);
    EXPECT_EQ(Compilations, 1U);
    EXPECT_TRUE(AllEnded) << "the compilation blocks the cycle";
  }
  for (auto &Cycle : Cycles) {
    EXPECT_TRUE(Cycle.get());
  }
#else
  GTEST_SKIP() << "the lazy JIT needs LLVM";
#endif
}

} // namespace
