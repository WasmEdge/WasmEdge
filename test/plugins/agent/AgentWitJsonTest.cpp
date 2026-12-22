// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "ast/component/type.h"
#include "common/component_valtype.h"
#include "common/component_variant.h"
#include "core/inference.h"
#include "core/run.h"
#include "core/tooltypes.h"
#include "driver/printer.h"
#include "runtime/instance/component/component.h"
#include "runtime/instance/component/function.h"
#include "wit/shape.h"
#include "wit/types.h"
#include "wit/witjson.h"

#include <cmath>
#include <cstdint>
#include <gtest/gtest.h>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace WasmEdge;
using namespace WasmEdge::Agent;
using namespace std::literals;
using Kind = WitShape::Kind;

WitShape prim(Kind Case) {
  WitShape Shape;
  Shape.Case = Case;
  return Shape;
}

WitShape listOf(WitShape Element,
                std::optional<uint32_t> FixedLength = std::nullopt) {
  WitShape Shape = prim(Kind::List);
  Shape.Items.emplace_back(std::move(Element));
  Shape.FixedLength = FixedLength;
  return Shape;
}

WitShape tupleOf(std::vector<WitShape> Items) {
  WitShape Shape = prim(Kind::Tuple);
  for (auto &Item : Items) {
    Shape.Items.emplace_back(std::move(Item));
  }
  return Shape;
}

WitShape recordOf(std::vector<std::pair<std::string, WitShape>> Fields) {
  WitShape Shape = prim(Kind::Record);
  for (auto &[Label, Field] : Fields) {
    Shape.Labels.push_back(Label);
    Shape.Items.emplace_back(std::move(Field));
  }
  return Shape;
}

WitShape
variantOf(std::vector<std::pair<std::string, std::optional<WitShape>>> Cases) {
  WitShape Shape = prim(Kind::Variant);
  for (auto &[Label, Payload] : Cases) {
    Shape.Labels.push_back(Label);
    Shape.Items.push_back(std::move(Payload));
  }
  return Shape;
}

WitShape labelled(Kind Case, std::vector<std::string> Labels) {
  WitShape Shape = prim(Case);
  Shape.Labels = std::move(Labels);
  return Shape;
}

WitShape optionOf(WitShape Element) {
  WitShape Shape = prim(Kind::Option);
  Shape.Items.emplace_back(std::move(Element));
  return Shape;
}

WitShape resultOf(std::optional<WitShape> Ok, std::optional<WitShape> Err) {
  WitShape Shape = prim(Kind::Result);
  Shape.Items.push_back(std::move(Ok));
  Shape.Items.push_back(std::move(Err));
  return Shape;
}

FuncShape funcOf(std::vector<std::pair<std::string, WitShape>> Params,
                 std::optional<WitShape> Result = std::nullopt) {
  FuncShape Func;
  Func.Params = std::move(Params);
  Func.Result = std::move(Result);
  return Func;
}

ComponentValVariant record(std::vector<ComponentValVariant> Fields) {
  return makeComponentVal(RecordVal{std::move(Fields)});
}
ComponentValVariant variant(uint32_t Case,
                            std::optional<ComponentValVariant> Payload = {}) {
  return makeComponentVal(VariantVal{Case, std::move(Payload)});
}
ComponentValVariant option(std::optional<ComponentValVariant> Value = {}) {
  return makeComponentVal(OptionVal{std::move(Value)});
}
ComponentValVariant result(bool IsOk,
                           std::optional<ComponentValVariant> Payload = {}) {
  return makeComponentVal(ResultVal{IsOk, std::move(Payload)});
}
ComponentValVariant list(std::vector<ComponentValVariant> Elements) {
  return makeComponentVal(ListVal{std::move(Elements)});
}
ComponentValVariant text(std::string Value) {
  return ComponentValVariant{std::move(Value)};
}

bool same(const ComponentValVariant &A, const ComponentValVariant &B);

bool same(const std::vector<ComponentValVariant> &A,
          const std::vector<ComponentValVariant> &B) {
  if (A.size() != B.size()) {
    return false;
  }
  for (size_t I = 0; I < A.size(); ++I) {
    if (!same(A[I], B[I])) {
      return false;
    }
  }
  return true;
}

bool same(const std::optional<ComponentValVariant> &A,
          const std::optional<ComponentValVariant> &B) {
  return A.has_value() == B.has_value() && (!A || same(*A, *B));
}

bool same(const ComponentValVariant &A, const ComponentValVariant &B) {
  const auto *CA = std::get_if<std::shared_ptr<ValComp>>(&A);
  const auto *CB = std::get_if<std::shared_ptr<ValComp>>(&B);
  if (CA == nullptr || CB == nullptr) {
    return A == B;
  }
  const auto &VA = (*CA)->V;
  const auto &VB = (*CB)->V;
  if (VA.index() != VB.index()) {
    return false;
  }
  if (const auto *R = std::get_if<RecordVal>(&VA)) {
    return same(R->Fields, std::get<RecordVal>(VB).Fields);
  }
  if (const auto *T = std::get_if<TupleVal>(&VA)) {
    return same(T->Values, std::get<TupleVal>(VB).Values);
  }
  if (const auto *L = std::get_if<ListVal>(&VA)) {
    return same(L->Elements, std::get<ListVal>(VB).Elements);
  }
  if (const auto *V = std::get_if<VariantVal>(&VA)) {
    const auto &W = std::get<VariantVal>(VB);
    return V->Case == W.Case && same(V->Payload, W.Payload);
  }
  if (const auto *O = std::get_if<OptionVal>(&VA)) {
    return same(O->Value, std::get<OptionVal>(VB).Value);
  }
  if (const auto *R = std::get_if<ResultVal>(&VA)) {
    const auto &S = std::get<ResultVal>(VB);
    return R->IsOk == S.IsOk && same(R->Payload, S.Payload);
  }
  if (const auto *F = std::get_if<FlagsVal>(&VA)) {
    return F->Bits == std::get<FlagsVal>(VB).Bits;
  }
  if (const auto *E = std::get_if<EnumVal>(&VA)) {
    return E->Case == std::get<EnumVal>(VB).Case;
  }
  return false;
}

