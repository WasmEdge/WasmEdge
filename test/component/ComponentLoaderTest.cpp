// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "validator/component_context.h"
#include "validator/component_name.h"

#include "aot/version.h"
#include "ast/component/component.h"
#include "ast/component/section.h"
#include "ast/component/type.h"
#include "common/configure.h"
#include "common/errcode.h"
#include "loader/loader.h"

#include <gtest/gtest.h>

#include <array>
#include <iterator>
#include <optional>

namespace {

using namespace WasmEdge;
using namespace std::literals;

std::optional<Validator::Component::ExternName>
parseName(std::string_view Name) {
  Validator::Component::ExternName CN;
  if (!CN.parse(Name)) {
    return std::nullopt;
  }
  return CN;
}

std::vector<uint8_t> leb128U32(uint32_t N) {
  std::vector<uint8_t> Out;
  do {
    uint8_t B = static_cast<uint8_t>(N & 0x7F);
    N >>= 7;
    if (N != 0) {
      B = static_cast<uint8_t>(B | 0x80);
    }
    Out.push_back(B);
  } while (N != 0);
  return Out;
}

const std::vector<uint8_t> ComponentPreamble = {0x00, 0x61, 0x73, 0x6d,
                                                0x0d, 0x00, 0x01, 0x00};

std::vector<uint8_t> makeTypeSection(uint8_t SecId,
                                     const std::vector<uint8_t> &TypeBody) {
  std::vector<uint8_t> Payload = {0x01};
  Payload.insert(Payload.end(), TypeBody.begin(), TypeBody.end());
  std::vector<uint8_t> Vec = ComponentPreamble;
  Vec.push_back(SecId);
  const auto Size = leb128U32(static_cast<uint32_t>(Payload.size()));
  Vec.insert(Vec.end(), Size.begin(), Size.end());
  Vec.insert(Vec.end(), Payload.begin(), Payload.end());
  return Vec;
}

// Component type nested `Depth` levels: `41 01 01` per level, `41 00` last.
std::vector<uint8_t> makeNestedComponentType(uint32_t Depth) {
  std::vector<uint8_t> Body;
  for (uint32_t I = 0; I + 1 < Depth; ++I) {
    Body.insert(Body.end(), {0x41, 0x01, 0x01});
  }
  Body.insert(Body.end(), {0x41, 0x00});
  return makeTypeSection(0x07, Body);
}

// `Depth` components nested via component sections (0x04), innermost empty.
std::vector<uint8_t> makeNestedComponents(uint32_t Depth) {
  std::vector<uint8_t> Body;
  for (uint32_t I = 0; I < Depth; ++I) {
    std::vector<uint8_t> Content = ComponentPreamble;
    Content.insert(Content.end(), Body.begin(), Body.end());
    std::vector<uint8_t> Sec = {0x04};
    const auto Size = leb128U32(static_cast<uint32_t>(Content.size()));
    Sec.insert(Sec.end(), Size.begin(), Size.end());
    Sec.insert(Sec.end(), Content.begin(), Content.end());
    Body = std::move(Sec);
  }
  std::vector<uint8_t> Vec = ComponentPreamble;
  Vec.insert(Vec.end(), Body.begin(), Body.end());
  return Vec;
}

TEST(ComponentLoaderTest, NameParse) {
  // Test parsing names.
  //
  //   1.  The basic forms.
  //   2.  Name kebab label.
  //   3.  Name only plain and interface names.
  //   4.  Name semver.
  //   5.  Name spec examples.

  {
    auto CName = parseName("[constructor]my-class"sv);
    ASSERT_TRUE(CName.has_value());
    EXPECT_EQ(CName->getKind(),
              Validator::Component::ExternName::Kind::Constructor);
    EXPECT_EQ(CName->getDetail().Resource, "my-class"sv);
    EXPECT_EQ(CName->getNoTagName(), "my-class"sv);
    EXPECT_EQ(CName->getOriginalName(), "[constructor]my-class"sv);
  }
  {
    auto CName = parseName("[method]my-resource.my-method"sv);
    ASSERT_TRUE(CName.has_value());
    EXPECT_EQ(CName->getKind(), Validator::Component::ExternName::Kind::Method);
    EXPECT_EQ(CName->getDetail().Resource, "my-resource"sv);
    EXPECT_EQ(CName->getDetail().Method, "my-method"sv);
    EXPECT_EQ(CName->getNoTagName(), "my-resource.my-method"sv);
    EXPECT_EQ(CName->getOriginalName(), "[method]my-resource.my-method"sv);
  }
  {
    auto CName = parseName("[static]my-resource.my-method"sv);
    ASSERT_TRUE(CName.has_value());
    EXPECT_EQ(CName->getKind(), Validator::Component::ExternName::Kind::Static);
    EXPECT_EQ(CName->getDetail().Resource, "my-resource"sv);
    EXPECT_EQ(CName->getDetail().Method, "my-method"sv);
    EXPECT_EQ(CName->getNoTagName(), "my-resource.my-method"sv);
    EXPECT_EQ(CName->getOriginalName(), "[static]my-resource.my-method"sv);
  }
  {
    auto CName = parseName("name-space:a-label/projection-label@1.2.3"sv);
    ASSERT_TRUE(CName.has_value());
    EXPECT_EQ(CName->getKind(),
              Validator::Component::ExternName::Kind::InterfaceType);
    auto &D = CName->getDetail();
    EXPECT_EQ(D.Namespace, "name-space"sv);
    EXPECT_EQ(D.Package, "a-label"sv);
    EXPECT_EQ(D.Interface, "projection-label"sv);
    EXPECT_EQ(D.Version, "1.2.3"sv);
  }
  // Invalid names
  EXPECT_FALSE(parseName("[constructor]"sv));
  EXPECT_FALSE(parseName("[method]"sv));
  EXPECT_FALSE(parseName("[method]resource"sv));
  EXPECT_FALSE(parseName("[unknown]label"sv));
  EXPECT_FALSE(parseName(""sv));
  EXPECT_FALSE(parseName("123-abc"sv));
  // Valid labels
  {
    auto CName = parseName("simple-label"sv);
    ASSERT_TRUE(CName.has_value());
    EXPECT_EQ(CName->getKind(), Validator::Component::ExternName::Kind::Label);
  }
  {
    auto CName = parseName("A"sv);
    ASSERT_TRUE(CName.has_value());
    EXPECT_EQ(CName->getKind(), Validator::Component::ExternName::Kind::Label);
  }

  // Valid mixed-case kebab labels
  EXPECT_TRUE(parseName("a"sv));
  EXPECT_TRUE(parseName("a1"sv));
  EXPECT_TRUE(parseName("a-1"sv));
  EXPECT_TRUE(parseName("a-1-b-2-c-3"sv));
  EXPECT_TRUE(parseName("a-1-c"sv));
  EXPECT_TRUE(parseName("abc-def-ghi"sv));
  EXPECT_TRUE(parseName("A"sv));
  EXPECT_TRUE(parseName("B"sv));
  EXPECT_TRUE(parseName("B1"sv));
  EXPECT_TRUE(parseName("B-1"sv));
  EXPECT_TRUE(parseName("B-1-C-2-D-3"sv));
  EXPECT_TRUE(parseName("ABC-DEF-GHI"sv));
  EXPECT_TRUE(parseName("ABC-def-GHI"sv));
  EXPECT_TRUE(parseName("ABC-123"sv));
  EXPECT_TRUE(parseName("ABC123-G45H"sv));
  EXPECT_TRUE(parseName("a11-B11-123-ABC-abc"sv));

  // Invalid kebab labels
  EXPECT_FALSE(parseName("abcDefGhi"sv));   // camelCase
  EXPECT_FALSE(parseName("abc_def_ghi"sv)); // snake_case
  EXPECT_FALSE(parseName("abc def ghi"sv)); // spaces
  EXPECT_FALSE(parseName("Abc-Fef-Ghi"sv)); // titleCase fragments
  EXPECT_FALSE(parseName("ABC123-G45h"sv)); // mixed within acronym
  EXPECT_FALSE(parseName("Abc--Ghi"sv));    // double hyphen
  EXPECT_FALSE(parseName("Abc-"sv));        // trailing hyphen
  EXPECT_FALSE(parseName("-Ghi"sv));        // leading hyphen
  EXPECT_FALSE(parseName("1-abc"sv));       // starts with digit
  EXPECT_FALSE(parseName(""sv));            // empty
  EXPECT_FALSE(parseName("1"sv));           // digit only
  EXPECT_FALSE(parseName("1-a"sv));         // digit start

  // Non-ASCII
  EXPECT_FALSE(parseName("中文字"sv));

  // externname ::= <plainname> | <interfacename>: the former dependency, url
  // and integrity forms are not extern names.
  EXPECT_FALSE(parseName("locked-dep=<my-registry:sqlite>"sv));
  EXPECT_FALSE(parseName("unlocked-dep=<my-registry:sqlite@*>"sv));
  EXPECT_FALSE(parseName("url=<https://mycdn.com/my-component.wasm>"sv));
  EXPECT_FALSE(parseName("integrity=<sha256-H8BRh8j>"sv));

  {
    // The version of an interface name is checked with its `version-suffix`.
    auto Check = [](std::string_view Name, std::string_view Suffix = {}) {
      auto CName = parseName(Name);
      return CName.has_value() && CName->checkVersion(Suffix).has_value();
    };
    // Valid semver via interface names.
    EXPECT_TRUE(Check("ns:pkg/iface@1.2.3"sv));
    EXPECT_TRUE(Check("ns:pkg/iface@0.1.0"sv));
    EXPECT_TRUE(Check("ns:pkg/iface@1.2.3-beta.1"sv));
    EXPECT_TRUE(Check("ns:pkg/iface@1.2.3+build"sv));
    EXPECT_TRUE(Check("ns:pkg/iface@1.2.3-beta.1+build.42"sv));
    // A canonversion needs the suffix that completes it.
    EXPECT_FALSE(Check("ns:pkg/iface@1"sv));
    EXPECT_TRUE(Check("ns:pkg/iface@1"sv, ".2.3"sv));
    EXPECT_FALSE(Check("ns:pkg/iface@0.1"sv));
    EXPECT_TRUE(Check("ns:pkg/iface@0.1"sv, ".0+build"sv));
    EXPECT_TRUE(Check("ns:pkg/iface@0.0.1"sv));
    EXPECT_TRUE(Check("ns:pkg/iface@42"sv, ".0.0"sv));
    EXPECT_TRUE(Check("ns:pkg/iface@1.2.3-beta.1"sv, "+build"sv));
    // The version and the suffix must be the canonical split.
    EXPECT_FALSE(Check("ns:pkg/iface@1.2"sv, ".3"sv));
    EXPECT_FALSE(Check("ns:pkg/iface@0"sv, ".1.0"sv));
    EXPECT_FALSE(Check("ns:pkg/iface@1"sv, ".2.3-beta"sv));
    EXPECT_FALSE(Check("ns:pkg/iface"sv, ".2.3"sv));
    // Invalid versions.
    EXPECT_FALSE(Check("ns:pkg/iface@01.2.3"sv));
    EXPECT_FALSE(Check("ns:pkg/iface@abc"sv));
    EXPECT_FALSE(parseName("a:B/c"sv));
    EXPECT_FALSE(parseName("ns:PKG/iface"sv));
    EXPECT_FALSE(parseName("ns:Pkg/iface"sv));
    EXPECT_FALSE(Check("ns:pkg/iface@"sv));
    EXPECT_TRUE(Check("ns:pkg/iface@0.0.0"sv));
    EXPECT_FALSE(Check("ns:pkg/iface@0"sv));
  }

  // Examples from Explainer.md
  EXPECT_EQ(parseName("custom-hook"sv)->getKind(),
            Validator::Component::ExternName::Kind::Label);
  EXPECT_EQ(parseName("wasi:http/handler"sv)->getKind(),
            Validator::Component::ExternName::Kind::InterfaceType);
  EXPECT_EQ(parseName("get-JSON"sv)->getKind(),
            Validator::Component::ExternName::Kind::Label);
}

TEST(ComponentLoaderTest, NameStronglyUnique) {
  // Test strongly unique names.
  //
  //   1.  Basic cases.
  //   2.  The kinds of names.
  //   3.  Import vs export.

  // Strong uniqueness applies to the import and the export name sets alike.
  for (const bool IsImport : {true, false}) {
    SCOPED_TRACE(IsImport ? "import"sv : "export"sv);
    Validator::Component::Context Ctx;
    Ctx.pushScope(Validator::Component::ScopeKind::Component);
    std::vector<Validator::Component::NameRecord> Names;

    auto add = [&](std::string_view S) -> bool {
      auto CN = parseName(S);
      if (!CN.has_value()) {
        return false;
      }
      return Ctx
          .addUniqueName(Names, Validator::Component::NameRecord(*CN), IsImport)
          .has_value();
    };

    EXPECT_TRUE(add("foo"sv));
    EXPECT_TRUE(add("foo-bar"sv));
    EXPECT_TRUE(add("[constructor]foo"sv));
    EXPECT_TRUE(add("[method]foo.bar"sv));
    EXPECT_TRUE(add("[method]foo.baz"sv));

    EXPECT_FALSE(add("foo"sv));
    EXPECT_FALSE(add("foo-BAR"sv));
    EXPECT_FALSE(add("foobar"sv));
    EXPECT_FALSE(add("[constructor]FOO"sv));
    EXPECT_FALSE(add("[method]foo.foo"sv));
    EXPECT_FALSE(add("[method]foo.BAR"sv));
    EXPECT_FALSE(add("[static]foo-bar.FOOB-ar"sv));
  }

  for (const bool IsImport : {true, false}) {
    SCOPED_TRACE(IsImport ? "import"sv : "export"sv);
    Validator::Component::Context Ctx;
    Ctx.pushScope(Validator::Component::ScopeKind::Component);
    std::vector<Validator::Component::NameRecord> Names;

    auto add = [&](std::string_view S) -> bool {
      auto CN = parseName(S);
      if (!CN.has_value()) {
        return false;
      }
      return Ctx
          .addUniqueName(Names, Validator::Component::NameRecord(*CN), IsImport)
          .has_value();
    };

    EXPECT_TRUE(add("[method]foo.abc"sv));
    EXPECT_TRUE(add("[constructor]foo"sv));
    EXPECT_TRUE(add("foo-bar"sv));
    EXPECT_TRUE(add("foo"sv));

    EXPECT_FALSE(add("[method]foo"sv));
    EXPECT_FALSE(add("[static]foo.abc"sv));
  }

  {
    // Spec: import and export name sets are checked *separately* — an import
    // and an export sharing a name is not a strong-uniqueness violation.
    Validator::Component::Context Ctx;
    Ctx.pushScope(Validator::Component::ScopeKind::Component);
    std::vector<Validator::Component::NameRecord> Imports, Exports;

    auto add = [&Ctx](std::vector<Validator::Component::NameRecord> &Names,
                      std::string_view S) {
      return Ctx
          .addUniqueName(Names, Validator::Component::NameRecord(*parseName(S)),
                         false)
          .has_value();
    };

    EXPECT_TRUE(add(Imports, "foo"sv));
    EXPECT_TRUE(add(Exports, "foo"sv));
    EXPECT_FALSE(add(Imports, "foo"sv));
    EXPECT_FALSE(add(Exports, "foo"sv));
  }
}

TEST(ComponentLoaderTest, AsyncFuncType) {
  WasmEdge::Configure Conf;
  Conf.addProposal(WasmEdge::Proposal::Component);
  WasmEdge::Loader::Loader Loader(Conf);

  // (component
  //   (type (;0;) (func async))
  // )
  std::array<WasmEdge::Byte, 15> Wasm{0x00, 0x61, 0x73, 0x6d, 0x0d,
                                      0x00, 0x01, 0x00, 0x07, 0x05,
                                      0x01, 0x43, 0x00, 0x01, 0x00};

  auto Res = Loader.parseWasmUnit(Wasm);
  ASSERT_TRUE(Res);
  auto *Comp =
      std::get_if<std::unique_ptr<WasmEdge::AST::Component::Component>>(&*Res);
  ASSERT_NE(Comp, nullptr);
  ASSERT_EQ((*Comp)->getSections().size(), 1U);
  const auto &Sec = std::get<WasmEdge::AST::Component::TypeSection>(
      (*Comp)->getSections()[0]);
  ASSERT_EQ(Sec.getContent().size(), 1U);
  ASSERT_TRUE(Sec.getContent()[0].isFuncType());
  EXPECT_TRUE(Sec.getContent()[0].getFuncType().isAsync());
}

TEST(ComponentLoaderTest, ValueSection) {
  // Test the value section.
  //
  //   1.  The basic forms.
  //   2.  Length exceeds input.

  {
    WasmEdge::Configure Conf;
    Conf.addProposal(WasmEdge::Proposal::Component);
    WasmEdge::Loader::Loader Loader(Conf);

    // A component whose value section holds one `bool` value `true`.
    std::array<WasmEdge::Byte, 14> Wasm{0x00, 0x61, 0x73, 0x6d, 0x0d,
                                        0x00, 0x01, 0x00, 0x0c, 0x04,
                                        0x01, 0x7f, 0x01, 0x01};

    auto Res = Loader.parseWasmUnit(Wasm);
    ASSERT_TRUE(Res);
    auto *Comp =
        std::get_if<std::unique_ptr<WasmEdge::AST::Component::Component>>(
            &*Res);
    ASSERT_NE(Comp, nullptr);
    ASSERT_EQ((*Comp)->getSections().size(), 1U);
    const auto &Sec = std::get<WasmEdge::AST::Component::ValueSection>(
        (*Comp)->getSections()[0]);
    ASSERT_EQ(Sec.getContent().size(), 1U);
    EXPECT_EQ(Sec.getContent()[0].getType().getCode(),
              WasmEdge::ComponentTypeCode::Bool);
    ASSERT_EQ(Sec.getContent()[0].getData().size(), 1U);
    EXPECT_EQ(Sec.getContent()[0].getData()[0], 0x01);
  }

  // Length exceeds input.
  {
    WasmEdge::Configure Conf;
    Conf.addProposal(WasmEdge::Proposal::Component);
    WasmEdge::Loader::Loader Loader(Conf);

    // A value section whose one value declares a length of 0xefffffff bytes.
    std::array<WasmEdge::Byte, 17> Wasm{0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00,
                                        0x01, 0x00, 0x0c, 0x00, 0x01, 0x20,
                                        0xff, 0xff, 0xff, 0xff, 0x0e};

    auto Res = Loader.parseWasmUnit(Wasm);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error().getEnum(), WasmEdge::ErrCode::Value::UnexpectedEnd);
  }
}

