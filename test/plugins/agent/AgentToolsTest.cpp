// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "agentrig.h"
#include "common/span.h"
#include "common/types.h"
#include "core/inference.h"
#include "fixtures.h"
#include "host/instances.h"
#include "options/options.h"
#include "runtime/instance/component/component.h"
#include "tools/catalog.h"
#include "tools/docs.h"
#include "wit/lines.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace WasmEdge;
using namespace WasmEdge::Agent;
using namespace std::literals;
using AgentTest::agentFixture04;
using AgentTest::provider04;
using AgentTest::provider05;
using AgentTest::TempDir;
using AgentTest::toolsDocs;
using AgentTest::toolsKit;

std::string writeFile(const std::filesystem::path &Path,
                      Span<const uint8_t> Bytes) {
  std::filesystem::create_directories(Path.parent_path());
  std::ofstream Out(Path, std::ios::binary);
  Out.write(reinterpret_cast<const char *>(Bytes.data()),
            static_cast<std::streamsize>(Bytes.size()));
  return Path.string();
}

// A component with one package-docs section of Version and Json.
std::vector<uint8_t> docsWasm(std::string_view Json, uint8_t Version = 1) {
  std::vector<uint8_t> Wasm = {0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00};
  constexpr std::string_view Name = "package-docs"sv;
  std::vector<uint8_t> Body;
  Body.push_back(static_cast<uint8_t>(Name.size()));
  Body.insert(Body.end(), Name.begin(), Name.end());
  Body.push_back(Version);
  Body.insert(Body.end(), Json.begin(), Json.end());
  Wasm.push_back(0x00);
  for (uint64_t Size = Body.size();;) {
    const auto Low = static_cast<uint8_t>(Size & 0x7f);
    Size >>= 7;
    Wasm.push_back(Size != 0 ? static_cast<uint8_t>(Low | 0x80) : Low);
    if (Size == 0) {
      break;
    }
  }
  Wasm.insert(Wasm.end(), Body.begin(), Body.end());
  return Wasm;
}

const TypedFunction *findFunction(const LoadedTool &Tool,
                                  std::string_view Interface,
                                  std::string_view Function) {
  for (const auto &Func : Tool.Functions) {
    if (Func.Interface == Interface && Func.Function == Function) {
      return &Func;
    }
  }
  return nullptr;
}

std::set<std::string> toolNames(const LoadedTool &Tool) {
  std::set<std::string> Names;
  for (const auto &Func : Tool.Functions) {
    Names.insert(Func.Def.Name);
  }
  return Names;
}

// Test readPackageDocs.
// 1. ToolsDocs gives the kit docs.
// 2. A component with no package-docs section is an error.
// 3. A version byte of 2 is an error.
// 4. JSON that does not parse is an error.
// 5. A section over 256 KiB is an error.
TEST(AgentToolsTest, ReadPackageDocs) {
  // 1. ToolsDocs gives the kit docs.
  {
    auto Docs = readPackageDocs(toolsDocs());
    ASSERT_TRUE(Docs) << Docs.error();
    const auto Kit = Docs->Interfaces.find("kit"s);
    ASSERT_NE(Kit, Docs->Interfaces.end());
    EXPECT_EQ(Kit->second.Docs, "Tools that the tests call."s);
    EXPECT_EQ(Kit->second.Funcs.at("convert"s),
              "Convert a temperature from one scale to another."s);
    EXPECT_EQ(Kit->second.Funcs.at("shout"s),
              "Shout the text.\n\nFreeform: the text to shout."s);
    EXPECT_EQ(Kit->second.Types.at("scale"s).Items.at("kelvin"s), "Kelvin."s);
    EXPECT_EQ(Docs->Interfaces.count("more"s), 1U);
  }

  // 2. A component with no package-docs section is an error.
  {
    const std::array<uint8_t, 8> Bare = {0x00, 0x61, 0x73, 0x6d,
                                         0x0d, 0x00, 0x01, 0x00};
    EXPECT_FALSE(readPackageDocs(Bare));
  }

  // 3. A version byte of 2 is an error.
  EXPECT_FALSE(readPackageDocs(docsWasm("{}"sv, 2)));

  // 4. JSON that does not parse is an error.
  EXPECT_FALSE(readPackageDocs(docsWasm("{\"interfaces\":"sv)));

  // 5. A section over 256 KiB is an error.
  {
    std::string Big = "{\"docs\":\"" + std::string(256 * 1024, 'a') + "\"}";
    EXPECT_FALSE(readPackageDocs(docsWasm(Big)));
  }
}

