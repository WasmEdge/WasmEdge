// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/runtime/instance/exception.h - Exception Instance --------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the exception instance definition in store manager.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/errcode.h"
#include "common/types.h"
#include "gc/allocator.h"
#include "gc/controller.h"
#include "gc/moduleregistry.h"
#include "runtime/instance/tag.h"
#include "runtime/refheap.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace Runtime {
namespace Instance {
class ExceptionInstance;
} // namespace Instance

template <> struct HeapTraits<Instance::ExceptionInstance> {
  static constexpr HeapKind Kind = HeapKind::Exception;
};

namespace Instance {

/// Exception object. Its module owns it, and the collector never frees it. The
/// references of its payload are roots of the collector as long as it exists.
class ExceptionInstance {
public:
  ~ExceptionInstance() noexcept { Alloc.removeException(*this); }
  ExceptionInstance() = delete;
  ExceptionInstance(const ExceptionInstance &) = delete;
  ExceptionInstance(ExceptionInstance &&) = delete;
  ExceptionInstance &operator=(const ExceptionInstance &) = delete;
  ExceptionInstance &operator=(ExceptionInstance &&) = delete;

  /// Create an exception instance in a slot of the global reference heap.
  /// `TagModule` is the id of the node of the module of `Tag`, or has the index
  /// 0 if there is no such node.
  static Expect<UniqueHeapPtr<ExceptionInstance>>
  create(TagInstance *Tag, std::vector<ValVariant> &&Payload,
         GC::ModuleId TagModule) noexcept {
    EXPECTED_TRY(auto *Heap, RefHeap::tryGetGlobal());
    EXPECTED_TRY(auto Inst, Heap->makeUnique<ExceptionInstance>(
                                Heap->getController()->getAllocator(), Tag,
                                std::move(Payload)));
    auto *Header = Heap->getHeader(Inst.getOffset());
    assuming(Header != nullptr);
    setTagModule(*Header, TagModule);
    return Inst;
  }

  /// The slot header of an exception keeps the id, because the module of the
  /// tag can end before the exception. `GrayNext` holds the index, and
  /// `AllNext` the generation.
  static void setTagModule(HeapHeader &Header, GC::ModuleId Id) noexcept {
    Header.AllNext.store(Id.Generation, std::memory_order_release);
    Header.GrayNext.store(Id.Index, std::memory_order_release);
  }
  static GC::ModuleId getTagModule(const HeapHeader &Header) noexcept {
    const uint32_t Index = Header.GrayNext.load(std::memory_order_acquire);
    return {Index, Header.AllNext.load(std::memory_order_acquire)};
  }

private:
  friend struct WasmEdge::LayoutDigest;
  friend class Runtime::RefHeap;
  friend class GC::Allocator;

  /// The payload has the values of the types of the tag. Throws if the map of
  /// its references cannot be allocated.
  ExceptionInstance(GC::Allocator &A, TagInstance *Tag,
                    std::vector<ValVariant> &&Payload)
      : Alloc(A), TgInst(Tag), Data(std::move(Payload)) {
    assuming(TgInst);
    if (!Data.empty()) {
      const auto Types = TgInst->getTagType().getAssocValTypes();
      assuming(Types.size() == Data.size());
      RefMap.reserve(Types.size());
      for (const auto &Type : Types) {
        RefMap.push_back(Type.isRefType() ? 1 : 0);
      }
    }
    Alloc.addException(*this);
  }

  /// Call `F` with the word of each reference of the payload.
  template <typename Fn> void forEachReference(Fn &&F) const {
    for (size_t I = 0; I < Data.size(); ++I) {
      if (RefMap[I] != 0) {
        F(Data[I].get<RefVariant>().getOffset());
      }
    }
  }

public:
  /// Getter for the referenced tag instance.
  TagInstance *getTag() const noexcept { return TgInst; }

  /// Getter for the captured argument values.
  const std::vector<ValVariant> &getPayload() const noexcept { return Data; }

private:
  /// \name Data of exception instance.
  /// @{
  GC::Allocator &Alloc;
  TagInstance *TgInst;
  std::vector<ValVariant> Data;
  /// Whether each payload value is a reference. It has no `vector<bool>`,
  /// which is too large for the heap slot in a debug build with MSVC.
  std::vector<uint8_t> RefMap;
  /// Links of the registry of the allocator.
  ExceptionInstance *Prev = nullptr;
  ExceptionInstance *Next = nullptr;
  /// @}
};

} // namespace Instance
} // namespace Runtime
} // namespace WasmEdge
