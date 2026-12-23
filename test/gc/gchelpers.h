// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/gc/gchelpers.h - Shared GC test helpers -------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the private collector and the objects that more than one
/// GC test file uses.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "ast/type.h"
#include "common/types.h"
#include "gc/allocator.h"
#include "gc/controller.h"
#include "runtime/refheap.h"
#include "runtime/refslot.h"
#include "runtime/typetable.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <thread>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace GCTest {

/// A controller on its own heap.
struct Env {
  explicit Env(GC::CycleAdmission Gate = GC::CycleAdmission::Open,
               Runtime::HeapMode Mode = Runtime::RefHeap::getDefaultMode(),
               uint64_t DataBytes = 4 * 65536) {
    if (auto Res =
            Runtime::RefHeap::create({DataBytes, UINT64_C(1) << 30, Mode})) {
      Heap = std::move(*Res);
      Ctrl = std::make_unique<GC::Controller>(*Heap, Gate);
    }
  }
  GC::Allocator &alloc() { return Ctrl->getAllocator(); }
  bool isLive(RefVariant Ref) const {
    return Heap->isLiveObject(Ref.getOffset());
  }

  std::unique_ptr<Runtime::RefHeap> Heap;
  std::unique_ptr<GC::Controller> Ctrl;
};

#define GC_TEST_ENV(E)                                                         \
  Env E;                                                                       \
  if (!E.Ctrl) {                                                               \
    GTEST_SKIP() << "this host cannot create a reference heap";                \
  }                                                                            \
  static_assert(true)

template <typename Fn> void waitFor(Fn &&Done) {
  while (!Done()) {
    std::this_thread::yield();
  }
}

/// Give the other threads time to do something wrong.
inline void letOthersRun() {
  std::this_thread::sleep_for(std::chrono::milliseconds(2));
}

/// Joins a thread when the scope ends, also after a failed ASSERT. The flag, if
/// any, tells the thread to end.
class ThreadGuard {
public:
  explicit ThreadGuard(std::thread &T, std::atomic<bool> *S = nullptr)
      : Thread(T), Stop(S) {}
  ThreadGuard(const ThreadGuard &) = delete;
  ThreadGuard &operator=(const ThreadGuard &) = delete;
  ~ThreadGuard() { finish(); }
  void finish() {
    if (Stop) {
      Stop->store(true);
    }
    if (Thread.joinable()) {
      Thread.join();
    }
  }

private:
  std::thread &Thread;
  std::atomic<bool> *const Stop;
};

/// Canonical id of a lone type in the global table.
inline uint32_t registerType(const AST::SubType &Type) {
  const AST::SubType *const Group[] = {&Type};
  auto Id =
      Runtime::CanonicalTypeTable::getGlobal().registerRecGroup(Group, 0, {});
  EXPECT_TRUE(Id);
  return Id.value_or(0);
}

/// The type (struct (field (mut i32)) (field (mut anyref))).
inline uint32_t getNodeType() {
  static const uint32_t Id = [] {
    AST::SubType Type;
    Type.getCompositeType().setStructType(
        {{ValType(TypeCode::I32), ValMut::Var},
         {ValType(TypeCode::RefNull, TypeCode::AnyRef), ValMut::Var}});
    return registerType(Type);
  }();
  return Id;
}

/// The type (array (mut `Elem`)).
inline uint32_t getArrayType(const ValType &Elem) {
  AST::SubType Type;
  Type.getCompositeType().setArrayType({Elem, ValMut::Var});
  return registerType(Type);
}

/// The place of the object in the heap, without the generation.
inline uint32_t getSlot(RefVariant Ref) {
  return Runtime::RefHeap::getSlotOffset(Ref.getOffset());
}

inline uint8_t *getPayload(const Env &E, RefVariant Ref) {
  return reinterpret_cast<uint8_t *>(E.Heap->getHeader(Ref.getOffset())) +
         sizeof(Runtime::HeapHeader);
}

/// The fields of a node.
inline uint32_t getValue(const Env &E, RefVariant Node) {
  uint32_t Value;
  std::memcpy(&Value, getPayload(E, Node), sizeof(Value));
  return Value;
}
inline uint64_t *getNext(const Env &E, RefVariant Node) {
  return reinterpret_cast<uint64_t *>(getPayload(E, Node) + sizeof(uint64_t));
}

/// The element `I` of an array of 8-byte elements.
inline uint64_t *getElem(const Env &E, RefVariant Array, uint32_t I) {
  return reinterpret_cast<uint64_t *>(getPayload(E, Array)) + I;
}

/// Reserve a node and fill it. Reads the reference `Next` after the
/// reservation, which can run a cycle.
inline Expect<Runtime::RefHeap::DataReservation>
reserveNode(Env &E, uint32_t Value, const RefVariant &Next) {
  EXPECTED_TRY(auto Slot,
               E.alloc().reserve(Runtime::HeapKind::Struct, getNodeType(), 0,
                                 2 * sizeof(uint64_t)));
  uint8_t *const Payload =
      Slot.getDataView().Slot + sizeof(Runtime::HeapHeader);
  std::memcpy(Payload, &Value, sizeof(Value));
  new (Payload + sizeof(uint64_t)) uint64_t(Next.getOffset());
  return Slot;
}

/// A new node, or null if the heap is full.
inline RefVariant newNode(Env &E, uint32_t Value, const RefVariant &Next = {}) {
  auto Slot = reserveNode(E, Value, Next);
  return Slot ? E.alloc().publish(std::move(*Slot)) : RefVariant();
}

/// Call `F` with no worker and then with the workers.
template <typename Fn> void forEachWorkerMode(Fn &&F) {
  for (const bool Workers : {false, true}) {
    SCOPED_TRACE(Workers ? "with workers" : "without workers");
    F(Workers);
  }
}

/// Call `F` with each address mode that this host supports.
template <typename Fn> void forEachHeapMode(Fn &&F) {
  for (const auto Mode : {Runtime::HeapMode::Flat, Runtime::HeapMode::Chunk}) {
    if (Runtime::RefHeap::isModeSupported(Mode)) {
      SCOPED_TRACE(Mode == Runtime::HeapMode::Flat ? "flat" : "chunk");
      F(Mode);
    }
  }
}

} // namespace GCTest
} // namespace WasmEdge
