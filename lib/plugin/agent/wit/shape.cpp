// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "wit/shape.h"
#include "ast/component/type.h"

#include <fmt/format.h>
#include <string_view>

namespace WasmEdge {
namespace Agent {

using namespace std::literals;

namespace {

constexpr uint32_t MaxDepth = 64;
constexpr uint32_t MaxNodes = 10000;

using Instance = Runtime::Instance::ComponentInstance;
using Kind = WitShape::Kind;

WitShape unsupported(std::string_view Why) {
  WitShape Shape;
  Shape.Why = std::string(Why);
  return Shape;
}

WitShape withKind(Kind Case) {
  WitShape Shape;
  Shape.Case = Case;
  return Shape;
}

WitShape primShape(PrimValType Prim) {
  switch (Prim) {
  case PrimValType::Bool:
    return withKind(Kind::Bool);
  case PrimValType::S8:
    return withKind(Kind::S8);
  case PrimValType::U8:
    return withKind(Kind::U8);
  case PrimValType::S16:
    return withKind(Kind::S16);
  case PrimValType::U16:
    return withKind(Kind::U16);
  case PrimValType::S32:
    return withKind(Kind::S32);
  case PrimValType::U32:
    return withKind(Kind::U32);
  case PrimValType::S64:
    return withKind(Kind::S64);
  case PrimValType::U64:
    return withKind(Kind::U64);
  case PrimValType::F32:
    return withKind(Kind::F32);
  case PrimValType::F64:
    return withKind(Kind::F64);
  case PrimValType::Char:
    return withKind(Kind::Char);
  case PrimValType::String:
    return withKind(Kind::String);
  case PrimValType::ErrorContext:
    return unsupported("error-context"sv);
  default:
    return unsupported("unknown type"sv);
  }
}

WitShape walk(const Instance &TypeInst, const ComponentValType &Type,
              uint32_t Depth, uint32_t &Budget);

std::optional<WitShape>
walkOptional(const Instance &TypeInst,
             const std::optional<ComponentValType> &Type, uint32_t Depth,
             uint32_t &Budget) {
  if (!Type) {
    return std::nullopt;
  }
  return walk(TypeInst, *Type, Depth, Budget);
}

/// Budget is the count of nodes that the walk may still give.
WitShape walk(const Instance &TypeInst, const ComponentValType &Type,
              uint32_t Depth, uint32_t &Budget) {
  if (Budget == 0) {
    return unsupported("too large"sv);
  }
  --Budget;
  if (Depth >= MaxDepth) {
    return unsupported("too deep"sv);
  }
  if (Type.isPrimValType()) {
    return primShape(Type.getPrimValType());
  }
  auto Definition = TypeInst.getTypeDefinition(Type.getTypeIndex());
  if (!Definition) {
    return unsupported("unknown type"sv);
  }
  const auto *Def = (*Definition)->Def;
  if (Def == nullptr || !Def->isDefValType()) {
    return unsupported("not a value type"sv);
  }
  const Instance &Owner =
      (*Definition)->Owner != nullptr ? *(*Definition)->Owner : TypeInst;
  const auto &Val = Def->getDefValType();
  const uint32_t Next = Depth + 1;
  if (Val.isPrimValType()) {
    return primShape(Val.getPrimValType());
  }
  if (Val.isRecordTy()) {
    WitShape Shape = withKind(Kind::Record);
    for (const auto &Field : Val.getRecord().LabelTypes) {
      Shape.Labels.emplace_back(Field.getLabel());
      Shape.Items.emplace_back(walk(Owner, Field.getValType(), Next, Budget));
    }
    return Shape;
  }
  if (Val.isVariantTy()) {
    WitShape Shape = withKind(Kind::Variant);
    for (const auto &[Label, Payload] : Val.getVariant().Cases) {
      Shape.Labels.push_back(Label);
      Shape.Items.push_back(walkOptional(Owner, Payload, Next, Budget));
    }
    return Shape;
  }
  if (Val.isListTy()) {
    WitShape Shape = withKind(Kind::List);
    Shape.Items.emplace_back(walk(Owner, Val.getList().ValTy, Next, Budget));
    Shape.FixedLength = Val.getList().Len;
    return Shape;
  }
  if (Val.isTupleTy()) {
    WitShape Shape = withKind(Kind::Tuple);
    for (const auto &Item : Val.getTuple().Types) {
      Shape.Items.emplace_back(walk(Owner, Item, Next, Budget));
    }
    return Shape;
  }
  if (Val.isFlagsTy()) {
    WitShape Shape = withKind(Kind::Flags);
    Shape.Labels = Val.getFlags().Labels;
    return Shape;
  }
  if (Val.isEnumTy()) {
    WitShape Shape = withKind(Kind::Enum);
    Shape.Labels = Val.getEnum().Labels;
    return Shape;
  }
  if (Val.isOptionTy()) {
    WitShape Inner = walk(Owner, Val.getOption().ValTy, Next, Budget);
    if (Inner.Case == Kind::Option) {
      return unsupported("option inside option"sv);
    }
    WitShape Shape = withKind(Kind::Option);
    Shape.Items.emplace_back(std::move(Inner));
    return Shape;
  }
  if (Val.isResultTy()) {
    WitShape Shape = withKind(Kind::Result);
    Shape.Items.push_back(
        walkOptional(Owner, Val.getResult().ValTy, Next, Budget));
    Shape.Items.push_back(
        walkOptional(Owner, Val.getResult().ErrTy, Next, Budget));
    return Shape;
  }
  if (Val.isOwnTy()) {
    return unsupported("own"sv);
  }
  if (Val.isBorrowTy()) {
    return unsupported("borrow"sv);
  }
  if (Val.isStreamTy()) {
    return unsupported("stream"sv);
  }
  if (Val.isFutureTy()) {
    return unsupported("future"sv);
  }
  if (Val.isMapTy()) {
    return unsupported("map"sv);
  }
  return unsupported("unknown type"sv);
}

std::optional<std::string> firstUnsupported(const WitShape &Shape) {
  if (Shape.Case == Kind::Unsupported) {
    return Shape.Why;
  }
  for (const auto &Item : Shape.Items) {
    if (Item) {
      if (auto Why = firstUnsupported(*Item)) {
        return Why;
      }
    }
  }
  return std::nullopt;
}

} // namespace

WitShape shapeOf(const Instance &TypeInst, const ComponentValType &Type) {
  uint32_t Budget = MaxNodes;
  return walk(TypeInst, Type, 0, Budget);
}

FuncShape shapeOf(const Runtime::Instance::ComponentFunctionInstance &Func) {
  FuncShape Shape;
  const auto &Type = Func.getFuncType();
  const Instance *TypeInst = Func.getTypeInstance();
  uint32_t Budget = MaxNodes;
  for (const auto &Param : Type.getParamList()) {
    Shape.Params.emplace_back(
        std::string(Param.getLabel()),
        TypeInst != nullptr ? walk(*TypeInst, Param.getValType(), 0, Budget)
                            : unsupported("unknown type"sv));
  }
  if (const auto &Result = Type.getResult()) {
    Shape.Result = TypeInst != nullptr ? walk(*TypeInst, *Result, 0, Budget)
                                       : unsupported("unknown type"sv);
  }
  Shape.Async = Type.isAsync();
  return Shape;
}

std::optional<std::string> unsupportedPart(const FuncShape &Func) {
  for (const auto &[Name, Shape] : Func.Params) {
    if (auto Why = firstUnsupported(Shape)) {
      return fmt::format("parameter `{}`: {}"sv, Name, *Why);
    }
  }
  if (Func.Result) {
    if (auto Why = firstUnsupported(*Func.Result)) {
      return fmt::format("result: {}"sv, *Why);
    }
  }
  return std::nullopt;
}

} // namespace Agent
} // namespace WasmEdge
