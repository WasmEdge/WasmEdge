// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "wast/runner.h"

#include "common/errcode.h"
#include "common/filesystem.h"
#include "common/hash.h"
#include "common/spdlog.h"
#include "loader/loader.h"
#include "runtime/instance/component/component.h"
#include "runtime/instance/composite.h"
#include "runtime/instance/module.h"
#ifdef WASMEDGE_BUILD_WAT
#include "wat/lexical.h"
#include "wat/parser.h"
#endif

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <variant>

namespace WasmEdge {
namespace WAST {

namespace {

using namespace std::literals;

// The canonical NaN bit patterns of f32 and f64, with a clear sign bit.
constexpr uint32_t CanonicalNaN32 = UINT32_C(0x7FC00000);
constexpr uint64_t CanonicalNaN64 = UINT64_C(0x7FF8000000000000);

// Match the bits of a float against a NaN pattern that is not None. A
// canonical NaN is CanonicalBits with any sign, and an arithmetic one is quiet.
template <typename BitsT>
bool matchNaN(BitsT Got, WAST::Result::NaNPattern NaN, BitsT CanonicalBits) {
  constexpr BitsT SignMask = static_cast<BitsT>(~BitsT{0} >> 1);
  if (NaN == WAST::Result::NaNPattern::Canonical) {
    return (Got & SignMask) == CanonicalBits;
  }
  return (Got & CanonicalBits) == CanonicalBits;
}

// Compare the float lanes of two V128 values. A lane with a NaN pattern
// matches any NaN of that pattern, and the other lanes match bit for bit.
template <typename BitsT>
bool compareFloatLanes(const uint128_t &GotV, const uint128_t &ExpV,
                       const std::vector<WAST::Result::NaNPattern> &LaneNaN,
                       BitsT CanonicalBits) {
  constexpr size_t LaneCount = sizeof(uint128_t) / sizeof(BitsT);
  BitsT GotBits[LaneCount], ExpBits[LaneCount];
  std::memcpy(GotBits, &GotV, sizeof(uint128_t));
  std::memcpy(ExpBits, &ExpV, sizeof(uint128_t));
  if constexpr (Endian::native == Endian::big) {
    std::reverse(GotBits, GotBits + LaneCount);
    std::reverse(ExpBits, ExpBits + LaneCount);
  }
  for (size_t I = 0; I < LaneCount; ++I) {
    const auto NaN =
        I < LaneNaN.size() ? LaneNaN[I] : WAST::Result::NaNPattern::None;
    if (NaN == WAST::Result::NaNPattern::None
            ? GotBits[I] != ExpBits[I]
            : !matchNaN(GotBits[I], NaN, CanonicalBits)) {
      return false;
    }
  }
  return true;
}

// The hierarchy of a reference. Two references can match only in the same
// hierarchy. All null references of one hierarchy are the same value.
enum class RefHierarchy { None, Any, Func, Extern, Exn };

RefHierarchy hierarchyOf(TypeCode Code) noexcept {
  switch (Code) {
  case TypeCode::AnyRef:
  case TypeCode::EqRef:
  case TypeCode::I31Ref:
  case TypeCode::StructRef:
  case TypeCode::ArrayRef:
  case TypeCode::NullRef:
    return RefHierarchy::Any;
  case TypeCode::FuncRef:
  case TypeCode::NullFuncRef:
    return RefHierarchy::Func;
  case TypeCode::ExternRef:
  case TypeCode::NullExternRef:
    return RefHierarchy::Extern;
  case TypeCode::ExnRef:
  case TypeCode::NullExnRef:
    return RefHierarchy::Exn;
  default:
    return RefHierarchy::None;
  }
}

// Give the runtime heap type of the reference R, which is not null. For a
// type index, the composite type gives StructRef, ArrayRef, or FuncRef.
TypeCode runtimeHeapType(const RefVariant &R) noexcept {
  const auto Code = R.getType().getHeapTypeCode();
  if (Code != TypeCode::TypeIndex) {
    return Code;
  }
  const auto *Inst = R.getPtr<const Runtime::Instance::CompositeBase>();
  const auto *ModInst = Inst->getModule();
  if (ModInst == nullptr) {
    return TypeCode::FuncRef;
  }
  const auto Type = ModInst->getType(Inst->getTypeIndex());
  if (!Type) {
    return TypeCode::Epsilon;
  }
  switch ((*Type)->getCompositeType().getContentTypeCode()) {
  case TypeCode::Func:
    return TypeCode::FuncRef;
  case TypeCode::Struct:
    return TypeCode::StructRef;
  case TypeCode::Array:
    return TypeCode::ArrayRef;
  default:
    return TypeCode::Epsilon;
  }
}

// Give the hierarchy of the reference Got. For a type index, the value gives
// it, and a null value holds the bottom type of its hierarchy.
RefHierarchy hierarchyOf(const std::pair<ValVariant, ValType> &Got) noexcept {
  if (const auto H = hierarchyOf(Got.second.getHeapTypeCode());
      H != RefHierarchy::None) {
    return H;
  }
  const auto &R = Got.first.get<RefVariant>();
  return hierarchyOf(R.isNull() ? R.getType().getHeapTypeCode()
                                : runtimeHeapType(R));
}

// Tell if a reference that is not null, with the runtime heap type Kind, fits
// the heap type Expected of the same hierarchy. A bottom type fits none.
bool fitsHeapType(TypeCode Expected, TypeCode Kind) noexcept {
  switch (Expected) {
  case TypeCode::AnyRef:
  case TypeCode::FuncRef:
  case TypeCode::ExternRef:
  case TypeCode::ExnRef:
    return true;
  case TypeCode::EqRef:
    return Kind == TypeCode::I31Ref || Kind == TypeCode::StructRef ||
           Kind == TypeCode::ArrayRef;
  case TypeCode::I31Ref:
  case TypeCode::StructRef:
  case TypeCode::ArrayRef:
    return Kind == Expected;
  default:
    return false;
  }
}

// Give the first code point of a UTF-8 string, which is the char that a
// script writes.
uint32_t decodeCodepoint(std::string_view Str) {
  if (Str.empty()) {
    return 0;
  }
  const auto Lead = static_cast<uint8_t>(Str[0]);
  auto Tail = [&Str](size_t I) {
    return static_cast<uint32_t>(static_cast<uint8_t>(Str[I]) & 0x3FU);
  };
  if (Lead < 0x80) {
    return Lead;
  }
  if ((Lead & 0xE0U) == 0xC0U && Str.size() >= 2) {
    return ((Lead & 0x1FU) << 6) | Tail(1);
  }
  if ((Lead & 0xF0U) == 0xE0U && Str.size() >= 3) {
    return ((Lead & 0x0FU) << 12) | (Tail(1) << 6) | Tail(2);
  }
  if ((Lead & 0xF8U) == 0xF0U && Str.size() >= 4) {
    return ((Lead & 0x07U) << 18) | (Tail(1) << 12) | (Tail(2) << 6) | Tail(3);
  }
  return Lead;
}

// Make the component value of the constant Const. The type Ty, read in
// TypeInst, places the fields, the cases, and the flags that Const names.
ComponentValVariant
makeComponentValue(const WAST::ComponentConst &Const,
                   const ComponentValType *Ty,
                   const Runtime::Instance::ComponentInstance *TypeInst,
                   const std::function<void(std::string)> &Fail) {
  const std::string_view Type = Const.Type;
  // The defined type behind an index, and the instance that owns it.
  const AST::Component::DefValType *Def = nullptr;
  if (Ty != nullptr && TypeInst != nullptr && !Ty->isPrimValType()) {
    if (auto TypeDef = TypeInst->getTypeDefinition(Ty->getTypeIndex());
        TypeDef && (*TypeDef)->Def != nullptr &&
        (*TypeDef)->Def->isDefValType()) {
      Def = &(*TypeDef)->Def->getDefValType();
      if ((*TypeDef)->Owner != nullptr) {
        TypeInst = (*TypeDef)->Owner;
      }
    }
  }
  if (Type == "bool"sv) {
    return ComponentValVariant{Const.Text == "true"sv};
  }
  if (Type == "string"sv) {
    return ComponentValVariant{Const.Text};
  }
  if (Type == "char"sv) {
    return ComponentValVariant{decodeCodepoint(Const.Text)};
  }
  if (Type == "u8"sv) {
    return ComponentValVariant{static_cast<uint8_t>(std::stoul(Const.Text))};
  }
  if (Type == "s8"sv) {
    return ComponentValVariant{static_cast<int8_t>(std::stol(Const.Text))};
  }
  if (Type == "u16"sv) {
    return ComponentValVariant{static_cast<uint16_t>(std::stoul(Const.Text))};
  }
  if (Type == "s16"sv) {
    return ComponentValVariant{static_cast<int16_t>(std::stol(Const.Text))};
  }
  if (Type == "u32"sv) {
    return ComponentValVariant{static_cast<uint32_t>(std::stoul(Const.Text))};
  }
  if (Type == "s32"sv) {
    return ComponentValVariant{static_cast<int32_t>(std::stol(Const.Text))};
  }
  if (Type == "u64"sv) {
    return ComponentValVariant{static_cast<uint64_t>(std::stoull(Const.Text))};
  }
  if (Type == "s64"sv) {
    return ComponentValVariant{static_cast<int64_t>(std::stoll(Const.Text))};
  }
  // A float constant is its bit pattern.
  if (Type == "f32"sv) {
    const auto Bits = static_cast<uint32_t>(std::stoul(Const.Text));
    float Val;
    std::memcpy(&Val, &Bits, sizeof(Val));
    return ComponentValVariant{Val};
  }
  if (Type == "f64"sv) {
    const auto Bits = static_cast<uint64_t>(std::stoull(Const.Text));
    double Val;
    std::memcpy(&Val, &Bits, sizeof(Val));
    return ComponentValVariant{Val};
  }
  if (Type == "list"sv) {
    const ComponentValType *ElemTy =
        Def != nullptr && Def->isListTy() ? &Def->getList().ValTy : nullptr;
    ListVal List;
    for (const auto &Item : Const.Items) {
      List.Elements.push_back(makeComponentValue(Item, ElemTy, TypeInst, Fail));
    }
    return makeComponentVal(std::move(List));
  }
  if (Type == "tuple"sv) {
    TupleVal Tuple;
    for (const auto &Item : Const.Items) {
      const size_t Pos = Tuple.Values.size();
      const ComponentValType *ElemTy =
          Def != nullptr && Def->isTupleTy() &&
                  Pos < Def->getTuple().Types.size()
              ? &Def->getTuple().Types[Pos]
              : nullptr;
      Tuple.Values.push_back(makeComponentValue(Item, ElemTy, TypeInst, Fail));
    }
    return makeComponentVal(std::move(Tuple));
  }
  if (Type == "record"sv) {
    if (Def == nullptr || !Def->isRecordTy()) {
      Fail("a record value without its record type"s);
      return ComponentValVariant{};
    }
    assuming(Const.Names.size() == Const.Items.size());
    const auto &Fields = Def->getRecord().LabelTypes;
    RecordVal Record;
    Record.Fields.resize(Fields.size());
    for (size_t I = 0; I < Const.Names.size(); ++I) {
      const std::string_view Name = Const.Names[I];
      const auto Iter =
          std::find_if(Fields.begin(), Fields.end(), [Name](const auto &Decl) {
            return Decl.getLabel() == Name;
          });
      if (Iter == Fields.end()) {
        Fail(fmt::format("unknown record field {}"sv, Name));
        continue;
      }
      Record.Fields[static_cast<size_t>(Iter - Fields.begin())] =
          makeComponentValue(Const.Items[I], &Iter->getValType(), TypeInst,
                             Fail);
    }
    return makeComponentVal(std::move(Record));
  }
  if (Type == "variant"sv) {
    if (Def == nullptr || !Def->isVariantTy()) {
      Fail("a variant value without its variant type"s);
      return ComponentValVariant{};
    }
    const auto &Cases = Def->getVariant().Cases;
    const std::string_view Label = Const.Text;
    const auto Iter =
        std::find_if(Cases.begin(), Cases.end(),
                     [Label](const auto &Case) { return Case.first == Label; });
    if (Iter == Cases.end()) {
      Fail(fmt::format("unknown variant case {}"sv, Label));
      return ComponentValVariant{};
    }
    VariantVal Variant;
    Variant.Case = static_cast<uint32_t>(Iter - Cases.begin());
    if (!Const.Items.empty()) {
      Variant.Payload = makeComponentValue(
          Const.Items[0], Iter->second.has_value() ? &*Iter->second : nullptr,
          TypeInst, Fail);
    }
    return makeComponentVal(std::move(Variant));
  }
  if (Type == "enum"sv) {
    if (Def == nullptr || !Def->isEnumTy()) {
      Fail("an enum value without its enum type"s);
      return ComponentValVariant{};
    }
    const auto &Labels = Def->getEnum().Labels;
    const auto Iter = std::find(Labels.begin(), Labels.end(), Const.Text);
    if (Iter == Labels.end()) {
      Fail(fmt::format("unknown enum case {}"sv, Const.Text));
      return ComponentValVariant{};
    }
    return makeComponentVal(
        EnumVal{static_cast<uint32_t>(Iter - Labels.begin())});
  }
  if (Type == "flags"sv) {
    if (Def == nullptr || !Def->isFlagsTy()) {
      Fail("a flags value without its flags type"s);
      return ComponentValVariant{};
    }
    const auto &Labels = Def->getFlags().Labels;
    FlagsVal Flags;
    Flags.Bits.resize(Labels.size());
    for (const auto &Label : Const.Names) {
      const auto Iter = std::find(Labels.begin(), Labels.end(), Label);
      if (Iter == Labels.end()) {
        Fail(fmt::format("unknown flag {}"sv, Label));
        continue;
      }
      Flags.Bits[static_cast<size_t>(Iter - Labels.begin())] = true;
    }
    return makeComponentVal(std::move(Flags));
  }
  if (Type == "option"sv) {
    OptionVal Option;
    if (!Const.Items.empty()) {
      Option.Value = makeComponentValue(Const.Items[0],
                                        Def != nullptr && Def->isOptionTy()
                                            ? &Def->getOption().ValTy
                                            : nullptr,
                                        TypeInst, Fail);
    }
    return makeComponentVal(std::move(Option));
  }
  if (Type == "result"sv) {
    ResultVal Result;
    Result.IsOk = Const.Text != "Err"sv;
    if (!Const.Items.empty()) {
      const ComponentValType *CaseTy = nullptr;
      if (Def != nullptr && Def->isResultTy()) {
        const auto &Case =
            Result.IsOk ? Def->getResult().ValTy : Def->getResult().ErrTy;
        CaseTy = Case.has_value() ? &*Case : nullptr;
      }
      Result.Payload =
          makeComponentValue(Const.Items[0], CaseTy, TypeInst, Fail);
    }
    return makeComponentVal(std::move(Result));
  }
  Fail(fmt::format("unsupported component value type {}"sv, Type));
  return ComponentValVariant{};
}

// Make the component values of the constants Consts, for the arguments and
// for the expected results. The types Types are read in TypeInst.
std::vector<ComponentValVariant>
makeComponentValues(const std::vector<WAST::ComponentConst> &Consts,
                    Span<const ComponentValType> Types,
                    const Runtime::Instance::ComponentInstance *TypeInst,
                    const std::function<void(std::string)> &Fail) {
  std::vector<ComponentValVariant> Values;
  Values.reserve(Consts.size());
  for (const auto &Const : Consts) {
    const size_t Pos = Values.size();
    Values.push_back(makeComponentValue(
        Const, Pos < Types.size() ? &Types[Pos] : nullptr, TypeInst, Fail));
  }
  return Values;
}

} // namespace

void Runner::runCommands(Span<const ScriptCommand> Commands,
                         const Configure &Conf, bool IsComponent,
                         std::string TestFile) {
  ContextHandle RootCtx = OnInit(nullptr, {});
  ThreadContexts Threads;
  executeCommands(Commands, Conf, IsComponent, RootCtx, std::move(TestFile),
                  Threads);
  // A context can refer to the instances of the one that made it, so the
  // latest one goes first.
  for (auto It = Threads.Handles.rbegin(); It != Threads.Handles.rend(); ++It) {
    OnFini(*It);
  }
  OnFini(RootCtx);
}

bool Runner::compareResult(const WAST::Result &Expected,
                           const std::pair<ValVariant, ValType> &Got) const {
  const auto Code = Expected.Type.getCode();
  // For a reference type, getCode() gives only Ref or RefNull. The heap kind
  // comes from getHeapTypeCode(), so select the code from that value.
  const auto HTCode = Expected.Type.getHeapTypeCode();

  auto IsRefMatch = [&Expected](const WasmEdge::RefVariant &R) {
    // This is an opaque reference. Every value of the type that is not null is
    // correct.
    if (Expected.OpaqueRef) {
      return !R.isNull();
    }
    // Find if the expected value is null.
    if (Expected.Value.get<RefVariant>().isNull()) {
      return R.isNull();
    }
    // The value is not null. Compare the pointer values. An externref can hold
    // a numeric value.
    auto ExpPtr = reinterpret_cast<uintptr_t>(
        Expected.Value.get<RefVariant>().getPtr<void>());
    auto GotPtr = reinterpret_cast<uintptr_t>(R.getPtr<void>());
    return static_cast<uint32_t>(ExpPtr) == static_cast<uint32_t>(GotPtr);
  };

  // These are the scalar numeric types. Compare their bits directly.
  switch (Code) {
  case TypeCode::I32:
    if (Got.second.getCode() != TypeCode::I32) {
      return false;
    }
    return Got.first.get<uint32_t>() == Expected.Value.get<uint32_t>();
  case TypeCode::F32:
    if (Got.second.getCode() != TypeCode::F32) {
      return false;
    }
    if (Expected.NaN != WAST::Result::NaNPattern::None) {
      return matchNaN(Got.first.get<uint32_t>(), Expected.NaN, CanonicalNaN32);
    }
    return Got.first.get<uint32_t>() == Expected.Value.get<uint32_t>();
  case TypeCode::I64:
    if (Got.second.getCode() != TypeCode::I64) {
      return false;
    }
    return Got.first.get<uint64_t>() == Expected.Value.get<uint64_t>();
  case TypeCode::F64:
    if (Got.second.getCode() != TypeCode::F64) {
      return false;
    }
    if (Expected.NaN != WAST::Result::NaNPattern::None) {
      return matchNaN(Got.first.get<uint64_t>(), Expected.NaN, CanonicalNaN64);
    }
    return Got.first.get<uint64_t>() == Expected.Value.get<uint64_t>();
  default:
    break;
  }

  // These are the reference types. A reference matches only in its own
  // hierarchy, and its runtime heap type must fit the expected heap type.
  if (Expected.Type.isRefType()) {
    if (!Got.second.isRefType()) {
      return false;
    }
    const auto &R = Got.first.get<RefVariant>();
    // A bare (ref.null) matches every null reference.
    if (Expected.AnyNullRef) {
      return R.isNull();
    }
    const auto GotHierarchy = hierarchyOf(Got);
    // A bare (ref) matches every reference of the any hierarchy that is not
    // null.
    if (Expected.AnyNonNullRef) {
      return !R.isNull() && GotHierarchy == RefHierarchy::Any;
    }
    if (GotHierarchy == RefHierarchy::None ||
        GotHierarchy != hierarchyOf(HTCode)) {
      return false;
    }
    if (!R.isNull() && !fitsHeapType(HTCode, runtimeHeapType(R))) {
      return false;
    }
    return IsRefMatch(R);
  }

  // This is the V128 type.
  if (Code == TypeCode::V128) {
    if (Got.second.getCode() != TypeCode::V128) {
      return false;
    }
    const auto &GotV = Got.first.get<uint128_t>();
    const auto &ExpV = Expected.Value.get<uint128_t>();
    // Only the float shapes need a compare lane by lane, for the NaN patterns.
    // For every other shape, all lanes match if all 128 bits match.
    if (Expected.V128Shape == "f32x4"sv) {
      return compareFloatLanes<uint32_t>(GotV, ExpV, Expected.V128LaneNaN,
                                         CanonicalNaN32);
    }
    if (Expected.V128Shape == "f64x2"sv) {
      return compareFloatLanes<uint64_t>(GotV, ExpV, Expected.V128LaneNaN,
                                         CanonicalNaN64);
    }
    return GotV == ExpV;
  }

  return false;
}

bool Runner::compareResults(
    const std::vector<WAST::ResultOrEither> &Expected,
    const std::vector<std::pair<ValVariant, ValType>> &Got) const {
  if (Expected.size() != Got.size()) {
    return false;
  }
  for (size_t I = 0; I < Expected.size(); ++I) {
    bool Matched = false;
    for (const auto &Alt : Expected[I].Alternatives) {
      if (compareResult(Alt, Got[I])) {
        Matched = true;
        break;
      }
    }
    if (!Matched) {
      return false;
    }
  }
  return true;
}

bool Runner::compareResult(const ComponentValVariant &Expected,
                           const ComponentValVariant &Got) const {
  // A list of bytes is lifted as one block, and a script lists its values.
  if (const auto *Bytes = std::get_if<std::vector<uint8_t>>(&Got);
      Bytes != nullptr && isComponentVal<ListVal>(Expected)) {
    const auto &Elems = getComponentVal<ListVal>(Expected).Elements;
    return compareResults(
        Elems, std::vector<ComponentValVariant>(Bytes->begin(), Bytes->end()));
  }
  if (Expected.index() != Got.index()) {
    return false;
  }
  if (!std::holds_alternative<std::shared_ptr<ValComp>>(Expected)) {
    return Expected == Got;
  }
  const auto &CompE = std::get<std::shared_ptr<ValComp>>(Expected);
  const auto &CompG = std::get<std::shared_ptr<ValComp>>(Got);
  if (!CompE || !CompG || CompE->V.index() != CompG->V.index()) {
    return false;
  }
  auto SameOptional = [this](const std::optional<ComponentValVariant> &E,
                             const std::optional<ComponentValVariant> &G) {
    return E.has_value() == G.has_value() &&
           (!E.has_value() || compareResult(*E, *G));
  };
  if (const auto *List = std::get_if<ListVal>(&CompE->V)) {
    return compareResults(List->Elements, std::get<ListVal>(CompG->V).Elements);
  }
  if (const auto *Tuple = std::get_if<TupleVal>(&CompE->V)) {
    return compareResults(Tuple->Values, std::get<TupleVal>(CompG->V).Values);
  }
  if (const auto *Record = std::get_if<RecordVal>(&CompE->V)) {
    return compareResults(Record->Fields, std::get<RecordVal>(CompG->V).Fields);
  }
  if (const auto *Variant = std::get_if<VariantVal>(&CompE->V)) {
    const auto &Other = std::get<VariantVal>(CompG->V);
    return Variant->Case == Other.Case &&
           SameOptional(Variant->Payload, Other.Payload);
  }
  if (const auto *Enum = std::get_if<EnumVal>(&CompE->V)) {
    return Enum->Case == std::get<EnumVal>(CompG->V).Case;
  }
  if (const auto *Option = std::get_if<OptionVal>(&CompE->V)) {
    return SameOptional(Option->Value, std::get<OptionVal>(CompG->V).Value);
  }
  if (const auto *Result = std::get_if<ResultVal>(&CompE->V)) {
    const auto &Other = std::get<ResultVal>(CompG->V);
    return Result->IsOk == Other.IsOk &&
           SameOptional(Result->Payload, Other.Payload);
  }
  if (const auto *Flags = std::get_if<FlagsVal>(&CompE->V)) {
    return Flags->Bits == std::get<FlagsVal>(CompG->V).Bits;
  }
  return false;
}

bool Runner::compareResults(const std::vector<ComponentValVariant> &Expected,
                            const std::vector<ComponentValVariant> &Got) const {
  if (Expected.size() != Got.size()) {
    return false;
  }
  for (size_t I = 0; I < Expected.size(); ++I) {
    if (!compareResult(Expected[I], Got[I])) {
      return false;
    }
  }
  return true;
}

bool Runner::compareResults(
    const std::vector<ComponentValVariant> &Expected,
    const std::vector<std::pair<ComponentValVariant, ComponentValType>> &Got)
    const {
  if (Expected.size() != Got.size()) {
    return false;
  }
  for (size_t I = 0; I < Expected.size(); ++I) {
    if (!compareResult(Expected[I], Got[I].first)) {
      return false;
    }
  }
  return true;
}

bool Runner::stringContains(std::string_view Expected,
                            std::string_view Got) const {
  if (Expected.rfind(Got, 0) != 0) {
    spdlog::error("   ##### expected text : {}"sv, Expected);
    spdlog::error("   ######## error text : {}"sv, Got);
    return false;
  }
  return true;
}

void Runner::executeCommands(Span<const WAST::ScriptCommand> Commands,
                             const Configure &Conf, bool IsComponent,
                             ContextHandle RootCtx, std::string TestFile,
                             ThreadContexts &Threads,
                             FailureList *ThreadFailures) {
  // The state of the script.

  std::unordered_set<size_t> RegisteredAnonCmds;
  // The module definitions by id, with the latest one under the empty name.
  // They are kept only if the script has a module instance command.
  std::unordered_map<std::string, std::shared_ptr<WasmUnit>, Hash::Hash>
      Definitions;
  bool HasInstanceCmd = false;
  std::string LastModName;
  // The store name of the latest instance of each script id. A module command
  // with a bound id binds the id again.
  std::unordered_map<std::string, std::string, Hash::Hash> Bindings;
  // This is the stable storage of the resolved file paths. It keeps each
  // string_view valid.
  std::deque<std::string> ResolvedPaths;
  std::unordered_map<std::string, std::thread, Hash::Hash> ThreadMap;
  // The failures of the threads. The parent reports them after the join, so
  // that the failure callback runs only on the thread of the script.
  std::mutex ThreadResultMutex;
  FailureList ThreadResults;

  // Report a failure of the command at the line Line. A thread keeps its
  // failures for its parent.
  auto Fail = [&](uint32_t Line, std::string Message) {
    if (ThreadFailures != nullptr) {
      ThreadFailures->emplace_back(Line, std::move(Message));
    } else {
      OnFailure(TestFile, Line, Message);
    }
  };

  // The store names of the module instances.

  // The position of the command Cmd in Commands. It identifies a command,
  // also when two commands are on one line.
  auto CmdIndex = [&Commands](const WAST::ScriptCommand &Cmd) {
    return static_cast<size_t>(&Cmd - Commands.data());
  };

  // The store names of the runner start with the byte 0xFF. A name of a script
  // is valid UTF-8, which never holds this byte.
  constexpr std::string_view RunnerPrefix = "\xFF"sv;

  // A module that a thread shares has the name "\xFF$<id>" in the store of
  // the thread. The id is "m" from the WAST parser and "$m" from the JSON one.
  auto SharedName = [RunnerPrefix](std::string_view Id) {
    return std::string(RunnerPrefix) + "$" + std::string(Id);
  };

  // This lambda gives the store name of the instance that the script id Id
  // names. An id with no binding is a shared module of a thread.
  auto StoreName = [&](std::string_view Id) {
    if (auto It = Bindings.find(std::string(Id)); It != Bindings.end()) {
      return It->second;
    }
    return SharedName(Id);
  };

  // Give the store name "\xFF#<command index>" of a module command, the target
  // of the unnamed actions. An anonymous module with no register has no name.
  auto EnterModule = [&](const WAST::ScriptCommand &Cmd) -> std::string {
    std::string ModName;
    if (Cmd.ModuleName || RegisteredAnonCmds.count(CmdIndex(Cmd)) != 0) {
      ModName = std::string(RunnerPrefix) + "#" + std::to_string(CmdIndex(Cmd));
    }
    LastModName = ModName;
    return ModName;
  };

  // Bind the id of the command Cmd to the store name ModName after a
  // successful instantiation.
  auto BindModule = [&](const WAST::ScriptCommand &Cmd,
                        const std::string &ModName) {
    if (Cmd.ModuleName) {
      Bindings[std::string(*Cmd.ModuleName)] = ModName;
    }
  };

  // This lambda resolves the module name of an action.
  auto GetModuleName = [&](const WAST::Action &Act) -> std::string {
    if (Act.ModuleName) {
      return StoreName(*Act.ModuleName);
    }
    return LastModName;
  };

  // The sources and the definitions of the modules.

  // Give the source of the command Cmd for OnParse. A file source is the full
  // path in UTF-8, and ResolvedPaths keeps the string of the view.
  auto ResolveSource = [&](const WAST::ScriptCommand &Cmd)
      -> std::pair<std::string_view, WAST::ModuleType> {
    if (Cmd.ModType == WAST::ModuleType::TextFile ||
        Cmd.ModType == WAST::ModuleType::BinaryFile) {
      auto Path = u8path(TestFile).parent_path() / u8path(Cmd.ModuleSource);
      ResolvedPaths.push_back(u8string(Path));
      return {ResolvedPaths.back(), Cmd.ModType};
    }
    return {Cmd.ModuleSource, Cmd.ModType};
  };

#ifdef WASMEDGE_BUILD_WAT
  // Tell from the first byte of a file if the WAT parser takes the file as
  // text. The result is std::nullopt if this byte does not decide.
  auto FirstByteLooksLikeText = [](int C) -> std::optional<bool> {
    if (C == std::char_traits<char>::eof()) {
      return false;
    }
    const auto B = static_cast<unsigned char>(C);
    if (B == '(') {
      return true;
    }
    if (WAT::isWatSpace(B) || B == ';' || B == 0xEF) {
      return std::nullopt;
    }
    return false;
  };
#endif

  // Parse a module in the format that the script declares. A loader with WAT
  // input finds the format from the bytes, which can look like the other one.
  auto ParseSource = [&](std::string_view Source,
                         WAST::ModuleType Type) -> Expect<WasmUnit> {
#ifdef WASMEDGE_BUILD_WAT
    const bool IsFile = Type == WAST::ModuleType::TextFile ||
                        Type == WAST::ModuleType::BinaryFile;
    const bool IsText =
        Type == WAST::ModuleType::TextFile || Type == WAST::ModuleType::Text;
    std::string FileBytes;
    if (IsFile) {
      // A fixture that cannot be read is an error, and not an empty module.
      std::ifstream File(u8path(Source), std::ios::binary);
      if (!File) {
        return Unexpect(ErrCode::Value::IllegalPath);
      }
      // The first byte decides for most fixtures. The runner then reads the
      // file by its path, because an AOT runner compiles the file.
      const auto FirstByteText = FirstByteLooksLikeText(File.peek());
      if (File.bad()) {
        return Unexpect(ErrCode::Value::IllegalPath);
      }
      if (FirstByteText == IsText) {
        return OnParse(RootCtx, Source, Type, Conf);
      }
      FileBytes.assign(std::istreambuf_iterator<char>(File),
                       std::istreambuf_iterator<char>());
      if (File.bad()) {
        return Unexpect(ErrCode::Value::IllegalPath);
      }
    }
    const std::string_view Bytes =
        IsFile ? std::string_view(FileBytes) : Source;
    const bool LooksLikeText = WAT::Parser::maybeWAT(Span<const uint8_t>(
        reinterpret_cast<const uint8_t *>(Bytes.data()), Bytes.size()));
    // A loader without WAT input rejects the binary bytes that look like text.
    if (!IsText && LooksLikeText) {
      Configure BinaryConf(Conf);
      BinaryConf.setEnableWAT(false);
      Loader::Loader Ld(BinaryConf);
      EXPECTED_TRY(
          auto Mod,
          Ld.parseModule(Span<const uint8_t>(
              reinterpret_cast<const uint8_t *>(Bytes.data()), Bytes.size())));
      return WasmUnit(std::move(Mod));
    }
    // The WAT parser takes the text that does not look like text.
    if (IsText && !LooksLikeText) {
      EXPECTED_TRY(auto Mod, WAT::Parser(Conf).parseModule(Bytes));
      return WasmUnit(std::make_unique<AST::Module>(std::move(Mod)));
    }
#endif
    return OnParse(RootCtx, Source, Type, Conf);
  };

  // Store the unit Unit as the latest definition, and also under the id of
  // the command Cmd if it has one.
  auto AddDefinition = [&](const WAST::ScriptCommand &Cmd, WasmUnit &&Unit) {
    if (!HasInstanceCmd) {
      return;
    }
    auto Def = std::make_shared<WasmUnit>(std::move(Unit));
    if (Cmd.ModuleName) {
      Definitions[std::string(*Cmd.ModuleName)] = Def;
    }
    Definitions[std::string()] = std::move(Def);
  };

  // Find the definition of the module instance Cmd, the latest one if Cmd has
  // no definition id. A missing one is reported, and the result is then null.
  auto FindDefinition =
      [&](const WAST::ScriptCommand &Cmd,
          std::string_view What) -> std::shared_ptr<WasmUnit> {
    const std::string DefName(Cmd.DefinitionName.value_or(""sv));
    auto Def = Definitions.find(DefName);
    if (Def == Definitions.end()) {
      Fail(Cmd.Line, fmt::format("{} module definition not found: {}"sv, What,
                                 DefName.empty() ? "(latest)"s : DefName));
      return nullptr;
    }
    return Def->second;
  };

  // The actions.

  // Run the action Act. An invoke calls a function, and a get reads a
  // global. The value of a get is the one value of the result list.
  auto RunAction = [&](const WAST::Action &Act)
      -> Expect<std::vector<std::pair<ValVariant, ValType>>> {
    const auto ModName = GetModuleName(Act);
    if (Act.Type == WAST::ActionType::Get) {
      EXPECTED_TRY(auto Value, OnGet(RootCtx, ModName, Act.FieldName));
      return std::vector<std::pair<ValVariant, ValType>>{std::move(Value)};
    }
    return OnInvoke(RootCtx, ModName, Act.FieldName, Act.Args, Act.ArgTypes);
  };

  // Run the action Act of a component script. The types of the function place
  // the names in its arguments and in Consts, which Expected gets as values.
  auto RunCompAction = [&](const WAST::Action &Act, uint32_t Line,
                           const std::vector<WAST::ComponentConst> &Consts = {},
                           std::vector<ComponentValVariant> *Expected = nullptr)
      -> Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>> {
    // A component exports no global.
    if (Act.Type == WAST::ActionType::Get) {
      return Unexpect(ErrCode::Value::WrongInstanceAddress);
    }
    const auto ModName = GetModuleName(Act);
    const auto FailValue = [&Fail, Line](std::string Message) {
      Fail(Line, std::move(Message));
    };
    std::vector<ComponentValType> ParamTypes;
    const Runtime::Instance::ComponentInstance *TypeInst = nullptr;
    if (const auto *Func = OnCompFunction(RootCtx, ModName, Act.FieldName)) {
      ParamTypes = Func->getFuncType().getParamValTypes();
      TypeInst = Func->getTypeInstance();
      if (Expected != nullptr) {
        *Expected =
            makeComponentValues(Consts, Func->getFuncType().getResultValTypes(),
                                TypeInst, FailValue);
      }
    }
    return OnCompInvoke(
        RootCtx, ModName, Act.FieldName,
        makeComponentValues(Act.CompArgs, ParamTypes, TypeInst, FailValue));
  };

  // Run the action Act of a core script or of a component script only for
  // its error.
  auto RunActionForError = [&](const WAST::Action &Act,
                               uint32_t Line) -> Expect<void> {
    if (IsComponent) {
      EXPECTED_TRY(RunCompAction(Act, Line));
    } else {
      EXPECTED_TRY(RunAction(Act));
    }
    return {};
  };

  // Run the action of an assertion that expects the action to fail, and give
  // the error. A failure of the assertion is reported, and gives no error.
  auto RunFailingAction = [&](const WAST::ScriptCommand &Cmd,
                              std::string_view What) -> std::optional<ErrCode> {
    auto Res = RunActionForError(*Cmd.Act, Cmd.Line);
    if (Res) {
      Fail(Cmd.Line, fmt::format("{} expected failure"sv, What));
      return std::nullopt;
    }
    // A get cannot trap, so a get that fails never satisfies the assertion.
    if (Cmd.Act->Type == WAST::ActionType::Get) {
      Fail(Cmd.Line, fmt::format("{} get failed: {}"sv, What,
                                 WasmEdge::ErrCodeStr[Res.error().getEnum()]));
      return std::nullopt;
    }
    return Res.error();
  };

  // The checks of an expected error.

  // Check that the error E of the assertion What comes from one of the phases
  // Phases, and that its text is in the expected message of Cmd.
  auto ExpectError = [this, &Fail](const WAST::ScriptCommand &Cmd,
                                   const ErrCode &E,
                                   std::initializer_list<WasmPhase> Phases,
                                   std::string_view What) {
    const auto Str = WasmEdge::ErrCodeStr[E.getEnum()];
    // A fixture that cannot be read never satisfies an assertion, also if the
    // expected message is empty.
    if (E.getEnum() == ErrCode::Value::IllegalPath) {
      Fail(Cmd.Line,
           fmt::format("{} cannot read its module fixture: {}"sv, What, Str));
      return;
    }
    if (std::find(Phases.begin(), Phases.end(), E.getErrCodePhase()) ==
        Phases.end()) {
      Fail(Cmd.Line, fmt::format("{} wrong phase: {}"sv, What, Str));
    }
    if (!Cmd.ExpectedMessage.empty() &&
        !stringContains(Cmd.ExpectedMessage, Str)) {
      Fail(Cmd.Line, fmt::format("{} message mismatch"sv, What));
    }
  };

  // Give the unit that the assertion Cmd instantiates: its definition, or its
  // module after OnParse and OnValidate. A failure is reported and gives null.
  auto AssertionUnit = [&](const WAST::ScriptCommand &Cmd,
                           std::string_view What) -> std::shared_ptr<WasmUnit> {
    if (Cmd.InstanceOperand) {
      return FindDefinition(Cmd, What);
    }
    auto [Source, Type] = ResolveSource(Cmd);
    auto ParseRes = ParseSource(Source, Type);
    if (!ParseRes) {
      Fail(Cmd.Line,
           fmt::format("{} parse unexpectedly failed: {}"sv, What,
                       WasmEdge::ErrCodeStr[ParseRes.error().getEnum()]));
      return nullptr;
    }
    if (auto ValRes = OnValidate(RootCtx, *ParseRes); !ValRes) {
      Fail(Cmd.Line,
           fmt::format("{} validate unexpectedly failed: {}"sv, What,
                       WasmEdge::ErrCodeStr[ValRes.error().getEnum()]));
      return nullptr;
    }
    // An inline module is also the latest definition, as in the script grammar.
    // The target of the unnamed actions does not change.
    auto Unit = std::make_shared<WasmUnit>(std::move(*ParseRes));
    if (HasInstanceCmd) {
      Definitions[std::string()] = Unit;
    }
    return Unit;
  };

  // Instantiate the unit of the assertion Cmd, and check that it fails in the
  // phase Phase: the instantiation for a link error, the execution for a trap.
  auto ExpectInstantiationError = [&](const WAST::ScriptCommand &Cmd,
                                      WasmPhase Phase, std::string_view What) {
    auto Unit = AssertionUnit(Cmd, What);
    if (!Unit) {
      return;
    }
    if (auto InstRes = OnInstantiate(RootCtx, "", *Unit); InstRes) {
      Fail(Cmd.Line, fmt::format("{} expected failure"sv, What));
    } else {
      ExpectError(Cmd, InstRes.error(), {Phase}, What);
    }
  };

  // Find the anonymous modules that a register command names, so that their
  // instances get a store name. A module definition creates no instance.
  {
    std::optional<size_t> LastAnonCmd;
    for (const auto &Cmd : Commands) {
      HasInstanceCmd |=
          Cmd.Type == WAST::CommandType::ModuleInstance || Cmd.InstanceOperand;
      if (Cmd.Type == WAST::CommandType::Module ||
          Cmd.Type == WAST::CommandType::ModuleInstance) {
        LastAnonCmd = Cmd.ModuleName ? std::nullopt
                                     : std::optional<size_t>(CmdIndex(Cmd));
      } else if (Cmd.Type == WAST::CommandType::Register && !Cmd.ModuleName &&
                 LastAnonCmd) {
        RegisteredAnonCmds.insert(*LastAnonCmd);
      }
    }
  }

  // Run the commands.
  for (const auto &Cmd : Commands) {
#ifndef WASMEDGE_BUILD_WAT
    // A build without the WAT loader cannot load a text module, so it skips
    // the commands of a text module.
    if (!Cmd.ModuleSource.empty() &&
        (Cmd.ModType == WAST::ModuleType::Text ||
         Cmd.ModType == WAST::ModuleType::TextFile ||
         Cmd.ModType == WAST::ModuleType::Quote)) {
      continue;
    }
#endif
    switch (Cmd.Type) {
    case WAST::CommandType::Module: {
      const auto ModName = EnterModule(Cmd);

      auto [Source, Type] = ResolveSource(Cmd);

      // Run OnParse.
      auto ParseRes = ParseSource(Source, Type);
      if (!ParseRes) {
        Fail(Cmd.Line,
             fmt::format("Module parse failed: {}"sv,
                         WasmEdge::ErrCodeStr[ParseRes.error().getEnum()]));
        break;
      }

      // Run OnValidate.
      auto ValRes = OnValidate(RootCtx, *ParseRes);
      if (!ValRes) {
        Fail(Cmd.Line,
             fmt::format("Module validate failed: {}"sv,
                         WasmEdge::ErrCodeStr[ValRes.error().getEnum()]));
        break;
      }

      // Run OnInstantiate.
      auto InstRes = OnInstantiate(RootCtx, ModName, *ParseRes);
      if (!InstRes) {
        Fail(Cmd.Line,
             fmt::format("Module instantiate failed: {}"sv,
                         WasmEdge::ErrCodeStr[InstRes.error().getEnum()]));
        break;
      }
      BindModule(Cmd, ModName);
      // A plain module is also a definition.
      AddDefinition(Cmd, std::move(*ParseRes));
      break;
    }
    case WAST::CommandType::ModuleDefinition: {
      // A definition creates no instance, so it does not change the target of
      // the actions that do not name a module.

      auto [Source, Type] = ResolveSource(Cmd);

      // Run OnParse.
      auto ParseRes = ParseSource(Source, Type);
      if (!ParseRes) {
        Fail(Cmd.Line,
             fmt::format("Module define parse failed: {}"sv,
                         WasmEdge::ErrCodeStr[ParseRes.error().getEnum()]));
        break;
      }

      // Run OnValidate.
      auto ValRes = OnValidate(RootCtx, *ParseRes);
      if (!ValRes) {
        Fail(Cmd.Line,
             fmt::format("Module define validate failed: {}"sv,
                         WasmEdge::ErrCodeStr[ValRes.error().getEnum()]));
        break;
      }

      // Store the unit for an instantiation that comes later.
      AddDefinition(Cmd, std::move(*ParseRes));
      break;
    }
    case WAST::CommandType::ModuleInstance: {
      auto Def = FindDefinition(Cmd, "module instance"sv);
      if (!Def) {
        break;
      }
      const auto ModName = EnterModule(Cmd);
      if (auto Res = OnInstantiate(RootCtx, ModName, *Def); !Res) {
        Fail(Cmd.Line,
             fmt::format("Module instance failed: {}"sv,
                         WasmEdge::ErrCodeStr[Res.error().getEnum()]));
        break;
      }
      BindModule(Cmd, ModName);
      break;
    }
    case WAST::CommandType::Register: {
      // Add the register name to the instance now, so that no earlier import
      // sees the name. A module can take more than one name.
      if (Cmd.RegisterName.find(RunnerPrefix) != std::string_view::npos) {
        Fail(Cmd.Line, "Register name is not valid UTF-8"s);
        break;
      }
      const auto ModName =
          Cmd.ModuleName ? StoreName(*Cmd.ModuleName) : LastModName;
      if (auto Res =
              OnRegister(RootCtx, ModName, std::string(Cmd.RegisterName));
          !Res) {
        Fail(Cmd.Line,
             fmt::format("Register failed: {}"sv,
                         WasmEdge::ErrCodeStr[Res.error().getEnum()]));
      }
      break;
    }
    case WAST::CommandType::Action: {
      if (!Cmd.Act) {
        break;
      }
      // A bare action fails the unit if it does not succeed, so it counts
      // as an assertion.
      if (auto Res = RunActionForError(*Cmd.Act, Cmd.Line); !Res) {
        Fail(Cmd.Line,
             fmt::format("Action failed: {}"sv,
                         WasmEdge::ErrCodeStr[Res.error().getEnum()]));
      }
      break;
    }
    case WAST::CommandType::AssertReturn: {
      if (!Cmd.Act) {
        Fail(Cmd.Line, "assert_return has no action"s);
        break;
      }
      if (IsComponent) {
        std::vector<ComponentValVariant> Expected;
        if (auto Res = RunCompAction(*Cmd.Act, Cmd.Line, Cmd.CompExpected,
                                     &Expected)) {
          if (!compareResults(Expected, *Res)) {
            Fail(Cmd.Line, "assert_return mismatch"s);
          }
        } else {
          Fail(Cmd.Line,
               fmt::format("assert_return action failed: {}"sv,
                           WasmEdge::ErrCodeStr[Res.error().getEnum()]));
        }
        break;
      }
      auto Res = RunAction(*Cmd.Act);
      if (!Res) {
        Fail(Cmd.Line,
             fmt::format("assert_return action failed: {}"sv,
                         WasmEdge::ErrCodeStr[Res.error().getEnum()]));
        break;
      }
      if (!compareResults(Cmd.Expected, *Res)) {
        Fail(Cmd.Line, "assert_return mismatch"s);
      }
      break;
    }
    case WAST::CommandType::AssertTrap: {
      if (Cmd.Act) {
        if (auto Err = RunFailingAction(Cmd, "assert_trap"sv)) {
          ExpectError(Cmd, *Err, {WasmPhase::Execution}, "assert_trap");
        }
      } else if (!Cmd.ModuleSource.empty() || Cmd.InstanceOperand) {
        // The module traps at the instantiation, in its start function or in
        // the initialization of a segment.
        ExpectInstantiationError(Cmd, WasmPhase::Execution, "assert_trap"sv);
      } else {
        Fail(Cmd.Line, "assert_trap has no action or module"s);
      }
      break;
    }
    case WAST::CommandType::AssertExhaustion: {
      if (!Cmd.Act) {
        Fail(Cmd.Line, "assert_exhaustion has no action"s);
        break;
      }
      if (auto Err = RunFailingAction(Cmd, "assert_exhaustion"sv);
          Err && Err->getEnum() != ErrCode::Value::CallStackExhausted) {
        Fail(Cmd.Line, fmt::format("assert_exhaustion wrong error: {}"sv,
                                   WasmEdge::ErrCodeStr[Err->getEnum()]));
      }
      break;
    }
    case WAST::CommandType::AssertInvalid: {
      if (IsComponent && Cmd.ModType != WAST::ModuleType::BinaryFile &&
          Cmd.ModType != WAST::ModuleType::Binary) {
        break;
      }

      auto [Source, Type] = ResolveSource(Cmd);

      // A text module must parse, because the converter reports only the
      // syntax errors. The binary loader reports some validation errors itself.

      // Run OnParse.
      auto ParseRes = ParseSource(Source, Type);
      if (!ParseRes) {
        if (Type == WAST::ModuleType::Text ||
            Type == WAST::ModuleType::TextFile) {
          Fail(Cmd.Line,
               fmt::format("assert_invalid text module failed to parse: {}"sv,
                           WasmEdge::ErrCodeStr[ParseRes.error().getEnum()]));
        } else {
          ExpectError(Cmd, ParseRes.error(), {WasmPhase::Validation},
                      "assert_invalid");
        }
        break;
      }

      // Run OnValidate. This step must fail.
      auto ValRes = OnValidate(RootCtx, *ParseRes);
      if (ValRes) {
        Fail(Cmd.Line, "assert_invalid expected failure"s);
      } else {
        ExpectError(Cmd, ValRes.error(), {WasmPhase::Validation},
                    "assert_invalid");
      }
      break;
    }
    case WAST::CommandType::AssertMalformed: {
      if (IsComponent && Cmd.ModType != WAST::ModuleType::BinaryFile &&
          Cmd.ModType != WAST::ModuleType::Binary) {
        break;
      }

      auto [Source, Type] = ResolveSource(Cmd);

      // The phase test is strict for a text module too. This test finds a
      // wrong class of error from the loader or from the validator.

      // Run only OnParse. This step must fail.
      auto ParseRes = ParseSource(Source, Type);
      if (ParseRes) {
        Fail(Cmd.Line, "assert_malformed expected failure"s);
      } else {
        ExpectError(Cmd, ParseRes.error(), {WasmPhase::Loading},
                    "assert_malformed");
      }
      break;
    }
    case WAST::CommandType::AssertUnlinkable:
    case WAST::CommandType::AssertUninstantiable: {
      // An unlinkable module fails in the instantiation, at the import matching
      // or the segment bounds. An uninstantiable module traps in the execution.
      if (Cmd.Type == WAST::CommandType::AssertUnlinkable) {
        ExpectInstantiationError(Cmd, WasmPhase::Instantiation,
                                 "assert_unlinkable"sv);
      } else {
        ExpectInstantiationError(Cmd, WasmPhase::Execution,
                                 "assert_uninstantiable"sv);
      }
      break;
    }
    case WAST::CommandType::AssertException: {
      if (IsComponent) {
        Fail(Cmd.Line, "assert_exception not supported for components"s);
        break;
      }
      if (Cmd.Act) {
        if (auto Err = RunFailingAction(Cmd, "assert_exception"sv);
            Err && Err->getEnum() != ErrCode::Value::UncaughtException) {
          Fail(Cmd.Line, fmt::format("assert_exception wrong error: {}"sv,
                                     WasmEdge::ErrCodeStr[Err->getEnum()]));
        }
      } else {
        Fail(Cmd.Line, "assert_exception has no action"s);
      }
      break;
    }
    case WAST::CommandType::Thread: {
      if (!OnInit) {
        break;
      }
      std::string ThreadName;
      if (Cmd.ThreadName) {
        ThreadName = std::string(*Cmd.ThreadName);
      }

      if (ThreadMap.find(ThreadName) != ThreadMap.end()) {
        Fail(Cmd.Line, fmt::format("Duplicate thread name: {}"sv, ThreadName));
        break;
      }

      // A shared module keeps its script id in the thread. A register
      // command of the thread then adds the name that its imports use.
      std::vector<std::pair<std::string, std::string>> SharedModules;
      for (const auto &OrigName : Cmd.SharedModules) {
        SharedModules.emplace_back(StoreName(OrigName), SharedName(OrigName));
      }

      // The context stays after the thread: a shared module can refer to the
      // instances that the thread made.
      auto ChildCtx = OnInit(RootCtx, SharedModules);
      {
        std::lock_guard<std::mutex> Lock(Threads.Mutex);
        Threads.Handles.push_back(ChildCtx);
      }

      ThreadMap.emplace(
          ThreadName,
          std::thread([this, ChildCtx, SubCmds = Cmd.SubCommands, Conf,
                       IsComponent, TestFile, &Threads, &ThreadResultMutex,
                       &ThreadResults]() mutable {
            FailureList Results;
            executeCommands(SubCmds, Conf, IsComponent, ChildCtx, TestFile,
                            Threads, &Results);
            std::lock_guard<std::mutex> Lock(ThreadResultMutex);
            ThreadResults.insert(ThreadResults.end(),
                                 std::make_move_iterator(Results.begin()),
                                 std::make_move_iterator(Results.end()));
          }));
      break;
    }
    case WAST::CommandType::Wait: {
      if (Cmd.ThreadName) {
        auto It = ThreadMap.find(std::string(*Cmd.ThreadName));
        if (It != ThreadMap.end()) {
          if (It->second.joinable()) {
            It->second.join();
          }
          ThreadMap.erase(It);
        } else {
          Fail(Cmd.Line,
               fmt::format("Wait for unknown thread: {}"sv, *Cmd.ThreadName));
        }
      }
      break;
    }
    }
  }
  // For safety, join each thread that no command waited for.
  for (auto &[Name, Thread] : ThreadMap) {
    if (Thread.joinable()) {
      Thread.join();
    }
  }

  // Every new thread joined. Report their failures on this thread.
  {
    std::lock_guard<std::mutex> Lock(ThreadResultMutex);
    for (auto &[Line, Message] : ThreadResults) {
      Fail(Line, std::move(Message));
    }
    ThreadResults.clear();
  }
}

} // namespace WAST
} // namespace WasmEdge
