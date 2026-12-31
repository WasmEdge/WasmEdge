// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/runtime/component/hostfunc.h - Host function interface ---===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the interface of the host component function class.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "ast/component/type.h"
#include "common/component_variant.h"
#include "common/errcode.h"
#include "common/span.h"
#include "runtime/component/wit.h"
#include "system/poll.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace Executor {
class ComponentExecutor;
} // namespace Executor

namespace Runtime {
namespace Component {

class CallingFrame;

/// What a host step that gave no result waits for: OS handles and a time.
struct HostWait {
  std::vector<PollEntry> Interests;
  std::optional<std::chrono::steady_clock::time_point> Deadline;
};

/// The result of a host body that cannot wait: the value now, or a step the
/// executor asks on no thread once its wait came, until it gives the value.
template <typename R> struct Later {
  using Step = std::function<Expect<std::optional<R>>(
      Executor::ComponentExecutor &, HostWait &, bool IsCancelled)>;
  Later(R Result) noexcept : Value(std::move(Result)) {}
  Later(HostWait First, Step Body) noexcept
      : Next(std::move(Body)), Wait(std::move(First)) {}
  std::optional<R> Value;
  Step Next;
  HostWait Wait;
};
template <> struct Later<void> {
  using Step = std::function<Expect<bool>(Executor::ComponentExecutor &,
                                          HostWait &, bool IsCancelled)>;
  Later() noexcept = default;
  Later(HostWait First, Step Body) noexcept
      : Next(std::move(Body)), Wait(std::move(First)) {}
  Step Next;
  HostWait Wait;
};

/// A host-implemented component function over component-level values.
class HostFunctionBase {
public:
  HostFunctionBase() = default;
  virtual ~HostFunctionBase() = default;

  /// Run host function body.
  virtual Expect<void> run(CallingFrame &Frame,
                           Span<const ComponentValVariant> Args,
                           Span<ComponentValVariant> Rets) = 0;

  /// Declare the function type through the minter.
  virtual void declare(const TypeMinter &) noexcept {}

  /// Getter for function type.
  const AST::Component::FuncType &getFuncType() const noexcept {
    return DeclType;
  }

