// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "executor/launch.h"

#include "gc/controller.h"
#include "runtime/escape.h"
#include "runtime/refheap.h"

#include <algorithm>
#include <cstdint>

namespace WasmEdge {
namespace Executor {

namespace {

/// Make one root for each of `Types`, or nothing if none is a reference.
Expect<std::optional<GC::RootReservation>>
reserveRoots(GC::RootKind Kind, const void *Owner,
             Span<const ValType> Types) noexcept {
  std::optional<GC::RootReservation> Roots;
  if (std::any_of(Types.begin(), Types.end(),
                  [](const ValType &Type) { return Type.isRefType(); })) {
    EXPECTED_TRY(auto *Heap, Runtime::RefHeap::tryGetGlobal());
    EXPECTED_TRY(
        auto Reserved,
        GC::RootReservation::make(Heap->getController()->getAllocator(), Kind,
                                  Owner, static_cast<uint32_t>(Types.size())));
    Roots.emplace(std::move(Reserved));
  }
  return Roots;
}

} // namespace

Expect<void> AsyncCall::reserveResults(const void *Owner,
                                       Span<const ValType> Types) noexcept {
  EXPECTED_TRY(auto Roots,
               reserveRoots(GC::RootKind::AsyncResult, Owner, Types));
  if (Roots) {
    try {
      Results = std::make_shared<GC::RootReservation>(std::move(*Roots));
    } catch (const std::bad_alloc &) {
      return Unexpect(ErrCode::Value::AllocationFailed);
    }
    Results->commit();
  }
  return {};
}

Expect<LaunchArgs> LaunchArgs::make(const void *Owner,
                                    Span<const ValVariant> Vals,
                                    Span<const ValType> Types) {
  LaunchArgs Args;
  Args.Params.assign(Vals.begin(), Vals.end());
  Args.ParamTypes.assign(Types.begin(), Types.end());
  // The call reports a wrong number of arguments.
  const auto Used = Types.first(std::min(Vals.size(), Types.size()));
  EXPECTED_TRY(Args.Roots, reserveRoots(GC::RootKind::Scoped, Owner, Used));
  if (Args.Roots) {
    for (uint32_t I = 0; I < Used.size(); ++I) {
      if (Used[I].isRefType()) {
        const auto Ref = Args.Params[I].get<RefVariant>();
        Runtime::markEscaped(Ref, nullptr);
        Args.Roots->set(I, Ref);
      }
    }
    Args.Roots->commit();
  }
  return Args;
}

} // namespace Executor
} // namespace WasmEdge