// The schema of a function with one parameter `v` of the shape.
std::string paramSchema(const WitShape &Shape) {
  return inputSchema(funcOf({{"v", Shape}}), {});
}
std::string wrapped(std::string_view Schema, bool Required = true) {
  return R"({"type":"object","properties":{"v":)" + std::string(Schema) +
         R"(},"required":[)" + (Required ? R"("v")" : "") +
         R"(],"additionalProperties":false})";
}

// The first argument of a function with one parameter `v`, or the error.
std::string argumentError(const WitShape &Shape, std::string_view Json) {
  auto Args = argumentsFromJson(funcOf({{"v", Shape}}), Json);
  return Args ? "no error"s : Args.error();
}
std::optional<ComponentValVariant> argument(const WitShape &Shape,
                                            std::string_view Json) {
  auto Args = argumentsFromJson(funcOf({{"v", Shape}}), Json);
  if (!Args || Args->size() != 1) {
    return std::nullopt;
  }
  return (*Args)[0];
}

std::string textOf(const ToolOutput &Output) {
  const auto *Text = std::get_if<TextContent>(&Output);
  return Text != nullptr ? Text->Text : "<attachment>"s;
}

// Test shapeOf and unsupportedPart.
// 1. A minted record of an option, a list of u8 and an enum.
// 2. A named primitive is the primitive.
// 3. An option inside an option, own and map are not offered.
// 4. A shape deeper than 64 levels is not offered.
// 5. A function gives its parameters, result and async flag.
// 6. unsupportedPart names the parameter or the result.
// 7. A shape of more than 10000 nodes is not offered.
TEST(AgentWitJsonTest, ShapeOf) {
  Runtime::Instance::ComponentInstance Inst("shapes"sv);
  const auto Mint = Inst.getTypeMinter();
  const auto Def = [&Mint](auto Set) {
    AST::Component::DefValType Ty;
    Set(Ty);
    return Mint.defValType(std::move(Ty));
  };

  // 1. A minted record of an option, a list of u8 and an enum.
  {
    const auto Enum = Def(
        [](auto &Ty) { Ty.setEnum(AST::Component::EnumTy{{"low", "high"}}); });
    using Runtime::Component::Wit;
    const auto Type = Runtime::Component::WitRecord::type(
        Mint, {{"reply-to", Wit<std::optional<std::string>>::type(Mint)},
               {"data", Wit<std::vector<uint8_t>>::type(Mint)},
               {"level", Enum}});
    const WitShape Record = shapeOf(Inst, Type);
    ASSERT_EQ(Record.Case, Kind::Record);
    EXPECT_EQ(Record.Labels,
              (std::vector<std::string>{"reply-to", "data", "level"}));
    ASSERT_EQ(Record.Items.size(), 3U);
    ASSERT_EQ(Record.Items[0]->Case, Kind::Option);
    EXPECT_EQ(Record.Items[0]->Items[0]->Case, Kind::String);
    ASSERT_EQ(Record.Items[1]->Case, Kind::List);
    EXPECT_EQ(Record.Items[1]->Items[0]->Case, Kind::U8);
    EXPECT_FALSE(Record.Items[1]->FixedLength);
    EXPECT_EQ(Record.Items[2]->Case, Kind::Enum);
    EXPECT_EQ(Record.Items[2]->Labels,
              (std::vector<std::string>{"low", "high"}));
  }

  // 2. A named primitive is the primitive.
  EXPECT_EQ(shapeOf(Inst, Mint.primDefType(PrimValType::Char)).Case,
            Kind::Char);

  // 3. An option inside an option, own and map are not offered.
  {
    const auto Nested =
        Runtime::Component::Wit<std::optional<std::optional<uint32_t>>>::type(
            Mint);
    EXPECT_EQ(shapeOf(Inst, Nested).Why, "option inside option");
    const auto Own = Def([](auto &Ty) { Ty.setOwn(AST::Component::OwnTy{0}); });
    EXPECT_EQ(shapeOf(Inst, Own).Why, "own");
    const auto Map = Def([](auto &Ty) {
      Ty.setMap(AST::Component::MapTy{ComponentValType(PrimValType::String),
                                      ComponentValType(PrimValType::U32)});
    });
    EXPECT_EQ(shapeOf(Inst, Map).Why, "map");
  }

  // 4. A shape deeper than 64 levels is not offered.
  {
    ComponentValType Type(PrimValType::U8);
    for (int I = 0; I < 64; ++I) {
      Type = Def([Type](auto &Ty) {
        Ty.setList(AST::Component::ListTy{Type, std::nullopt});
      });
    }
    const WitShape Deep = shapeOf(Inst, Type);
    const WitShape *Inner = &Deep;
    while (Inner->Case == Kind::List) {
      Inner = &*Inner->Items[0];
    }
    EXPECT_EQ(Inner->Why, "too deep");
  }

  // 5. A function gives its parameters, result and async flag.
  {
    AST::Component::FuncType Type(
        {AST::Component::LabelValType("city", PrimValType::String)},
        ComponentValType(PrimValType::F64));
    Type.setAsync(true);
    Runtime::Instance::ComponentFunctionInstance Func(
        Type, &Inst, nullptr, Runtime::Component::CanonOptions{});
    const FuncShape Shape = shapeOf(Func);
    ASSERT_EQ(Shape.Params.size(), 1U);
    EXPECT_EQ(Shape.Params[0].first, "city");
    EXPECT_EQ(Shape.Params[0].second.Case, Kind::String);
    ASSERT_TRUE(Shape.Result);
    EXPECT_EQ(Shape.Result->Case, Kind::F64);
    EXPECT_TRUE(Shape.Async);
    EXPECT_FALSE(unsupportedPart(Shape));
  }

  // 6. unsupportedPart names the parameter or the result.
  {
    WitShape Own;
    Own.Why = "own";
    EXPECT_EQ(unsupportedPart(funcOf({{"to", recordOf({{"h", Own}})}})),
              "parameter `to`: own");
    EXPECT_EQ(unsupportedPart(funcOf({}, listOf(Own))), "result: own");
  }

  // 7. A shape of more than 10000 nodes is not offered.
  {
    ComponentValType Type(PrimValType::U8);
    for (int I = 0; I < 30; ++I) {
      Type =
          Runtime::Component::WitRecord::type(Mint, {{"a", Type}, {"b", Type}});
    }
    EXPECT_EQ(unsupportedPart(funcOf({}, shapeOf(Inst, Type))),
              "result: too large");
  }
}

