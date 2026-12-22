// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "wit/witjson.h"
#include "core/json.h"
#include "core/jsonread.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fmt/format.h>
#include <limits>
#include <type_traits>
#include <utility>

namespace WasmEdge {
namespace Agent {

using namespace std::literals;

namespace {

using Kind = WitShape::Kind;
using Element = simdjson::dom::element;
using DocMap = std::map<std::string, std::string>;
using ValueOrError = cxx20::expected<ComponentValVariant, std::string>;

constexpr std::array ResultLabels{"ok"sv, "err"sv};

/// A field of an argument object: its WIT name and its shape.
struct FieldRef {
  std::string_view Label;
  const WitShape *Shape;
};

std::string jsonName(std::string_view Label) {
  std::string Name(Label);
  std::replace(Name.begin(), Name.end(), '-', '_');
  return Name;
}

std::string_view caseLabel(const WitShape &Shape, size_t Index) {
  if (Shape.Case == Kind::Result) {
    return ResultLabels[Index];
  }
  return Shape.Labels[Index];
}

size_t caseCount(const WitShape &Shape) {
  return Shape.Case == Kind::Result ? ResultLabels.size() : Shape.Labels.size();
}

const WitShape *itemAt(const WitShape &Shape, size_t Index) {
  return Index < Shape.Items.size() && Shape.Items[Index] ? &*Shape.Items[Index]
                                                          : nullptr;
}

bool isRequired(const WitShape &Shape) {
  return Shape.Case != Kind::Option && Shape.Case != Kind::Bool;
}

std::vector<FieldRef> recordFields(const WitShape &Record) {
  std::vector<FieldRef> Fields;
  for (size_t I = 0; I < Record.Labels.size() && I < Record.Items.size(); ++I) {
    if (Record.Items[I]) {
      Fields.push_back({Record.Labels[I], &*Record.Items[I]});
    }
  }
  return Fields;
}

std::string_view kindName(Kind Case) {
  switch (Case) {
  case Kind::S8:
    return "s8"sv;
  case Kind::U8:
    return "u8"sv;
  case Kind::S16:
    return "s16"sv;
  case Kind::U16:
    return "u16"sv;
  case Kind::S32:
    return "s32"sv;
  case Kind::U32:
    return "u32"sv;
  case Kind::S64:
    return "s64"sv;
  case Kind::U64:
    return "u64"sv;
  default:
    return "a number"sv;
  }
}

template <typename T> const T *aggregate(const ComponentValVariant &Value) {
  return isComponentVal<T>(Value) ? &getComponentVal<T>(Value) : nullptr;
}

std::string encodeUtf8(uint32_t Code) {
  std::string Out;
  if (Code < 0x80) {
    Out += static_cast<char>(Code);
  } else if (Code < 0x800) {
    Out += static_cast<char>(0xC0 | (Code >> 6));
    Out += static_cast<char>(0x80 | (Code & 0x3F));
  } else if (Code < 0x10000) {
    Out += static_cast<char>(0xE0 | (Code >> 12));
    Out += static_cast<char>(0x80 | ((Code >> 6) & 0x3F));
    Out += static_cast<char>(0x80 | (Code & 0x3F));
  } else {
    Out += static_cast<char>(0xF0 | (Code >> 18));
    Out += static_cast<char>(0x80 | ((Code >> 12) & 0x3F));
    Out += static_cast<char>(0x80 | ((Code >> 6) & 0x3F));
    Out += static_cast<char>(0x80 | (Code & 0x3F));
  }
  return Out;
}

uint32_t decodeUtf8(std::string_view Text) {
  const auto Byte = [&](size_t I) { return static_cast<uint8_t>(Text[I]); };
  switch (Text.size()) {
  case 1:
    return Byte(0);
  case 2:
    return (uint32_t{Byte(0)} & 0x1F) << 6 | (Byte(1) & 0x3F);
  case 3:
    return (uint32_t{Byte(0)} & 0x0F) << 12 | (uint32_t{Byte(1)} & 0x3F) << 6 |
           (Byte(2) & 0x3F);
  default:
    return (uint32_t{Byte(0)} & 0x07) << 18 | (uint32_t{Byte(1)} & 0x3F) << 12 |
           (uint32_t{Byte(2)} & 0x3F) << 6 | (Byte(3) & 0x3F);
  }
}

// ---- JSON Schema ----

class SchemaWriter {
public:
  explicit SchemaWriter(const ShapeDocs &Docs) noexcept : Docs(Docs) {}