TEST(ComponentLoaderTest, MultiBytePrimValTypeRejected) {
  WasmEdge::Configure Conf;
  Conf.addProposal(WasmEdge::Proposal::Component);
  WasmEdge::Loader::Loader Loader(Conf);

  // A value section with one `bool true` value whose valtype 0x7f (bool) is
  // encoded in 2 bytes as 0xff 0x7f.
  std::array<WasmEdge::Byte, 15> Wasm{0x00, 0x61, 0x73, 0x6d, 0x0d,
                                      0x00, 0x01, 0x00, 0x0c, 0x05,
                                      0x01, 0xff, 0x7f, 0x01, 0x01};

  auto Res = Loader.parseWasmUnit(Wasm);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error().getEnum(), WasmEdge::ErrCode::Value::MalformedValType);
}

TEST(ComponentLoaderTest, MalformedResultList) {
  // Test malformed result lists.
  //
  //   1.  A function type.
  //   2.  Malformed task return result list.

  {
    WasmEdge::Configure Conf;
    Conf.addProposal(WasmEdge::Proposal::Component);
    WasmEdge::Loader::Loader Loader(Conf);

    // A functype whose resultlist flag 0x01 is followed by 0x01, not 0x00.
    std::array<WasmEdge::Byte, 15> Wasm{0x00, 0x61, 0x73, 0x6d, 0x0d,
                                        0x00, 0x01, 0x00, 0x07, 0x05,
                                        0x01, 0x40, 0x00, 0x01, 0x01};

    auto Res = Loader.parseWasmUnit(Wasm);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error().getEnum(),
              WasmEdge::ErrCode::Value::ComponentMalformedDefinedType);
  }

  // Malformed task return result list.
  {
    WasmEdge::Configure Conf;
    Conf.addProposal(WasmEdge::Proposal::Component);
    WasmEdge::Loader::Loader Loader(Conf);

    // A task.return whose resultlist flag 0x01 is followed by 0x01, not 0x00.
    std::array<WasmEdge::Byte, 14> Wasm{0x00, 0x61, 0x73, 0x6d, 0x0d,
                                        0x00, 0x01, 0x00, 0x08, 0x04,
                                        0x01, 0x09, 0x01, 0x01};

    auto Res = Loader.parseWasmUnit(Wasm);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error().getEnum(),
              WasmEdge::ErrCode::Value::ComponentMalformedCanonical);
  }
}