// Test loadTool.
// 1. ToolsKit gives every kit and more function except hold.
// 2. shout is not freeform without docs.
// 3. With docs, shout is freeform and convert has its description.
// 4. Docs of a types-only interface apply to a record that place uses.
// 5. Provider04 and Provider05 give their kind and export names.
// 6. A tool path that does not exist is an error that names it.
// 7. An agent as a tool is an error that names its models import.
// 8. A provider whose list and call have other types is an error.
// 9. Root, wasi:, cosmonic:agent/ and resource functions are not offered.
TEST(AgentToolsTest, LoadTool) {
  TempDir Dir;
  ToolSpec Kit;
  Kit.Path = writeFile(Dir.Path / "kit.wasm", toolsKit());
  const std::string DocsPath = writeFile(Dir.Path / "docs.wasm", toolsDocs());

  // 1. ToolsKit gives every kit and more function except hold.
  {
    auto Tool = loadTool(Kit);
    ASSERT_TRUE(Tool) << Tool.error();
    EXPECT_EQ(Tool->Case, LoadedTool::Kind::Typed);
    EXPECT_EQ(Tool->Bytes.size(), toolsKit().size());
    std::set<std::string> Names;
    for (const auto &Func : Tool->Functions) {
      Names.insert(Func.Interface + "." + Func.Function);
    }
    EXPECT_EQ(Names, (std::set<std::string>{
                         "kit.big", "kit.convert", "kit.crash", "kit.dirs",
                         "kit.echo", "kit.list", "kit.lookup", "kit.shout",
                         "kit.spin", "more.list", "more.place"}));
    const auto *Convert = findFunction(*Tool, "kit"sv, "convert"sv);
    ASSERT_NE(Convert, nullptr);
    EXPECT_EQ(Convert->Export, "test:tools/kit@0.1.0#convert"s);
    EXPECT_EQ(Convert->Def.Input, ToolDef::InputKind::JsonSchema);

    // 2. shout is not freeform without docs.
    const auto *Shout = findFunction(*Tool, "kit"sv, "shout"sv);
    ASSERT_NE(Shout, nullptr);
    EXPECT_FALSE(Shout->Freeform);
    EXPECT_EQ(Shout->Def.Input, ToolDef::InputKind::JsonSchema);
    EXPECT_EQ(Shout->Def.Description, ""s);
  }

  // 3. With docs, shout is freeform and convert has its description.
  {
    ToolSpec Spec = Kit;
    Spec.Docs = DocsPath;
    auto Tool = loadTool(Spec);
    ASSERT_TRUE(Tool) << Tool.error();
    const auto *Shout = findFunction(*Tool, "kit"sv, "shout"sv);
    ASSERT_NE(Shout, nullptr);
    EXPECT_TRUE(Shout->Freeform);
    EXPECT_EQ(Shout->Def.Input, ToolDef::InputKind::Text);
    const auto *Convert = findFunction(*Tool, "kit"sv, "convert"sv);
    ASSERT_NE(Convert, nullptr);
    EXPECT_FALSE(Convert->Freeform);
    EXPECT_EQ(Convert->Def.Description,
              "Convert a temperature from one scale to another."s);
    EXPECT_NE(Convert->Def.Schema.find("The temperature to convert."sv),
              std::string::npos);

    // 4. Docs of a types-only interface apply to a record that place uses.
    const auto *Place = findFunction(*Tool, "more"sv, "place"sv);
    ASSERT_NE(Place, nullptr);
    EXPECT_EQ(Place->Def.Description, "Place a point."s);
    EXPECT_NE(Place->Def.Schema.find("The x coordinate."sv), std::string::npos)
        << Place->Def.Schema;
  }

  // 5. Provider04 and Provider05 give their kind and export names.
  {
    ToolSpec Spec;
    Spec.Path = writeFile(Dir.Path / "p04.wasm", provider04());
    auto Tool = loadTool(Spec);
    ASSERT_TRUE(Tool) << Tool.error();
    EXPECT_EQ(Tool->Case, LoadedTool::Kind::Provider04);
    EXPECT_EQ(Tool->ListExport, "cosmonic:agent/tools@0.4.7#list"s);
    EXPECT_EQ(Tool->CallExport, "cosmonic:agent/tools@0.4.7#call"s);
    EXPECT_TRUE(Tool->Functions.empty());
    Spec.Path = writeFile(Dir.Path / "p05.wasm", provider05());
    Tool = loadTool(Spec);
    ASSERT_TRUE(Tool) << Tool.error();
    EXPECT_EQ(Tool->Case, LoadedTool::Kind::Provider05);
    EXPECT_EQ(Tool->ListExport, "cosmonic:agent/tools@0.5.0#list"s);
    EXPECT_EQ(Tool->CallExport, "cosmonic:agent/tools@0.5.0#call"s);
  }

  // 6. A tool path that does not exist is an error that names it.
  {
    ToolSpec Spec;
    Spec.Path = (Dir.Path / "missing.wasm").string();
    auto Tool = loadTool(Spec);
    ASSERT_FALSE(Tool);
    EXPECT_NE(Tool.error().find(Spec.Path), std::string::npos) << Tool.error();
  }

  // 7. An agent as a tool is an error that names its models import.
  {
    ToolSpec Spec;
    Spec.Path = writeFile(Dir.Path / "agent.wasm", agentFixture04());
    auto Tool = loadTool(Spec);
    ASSERT_FALSE(Tool);
    EXPECT_EQ(Tool.error(), Spec.Path + " imports cosmonic:agent/models@0.4.7, "
                                        "which a tool store does not have");
  }

  // 8. A provider whose list and call have other types is an error.
  {
    // (component
    //   (core module $m
    //     (func (export "list") (result i32) (i32.const 7))
    //     (func (export "call") (result i32) (i32.const 7)))
    //   (core instance $i (instantiate $m))
    //   (type $ft (func (result u32)))
    //   (func $list (type $ft) (canon lift (core func $i "list")))
    //   (func $call (type $ft) (canon lift (core func $i "call")))
    //   (instance $tools
    //     (export "list" (func $list)) (export "call" (func $call)))
    //   (export "cosmonic:agent/tools@0.4.7" (instance $tools)))
    const std::array<uint8_t, 247> Wasm = {
        0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x01, 0x3d, 0x00, 0x61,
        0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60, 0x00, 0x01,
        0x7f, 0x03, 0x03, 0x02, 0x00, 0x00, 0x07, 0x0f, 0x02, 0x04, 0x6c, 0x69,
        0x73, 0x74, 0x00, 0x00, 0x04, 0x63, 0x61, 0x6c, 0x6c, 0x00, 0x01, 0x0a,
        0x0b, 0x02, 0x04, 0x00, 0x41, 0x07, 0x0b, 0x04, 0x00, 0x41, 0x07, 0x0b,
        0x00, 0x09, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x00, 0x02, 0x01, 0x6d, 0x02,
        0x04, 0x01, 0x00, 0x00, 0x00, 0x07, 0x05, 0x01, 0x40, 0x00, 0x00, 0x79,
        0x06, 0x0a, 0x01, 0x00, 0x00, 0x01, 0x00, 0x04, 0x6c, 0x69, 0x73, 0x74,
        0x08, 0x06, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0x0a, 0x01, 0x00,
        0x00, 0x01, 0x00, 0x04, 0x63, 0x61, 0x6c, 0x6c, 0x08, 0x06, 0x01, 0x00,
        0x00, 0x01, 0x00, 0x00, 0x05, 0x13, 0x01, 0x01, 0x02, 0x00, 0x04, 0x6c,
        0x69, 0x73, 0x74, 0x01, 0x00, 0x00, 0x04, 0x63, 0x61, 0x6c, 0x6c, 0x01,
        0x01, 0x0b, 0x20, 0x01, 0x00, 0x1a, 0x63, 0x6f, 0x73, 0x6d, 0x6f, 0x6e,
        0x69, 0x63, 0x3a, 0x61, 0x67, 0x65, 0x6e, 0x74, 0x2f, 0x74, 0x6f, 0x6f,
        0x6c, 0x73, 0x40, 0x30, 0x2e, 0x34, 0x2e, 0x37, 0x05, 0x00, 0x00, 0x00,
        0x42, 0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d,
        0x6e, 0x61, 0x6d, 0x65, 0x01, 0x06, 0x00, 0x11, 0x01, 0x00, 0x01, 0x6d,
        0x01, 0x06, 0x00, 0x12, 0x01, 0x00, 0x01, 0x69, 0x01, 0x0e, 0x01, 0x02,
        0x00, 0x04, 0x6c, 0x69, 0x73, 0x74, 0x01, 0x04, 0x63, 0x61, 0x6c, 0x6c,
        0x01, 0x06, 0x03, 0x01, 0x00, 0x02, 0x66, 0x74, 0x01, 0x09, 0x05, 0x01,
        0x00, 0x05, 0x74, 0x6f, 0x6f, 0x6c, 0x73};
    ToolSpec Spec;
    Spec.Path = writeFile(Dir.Path / "bad.wasm", Wasm);
    auto Tool = loadTool(Spec);
    ASSERT_FALSE(Tool);
    EXPECT_EQ(Tool.error(),
              Spec.Path + " exports cosmonic:agent/tools@0.4.7#list, but its "
                          "shape does not match cosmonic:agent 0.4");
  }

  // 9. Root, wasi:, cosmonic:agent/ and resource functions are not offered.
  {
    // (component
    //   (core module $m
    //     (func (export "f") (result i32) (i32.const 7)))
    //   (core instance $i (instantiate $m))
    //   (type $thing (resource (rep i32)))
    //   (func $f (result u32) (canon lift (core func $i "f")))
    //   (instance $run (export "run" (func $f)))
    //   (export "wasi:cli/run@0.2.6" (instance $run))
    //   (instance $session (export "current" (func $f)))
    //   (export "cosmonic:agent/session@0.4.7" (instance $session))
    //   (component $c
    //     (import "thing" (type $t (sub resource)))
    //     (import "f" (func $g (result u32)))
    //     (export "thing" (type $t))
    //     (export "[static]thing.make" (func $g))
    //     (export "ping" (func $g)))
    //   (instance $kit (instantiate $c
    //     (with "thing" (type $thing)) (with "f" (func $f))))
    //   (export "test:x/kit@0.1.0" (instance $kit))
    //   (export "top" (func $f)))
    const std::array<uint8_t, 426> Wasm = {
        0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x01, 0x2d, 0x00, 0x61,
        0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60, 0x00, 0x01,
        0x7f, 0x03, 0x02, 0x01, 0x00, 0x07, 0x05, 0x01, 0x01, 0x66, 0x00, 0x00,
        0x0a, 0x06, 0x01, 0x04, 0x00, 0x41, 0x07, 0x0b, 0x00, 0x09, 0x04, 0x6e,
        0x61, 0x6d, 0x65, 0x00, 0x02, 0x01, 0x6d, 0x02, 0x04, 0x01, 0x00, 0x00,
        0x00, 0x07, 0x08, 0x02, 0x3f, 0x7f, 0x00, 0x40, 0x00, 0x00, 0x79, 0x06,
        0x07, 0x01, 0x00, 0x00, 0x01, 0x00, 0x01, 0x66, 0x08, 0x06, 0x01, 0x00,
        0x00, 0x00, 0x00, 0x01, 0x05, 0x0a, 0x01, 0x01, 0x01, 0x00, 0x03, 0x72,
        0x75, 0x6e, 0x01, 0x00, 0x0b, 0x18, 0x01, 0x00, 0x12, 0x77, 0x61, 0x73,
        0x69, 0x3a, 0x63, 0x6c, 0x69, 0x2f, 0x72, 0x75, 0x6e, 0x40, 0x30, 0x2e,
        0x32, 0x2e, 0x36, 0x05, 0x00, 0x00, 0x05, 0x0e, 0x01, 0x01, 0x01, 0x00,
        0x07, 0x63, 0x75, 0x72, 0x72, 0x65, 0x6e, 0x74, 0x01, 0x00, 0x0b, 0x22,
        0x01, 0x00, 0x1c, 0x63, 0x6f, 0x73, 0x6d, 0x6f, 0x6e, 0x69, 0x63, 0x3a,
        0x61, 0x67, 0x65, 0x6e, 0x74, 0x2f, 0x73, 0x65, 0x73, 0x73, 0x69, 0x6f,
        0x6e, 0x40, 0x30, 0x2e, 0x34, 0x2e, 0x37, 0x05, 0x02, 0x00, 0x04, 0x73,
        0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x0a, 0x0a, 0x01, 0x00,
        0x05, 0x74, 0x68, 0x69, 0x6e, 0x67, 0x03, 0x01, 0x07, 0x05, 0x01, 0x40,
        0x00, 0x00, 0x79, 0x0a, 0x06, 0x01, 0x00, 0x01, 0x66, 0x01, 0x01, 0x0b,
        0x2b, 0x03, 0x00, 0x05, 0x74, 0x68, 0x69, 0x6e, 0x67, 0x03, 0x00, 0x00,
        0x00, 0x12, 0x5b, 0x73, 0x74, 0x61, 0x74, 0x69, 0x63, 0x5d, 0x74, 0x68,
        0x69, 0x6e, 0x67, 0x2e, 0x6d, 0x61, 0x6b, 0x65, 0x01, 0x00, 0x00, 0x00,
        0x04, 0x70, 0x69, 0x6e, 0x67, 0x01, 0x00, 0x00, 0x00, 0x21, 0x0e, 0x63,
        0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d,
        0x65, 0x00, 0x02, 0x01, 0x63, 0x01, 0x05, 0x01, 0x01, 0x00, 0x01, 0x67,
        0x01, 0x05, 0x03, 0x01, 0x00, 0x01, 0x74, 0x05, 0x10, 0x01, 0x00, 0x00,
        0x02, 0x05, 0x74, 0x68, 0x69, 0x6e, 0x67, 0x03, 0x00, 0x01, 0x66, 0x01,
        0x00, 0x0b, 0x1e, 0x02, 0x00, 0x10, 0x74, 0x65, 0x73, 0x74, 0x3a, 0x78,
        0x2f, 0x6b, 0x69, 0x74, 0x40, 0x30, 0x2e, 0x31, 0x2e, 0x30, 0x05, 0x04,
        0x00, 0x00, 0x03, 0x74, 0x6f, 0x70, 0x01, 0x00, 0x00, 0x00, 0x4f, 0x0e,
        0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61,
        0x6d, 0x65, 0x01, 0x06, 0x00, 0x11, 0x01, 0x00, 0x01, 0x6d, 0x01, 0x06,
        0x00, 0x12, 0x01, 0x00, 0x01, 0x69, 0x01, 0x05, 0x01, 0x01, 0x00, 0x01,
        0x66, 0x01, 0x09, 0x03, 0x01, 0x00, 0x05, 0x74, 0x68, 0x69, 0x6e, 0x67,
        0x01, 0x05, 0x04, 0x01, 0x00, 0x01, 0x63, 0x01, 0x15, 0x05, 0x03, 0x00,
        0x03, 0x72, 0x75, 0x6e, 0x02, 0x07, 0x73, 0x65, 0x73, 0x73, 0x69, 0x6f,
        0x6e, 0x04, 0x03, 0x6b, 0x69, 0x74};
    ToolSpec Spec;
    Spec.Path = writeFile(Dir.Path / "hidden.wasm", Wasm);
    auto Tool = loadTool(Spec);
    ASSERT_TRUE(Tool) << Tool.error();
    std::set<std::string> Names;
    for (const auto &Func : Tool->Functions) {
      Names.insert(Func.Interface + "." + Func.Function);
    }
    EXPECT_EQ(Names, (std::set<std::string>{"kit.ping"}));
  }
}