// Test inputSchema.
// 1. Each WIT type gives its JSON Schema.
// 2. A single record parameter gives its fields as the argument object.
// 3. Two parameters give one property each, named in snake case.
// 4. No parameters give an empty object.
// 5. An option and a bool field are not required.
// 6. Docs give descriptions to parameters, fields, cases and labels.
TEST(AgentWitJsonTest, InputSchema) {
  // 1. Each WIT type gives its JSON Schema.
  EXPECT_EQ(paramSchema(prim(Kind::Bool)),
            wrapped(R"({"type":"boolean"})", false));
  EXPECT_EQ(paramSchema(prim(Kind::U8)),
            wrapped(R"({"type":"integer","minimum":0,"maximum":255})"));
  EXPECT_EQ(paramSchema(prim(Kind::S8)),
            wrapped(R"({"type":"integer","minimum":-128,"maximum":127})"));
  EXPECT_EQ(paramSchema(prim(Kind::U16)),
            wrapped(R"({"type":"integer","minimum":0,"maximum":65535})"));
  EXPECT_EQ(paramSchema(prim(Kind::S16)),
            wrapped(R"({"type":"integer","minimum":-32768,"maximum":32767})"));
  EXPECT_EQ(paramSchema(prim(Kind::U32)),
            wrapped(R"({"type":"integer","minimum":0,"maximum":4294967295})"));
  EXPECT_EQ(
      paramSchema(prim(Kind::S32)),
      wrapped(
          R"({"type":"integer","minimum":-2147483648,"maximum":2147483647})"));
  EXPECT_EQ(paramSchema(prim(Kind::U64)),
            wrapped(R"({"type":"integer","minimum":0})"));
  EXPECT_EQ(paramSchema(prim(Kind::S64)), wrapped(R"({"type":"integer"})"));
  EXPECT_EQ(paramSchema(prim(Kind::F32)), wrapped(R"({"type":"number"})"));
  EXPECT_EQ(paramSchema(prim(Kind::F64)), wrapped(R"({"type":"number"})"));
  EXPECT_EQ(paramSchema(prim(Kind::Char)),
            wrapped(R"({"type":"string","minLength":1,"maxLength":1})"));
  EXPECT_EQ(paramSchema(prim(Kind::String)), wrapped(R"({"type":"string"})"));
  EXPECT_EQ(paramSchema(listOf(prim(Kind::U8))),
            wrapped(R"({"type":"array","items":{"type":"integer",)"
                    R"("minimum":0,"maximum":255}})"));
  EXPECT_EQ(paramSchema(listOf(prim(Kind::String), 2)),
            wrapped(R"({"type":"array","items":{"type":"string"},)"
                    R"("minItems":2,"maxItems":2})"));
  EXPECT_EQ(paramSchema(tupleOf({prim(Kind::String), prim(Kind::Bool)})),
            wrapped(R"({"type":"array","prefixItems":[{"type":"string"},)"
                    R"({"type":"boolean"}],"minItems":2,"maxItems":2})"));
  EXPECT_EQ(paramSchema(optionOf(prim(Kind::String))),
            wrapped(R"({"anyOf":[{"type":"string"},{"type":"null"}]})", false));
  EXPECT_EQ(paramSchema(labelled(Kind::Enum, {"low", "high-ish"})),
            wrapped(R"({"type":"string","enum":["low","high-ish"]})"));
  EXPECT_EQ(
      paramSchema(
          variantOf({{"none", std::nullopt}, {"by-name", prim(Kind::String)}})),
      wrapped(R"({"oneOf":[{"const":"none"},{"type":"object",)"
              R"("properties":{"by-name":{"type":"string"}},)"
              R"("required":["by-name"],"additionalProperties":false}]})"));
  EXPECT_EQ(paramSchema(labelled(Kind::Flags, {"read", "write"})),
            wrapped(R"({"type":"array","items":{"type":"string",)"
                    R"("enum":["read","write"]},"uniqueItems":true})"));
  EXPECT_EQ(paramSchema(resultOf(std::nullopt, prim(Kind::String))),
            wrapped(R"({"oneOf":[{"const":"ok"},{"type":"object",)"
                    R"("properties":{"err":{"type":"string"}},)"
                    R"("required":["err"],"additionalProperties":false}]})"));

  // 2. A single record parameter gives its fields as the argument object.
  const WitShape Mail = recordOf(
      {{"to", prim(Kind::String)}, {"reply-to", optionOf(prim(Kind::String))}});
  EXPECT_EQ(inputSchema(funcOf({{"mail", Mail}}), {}),
            R"({"type":"object","properties":{"to":{"type":"string"},)"
            R"("reply_to":{"anyOf":[{"type":"string"},{"type":"null"}]}},)"
            R"("required":["to"],"additionalProperties":false})");

  // 3. Two parameters give one property each, named in snake case.
  EXPECT_EQ(inputSchema(funcOf({{"city-name", prim(Kind::String)},
                                {"days", prim(Kind::U8)}}),
                        {}),
            R"({"type":"object","properties":{"city_name":{"type":"string"},)"
            R"("days":{"type":"integer","minimum":0,"maximum":255}},)"
            R"("required":["city_name","days"],"additionalProperties":false})");

  // 4. No parameters give an empty object.
  EXPECT_EQ(inputSchema(funcOf({}), {}),
            R"({"type":"object","properties":{},"required":[],)"
            R"("additionalProperties":false})");

  // 5. An option and a bool field are not required.
  EXPECT_EQ(
      inputSchema(
          funcOf({{"q", recordOf({{"term", prim(Kind::String)},
                                  {"exact", prim(Kind::Bool)},
                                  {"limit", optionOf(prim(Kind::U32))}})}}),
          {}),
      R"({"type":"object","properties":{"term":{"type":"string"},)"
      R"("exact":{"type":"boolean"},"limit":{"anyOf":[{"type":)"
      R"("integer","minimum":0,"maximum":4294967295},{"type":"null"}]}},)"
      R"("required":["term"],"additionalProperties":false})");

  // 6. Docs give descriptions to parameters, fields, cases and labels.
  {
    ShapeDocs Docs;
    Docs.Function = "Sends mail.";
    Docs.Params["mail"] = "The mail.";
    Docs.Params["level"] = "How loud.";
    Docs.Items[{"reply-to", "to"}] = {{"to", "The address."}};
    Docs.Items[{"high", "low"}] = {{"low", "Quiet."}, {"high", "Loud."}};
    Docs.Items[{"by-name", "none"}] = {{"by-name", "A name."}};
    EXPECT_EQ(inputSchema(funcOf({{"mail", Mail}}), Docs),
              R"({"type":"object","properties":{"to":{"type":"string",)"
              R"("description":"The address."},"reply_to":{"anyOf":[{"type":)"
              R"("string"},{"type":"null"}]}},"required":["to"],)"
              R"("additionalProperties":false,"description":"The mail."})");
    EXPECT_EQ(
        inputSchema(
            funcOf({{"level", labelled(Kind::Enum, {"low", "high"})},
                    {"who", variantOf({{"none", std::nullopt},
                                       {"by-name", prim(Kind::String)}})}}),
            Docs),
        R"({"type":"object","properties":{"level":{"type":"string",)"
        R"("enum":["low","high"],"description":"How loud."},"who":{"oneOf":)"
        R"([{"const":"none"},{"type":"object","properties":{"by-name":)"
        R"({"type":"string"}},"required":["by-name"],)"
        R"("additionalProperties":false,"description":"A name."}]}},)"
        R"("required":["level","who"],"additionalProperties":false})");
    EXPECT_EQ(paramSchema(labelled(Kind::Enum, {"low", "high"})),
              wrapped(R"({"type":"string","enum":["low","high"]})"));
    EXPECT_EQ(inputSchema(
                  funcOf({{"v", labelled(Kind::Enum, {"low", "high"})}}), Docs),
              wrapped(R"({"type":"string","enum":["low","high"],)"
                      R"("description":"low: Quiet.\nhigh: Loud."})"));
  }
}