TEST(ComponentLoaderTest, OuterAliasOfCoreFuncRejected) {
  WasmEdge::Configure Conf;
  Conf.addProposal(WasmEdge::Proposal::Component);
  WasmEdge::Loader::Loader Loader(Conf);

  // (alias outer 0 0 (core func)): a core sort that no outer alias takes.
  std::array<WasmEdge::Byte, 16> Wasm{0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00,
                                      0x01, 0x00, 0x06, 0x06, 0x01, 0x00,
                                      0x00, 0x02, 0x00, 0x00};

  auto Res = Loader.parseWasmUnit(Wasm);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error().getEnum(),
            WasmEdge::ErrCode::Value::ComponentMalformedSort);
}

TEST(ComponentLoaderTest, ContextTypeIsCoreValType) {
  WasmEdge::Configure Conf;
  Conf.addProposal(WasmEdge::Proposal::Component);
  WasmEdge::Loader::Loader Loader(Conf);

  // Both decode; rejecting types other than i32/i64 is a validation rule.
  // (component
  //   (core func (;0;) (canon context.get i64 0))
  //   (core func (;1;) (canon context.set f32 0))
  // )
  std::array<WasmEdge::Byte, 17> Wasm{0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00,
                                      0x01, 0x00, 0x08, 0x07, 0x02, 0x0a,
                                      0x7e, 0x00, 0x0b, 0x7d, 0x00};

  auto Res = Loader.parseWasmUnit(Wasm);
  ASSERT_TRUE(Res);
  auto *Comp =
      std::get_if<std::unique_ptr<WasmEdge::AST::Component::Component>>(&*Res);
  ASSERT_NE(Comp, nullptr);
  ASSERT_EQ((*Comp)->getSections().size(), 1U);
  const auto &Sec = std::get<WasmEdge::AST::Component::CanonSection>(
      (*Comp)->getSections()[0]);
  ASSERT_EQ(Sec.getContent().size(), 2U);
  EXPECT_EQ(Sec.getContent()[0].getContextType(),
            WasmEdge::ValType(WasmEdge::TypeCode::I64));
  EXPECT_EQ(Sec.getContent()[1].getContextType(),
            WasmEdge::ValType(WasmEdge::TypeCode::F32));
}