// Test nameTools.
// 1. kit.list and more.list get their interface as a prefix.
// 2. Two copies of ToolsKit fail with the colliding name.
// 3. Functions named find-tools and load-tools are left out.
// 4. A prefixed name that is reserved is left out.
TEST(AgentToolsTest, NameTools) {
  TempDir Dir;
  ToolSpec Kit;
  Kit.Path = writeFile(Dir.Path / "kit.wasm", toolsKit());
  auto Loaded = loadTool(Kit);
  ASSERT_TRUE(Loaded) << Loaded.error();

  // 1. kit.list and more.list get their interface as a prefix.
  {
    std::vector<LoadedTool> Tools{*Loaded};
    ASSERT_TRUE(nameTools(Tools));
    EXPECT_EQ(toolNames(Tools[0]),
              (std::set<std::string>{"big", "convert", "crash", "dirs", "echo",
                                     "kit_list", "lookup", "shout", "spin",
                                     "more_list", "place"}));
  }

  // 2. Two copies of ToolsKit fail with the colliding name.
  {
    std::vector<LoadedTool> Tools{*Loaded, *Loaded};
    auto Named = nameTools(Tools);
    ASSERT_FALSE(Named);
    EXPECT_NE(Named.error().find("kit_big"sv), std::string::npos)
        << Named.error();
  }

  // 3. Functions named find-tools and load-tools are left out.
  {
    LoadedTool Tool;
    for (const auto *Name : {"find-tools", "load-tools", "keep-tools"}) {
      TypedFunction Func;
      Func.Interface = "kit";
      Func.Function = Name;
      Func.Export = "test:tools/kit@0.1.0#"s + Name;
      Tool.Functions.push_back(std::move(Func));
    }
    std::vector<LoadedTool> Tools{std::move(Tool)};
    ASSERT_TRUE(nameTools(Tools));
    EXPECT_EQ(toolNames(Tools[0]), (std::set<std::string>{"keep_tools"}));
  }

  // 4. A prefixed name that is reserved is left out.
  {
    LoadedTool Tool;
    for (const auto *Interface : {"find", "kit"}) {
      TypedFunction Func;
      Func.Interface = Interface;
      Func.Function = "tools";
      Func.Export = "test:tools/"s + Interface + "@0.1.0#tools";
      Tool.Functions.push_back(std::move(Func));
    }
    std::vector<LoadedTool> Tools{std::move(Tool)};
    ASSERT_TRUE(nameTools(Tools));
    EXPECT_EQ(toolNames(Tools[0]), (std::set<std::string>{"kit_tools"}));
  }
}