// Test argumentsFromJson.
// 1. Good values of each kind.
// 2. A single record parameter takes its fields; omitted ones get defaults.
// 3. Two parameters and no parameters.
// 4. An extra property.
// 5. A wrong type.
// 6. A number out of range.
// 7. A missing required field.
// 8. A char of two code points.
// 9. An unknown enum or variant case.
// 10. A flag listed twice.
// 11. JSON that does not parse, and JSON that is not an object.
// 12. A double with no fraction is an integer when it is in range.
TEST(AgentWitJsonTest, ArgumentsFromJson) {
  const auto Expect = [](const WitShape &Shape, std::string_view Json,
                         const ComponentValVariant &Value) {
    const auto Got = argument(Shape, Json);
    ASSERT_TRUE(Got) << Json << ": " << argumentError(Shape, Json);
    EXPECT_TRUE(same(*Got, Value)) << Json;
  };

  // 1. Good values of each kind.
  Expect(prim(Kind::Bool), R"({"v":true})", ComponentValVariant{true});
  Expect(prim(Kind::S8), R"({"v":-128})", ComponentValVariant{int8_t{-128}});
  Expect(prim(Kind::U8), R"({"v":255})", ComponentValVariant{uint8_t{255}});
  Expect(prim(Kind::S16), R"({"v":-2})", ComponentValVariant{int16_t{-2}});
  Expect(prim(Kind::U16), R"({"v":65535})",
         ComponentValVariant{uint16_t{65535}});
  Expect(prim(Kind::S32), R"({"v":-7})", ComponentValVariant{int32_t{-7}});
  Expect(prim(Kind::U32), R"({"v":4294967295})",
         ComponentValVariant{uint32_t{4294967295U}});
  Expect(prim(Kind::S64), R"({"v":-9223372036854775808})",
         ComponentValVariant{std::numeric_limits<int64_t>::min()});
  Expect(prim(Kind::U64), R"({"v":18446744073709551615})",
         ComponentValVariant{std::numeric_limits<uint64_t>::max()});
  Expect(prim(Kind::F32), R"({"v":1.5})", ComponentValVariant{1.5F});
  Expect(prim(Kind::F64), R"({"v":2})", ComponentValVariant{2.0});
  Expect(prim(Kind::Char), R"({"v":"\u00e9"})",
         ComponentValVariant{uint32_t{0xE9}});
  Expect(prim(Kind::Char), "{\"v\":\"\xf0\x9f\x98\x80\"}",
         ComponentValVariant{uint32_t{0x1F600}});
  Expect(prim(Kind::String), R"({"v":"hi"})", text("hi"));
  Expect(listOf(prim(Kind::U8)), R"({"v":[1,2]})",
         ComponentValVariant{std::vector<uint8_t>{1, 2}});
  Expect(listOf(prim(Kind::String)), R"({"v":["a"]})", list({text("a")}));
  Expect(tupleOf({prim(Kind::String), prim(Kind::U32)}), R"({"v":["a",1]})",
         makeComponentVal(TupleVal{{text("a"), uint32_t{1}}}));
  Expect(optionOf(prim(Kind::String)), R"({"v":null})", option());
  Expect(optionOf(prim(Kind::String)), R"({"v":"x"})", option(text("x")));
  Expect(labelled(Kind::Enum, {"low", "high"}), R"({"v":"high"})",
         makeComponentVal(EnumVal{1}));
  const WitShape Who =
      variantOf({{"none", std::nullopt}, {"by-name", prim(Kind::String)}});
  Expect(Who, R"({"v":"none"})", variant(0));
  Expect(Who, R"({"v":{"none":null}})", variant(0));
  Expect(Who, R"({"v":{"by-name":"ann"}})", variant(1, text("ann")));
  Expect(labelled(Kind::Flags, {"read", "write", "exec"}),
         R"({"v":["exec","read"]})",
         makeComponentVal(FlagsVal{{true, false, true}}));
  const WitShape Outcome = resultOf(prim(Kind::U8), std::nullopt);
  Expect(Outcome, R"({"v":{"ok":3}})", result(true, uint8_t{3}));
  Expect(Outcome, R"({"v":"err"})", result(false));

  // 2. A single record parameter takes its fields; omitted ones get defaults.
  const WitShape Mail = recordOf({{"to", prim(Kind::String)},
                                  {"reply-to", optionOf(prim(Kind::String))},
                                  {"urgent", prim(Kind::Bool)},
                                  {"tags", listOf(prim(Kind::String))}});
  const FuncShape Send = funcOf({{"mail", Mail}});
  {
    auto Args = argumentsFromJson(Send, R"({"to":"a@b","tags":[]})");
    ASSERT_TRUE(Args) << Args.error();
    ASSERT_EQ(Args->size(), 1U);
    EXPECT_TRUE(same(
        (*Args)[0],
        record({text("a@b"), option(), ComponentValVariant{false}, list({})})));
    Args = argumentsFromJson(
        Send, R"({"to":"a@b","reply_to":"c@d","urgent":true,"tags":["x"]})");
    ASSERT_TRUE(Args) << Args.error();
    EXPECT_TRUE(same((*Args)[0],
                     record({text("a@b"), option(text("c@d")),
                             ComponentValVariant{true}, list({text("x")})})));
  }

  // 3. Two parameters and no parameters.
  {
    auto Args = argumentsFromJson(
        funcOf({{"city-name", prim(Kind::String)}, {"days", prim(Kind::U8)}}),
        R"({"days":3,"city_name":"Oslo"})");
    ASSERT_TRUE(Args) << Args.error();
    ASSERT_EQ(Args->size(), 2U);
    EXPECT_TRUE(same((*Args)[0], text("Oslo")));
    EXPECT_TRUE(same((*Args)[1], ComponentValVariant{uint8_t{3}}));
    Args = argumentsFromJson(funcOf({}), "{}");
    ASSERT_TRUE(Args) << Args.error();
    EXPECT_TRUE(Args->empty());
  }

  // 4. An extra property.
  EXPECT_EQ(argumentsFromJson(Send, R"({"to":"a","tags":[],"cc":"b"})").error(),
            "args.cc: unexpected property");
  EXPECT_EQ(
      argumentsFromJson(Send, R"({"to":"a","tags":[],"reply-to":"b"})").error(),
      "args.reply-to: unexpected property");
  EXPECT_EQ(argumentsFromJson(funcOf({}), R"({"x":1})").error(),
            "args.x: unexpected property");

  // 5. A wrong type.
  EXPECT_EQ(argumentsFromJson(Send, R"({"to":5,"tags":[]})").error(),
            "args.to: expected a string");
  EXPECT_EQ(argumentsFromJson(Send, R"({"to":"a","tags":["x",1]})").error(),
            "args.tags[1]: expected a string");
  EXPECT_EQ(argumentError(prim(Kind::U32), R"({"v":1.5})"),
            "args.v: expected an integer");
  EXPECT_EQ(argumentError(prim(Kind::Bool), R"({"v":"yes"})"),
            "args.v: expected a boolean");
  EXPECT_EQ(argumentError(tupleOf({prim(Kind::U8)}), R"({"v":[1,2]})"),
            "args.v: expected 1 items");
  EXPECT_EQ(argumentError(listOf(prim(Kind::U8), 2), R"({"v":[1]})"),
            "args.v: expected 2 items");
  EXPECT_EQ(argumentError(Who, R"({"v":{"by-name":"a","none":null}})"),
            "args.v: expected a case name or an object with one case");
  EXPECT_EQ(argumentError(Who, R"({"v":{"none":1}})"),
            "args.v.none: this case takes no payload");
  EXPECT_EQ(argumentError(Who, R"({"v":"by-name"})"),
            "args.v: case `by-name` needs a payload");
  EXPECT_EQ(argumentError(Who, R"({"v":{"by-name":2}})"),
            "args.v.by-name: expected a string");

  // 6. A number out of range.
  EXPECT_EQ(argumentError(prim(Kind::U8), R"({"v":256})"),
            "args.v: 256 is out of range for u8");
  EXPECT_EQ(argumentError(prim(Kind::U32), R"({"v":-1})"),
            "args.v: -1 is out of range for u32");
  EXPECT_EQ(argumentError(prim(Kind::S8), R"({"v":-129})"),
            "args.v: -129 is out of range for s8");
  EXPECT_EQ(argumentError(prim(Kind::S64), R"({"v":9223372036854775808})"),
            "args.v: 9223372036854775808 is out of range for s64");

  // 7. A missing required field.
  EXPECT_EQ(argumentsFromJson(Send, R"({"tags":[]})").error(),
            "args.to: missing required property");
  EXPECT_EQ(argumentError(prim(Kind::String), "{}"),
            "args.v: missing required property");

  // 8. A char of two code points.
  EXPECT_EQ(argumentError(prim(Kind::Char), R"({"v":"ab"})"),
            "args.v: expected one character");
  EXPECT_EQ(argumentError(prim(Kind::Char), R"({"v":""})"),
            "args.v: expected one character");

  // 9. An unknown enum or variant case.
  EXPECT_EQ(argumentError(labelled(Kind::Enum, {"low"}), R"({"v":"mid"})"),
            "args.v: unknown case `mid`");
  EXPECT_EQ(argumentError(Who, R"({"v":{"by_name":"a"}})"),
            "args.v: unknown case `by_name`");

  // 10. A flag listed twice.
  EXPECT_EQ(argumentError(labelled(Kind::Flags, {"read", "write"}),
                          R"({"v":["read","read"]})"),
            "args.v[1]: flag `read` is listed twice");
  EXPECT_EQ(argumentError(labelled(Kind::Flags, {"read"}), R"({"v":["x"]})"),
            "args.v[0]: unknown flag `x`");

  // 11. JSON that does not parse, and JSON that is not an object.
  {
    const auto Args = argumentsFromJson(Send, R"({"to":)");
    ASSERT_FALSE(Args);
    EXPECT_EQ(Args.error().rfind("args: not valid JSON: ", 0), 0U)
        << Args.error();
    EXPECT_EQ(argumentsFromJson(Send, "[]").error(),
              "args: expected an object");
    EXPECT_EQ(argumentsFromJson(funcOf({}), "3").error(),
              "args: expected an object");
  }

  // 12. A double with no fraction is an integer when it is in range.
  Expect(prim(Kind::U32), R"({"v":212.0})", ComponentValVariant{uint32_t{212}});
  Expect(prim(Kind::S8), R"({"v":-1e2})", ComponentValVariant{int8_t{-100}});
  Expect(prim(Kind::U64), R"({"v":1.8446744073709550e19})",
         ComponentValVariant{uint64_t{18446744073709549568U}});
  EXPECT_EQ(argumentError(prim(Kind::U8), R"({"v":256.0})"),
            "args.v: 256.0 is out of range for u8");
  EXPECT_EQ(argumentError(prim(Kind::U64), R"({"v":1.8446744073709552e19})"),
            "args.v: 1.8446744073709552e+19 is out of range for u64");
  EXPECT_EQ(argumentError(prim(Kind::U32), R"({"v":-1.0})"),
            "args.v: -1.0 is out of range for u32");
}