  void shape(const WitShape &Shape, const std::string *Description);
  void object(const std::vector<FieldRef> &Fields, const DocMap *FieldDocs,
              const std::string *Description);
  std::string take() { return W.take(); }

private:
  const DocMap *itemDocs(const WitShape &Shape) const;
  static const std::string *docOf(const DocMap *Map, std::string_view Label);
  void typed(std::string_view Type) { W.key("type"sv).string(Type); }
  template <typename T> void integer();
  void cases(const WitShape &Shape, const DocMap *CaseDocs);
  void labels(const std::vector<std::string> &Labels);
  void describe(const std::string *Description) {
    if (Description != nullptr) {
      W.key("description"sv).string(*Description);
    }
  }
  static std::optional<std::string> labelText(const WitShape &Shape,
                                              const DocMap *LabelDocs);

  const ShapeDocs &Docs;
  JsonWriter W;
};

const DocMap *SchemaWriter::itemDocs(const WitShape &Shape) const {
  if (Shape.Case != Kind::Record && Shape.Case != Kind::Variant &&
      Shape.Case != Kind::Enum && Shape.Case != Kind::Flags) {
    return nullptr;
  }
  std::vector<std::string> Key = Shape.Labels;
  std::sort(Key.begin(), Key.end());
  const auto It = Docs.Items.find(Key);
  return It == Docs.Items.end() ? nullptr : &It->second;
}

const std::string *SchemaWriter::docOf(const DocMap *Map,
                                       std::string_view Label) {
  if (Map == nullptr) {
    return nullptr;
  }
  const auto It = Map->find(std::string(Label));
  return It == Map->end() ? nullptr : &It->second;
}

template <typename T> void SchemaWriter::integer() {
  typed("integer"sv);
  W.key("minimum"sv)
      .number(static_cast<int64_t>(std::numeric_limits<T>::min()));
  if constexpr (sizeof(T) < sizeof(uint64_t)) {
    W.key("maximum"sv)
        .number(static_cast<int64_t>(std::numeric_limits<T>::max()));
  }
}

void SchemaWriter::labels(const std::vector<std::string> &Labels) {
  W.key("enum"sv).beginArray();
  for (const auto &Label : Labels) {
    W.string(Label);
  }
  W.endArray();
}

std::optional<std::string> SchemaWriter::labelText(const WitShape &Shape,
                                                   const DocMap *LabelDocs) {
  std::string Text;
  for (const auto &Label : Shape.Labels) {
    if (const auto *Doc = docOf(LabelDocs, Label)) {
      if (!Text.empty()) {
        Text += '\n';
      }
      Text += fmt::format("{}: {}"sv, Label, *Doc);
    }
  }
  if (Text.empty()) {
    return std::nullopt;
  }
  return Text;
}

void SchemaWriter::cases(const WitShape &Shape, const DocMap *CaseDocs) {
  W.key("oneOf"sv).beginArray();
  for (size_t I = 0; I < caseCount(Shape); ++I) {
    const std::string_view Label = caseLabel(Shape, I);
    const auto &Payload =
        I < Shape.Items.size() ? Shape.Items[I] : std::optional<WitShape>{};
    W.beginObject();
    if (!Payload) {
      W.key("const"sv).string(Label);
    } else {
      typed("object"sv);
      W.key("properties"sv).beginObject().key(Label);
      shape(*Payload, nullptr);
      W.endObject();
      W.key("required"sv).beginArray().string(Label).endArray();
      W.key("additionalProperties"sv).boolean(false);
    }
    describe(docOf(CaseDocs, Label));
    W.endObject();
  }
  W.endArray();
}

void SchemaWriter::object(const std::vector<FieldRef> &Fields,
                          const DocMap *FieldDocs,
                          const std::string *Description) {
  W.beginObject();
  typed("object"sv);
  W.key("properties"sv).beginObject();
  for (const auto &Field : Fields) {
    W.key(jsonName(Field.Label));
    shape(*Field.Shape, docOf(FieldDocs, Field.Label));
  }
  W.endObject();
  W.key("required"sv).beginArray();
  for (const auto &Field : Fields) {
    if (isRequired(*Field.Shape)) {
      W.string(jsonName(Field.Label));
    }
  }
  W.endArray();
  W.key("additionalProperties"sv).boolean(false);
  describe(Description);
  W.endObject();
}

void SchemaWriter::shape(const WitShape &Shape,
                         const std::string *Description) {
  if (Shape.Case == Kind::Record) {
    object(recordFields(Shape), itemDocs(Shape), Description);
    return;
  }
  W.beginObject();
  switch (Shape.Case) {
  case Kind::Bool:
    typed("boolean"sv);
    break;
  case Kind::S8:
    integer<int8_t>();
    break;
  case Kind::U8:
    integer<uint8_t>();
    break;
  case Kind::S16:
    integer<int16_t>();
    break;
  case Kind::U16:
    integer<uint16_t>();
    break;
  case Kind::S32:
    integer<int32_t>();
    break;
  case Kind::U32:
    integer<uint32_t>();
    break;
  case Kind::S64:
    typed("integer"sv);
    break;
  case Kind::U64:
    integer<uint64_t>();
    break;
  case Kind::F32:
  case Kind::F64:
    typed("number"sv);
    break;
  case Kind::Char:
    typed("string"sv);
    W.key("minLength"sv).number(uint64_t{1});
    W.key("maxLength"sv).number(uint64_t{1});
    break;
  case Kind::String:
    typed("string"sv);
    break;
  case Kind::List:
    typed("array"sv);
    W.key("items"sv);
    if (const WitShape *Element = itemAt(Shape, 0)) {
      shape(*Element, nullptr);
    } else {
      W.beginObject().endObject();
    }
    if (Shape.FixedLength) {
      W.key("minItems"sv).number(uint64_t{*Shape.FixedLength});
      W.key("maxItems"sv).number(uint64_t{*Shape.FixedLength});
    }
    break;
  case Kind::Tuple:
    typed("array"sv);
    W.key("prefixItems"sv).beginArray();
    for (const auto &Item : Shape.Items) {
      if (Item) {
        shape(*Item, nullptr);
      }
    }
    W.endArray();
    W.key("minItems"sv).number(uint64_t{Shape.Items.size()});
    W.key("maxItems"sv).number(uint64_t{Shape.Items.size()});
    break;
  case Kind::Option:
    W.key("anyOf"sv).beginArray();
    if (const WitShape *Element = itemAt(Shape, 0)) {
      shape(*Element, nullptr);
    }
    W.beginObject();
    typed("null"sv);
    W.endObject().endArray();
    break;
  case Kind::Enum:
    typed("string"sv);
    labels(Shape.Labels);
    break;
  case Kind::Variant:
    cases(Shape, itemDocs(Shape));
    break;
  case Kind::Result:
    cases(Shape, nullptr);
    break;
  case Kind::Flags:
    typed("array"sv);
    W.key("items"sv).beginObject();
    typed("string"sv);
    labels(Shape.Labels);
    W.endObject();
    W.key("uniqueItems"sv).boolean(true);
    break;
  default:
    break;
  }
  if (Description == nullptr &&
      (Shape.Case == Kind::Enum || Shape.Case == Kind::Flags)) {
    const auto Text = labelText(Shape, itemDocs(Shape));
    describe(Text ? &*Text : nullptr);
  } else {
    describe(Description);
  }
  W.endObject();
}

// ---- JSON to values ----

cxx20::unexpected<std::string> fail(std::string_view Path,
                                    std::string_view What) {
  return cxx20::unexpected(fmt::format("{}: {}"sv, Path, What));
}

ValueOrError read(const WitShape &Shape, Element E, const std::string &Path);

template <typename T>
ValueOrError readInteger(Element E, const std::string &Path, Kind Case) {
  using Limits = std::numeric_limits<T>;
  bool InRange = false;
  T Value{};
  if (int64_t Signed;
      E.type() == simdjson::dom::element_type::INT64 && !E.get(Signed)) {
    if (Signed < 0) {
      InRange =
          std::is_signed_v<T> && Signed >= static_cast<int64_t>(Limits::min());
    } else {
      InRange =
          static_cast<uint64_t>(Signed) <= static_cast<uint64_t>(Limits::max());
    }
    Value = static_cast<T>(Signed);
  } else if (uint64_t Unsigned;
             E.type() == simdjson::dom::element_type::UINT64 &&
             !E.get(Unsigned)) {
    InRange = Unsigned <= static_cast<uint64_t>(Limits::max());
    Value = static_cast<T>(Unsigned);
  } else if (double Real; E.type() == simdjson::dom::element_type::DOUBLE &&
                          !E.get(Real) && std::isfinite(Real) &&
                          std::trunc(Real) == Real) {
    InRange = Real >= static_cast<double>(Limits::min()) &&
              Real < static_cast<double>(Limits::max()) + 1.0;
    if (InRange) {
      Value = static_cast<T>(Real);
    }
  } else {
    return fail(Path, "expected an integer"sv);
  }
  if (!InRange) {
    return fail(Path, fmt::format("{} is out of range for {}"sv, minify(E),
                                  kindName(Case)));
  }
  return ComponentValVariant{Value};
}

cxx20::expected<double, std::string> readNumber(Element E,
                                                const std::string &Path) {
  switch (E.type()) {
  case simdjson::dom::element_type::INT64:
    return static_cast<double>(E.get_int64().value_unsafe());
  case simdjson::dom::element_type::UINT64:
    return static_cast<double>(E.get_uint64().value_unsafe());
  case simdjson::dom::element_type::DOUBLE:
    return E.get_double().value_unsafe();
  default:
    return fail(Path, "expected a number"sv);
  }
}

cxx20::expected<std::vector<ComponentValVariant>, std::string>
readFields(const std::vector<FieldRef> &Fields, Element E,
           const std::string &Path) {
  simdjson::dom::object Object;
  if (E.get(Object)) {
    return fail(Path, "expected an object"sv);
  }
  for (auto Member : Object) {
    const bool Known =
        std::any_of(Fields.begin(), Fields.end(), [&](const FieldRef &Field) {
          return jsonName(Field.Label) == Member.key;
        });
    if (!Known) {
      return fail(fmt::format("{}.{}"sv, Path, Member.key),
                  "unexpected property"sv);
    }
  }
  std::vector<ComponentValVariant> Values;
  Values.reserve(Fields.size());
  for (const auto &Field : Fields) {
    const std::string Name = jsonName(Field.Label);
    const std::string FieldPath = fmt::format("{}.{}"sv, Path, Name);
    Element Member;
    if (Object[Name].get(Member)) {
      if (Field.Shape->Case == Kind::Option) {
        Values.push_back(makeComponentVal(OptionVal{}));
      } else if (Field.Shape->Case == Kind::Bool) {
        Values.emplace_back(false);
      } else {
        return fail(FieldPath, "missing required property"sv);
      }
      continue;
    }
    auto Value = read(*Field.Shape, Member, FieldPath);
    if (!Value) {
      return cxx20::unexpected(std::move(Value.error()));
    }
    Values.push_back(std::move(*Value));
  }
  return Values;
}

std::optional<size_t> findLabel(const WitShape &Shape, std::string_view Name) {
  for (size_t I = 0; I < caseCount(Shape); ++I) {
    if (caseLabel(Shape, I) == Name) {
      return I;
    }
  }
  return std::nullopt;
}

ValueOrError makeCase(const WitShape &Shape, size_t Index,
                      std::optional<ComponentValVariant> Payload) {
  if (Shape.Case == Kind::Result) {
    return makeComponentVal(ResultVal{Index == 0, std::move(Payload)});
  }
  return makeComponentVal(
      VariantVal{static_cast<uint32_t>(Index), std::move(Payload)});
}

ValueOrError readCase(const WitShape &Shape, Element E,
                      const std::string &Path) {
  if (std::string_view Name; !E.get(Name)) {
    const auto Index = findLabel(Shape, Name);
    if (!Index) {
      return fail(Path, fmt::format("unknown case `{}`"sv, Name));
    }
    if (itemAt(Shape, *Index) != nullptr) {
      return fail(Path, fmt::format("case `{}` needs a payload"sv, Name));
    }
    return makeCase(Shape, *Index, std::nullopt);
  }
  simdjson::dom::object Object;
  if (E.get(Object) || Object.size() != 1) {
    return fail(Path, "expected a case name or an object with one case"sv);
  }
  const auto Member = *Object.begin();
  const auto Index = findLabel(Shape, Member.key);
  if (!Index) {
    return fail(Path, fmt::format("unknown case `{}`"sv, Member.key));
  }
  const WitShape *Payload = itemAt(Shape, *Index);
  const std::string CasePath = fmt::format("{}.{}"sv, Path, Member.key);
  if (Payload == nullptr) {
    if (!Member.value.is_null()) {
      return fail(CasePath, "this case takes no payload"sv);
    }
    return makeCase(Shape, *Index, std::nullopt);
  }
  auto Value = read(*Payload, Member.value, CasePath);
  if (!Value) {
    return Value;
  }
  return makeCase(Shape, *Index, std::move(*Value));
}

ValueOrError readFlags(const WitShape &Shape, Element E,
                       const std::string &Path) {
  simdjson::dom::array Array;
  if (E.get(Array)) {
    return fail(Path, "expected an array of flag names"sv);
  }
  FlagsVal Flags;
  Flags.Bits.assign(Shape.Labels.size(), false);
  size_t Position = 0;
  for (auto Item : Array) {
    const std::string ItemPath = fmt::format("{}[{}]"sv, Path, Position++);
    std::string_view Name;
    if (Item.get(Name)) {
      return fail(ItemPath, "expected a flag name"sv);
    }
    const auto It = std::find(Shape.Labels.begin(), Shape.Labels.end(), Name);
    if (It == Shape.Labels.end()) {
      return fail(ItemPath, fmt::format("unknown flag `{}`"sv, Name));
    }
    const auto Index = static_cast<size_t>(It - Shape.Labels.begin());
    if (Flags.Bits[Index]) {
      return fail(ItemPath, fmt::format("flag `{}` is listed twice"sv, Name));
    }
    Flags.Bits[Index] = true;
  }
  return makeComponentVal(std::move(Flags));
}

ValueOrError readList(const WitShape &Shape, Element E,
                      const std::string &Path) {
  simdjson::dom::array Array;
  if (E.get(Array)) {
    return fail(Path, "expected an array"sv);
  }
  if (Shape.FixedLength && Array.size() != *Shape.FixedLength) {
    return fail(Path, fmt::format("expected {} items"sv, *Shape.FixedLength));
  }
  const WitShape *ElementShape = itemAt(Shape, 0);
  if (ElementShape == nullptr) {
    return fail(Path, "unsupported type"sv);
  }
  const WitShape &Element = *ElementShape;
  std::vector<ComponentValVariant> Values;
  size_t Position = 0;
  for (auto Item : Array) {
    auto Value = read(Element, Item, fmt::format("{}[{}]"sv, Path, Position++));
    if (!Value) {
      return Value;
    }
    Values.push_back(std::move(*Value));
  }
  if (Element.Case == Kind::U8) {
    std::vector<uint8_t> Bytes;
    Bytes.reserve(Values.size());
    for (const auto &Value : Values) {
      Bytes.push_back(std::get<uint8_t>(Value));
    }
    return ComponentValVariant{std::move(Bytes)};
  }
  return makeComponentVal(ListVal{std::move(Values)});
}

ValueOrError readTuple(const WitShape &Shape, Element E,
                       const std::string &Path) {
  simdjson::dom::array Array;
  if (E.get(Array)) {
    return fail(Path, "expected an array"sv);
  }
  if (Array.size() != Shape.Items.size()) {
    return fail(Path, fmt::format("expected {} items"sv, Shape.Items.size()));
  }
  TupleVal Tuple;
  size_t Position = 0;
  for (auto Item : Array) {
    const auto &ItemShape = Shape.Items[Position];
    const std::string ItemPath = fmt::format("{}[{}]"sv, Path, Position++);
    if (!ItemShape) {
      return fail(ItemPath, "unsupported type"sv);
    }
    auto Value = read(*ItemShape, Item, ItemPath);
    if (!Value) {
      return Value;
    }
    Tuple.Values.push_back(std::move(*Value));
  }
  return makeComponentVal(std::move(Tuple));
}

ValueOrError read(const WitShape &Shape, Element E, const std::string &Path) {
  switch (Shape.Case) {
  case Kind::Bool:
    if (bool Value; !E.get(Value)) {
      return ComponentValVariant{Value};
    }
    return fail(Path, "expected a boolean"sv);
  case Kind::S8:
    return readInteger<int8_t>(E, Path, Shape.Case);
  case Kind::U8:
    return readInteger<uint8_t>(E, Path, Shape.Case);
  case Kind::S16:
    return readInteger<int16_t>(E, Path, Shape.Case);
  case Kind::U16:
    return readInteger<uint16_t>(E, Path, Shape.Case);
  case Kind::S32:
    return readInteger<int32_t>(E, Path, Shape.Case);
  case Kind::U32:
    return readInteger<uint32_t>(E, Path, Shape.Case);
  case Kind::S64:
    return readInteger<int64_t>(E, Path, Shape.Case);
  case Kind::U64:
    return readInteger<uint64_t>(E, Path, Shape.Case);
  case Kind::F32:
  case Kind::F64: {
    auto Number = readNumber(E, Path);
    if (!Number) {
      return cxx20::unexpected(std::move(Number.error()));
    }
    if (Shape.Case == Kind::F32) {
      return ComponentValVariant{static_cast<float>(*Number)};
    }
    return ComponentValVariant{*Number};
  }
  case Kind::Char: {
    std::string_view Text;
    if (E.get(Text) || Text.empty() ||
        utf8SequenceLength(Text) != Text.size()) {
      return fail(Path, "expected one character"sv);
    }
    return ComponentValVariant{decodeUtf8(Text)};
  }
  case Kind::String:
    if (std::string_view Text; !E.get(Text)) {
      return ComponentValVariant{std::string(Text)};
    }
    return fail(Path, "expected a string"sv);
  case Kind::List:
    return readList(Shape, E, Path);
  case Kind::Tuple:
    return readTuple(Shape, E, Path);
  case Kind::Record: {
    auto Fields = readFields(recordFields(Shape), E, Path);
    if (!Fields) {
      return cxx20::unexpected(std::move(Fields.error()));
    }
    return makeComponentVal(RecordVal{std::move(*Fields)});
  }
  case Kind::Option: {
    if (E.is_null()) {
      return makeComponentVal(OptionVal{});
    }
    const WitShape *Element = itemAt(Shape, 0);
    if (Element == nullptr) {
      return fail(Path, "unsupported type"sv);
    }
    auto Value = read(*Element, E, Path);
    if (!Value) {
      return Value;
    }
    return makeComponentVal(OptionVal{std::move(*Value)});
  }
  case Kind::Enum: {
    std::string_view Name;
    if (E.get(Name)) {
      return fail(Path, "expected a case name"sv);
    }
    const auto Index = findLabel(Shape, Name);
    if (!Index) {
      return fail(Path, fmt::format("unknown case `{}`"sv, Name));
    }
    return makeComponentVal(EnumVal{static_cast<uint32_t>(*Index)});
  }
  case Kind::Variant:
  case Kind::Result:
    return readCase(Shape, E, Path);
  case Kind::Flags:
    return readFlags(Shape, E, Path);
  default:
    return fail(Path, "unsupported type"sv);
  }
}

// ---- Values to JSON ----

void write(JsonWriter &W, const WitShape &Shape,
           const ComponentValVariant &Value);

template <typename T>
void writeInteger(JsonWriter &W, const ComponentValVariant &Value) {
  if (const auto *Number = std::get_if<T>(&Value)) {
    if constexpr (std::is_signed_v<T>) {
      W.number(static_cast<int64_t>(*Number));
    } else {
      W.number(static_cast<uint64_t>(*Number));
    }
  } else {
    W.null();
  }
}

void writeRecord(JsonWriter &W, const WitShape &Shape, const RecordVal &Record,
                 const std::vector<bool> &Skip = {}) {
  W.beginObject();
  for (size_t I = 0; I < Shape.Labels.size() && I < Shape.Items.size() &&
                     I < Record.Fields.size();
       ++I) {
    if ((I < Skip.size() && Skip[I]) || !Shape.Items[I]) {
      continue;
    }
    W.key(jsonName(Shape.Labels[I]));
    write(W, *Shape.Items[I], Record.Fields[I]);
  }
  W.endObject();
}

void writeCase(JsonWriter &W, const WitShape &Shape, size_t Index,
               const std::optional<ComponentValVariant> &Payload) {
  if (Index >= caseCount(Shape)) {
    W.null();
    return;
  }
  const std::string_view Label = caseLabel(Shape, Index);
  if (Index < Shape.Items.size() && Shape.Items[Index] && Payload) {
    W.beginObject().key(Label);
    write(W, *Shape.Items[Index], *Payload);
    W.endObject();
  } else {
    W.string(Label);
  }
}

void write(JsonWriter &W, const WitShape &Shape,
           const ComponentValVariant &Value) {
  switch (Shape.Case) {
  case Kind::Bool:
    if (const auto *Flag = std::get_if<bool>(&Value)) {
      W.boolean(*Flag);
    } else {
      W.null();
    }
    return;
  case Kind::S8:
    return writeInteger<int8_t>(W, Value);
  case Kind::U8:
    return writeInteger<uint8_t>(W, Value);
  case Kind::S16:
    return writeInteger<int16_t>(W, Value);
  case Kind::U16:
    return writeInteger<uint16_t>(W, Value);
  case Kind::S32:
    return writeInteger<int32_t>(W, Value);
  case Kind::U32:
    return writeInteger<uint32_t>(W, Value);
  case Kind::S64:
    return writeInteger<int64_t>(W, Value);
  case Kind::U64:
    return writeInteger<uint64_t>(W, Value);
  case Kind::F32:
    if (const auto *Number = std::get_if<float>(&Value);
        Number != nullptr && std::isfinite(*Number)) {
      W.raw(fmt::format("{}"sv, *Number));
    } else {
      W.null();
    }
    return;
  case Kind::F64:
    if (const auto *Number = std::get_if<double>(&Value)) {
      W.number(*Number);
    } else {
      W.null();
    }
    return;
  case Kind::Char:
    if (const auto *Code = std::get_if<uint32_t>(&Value)) {
      W.string(encodeUtf8(*Code));
    } else {
      W.null();
    }
    return;
  case Kind::String:
    if (const auto *Text = std::get_if<std::string>(&Value)) {
      W.string(*Text);
    } else {
      W.null();
    }
    return;
  case Kind::List:
    if (const auto *Bytes = std::get_if<std::vector<uint8_t>>(&Value)) {
      W.beginArray();
      for (const uint8_t Byte : *Bytes) {
        W.number(uint64_t{Byte});
      }
      W.endArray();
    } else if (const auto *List = aggregate<ListVal>(Value);
               List != nullptr && itemAt(Shape, 0) != nullptr) {
      W.beginArray();
      for (const auto &Element : List->Elements) {
        write(W, *itemAt(Shape, 0), Element);
      }
      W.endArray();
    } else {
      W.null();
    }
    return;
  case Kind::Tuple:
    if (const auto *Tuple = aggregate<TupleVal>(Value)) {
      W.beginArray();
      for (size_t I = 0; I < Shape.Items.size() && I < Tuple->Values.size();
           ++I) {
        if (Shape.Items[I]) {
          write(W, *Shape.Items[I], Tuple->Values[I]);
        } else {
          W.null();
        }
      }
      W.endArray();
    } else {
      W.null();
    }
    return;
  case Kind::Record:
    if (const auto *Record = aggregate<RecordVal>(Value)) {
      writeRecord(W, Shape, *Record);
    } else {
      W.null();
    }
    return;
  case Kind::Variant:
    if (const auto *Variant = aggregate<VariantVal>(Value)) {
      writeCase(W, Shape, Variant->Case, Variant->Payload);
    } else {
      W.null();
    }
    return;
  case Kind::Result:
    if (const auto *Result = aggregate<ResultVal>(Value)) {
      writeCase(W, Shape, Result->IsOk ? 0 : 1, Result->Payload);
    } else {
      W.null();
    }
    return;
  case Kind::Enum:
    if (const auto *Enum = aggregate<EnumVal>(Value);
        Enum != nullptr && Enum->Case < Shape.Labels.size()) {
      W.string(Shape.Labels[Enum->Case]);
    } else {
      W.null();
    }
    return;
  case Kind::Flags:
    if (const auto *Flags = aggregate<FlagsVal>(Value)) {
      W.beginArray();
      for (size_t I = 0; I < Shape.Labels.size() && I < Flags->Bits.size();
           ++I) {
        if (Flags->Bits[I]) {
          W.string(Shape.Labels[I]);
        }
      }
      W.endArray();
    } else {
      W.null();
    }
    return;
  case Kind::Option:
    if (const auto *Option = aggregate<OptionVal>(Value);
        Option != nullptr && Option->Value && itemAt(Shape, 0) != nullptr) {
      write(W, *itemAt(Shape, 0), *Option->Value);
    } else {
      W.null();
    }
    return;
  default:
    W.null();
    return;
  }
}

// ---- Responses ----

bool isShape(const std::optional<WitShape> &Shape, Kind Case) {
  return Shape && Shape->Case == Case;
}

std::optional<size_t> fieldIndex(const WitShape &Record,
                                 std::string_view Label) {
  for (size_t I = 0; I < Record.Labels.size() && I < Record.Items.size(); ++I) {
    if (Record.Labels[I] == Label) {
      return I;
    }
  }
  return std::nullopt;
}

bool isImage(const std::optional<WitShape> &Shape) {
  if (!isShape(Shape, Kind::Record) || Shape->Labels.size() != 2) {
    return false;
  }
  const auto MediaType = fieldIndex(*Shape, "media-type"sv);
  const auto Data = fieldIndex(*Shape, "data"sv);
  return MediaType && Data && isShape(Shape->Items[*MediaType], Kind::String) &&
         isShape(Shape->Items[*Data], Kind::List) &&
         !Shape->Items[*Data]->Items.empty() &&
         isShape(Shape->Items[*Data]->Items[0], Kind::U8);
}

std::optional<Attachment> imageOf(const WitShape &Shape,
                                  const ComponentValVariant &Value) {
  const auto *Record = aggregate<RecordVal>(Value);
  if (Record == nullptr || Record->Fields.size() != 2) {
    return std::nullopt;
  }
  const auto &MediaType = Record->Fields[*fieldIndex(Shape, "media-type"sv)];
  const auto &Data = Record->Fields[*fieldIndex(Shape, "data"sv)];
  Attachment Image;
  if (const auto *Text = std::get_if<std::string>(&MediaType)) {
    Image.MediaType = *Text;
  }
  if (const auto *Bytes = std::get_if<std::vector<uint8_t>>(&Data)) {
    Image.Bytes = *Bytes;
  } else if (const auto *List = aggregate<ListVal>(Data)) {
    for (const auto &Element : List->Elements) {
      if (const auto *Byte = std::get_if<uint8_t>(&Element)) {
        Image.Bytes.push_back(*Byte);
      }
    }
  }
  return Image;
}

void recordResponse(ToolResponse &Response, const WitShape &Shape,
                    const RecordVal &Record) {
  std::vector<bool> Skip(Shape.Labels.size(), false);
  std::optional<Attachment> Image;
  if (const auto Index = fieldIndex(Shape, "image"sv);
      Index && isImage(Shape.Items[*Index]) && *Index < Record.Fields.size()) {
    Image = imageOf(*Shape.Items[*Index], Record.Fields[*Index]);
    Skip[*Index] = Image.has_value();
  }
  const std::string *Text = nullptr;
  if (const auto Index = fieldIndex(Shape, "text"sv);
      Index && isShape(Shape.Items[*Index], Kind::String) &&
      *Index < Record.Fields.size()) {
    Text = std::get_if<std::string>(&Record.Fields[*Index]);
    Skip[*Index] = Text != nullptr;
  }
  JsonWriter W;
  writeRecord(W, Shape, Record, Skip);
  std::string Header = W.take();
  if (Text != nullptr) {
    const bool OnlyText = std::all_of(Skip.begin(), Skip.end(),
                                      [](bool Skipped) { return Skipped; });
    Response.Output.push_back(
        TextContent{OnlyText ? *Text : Header + '\n' + *Text});
  } else {
    Response.Output.push_back(TextContent{Header});
    Response.Structured = std::move(Header);
  }
  if (Image) {
    Response.Output.push_back(std::move(*Image));
  }
}

} // namespace

std::string inputSchema(const FuncShape &Func, const ShapeDocs &Docs) {
  SchemaWriter Writer(Docs);
  const auto ParamDoc =
      [&Docs](const std::string &Name) -> const std::string * {
    const auto It = Docs.Params.find(Name);
    return It == Docs.Params.end() ? nullptr : &It->second;
  };
  if (Func.Params.size() == 1 && Func.Params[0].second.Case == Kind::Record) {
    const auto &[Name, Record] = Func.Params[0];
    Writer.shape(Record, ParamDoc(Name));
    return Writer.take();
  }
  std::vector<FieldRef> Fields;
  DocMap FieldDocs;
  for (const auto &[Name, Shape] : Func.Params) {
    Fields.push_back({Name, &Shape});
    if (const auto *Doc = ParamDoc(Name)) {
      FieldDocs.emplace(Name, *Doc);
    }
  }
  Writer.object(Fields, &FieldDocs, nullptr);
  return Writer.take();
}

cxx20::expected<std::vector<ComponentValVariant>, std::string>
argumentsFromJson(const FuncShape &Func, std::string_view Json) {
  const std::string Root = "args";
  auto Doc = JsonDoc::parse(Json);
  if (!Doc) {
    return fail(Root, fmt::format("not valid JSON: {}"sv, Doc.error()));
  }
  if (Func.Params.size() == 1 && Func.Params[0].second.Case == Kind::Record) {
    auto Value = read(Func.Params[0].second, Doc->root(), Root);
    if (!Value) {
      return cxx20::unexpected(std::move(Value.error()));
    }
    return std::vector<ComponentValVariant>{std::move(*Value)};
  }
  std::vector<FieldRef> Fields;
  for (const auto &[Name, Shape] : Func.Params) {
    Fields.push_back({Name, &Shape});
  }
  return readFields(Fields, Doc->root(), Root);
}

std::string valueToJson(const WitShape &Shape,
                        const ComponentValVariant &Value) {
  JsonWriter W;
  write(W, Shape, Value);
  return W.take();
}

ToolResponse responseOf(const FuncShape &Func,
                        const std::optional<ComponentValVariant> &Result) {
  ToolResponse Response;
  const WitShape *Shape = Func.Result ? &*Func.Result : nullptr;
  const ComponentValVariant *Value = Result ? &*Result : nullptr;
  if (Shape != nullptr && Shape->Case == Kind::Result && Value != nullptr) {
    const auto *Outcome = aggregate<ResultVal>(*Value);
    const WitShape *OkShape = itemAt(*Shape, 0);
    if (Outcome != nullptr && !Outcome->IsOk) {
      Response.IsError = true;
      const WitShape *ErrShape = itemAt(*Shape, 1);
      std::string Text = "err";
      if (ErrShape != nullptr && Outcome->Payload) {
        const auto *Plain = std::get_if<std::string>(&*Outcome->Payload);
        Text = ErrShape->Case == Kind::String && Plain != nullptr
                   ? *Plain
                   : valueToJson(*ErrShape, *Outcome->Payload);
      }
      Response.Output.push_back(TextContent{std::move(Text)});
      return Response;
    }
    Shape = OkShape;
    Value =
        Outcome != nullptr && Outcome->Payload ? &*Outcome->Payload : nullptr;
  }
  if (Shape == nullptr || Value == nullptr) {
    Response.Output.push_back(TextContent{"ok"});
    return Response;
  }
  if (const auto *Text = std::get_if<std::string>(Value);
      Shape->Case == Kind::String && Text != nullptr) {
    Response.Output.push_back(TextContent{*Text});
    return Response;
  }
  if (const auto *Record = aggregate<RecordVal>(*Value);
      Shape->Case == Kind::Record && Record != nullptr) {
    recordResponse(Response, *Shape, *Record);
    return Response;
  }
  std::string Json = valueToJson(*Shape, *Value);
  Response.Output.push_back(TextContent{Json});
  Response.Structured = std::move(Json);
  return Response;
}

} // namespace Agent
} // namespace WasmEdge