TEST(ComponentLoaderTest, NameAttributesRejectDuplicateKinds) {
  WasmEdge::Configure Conf;
  Conf.addProposal(WasmEdge::Proposal::Component);
  WasmEdge::Loader::Loader Loader(Conf);

  // Kind: 0x00 implements, 0x01 version-suffix, 0x02 external-id.
  auto Load = [&Loader](uint8_t Kind) {
    // A component importing a func "f" with two name attributes of `Kind`.
    std::array<WasmEdge::Byte, 30> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x05,
        0x01, 0x40, 0x00, 0x01, 0x00, 0x0a, 0x0d, 0x01, 0x02, 0x01,
        0x66, 0x02, Kind, 0x01, 0x61, Kind, 0x01, 0x62, 0x01, 0x00};
    return Loader.parseWasmUnit(Wasm);
  };

  auto Res = Load(0x00);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(),
            WasmEdge::ErrCode::Value::ComponentDuplicateImplements);
  Res = Load(0x01);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(),
            WasmEdge::ErrCode::Value::ComponentDuplicateVersionSuffix);
  Res = Load(0x02);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(),
            WasmEdge::ErrCode::Value::ComponentDuplicateExternalId);
}

TEST(ComponentLoaderTest, I64ResourceRep) {
  // Test resources with an i64 representation.
  //
  //   1.  Needs memory64.
  //   2.  With memory64.

  // Needs memory64.
  {
    WasmEdge::Configure Conf;
    Conf.addProposal(WasmEdge::Proposal::Component);
    // The default Configure enables Memory64.
    Conf.removeProposal(WasmEdge::Proposal::Memory64);
    WasmEdge::Loader::Loader Loader(Conf);

    // (component
    //   (type (;0;) (resource (rep i64)))
    // )
    std::array<WasmEdge::Byte, 14> Wasm{0x00, 0x61, 0x73, 0x6d, 0x0d,
                                        0x00, 0x01, 0x00, 0x07, 0x04,
                                        0x01, 0x3f, 0x7e, 0x00};

    auto Res = Loader.parseWasmUnit(Wasm);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error().getEnum(),
              WasmEdge::ErrCode::Value::ComponentMalformedDefinedType);
  }

  // With memory64.
  {
    WasmEdge::Configure Conf;
    Conf.addProposal(WasmEdge::Proposal::Component);
    // Memory64 proposal is enabled by default.
    WasmEdge::Loader::Loader Loader(Conf);

    // (component
    //   (type (;0;) (resource (rep i64)))
    // )
    std::array<WasmEdge::Byte, 14> Wasm{0x00, 0x61, 0x73, 0x6d, 0x0d,
                                        0x00, 0x01, 0x00, 0x07, 0x04,
                                        0x01, 0x3f, 0x7e, 0x00};

    auto Res = Loader.parseWasmUnit(Wasm);
    ASSERT_TRUE(Res);
    auto *Comp =
        std::get_if<std::unique_ptr<WasmEdge::AST::Component::Component>>(
            &*Res);
    ASSERT_NE(Comp, nullptr);
    ASSERT_EQ((*Comp)->getSections().size(), 1U);
    const auto &Sec = std::get<WasmEdge::AST::Component::TypeSection>(
        (*Comp)->getSections()[0]);
    ASSERT_EQ(Sec.getContent().size(), 1U);
    ASSERT_TRUE(Sec.getContent()[0].isResourceType());
    EXPECT_TRUE(Sec.getContent()[0].getResourceType().isAddrI64());
  }
}