// Test valueToJson.
// 1. Each primitive kind.
// 2. A NaN and an infinity print as null.
// 3. list<u8> as a byte vector and as a ListVal.
// 4. Each aggregate kind, with snake case field names.
TEST(AgentWitJsonTest, ValueToJson) {
  // 1. Each primitive kind.
  EXPECT_EQ(valueToJson(prim(Kind::Bool), true), "true");
  EXPECT_EQ(valueToJson(prim(Kind::S8), int8_t{-8}), "-8");
  EXPECT_EQ(valueToJson(prim(Kind::U8), uint8_t{8}), "8");
  EXPECT_EQ(valueToJson(prim(Kind::S16), int16_t{-16}), "-16");
  EXPECT_EQ(valueToJson(prim(Kind::U16), uint16_t{16}), "16");
  EXPECT_EQ(valueToJson(prim(Kind::S32), int32_t{-32}), "-32");
  EXPECT_EQ(valueToJson(prim(Kind::U32), uint32_t{32}), "32");
  EXPECT_EQ(valueToJson(prim(Kind::S64), std::numeric_limits<int64_t>::min()),
            "-9223372036854775808");
  EXPECT_EQ(valueToJson(prim(Kind::U64), std::numeric_limits<uint64_t>::max()),
            "18446744073709551615");
  EXPECT_EQ(valueToJson(prim(Kind::F32), 0.1F), "0.1");
  EXPECT_EQ(valueToJson(prim(Kind::F64), 2.5), "2.5");
  EXPECT_EQ(valueToJson(prim(Kind::Char), uint32_t{0x1F600}),
            "\"\xf0\x9f\x98\x80\"");
  EXPECT_EQ(valueToJson(prim(Kind::Char), uint32_t{'a'}), R"("a")");
  EXPECT_EQ(valueToJson(prim(Kind::String), text("a\"b")), R"("a\"b")");

  // 2. A NaN and an infinity print as null.
  EXPECT_EQ(valueToJson(prim(Kind::F64), std::nan("")), "null");
  EXPECT_EQ(
      valueToJson(prim(Kind::F32), std::numeric_limits<float>::infinity()),
      "null");

  // 3. list<u8> as a byte vector and as a ListVal.
  EXPECT_EQ(valueToJson(listOf(prim(Kind::U8)), std::vector<uint8_t>{0, 255}),
            "[0,255]");
  EXPECT_EQ(
      valueToJson(listOf(prim(Kind::U8)), list({uint8_t{0}, uint8_t{255}})),
      "[0,255]");

  // 4. Each aggregate kind, with snake case field names.
  EXPECT_EQ(valueToJson(listOf(prim(Kind::String)), list({text("a")})),
            R"(["a"])");
  EXPECT_EQ(valueToJson(tupleOf({prim(Kind::String), prim(Kind::Bool)}),
                        makeComponentVal(TupleVal{{text("a"), false}})),
            R"(["a",false])");
  EXPECT_EQ(valueToJson(recordOf({{"reply-to", optionOf(prim(Kind::String))},
                                  {"n", prim(Kind::U8)}}),
                        record({option(), uint8_t{1}})),
            R"({"reply_to":null,"n":1})");
  const WitShape Who =
      variantOf({{"none", std::nullopt}, {"by-name", prim(Kind::String)}});
  EXPECT_EQ(valueToJson(Who, variant(0)), R"("none")");
  EXPECT_EQ(valueToJson(Who, variant(1, text("ann"))), R"({"by-name":"ann"})");
  EXPECT_EQ(valueToJson(labelled(Kind::Enum, {"low", "high"}),
                        makeComponentVal(EnumVal{1})),
            R"("high")");
  EXPECT_EQ(valueToJson(labelled(Kind::Flags, {"read", "write", "exec"}),
                        makeComponentVal(FlagsVal{{true, false, true}})),
            R"(["read","exec"])");
  EXPECT_EQ(valueToJson(optionOf(prim(Kind::U8)), option(uint8_t{4})), "4");
  EXPECT_EQ(valueToJson(optionOf(prim(Kind::U8)), option()), "null");
  const WitShape Outcome = resultOf(std::nullopt, prim(Kind::String));
  EXPECT_EQ(valueToJson(Outcome, result(true)), R"("ok")");
  EXPECT_EQ(valueToJson(Outcome, result(false, text("no"))), R"({"err":"no"})");
}