  /// Whether the body can wait; one that cannot needs no stack of its own.
  bool canWait() const noexcept { return CanWait; }

protected:
  AST::Component::FuncType DeclType;
  bool CanWait = true;
};

/// A host function over a typed body `Expect<R> T::body(CallingFrame &, A...)`.
/// T names its parameters in `ParamNames`; a body on a const frame cannot wait.
template <typename T> class HostFunction : public HostFunctionBase {
public:
  explicit HostFunction(bool Async = false) noexcept : IsAsync(Async) {
    CanWait = FuncTraits<decltype(&T::body)>::CanWait;
  }

  Expect<void> run(CallingFrame &Frame, Span<const ComponentValVariant> Args,
                   Span<ComponentValVariant> Rets) override {
    using F = FuncTraits<decltype(&T::body)>;
    if (unlikely(F::ArgsN != Args.size())) {
      return Unexpect(ErrCode::Value::FuncSigMismatch);
    }
    if (unlikely(F::RetsN != Rets.size())) {
      return Unexpect(ErrCode::Value::FuncSigMismatch);
    }
    return invoke(Frame, Args.first<F::ArgsN>(), Rets.first<F::RetsN>());
  }

  void declare(const TypeMinter &Mint) noexcept override {
    using F = FuncTraits<decltype(&T::body)>;
    std::vector<AST::Component::LabelValType> Params;
    Params.reserve(F::ArgsN);
    if constexpr (F::ArgsN > 0) {
      static_assert(std::size(T::ParamNames) == F::ArgsN,
                    "ParamNames must name every parameter of body");
      pushParamTypes<typename F::ArgsT>(Mint, Params,
                                        std::make_index_sequence<F::ArgsN>());
    }
    std::optional<ComponentValType> Result;
    if constexpr (F::HasResult) {
      Result = Wit<typename F::RetT>::type(Mint);
    }
    DeclType = AST::Component::FuncType(std::move(Params), Result);
    DeclType.setAsync(IsAsync);
  }

private:
  template <typename> struct FuncTraits;
  template <typename R, typename C, typename... A>
  struct FuncTraits<Expect<R> (C::*)(CallingFrame &, A...)> {
    using ArgsT = std::tuple<A...>;
    using RetT = R;
    static inline constexpr const std::size_t ArgsN = sizeof...(A);
    static inline constexpr const std::size_t RetsN = 1;
    static inline constexpr const bool HasResult = true;
    static inline constexpr const bool CanWait = true;
    static inline constexpr const bool IsLater = false;
  };
  template <typename C, typename... A>
  struct FuncTraits<Expect<void> (C::*)(CallingFrame &, A...)> {
    using ArgsT = std::tuple<A...>;
    using RetT = void;
    static inline constexpr const std::size_t ArgsN = sizeof...(A);
    static inline constexpr const std::size_t RetsN = 0;
    static inline constexpr const bool HasResult = false;
    static inline constexpr const bool CanWait = true;
    static inline constexpr const bool IsLater = false;
  };
  template <typename R, typename C, typename... A>
  struct FuncTraits<Expect<R> (C::*)(const CallingFrame &, A...)> {
    using ArgsT = std::tuple<A...>;
    using RetT = R;
    static inline constexpr const std::size_t ArgsN = sizeof...(A);
    static inline constexpr const std::size_t RetsN = 1;
    static inline constexpr const bool HasResult = true;
    static inline constexpr const bool CanWait = false;
    static inline constexpr const bool IsLater = false;
  };
  template <typename C, typename... A>
  struct FuncTraits<Expect<void> (C::*)(const CallingFrame &, A...)> {
    using ArgsT = std::tuple<A...>;
    using RetT = void;
    static inline constexpr const std::size_t ArgsN = sizeof...(A);
    static inline constexpr const std::size_t RetsN = 0;
    static inline constexpr const bool HasResult = false;
    static inline constexpr const bool CanWait = false;
    static inline constexpr const bool IsLater = false;
  };

  template <typename R, typename C, typename... A>
  struct FuncTraits<Expect<Later<R>> (C::*)(const CallingFrame &, A...)> {
    using ArgsT = std::tuple<A...>;
    using RetT = R;
    static inline constexpr const std::size_t ArgsN = sizeof...(A);
    static inline constexpr const std::size_t RetsN = 1;
    static inline constexpr const bool HasResult = true;
    static inline constexpr const bool CanWait = false;
    static inline constexpr const bool IsLater = true;
  };
  template <typename C, typename... A>
  struct FuncTraits<Expect<Later<void>> (C::*)(const CallingFrame &, A...)> {
    using ArgsT = std::tuple<A...>;
    using RetT = void;
    static inline constexpr const std::size_t ArgsN = sizeof...(A);
    static inline constexpr const std::size_t RetsN = 0;
    static inline constexpr const bool HasResult = false;
    static inline constexpr const bool CanWait = false;
    static inline constexpr const bool IsLater = true;
  };

  template <typename FrameT, typename SpanA, typename SpanR>
  Expect<void> invoke(FrameT &Frame, SpanA &&Args, SpanR &&Rets) {
    using F = FuncTraits<decltype(&T::body)>;
    using ArgsT = typename F::ArgsT;

    if constexpr (F::IsLater) {
      EXPECTED_TRY(auto Ret,
                   callBody<ArgsT>(Frame, std::forward<SpanA>(Args),
                                   std::make_index_sequence<F::ArgsN>()));
      // A step gives the results later.
      if (Ret.Next) {
        Frame.setStep(
            std::move(Ret.Wait),
            [Next = std::move(Ret.Next)](Executor::ComponentExecutor &Exec,
                                         HostWait &Wait, bool IsCancelled)
                -> Expect<std::optional<std::vector<ComponentValVariant>>> {
              EXPECTED_TRY(auto Result, Next(Exec, Wait, IsCancelled));
              std::optional<std::vector<ComponentValVariant>> Vals;
              if constexpr (F::HasResult) {
                if (Result.has_value()) {
                  Vals.emplace();
                  Vals->push_back(
                      Wit<typename F::RetT>::into(std::move(*Result)));
                }
              } else if (Result) {
                Vals.emplace();
              }
              return Vals;
            });
        return {};
      }
      if constexpr (F::HasResult) {
        std::forward<SpanR>(Rets)[0] =
            Wit<typename F::RetT>::into(std::move(*Ret.Value));
      }
    } else if constexpr (F::HasResult) {
      EXPECTED_TRY(auto Ret,
                   callBody<ArgsT>(Frame, std::forward<SpanA>(Args),
                                   std::make_index_sequence<F::ArgsN>()));
      std::forward<SpanR>(Rets)[0] =
          Wit<typename F::RetT>::into(std::move(Ret));
    } else {
      EXPECTED_TRY(callBody<ArgsT>(Frame, std::forward<SpanA>(Args),
                                   std::make_index_sequence<F::ArgsN>()));
    }
    return {};
  }

  // Call the body with each argument lifted from its value in Args.
  template <typename Tuple, typename SpanT, std::size_t... Indices>
  auto callBody(CallingFrame &Frame, SpanT &&Args,
                std::index_sequence<Indices...>) {
    return static_cast<T *>(this)->body(
        Frame, Wit<std::tuple_element_t<Indices, Tuple>>::from(
                   std::forward<SpanT>(Args)[Indices])...);
  }

  template <typename Tuple, std::size_t... Indices>
  static void pushParamTypes(const TypeMinter &Mint,
                             std::vector<AST::Component::LabelValType> &Params,
                             std::index_sequence<Indices...>) noexcept {
    (Params.emplace_back(std::string(T::ParamNames[Indices]),
                         Wit<std::tuple_element_t<Indices, Tuple>>::type(Mint)),
     ...);
  }

  bool IsAsync;
};

/// The table of the host objects behind a resource type; a representation
/// packs the generation of a slot over its one-based number.
template <typename T, typename Holder = std::unique_ptr<T>>
class ResourceTable {
public:
  uint64_t add(Holder Obj) noexcept {
    uint64_t Slot = Slots.size();
    if (!Free.empty()) {
      Slot = Free.back();
      Free.pop_back();
      Slots[Slot] = std::move(Obj);
    } else {
      Slots.push_back(std::move(Obj));
      Generations.push_back(0);
    }
    return (static_cast<uint64_t>(Generations[Slot]) << 32) | (Slot + 1);
  }