TEST(ComponentLoaderTest, UnallocatedResourceTypeOpcodeRejected) {
  WasmEdge::Configure Conf;
  Conf.addProposal(WasmEdge::Proposal::Component);
  WasmEdge::Loader::Loader Loader(Conf);

  // A resource type spelled with 0x3e, which only an earlier draft allocated
  // (for an async destructor); `resourcetype` has only the 0x3f form now.
  std::array<WasmEdge::Byte, 15> Wasm{0x00, 0x61, 0x73, 0x6d, 0x0d,
                                      0x00, 0x01, 0x00, 0x07, 0x05,
                                      0x01, 0x3e, 0x7e, 0x00, 0x00};

  auto Res = Loader.parseWasmUnit(Wasm);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error().getEnum(),
            WasmEdge::ErrCode::Value::ComponentMalformedDefinedType);
}

TEST(ComponentLoaderTest, NestingDepthLimit) {
  // Test the nesting depth limit.
  //
  //   1.  Deeply nested component type rejected.
  //   2.  Nested component type accepted.
  //   3.  Deeply nested component rejected.

  // Deeply nested component type rejected.
  {
    WasmEdge::Configure Conf;
    Conf.addProposal(WasmEdge::Proposal::Component);
    WasmEdge::Loader::Loader Loader(Conf);

    // Over the limit: rejected, not a stack overflow.
    auto Res = Loader.parseWasmUnit(makeNestedComponentType(1000));
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error().getEnum(),
              WasmEdge::ErrCode::Value::ComponentNestLevelExceeded);
  }

  // Nested component type accepted.
  {
    WasmEdge::Configure Conf;
    Conf.addProposal(WasmEdge::Proposal::Component);
    WasmEdge::Loader::Loader Loader(Conf);

    // Within the limit: still loads.
    auto Res = Loader.parseWasmUnit(makeNestedComponentType(200));
    ASSERT_TRUE(Res);
    EXPECT_NE(std::get_if<std::unique_ptr<WasmEdge::AST::Component::Component>>(
                  &*Res),
              nullptr);
  }

  // Deeply nested component rejected.
  {
    WasmEdge::Configure Conf;
    Conf.addProposal(WasmEdge::Proposal::Component);
    WasmEdge::Loader::Loader Loader(Conf);

    // Nested components share the guard.
    auto Res = Loader.parseWasmUnit(makeNestedComponents(300));
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error().getEnum(),
              WasmEdge::ErrCode::Value::ComponentNestLevelExceeded);
  }
}