// Test argumentsFromJson then valueToJson.
// 1. A record that holds every kind gives the input back.
TEST(AgentWitJsonTest, RoundTrip) {
  // 1. A record that holds every kind gives the input back.
  const WitShape All = recordOf(
      {{"flag", prim(Kind::Bool)},
       {"s-8", prim(Kind::S8)},
       {"u-8", prim(Kind::U8)},
       {"s-16", prim(Kind::S16)},
       {"u-16", prim(Kind::U16)},
       {"s-32", prim(Kind::S32)},
       {"u-32", prim(Kind::U32)},
       {"s-64", prim(Kind::S64)},
       {"u-64", prim(Kind::U64)},
       {"f-32", prim(Kind::F32)},
       {"f-64", prim(Kind::F64)},
       {"letter", prim(Kind::Char)},
       {"name", prim(Kind::String)},
       {"bytes", listOf(prim(Kind::U8))},
       {"pair", tupleOf({prim(Kind::String), prim(Kind::U32)})},
       {"inner", recordOf({{"x", prim(Kind::S32)}})},
       {"who",
        variantOf({{"none", std::nullopt}, {"by-name", prim(Kind::String)}})},
       {"level", labelled(Kind::Enum, {"low", "high"})},
       {"mode", labelled(Kind::Flags, {"read", "write"})},
       {"maybe", optionOf(prim(Kind::String))},
       {"done", resultOf(prim(Kind::U8), prim(Kind::String))}});
  const std::string Json =
      R"({"flag":true,"s_8":-1,"u_8":2,"s_16":-3,"u_16":4,"s_32":-5,)"
      R"("u_32":6,"s_64":-7,"u_64":8,"f_32":0.25,"f_64":1.5,"letter":"z",)"
      R"("name":"n","bytes":[1,2],"pair":["p",9],"inner":{"x":-10},)"
      R"("who":{"by-name":"ann"},"level":"high","mode":["write"],)"
      R"("maybe":null,"done":{"err":"bad"}})";
  const auto Args = argumentsFromJson(funcOf({{"all", All}}), Json);
  ASSERT_TRUE(Args) << Args.error();
  ASSERT_EQ(Args->size(), 1U);
  EXPECT_EQ(valueToJson(All, (*Args)[0]), Json);
}