  /// The object behind a representation, null when there is none.
  T *get(uint64_t Rep) const noexcept {
    const Holder *Obj = getHolder(Rep);
    return Obj == nullptr ? nullptr : Obj->get();
  }

  /// The holder of the object behind a representation, null when none.
  const Holder *getHolder(uint64_t Rep) const noexcept {
    const uint64_t Slot = (Rep & UINT64_C(0xFFFFFFFF)) - 1;
    if ((Rep & UINT64_C(0xFFFFFFFF)) == 0 || Slot >= Slots.size() ||
        Generations[Slot] != static_cast<uint32_t>(Rep >> 32) || !Slots[Slot]) {
      return nullptr;
    }
    return &Slots[Slot];
  }

  Holder remove(uint64_t Rep) noexcept {
    if (getHolder(Rep) == nullptr) {
      return nullptr;
    }
    const uint64_t Slot = (Rep & UINT64_C(0xFFFFFFFF)) - 1;
    Free.push_back(Slot);
    Generations[Slot] += 1;
    return std::move(Slots[Slot]);
  }

  /// The number of live objects.
  std::size_t size() const noexcept { return Slots.size() - Free.size(); }

private:
  std::vector<Holder> Slots;
  std::vector<uint32_t> Generations;
  std::vector<uint64_t> Free;
};

} // namespace Component
} // namespace Runtime
} // namespace WasmEdge