TEST(ComponentLoaderTest, CoreModuleTypeDeclaresRecType) {
  WasmEdge::Configure Conf;
  Conf.addProposal(WasmEdge::Proposal::Component);
  WasmEdge::Loader::Loader Loader(Conf);

  // (core type (module (type (sub (func))))): a bare 0x50 is a non-final sub.
  EXPECT_TRUE(Loader.parseWasmUnit(
      makeTypeSection(0x03, {0x50, 0x01, 0x01, 0x50, 0x00, 0x60, 0x00, 0x00})));

  // 0x00 does not start a core:rectype, and a nested module type is a sub
  // missing its comptype.
  for (const auto &Body : {std::vector<uint8_t>{0x50, 0x01, 0x01, 0x00, 0x50,
                                                0x00, 0x60, 0x00, 0x00},
                           std::vector<uint8_t>{0x50, 0x02, 0x01, 0x50, 0x00,
                                                0x01, 0x60, 0x00, 0x00}}) {
    auto Res = Loader.parseWasmUnit(makeTypeSection(0x03, Body));
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error().getEnum(), WasmEdge::ErrCode::Value::IntegerTooLong);
  }
}

TEST(ComponentLoaderTest, CoreModuleAOTSection) {
  // Test the AOT section of a core module in the AOT mode.
  //
  //   1.  Section that cannot be loaded.
  //   2.  Core module that ends past its section.
  //   3.  Custom section of the component.

  WasmEdge::Configure Conf;
  Conf.addProposal(WasmEdge::Proposal::Component);
  Conf.getRuntimeConfigure().setRunMode(WasmEdge::RunMode::AOT);
  WasmEdge::Loader::Loader Loader(Conf);
  const auto Ver = static_cast<uint8_t>(WasmEdge::AOT::kBinaryVersion);

  // The host matches at most one pair of OS and architecture codes.
  for (uint8_t OS = 1; OS <= 3; OS++) {
    for (uint8_t Arch = 1; Arch <= 5; Arch++) {
      // Section that cannot be loaded.
      {
        // Two core modules (module (func)), each with a custom section
        // "wasmedge" of the codes `Ver`, `OS`, `Arch`, no symbol, and no code.
        std::array<WasmEdge::Byte, 98> Wasm{
            0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x01, 0x2b, 0x00,
            0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
            0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x04, 0x01, 0x02, 0x00,
            0x0b, 0x00, 0x11, 0x08, 0x77, 0x61, 0x73, 0x6d, 0x65, 0x64, 0x67,
            0x65, Ver,  OS,   Arch, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x2b,
            0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01,
            0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x04, 0x01, 0x02,
            0x00, 0x0b, 0x00, 0x11, 0x08, 0x77, 0x61, 0x73, 0x6d, 0x65, 0x64,
            0x67, 0x65, Ver,  OS,   Arch, 0x00, 0x00, 0x00, 0x00, 0x00};

        auto Res = Loader.parseWasmUnit(Wasm);
        ASSERT_TRUE(Res);
        auto *Comp =
            std::get_if<std::unique_ptr<WasmEdge::AST::Component::Component>>(
                &*Res);
        ASSERT_NE(Comp, nullptr);
        ASSERT_EQ((*Comp)->getSections().size(), 2U);
        for (const auto &Sec : (*Comp)->getSections()) {
          const auto &Codes =
              std::get<WasmEdge::AST::Component::CoreModuleSection>(Sec)
                  .getContent()
                  .getCodeSection()
                  .getContent();
          ASSERT_EQ(Codes.size(), 1U);
          const auto &Instrs = Codes[0].getExpr().getInstrs();
          EXPECT_EQ(std::distance(Instrs.begin(), Instrs.end()), 1);
        }

        // One core module (module) with the same custom section, and without
        // a code section.
        std::array<WasmEdge::Byte, 37> NoCode{
            0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x01, 0x1b,
            0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x11,
            0x08, 0x77, 0x61, 0x73, 0x6d, 0x65, 0x64, 0x67, 0x65, Ver,
            OS,   Arch, 0x00, 0x00, 0x00, 0x00, 0x00};

        Res = Loader.parseWasmUnit(NoCode);
        ASSERT_TRUE(Res);
        Comp =
            std::get_if<std::unique_ptr<WasmEdge::AST::Component::Component>>(
                &*Res);
        ASSERT_NE(Comp, nullptr);
        ASSERT_EQ((*Comp)->getSections().size(), 1U);
        EXPECT_TRUE(std::get<WasmEdge::AST::Component::CoreModuleSection>(
                        (*Comp)->getSections()[0])
                        .getContent()
                        .getCodeSection()
                        .getContent()
                        .empty());
      }

      // Core module that ends past its section.
      {
        // The same core module with a second custom section "a", whose content
        // lies after the end of the core module section.
        std::array<WasmEdge::Byte, 57> Wasm{
            0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x01, 0x2d,
            0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04,
            0x01, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x04,
            0x01, 0x02, 0x00, 0x0b, 0x00, 0x11, 0x08, 0x77, 0x61, 0x73,
            0x6d, 0x65, 0x64, 0x67, 0x65, Ver,  OS,   Arch, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x02, 0x01, 0x61};

        auto Res = Loader.parseWasmUnit(Wasm);
        ASSERT_FALSE(Res);
        EXPECT_EQ(Res.error().getEnum(),
                  WasmEdge::ErrCode::Value::SectionSizeMismatch);
      }

      // Custom section of the component.
      {
        // One core module (module (func)), followed by a custom section
        // "wasmedge" of the component with the same content.
        std::array<WasmEdge::Byte, 53> Wasm{
            0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x01, 0x18, 0x00,
            0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
            0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x04, 0x01, 0x02, 0x00,
            0x0b, 0x00, 0x11, 0x08, 0x77, 0x61, 0x73, 0x6d, 0x65, 0x64, 0x67,
            0x65, Ver,  OS,   Arch, 0x00, 0x00, 0x00, 0x00, 0x00};

        auto Res = Loader.parseWasmUnit(Wasm);
        ASSERT_TRUE(Res);
        auto *Comp =
            std::get_if<std::unique_ptr<WasmEdge::AST::Component::Component>>(
                &*Res);
        ASSERT_NE(Comp, nullptr);
        ASSERT_EQ((*Comp)->getSections().size(), 2U);
        const auto &Sec = std::get<WasmEdge::AST::Component::CoreModuleSection>(
            (*Comp)->getSections()[0]);
        EXPECT_EQ(Sec.getContent().getAOTSection().getVersion(), 0U);
      }
    }
  }
}

} // namespace