// Test responseOf.
// 1. No result, and a result with no ok type, give `ok`.
// 2. A string result is the text.
// 3. An err gives an error; a string err is the text itself.
// 4. A record with a text field and other fields gives a header line.
// 5. A record with only a text field gives the text alone.
// 6. An image field becomes an attachment.
// 7. Any other value gives its JSON as text and as structured.
TEST(AgentWitJsonTest, ResponseOf) {
  const auto Texts = [](const ToolResponse &Response) {
    std::vector<std::string> Out;
    for (const auto &Part : Response.Output) {
      Out.push_back(textOf(Part));
    }
    return Out;
  };
  using Strings = std::vector<std::string>;

  // 1. No result, and a result with no ok type, give `ok`.
  {
    const auto Response = responseOf(funcOf({}), std::nullopt);
    EXPECT_EQ(Texts(Response), Strings{"ok"});
    EXPECT_FALSE(Response.Structured);
    EXPECT_FALSE(Response.IsError);
    const auto Unit = responseOf(
        funcOf({}, resultOf(std::nullopt, prim(Kind::String))), result(true));
    EXPECT_EQ(Texts(Unit), Strings{"ok"});
    EXPECT_FALSE(Unit.IsError);
  }

  // 2. A string result is the text.
  {
    const auto Response =
        responseOf(funcOf({}, prim(Kind::String)), text("sunny"));
    EXPECT_EQ(Texts(Response), Strings{"sunny"});
    EXPECT_FALSE(Response.Structured);
    const auto Ok =
        responseOf(funcOf({}, resultOf(prim(Kind::String), prim(Kind::String))),
                   result(true, text("rain")));
    EXPECT_EQ(Texts(Ok), Strings{"rain"});
    EXPECT_FALSE(Ok.IsError);
  }

  // 3. An err gives an error; a string err is the text itself.
  {
    const auto Plain =
        responseOf(funcOf({}, resultOf(prim(Kind::String), prim(Kind::String))),
                   result(false, text("no such city")));
    EXPECT_TRUE(Plain.IsError);
    EXPECT_EQ(Texts(Plain), Strings{"no such city"});
    EXPECT_FALSE(Plain.Structured);
    const WitShape Code = labelled(Kind::Enum, {"denied", "missing"});
    const auto Typed =
        responseOf(funcOf({}, resultOf(prim(Kind::String), Code)),
                   result(false, makeComponentVal(EnumVal{1})));
    EXPECT_TRUE(Typed.IsError);
    EXPECT_EQ(Texts(Typed), Strings{R"("missing")"});
  }

  // 4. A record with a text field and other fields gives a header line.
  const WitShape Page = recordOf({{"text", prim(Kind::String)},
                                  {"page-count", prim(Kind::U32)},
                                  {"next", optionOf(prim(Kind::String))}});
  {
    const auto Response =
        responseOf(funcOf({}, Page),
                   record({text("Hello\nworld"), uint32_t{2}, option()}));
    EXPECT_EQ(Texts(Response),
              Strings{"{\"page_count\":2,\"next\":null}\nHello\nworld"});
    EXPECT_FALSE(Response.Structured);
  }

  // 5. A record with only a text field gives the text alone.
  EXPECT_EQ(
      Texts(responseOf(funcOf({}, recordOf({{"text", prim(Kind::String)}})),
                       record({text("alone")}))),
      Strings{"alone"});

  // 6. An image field becomes an attachment.
  {
    const WitShape Image = recordOf(
        {{"media-type", prim(Kind::String)}, {"data", listOf(prim(Kind::U8))}});
    const auto Png = record(
        {text("image/png"), ComponentValVariant{std::vector<uint8_t>{1, 2}}});
    const auto WithText = responseOf(
        funcOf({}, recordOf({{"text", prim(Kind::String)}, {"image", Image}})),
        record({text("a chart"), Png}));
    ASSERT_EQ(WithText.Output.size(), 2U);
    EXPECT_EQ(textOf(WithText.Output[0]), "a chart");
    const auto *Picture = std::get_if<Attachment>(&WithText.Output[1]);
    ASSERT_NE(Picture, nullptr);
    EXPECT_EQ(Picture->MediaType, "image/png");
    EXPECT_EQ(Picture->Kind, Attachment::SourceKind::Bytes);
    EXPECT_EQ(Picture->Bytes, (std::vector<uint8_t>{1, 2}));
    const auto NoText = responseOf(
        funcOf({}, recordOf({{"count", prim(Kind::U8)}, {"image", Image}})),
        record({uint8_t{3}, Png}));
    ASSERT_EQ(NoText.Output.size(), 2U);
    EXPECT_EQ(textOf(NoText.Output[0]), R"({"count":3})");
    EXPECT_EQ(NoText.Structured, R"({"count":3})");
    EXPECT_TRUE(std::holds_alternative<Attachment>(NoText.Output[1]));
  }

  // 7. Any other value gives its JSON as text and as structured.
  {
    const auto Response =
        responseOf(funcOf({}, resultOf(listOf(prim(Kind::U32)), std::nullopt)),
                   result(true, list({uint32_t{1}, uint32_t{2}})));
    EXPECT_EQ(Texts(Response), Strings{"[1,2]"});
    EXPECT_EQ(Response.Structured, "[1,2]");
    EXPECT_FALSE(Response.IsError);
    const auto Record = responseOf(
        funcOf({}, recordOf({{"temp-c", prim(Kind::F64)}})), record({-1.5}));
    EXPECT_EQ(Texts(Record), Strings{R"({"temp_c":-1.5})"});
    EXPECT_EQ(Record.Structured, R"({"temp_c":-1.5})");
  }
}