// Test docs that do not match the tool.
// 1. Docs that name a function the tool lacks give no descriptions.
// 2. Docs that name an interface the tool lacks give no descriptions.
TEST(AgentToolsTest, DocsMismatch) {
  TempDir Dir;
  ToolSpec Spec;
  Spec.Path = writeFile(Dir.Path / "kit.wasm", toolsKit());
  const auto Plain = [](const LoadedTool &Tool) {
    return std::all_of(Tool.Functions.begin(), Tool.Functions.end(),
                       [](const TypedFunction &Func) {
                         return Func.Def.Description.empty() && !Func.Freeform;
                       });
  };

  // 1. Docs that name a function the tool lacks give no descriptions.
  {
    Spec.Docs = writeFile(Dir.Path / "func.wasm",
                          docsWasm(R"({"interfaces":{"kit":{"funcs":{
            "convert":{"docs":"Convert."},
            "shout":{"docs":"Freeform: text."},
            "missing":{"docs":"Missing."}}}}})"sv));
    auto Tool = loadTool(Spec);
    ASSERT_TRUE(Tool) << Tool.error();
    EXPECT_EQ(Tool->Functions.size(), 11U);
    EXPECT_TRUE(Plain(*Tool));
  }

  // 2. Docs that name an interface the tool lacks give no descriptions.
  {
    Spec.Docs = writeFile(Dir.Path / "iface.wasm",
                          docsWasm(R"({"interfaces":{"kit":{"funcs":{
            "convert":{"docs":"Convert."}}},"other":{"docs":"Other."}}})"sv));
    auto Tool = loadTool(Spec);
    ASSERT_TRUE(Tool) << Tool.error();
    EXPECT_TRUE(Plain(*Tool));
  }
}

// Test newTypeInstances.
// 1. The 0.4 line gives inference-types and tool-types.
TEST(AgentToolsTest, TypeInstances) {
  // 1. The 0.4 line gives inference-types and tool-types.
  auto Insts = newTypeInstances<Line04>();
  ASSERT_EQ(Insts.size(), 2U);
  EXPECT_EQ(Insts[0]->getComponentName(),
            "cosmonic:agent/inference-types@0.4.7"sv);
  EXPECT_EQ(Insts[1]->getComponentName(), "cosmonic:agent/tool-types@0.4.7"sv);
  for (auto &Inst : Insts) {
    Inst.release()->terminate();
  }
}

} // namespace