// Test valueToJson against the printer of the agent command.
// 1. A tool-call value.
// 2. A step value, which holds variants, options, a tuple and a list.
TEST(AgentWitJsonTest, MatchesPrinter) {
  Runtime::Instance::ComponentInstance Inst("printer"sv);
  const auto Mint = Inst.getTypeMinter();
  ToolCall Call{"call-1", "get_weather", {false, R"({"city":"Oslo"})"}};
  Citation Cite;
  Cite.Url = "https://example.com";
  Cite.CitedText = "cold";
  Cite.Span = std::make_pair(uint32_t{1}, uint32_t{5});
  AssistantPart Part;
  Part.Content = Call;
  Part.Citations.push_back(Cite);
  Step StepValue;
  StepValue.Content = AssistantMessage{{Part}};
  StepValue.Seq = 7;
  RunEvent Event;
  Event.Case = RunEvent::Kind::StepDone;
  Event.StepValue = StepValue;
  const std::string Printed = eventJson(Event);

  // 1. A tool-call value.
  {
    const WitShape Shape =
        shapeOf(Inst, Runtime::Component::Wit<ToolCall>::type(Mint));
    ToolCall Copy = Call;
    const std::string Json = valueToJson(
        Shape, Runtime::Component::Wit<ToolCall>::into(std::move(Copy)));
    EXPECT_EQ(Json, R"({"id":"call-1","name":"get_weather",)"
                    R"("arguments":{"json":"{\"city\":\"Oslo\"}"}})");
    EXPECT_NE(Printed.find(R"("tool-use":)" + Json), std::string::npos)
        << Printed;
  }

  // 2. A step value, which holds variants, options, a tuple and a list.
  {
    const WitShape Shape =
        shapeOf(Inst, Runtime::Component::Wit<Step>::type(Mint));
    EXPECT_FALSE(unsupportedPart(funcOf({{"step", Shape}})));
    Step Copy = StepValue;
    EXPECT_EQ(R"({"type":"step","data":)" +
                  valueToJson(Shape, Runtime::Component::Wit<Step>::into(
                                         std::move(Copy))) +
                  "}",
              Printed);
  }
}

} // namespace
