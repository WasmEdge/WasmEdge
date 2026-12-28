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
#include "tools/registry.h"
#include "wit/lines.h"

#include <gtest/gtest.h>

#include <poll.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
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

// The result of Job once its ready handle is readable, waiting at most 5 s.
template <typename T>
std::optional<T> waitFor(const std::shared_ptr<Pending<T>> &Job) {
  if (!Job->done()) {
    pollfd Fd{static_cast<int>(Job->readyHandle()), POLLIN, 0};
    poll(&Fd, 1, 5000);
  }
  if (!Job->done()) {
    return std::nullopt;
  }
  return Job->take();
}

ToolCall jsonCall(std::string Name, std::string Json) {
  return {"call-1", std::move(Name), {false, std::move(Json)}};
}

ToolCall textCall(std::string Name, std::string Text) {
  return {"call-1", std::move(Name), {true, std::move(Text)}};
}

std::string textOf(const ToolResponse &Response, size_t Index = 0) {
  if (Index >= Response.Output.size()) {
    return "<no part " + std::to_string(Index) + ">";
  }
  const auto *Text = std::get_if<TextContent>(&Response.Output[Index]);
  return Text != nullptr ? Text->Text : "<not text>"s;
}

// The response of Call, or a failure that names the error.
ToolResponse respond(ToolRegistry &Registry, ToolCall Call) {
  auto Result = waitFor(Registry.startCall(std::move(Call)));
  if (!Result) {
    ADD_FAILURE() << "the call did not finish within 5 s";
    return {};
  }
  if (!*Result) {
    const auto &Error = Result->error();
    ADD_FAILURE() << "the call failed: dispatched " << Error.Dispatched << ": "
                  << Error.NotDispatched.Text << Error.Unknown.Text;
    return {};
  }
  return std::move(**Result);
}

// The error of Call; a response is a failure.
CallError failure(ToolRegistry &Registry, ToolCall Call) {
  auto Result = waitFor(Registry.startCall(std::move(Call)));
  if (!Result) {
    ADD_FAILURE() << "the call did not finish within 5 s";
    return {};
  }
  if (*Result) {
    ADD_FAILURE() << "the call gave a response: " << textOf(**Result);
    return {};
  }
  return Result->error();
}

// A registry of Specs; a failure ends the test.
std::unique_ptr<ToolRegistry> registryOf(const std::vector<ToolSpec> &Specs) {
  auto Registry = ToolRegistry::build(Specs);
  if (!Registry) {
    ADD_FAILURE() << Registry.error();
    return nullptr;
  }
  return std::move(*Registry);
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
                         "kit.big", "kit.big-error", "kit.convert", "kit.crash",
                         "kit.dirs", "kit.echo", "kit.list", "kit.lookup",
                         "kit.nap", "kit.save", "kit.shout", "kit.spin",
                         "more.list", "more.place"}));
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
    EXPECT_EQ(
        toolNames(Tools[0]),
        (std::set<std::string>{"big", "big_error", "convert", "crash", "dirs",
                               "echo", "kit_list", "lookup", "nap", "save",
                               "shout", "spin", "more_list", "place"}));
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
    EXPECT_EQ(Tool->Functions.size(), 14U);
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

// Test ToolRegistry::startList.
// 1. ToolsKit and Provider04 give their tools with their annotations.
// 2. allow-host=localhost turns the read-only claim to none.
// 3. A writable dir= grant turns the read-only claim to none.
// 4. A read-only dir= grant keeps the read-only claim.
TEST(AgentToolsTest, ListTools) {
  TempDir Dir;
  std::filesystem::create_directories(Dir.Path / "data");
  ToolSpec Kit;
  Kit.Path = writeFile(Dir.Path / "kit.wasm", toolsKit());
  ToolSpec Provider;
  Provider.Path = writeFile(Dir.Path / "p04.wasm", provider04());
  const auto ReadOnlyOf = [&](const ToolSpec &Spec) -> std::optional<bool> {
    auto Registry = registryOf({Spec});
    if (!Registry) {
      return std::nullopt;
    }
    auto Tools = waitFor(Registry->startList());
    if (!Tools || !*Tools || (*Tools)->empty()) {
      ADD_FAILURE() << "the list failed";
      return std::nullopt;
    }
    EXPECT_EQ((*Tools)->front().Def.Name, "provider_echo"s);
    return (*Tools)->front().Annotations.ReadOnly;
  };

  // 1. ToolsKit and Provider04 give their tools with their annotations.
  {
    auto Registry = registryOf({Kit, Provider});
    ASSERT_TRUE(Registry);
    auto Tools = waitFor(Registry->startList());
    ASSERT_TRUE(Tools);
    ASSERT_TRUE(*Tools) << Tools->error().Text;
    std::set<std::string> Names;
    for (const auto &Tool : **Tools) {
      Names.insert(Tool.Def.Name);
      if (Tool.Def.Name.substr(0, 9) == "provider_"sv) {
        EXPECT_EQ(Tool.Annotations.ReadOnly, std::optional<bool>(true));
        EXPECT_EQ(Tool.Def.Description, "Echo the arguments."s);
      } else {
        EXPECT_FALSE(Tool.Annotations.ReadOnly) << Tool.Def.Name;
        EXPECT_FALSE(Tool.Annotations.Destructive) << Tool.Def.Name;
        EXPECT_FALSE(Tool.Annotations.Idempotent) << Tool.Def.Name;
        EXPECT_FALSE(Tool.Annotations.OpenWorld) << Tool.Def.Name;
      }
    }
    EXPECT_EQ(Names, (std::set<std::string>{"big", "big_error", "convert",
                                            "crash", "dirs", "echo", "kit_list",
                                            "lookup", "nap", "save", "shout",
                                            "spin", "more_list", "place",
                                            "provider_echo", "provider_slow"}));
  }

  // 2. allow-host=localhost turns the read-only claim to none.
  {
    ToolSpec Spec = Provider;
    Spec.AllowHosts = {"localhost"};
    EXPECT_EQ(ReadOnlyOf(Spec), std::nullopt);
  }

  // 3. A writable dir= grant turns the read-only claim to none.
  {
    ToolSpec Spec = Provider;
    Spec.Dirs.push_back({(Dir.Path / "data").string(), "/data", false});
    EXPECT_EQ(ReadOnlyOf(Spec), std::nullopt);
  }

  // 4. A read-only dir= grant keeps the read-only claim.
  {
    ToolSpec Spec = Provider;
    Spec.Dirs.push_back({(Dir.Path / "data").string(), "/data", true});
    EXPECT_EQ(ReadOnlyOf(Spec), std::optional<bool>(true));
  }
}

// Test ToolRegistry::startCall.
// 1. convert of 212 F to C gives the text {"value":100}.
// 2. convert below 0 K gives is-error.
// 3. echo gives its input back, with its text field after the JSON.
// 4. shout with text input gives upper case.
// 5. provider_echo gives the argument text.
TEST(AgentToolsTest, CallTool) {
  TempDir Dir;
  ToolSpec Kit;
  Kit.Path = writeFile(Dir.Path / "kit.wasm", toolsKit());
  Kit.Docs = writeFile(Dir.Path / "docs.wasm", toolsDocs());
  ToolSpec Provider;
  Provider.Path = writeFile(Dir.Path / "p05.wasm", provider05());
  auto Registry = registryOf({Kit, Provider});
  ASSERT_TRUE(Registry);

  // 1. convert of 212 F to C gives the text {"value":100}.
  {
    auto Response = respond(
        *Registry,
        jsonCall("convert",
                 R"({"value":212,"from":"fahrenheit","to":"celsius"})"));
    EXPECT_FALSE(Response.IsError);
    EXPECT_EQ(textOf(Response), R"({"value":100})"s);
    EXPECT_EQ(Response.Structured, std::optional(R"({"value":100})"s));
  }

  // 2. convert below 0 K gives is-error.
  {
    auto Response =
        respond(*Registry,
                jsonCall("convert",
                         R"({"value":-500,"from":"celsius","to":"kelvin"})"));
    EXPECT_TRUE(Response.IsError);
    EXPECT_NE(textOf(Response).find("below-absolute-zero"sv), std::string::npos)
        << textOf(Response);
  }

  // 3. echo gives its input back, with its text field after the JSON.
  {
    const std::string Input =
        R"({"flag":true,"small":7,"tiny":-3,"short":300,"signed_short":-300,)"
        R"("word":70000,"signed_word":-70000,"wide":5000000000,)"
        R"("signed_wide":-5000000000,"single":1.5,"double":2.25,)"
        R"("letter":"x","text":"hi","numbers":[1,2],"quad":[1,2,3,4],)"
        R"("pair":["a",9],"inner":{"name":"n"},"shape":{"circle":1.5},)"
        R"("color":"green","perms":["read","write"],"maybe":"m",)"
        R"("outcome":{"ok":5}})";
    auto Response = respond(*Registry, jsonCall("echo", Input));
    EXPECT_FALSE(Response.IsError);
    std::string Header = Input;
    Header.erase(Header.find(R"("text":"hi",)"sv), 12);
    EXPECT_EQ(textOf(Response), Header + "\nhi");
    EXPECT_EQ(Response.Structured, std::nullopt);
  }

  // 4. shout with text input gives upper case.
  {
    auto Response = respond(*Registry, textCall("shout", "hello, tools"));
    EXPECT_EQ(textOf(Response), "HELLO, TOOLS"s);
  }

  // 5. provider_echo gives the argument text.
  {
    auto Response =
        respond(*Registry, jsonCall("provider_echo", R"({"say":"hi"})"));
    EXPECT_FALSE(Response.IsError);
    EXPECT_EQ(textOf(Response), R"({"say":"hi"})"s);
  }
}

// Test the error table of tools.call.
// 1. An unknown name is not-dispatched(unknown-tool).
// 2. Bad arguments are not-dispatched(invalid-arguments) with the path.
// 3. JSON for shout is not-dispatched(invalid-arguments).
// 4. Text for convert is not-dispatched(invalid-arguments).
// 5. A store that fails to open is not-dispatched(upstream).
// 6. A cancel before the result gives cancelled.
TEST(AgentToolsTest, CallErrors) {
  TempDir Dir;
  std::filesystem::create_directories(Dir.Path / "gone");
  ToolSpec Kit;
  Kit.Path = writeFile(Dir.Path / "kit.wasm", toolsKit());
  Kit.Docs = writeFile(Dir.Path / "docs.wasm", toolsDocs());
  auto Registry = registryOf({Kit});
  ASSERT_TRUE(Registry);

  // 1. An unknown name is not-dispatched(unknown-tool).
  {
    auto Error = failure(*Registry, jsonCall("missing", "{}"));
    EXPECT_FALSE(Error.Dispatched);
    EXPECT_EQ(Error.NotDispatched.Case, DispatchError::Kind::UnknownTool);
    EXPECT_NE(Error.NotDispatched.Text.find("missing"sv), std::string::npos)
        << Error.NotDispatched.Text;
  }

  // 2. Bad arguments are not-dispatched(invalid-arguments) with the path.
  for (const auto *Json :
       {R"({"value":1,"from":"celsius","to":"kelvin","extra":1})",
        R"({"value":"hot","from":"celsius","to":"kelvin"})",
        R"({"value":1,"to":"kelvin"})"}) {
    auto Error = failure(*Registry, jsonCall("convert", Json));
    EXPECT_FALSE(Error.Dispatched) << Json;
    EXPECT_EQ(Error.NotDispatched.Case, DispatchError::Kind::InvalidArguments)
        << Json;
    EXPECT_NE(Error.NotDispatched.Text.find("args"sv), std::string::npos)
        << Error.NotDispatched.Text;
  }
  {
    auto Error = failure(*Registry, jsonCall("echo", R"({"small":300})"));
    EXPECT_EQ(Error.NotDispatched.Case, DispatchError::Kind::InvalidArguments);
    EXPECT_NE(Error.NotDispatched.Text.find("small"sv), std::string::npos)
        << Error.NotDispatched.Text;
  }

  // 3. JSON for shout is not-dispatched(invalid-arguments).
  {
    auto Error = failure(*Registry, jsonCall("shout", R"({"text":"hi"})"));
    EXPECT_FALSE(Error.Dispatched);
    EXPECT_EQ(Error.NotDispatched.Case, DispatchError::Kind::InvalidArguments);
    EXPECT_NE(Error.NotDispatched.Text.find("text"sv), std::string::npos)
        << Error.NotDispatched.Text;
  }

  // 4. Text for convert is not-dispatched(invalid-arguments).
  {
    auto Error = failure(*Registry, textCall("convert", "212 F"));
    EXPECT_FALSE(Error.Dispatched);
    EXPECT_EQ(Error.NotDispatched.Case, DispatchError::Kind::InvalidArguments);
    EXPECT_NE(Error.NotDispatched.Text.find("JSON"sv), std::string::npos)
        << Error.NotDispatched.Text;
  }

  // 5. A store that fails to open is not-dispatched(upstream).
  {
    ToolSpec Spec = Kit;
    Spec.Dirs.push_back({(Dir.Path / "gone").string(), "/gone", true});
    auto Gone = registryOf({Spec});
    ASSERT_TRUE(Gone);
    std::filesystem::remove(Dir.Path / "gone");
    auto Error = failure(*Gone, jsonCall("dirs", "{}"));
    EXPECT_FALSE(Error.Dispatched);
    EXPECT_EQ(Error.NotDispatched.Case, DispatchError::Kind::Upstream);
    EXPECT_NE(Error.NotDispatched.Text.find("does not exist"sv),
              std::string::npos)
        << Error.NotDispatched.Text;
  }

  // 6. A cancel before the result gives cancelled.
  {
    auto Job = Registry->startCall(jsonCall("spin", "{}"));
    Job->cancel();
    auto Result = waitFor(Job);
    ASSERT_TRUE(Result);
    ASSERT_FALSE(*Result);
    if (Result->error().Dispatched) {
      EXPECT_EQ(Result->error().Unknown.Case, OutcomeError::Kind::Cancelled);
    } else {
      EXPECT_EQ(Result->error().NotDispatched.Case,
                DispatchError::Kind::Cancelled);
    }
  }
}

// Test the deadline of a call.
// 1. spin gives outcome-unknown(timed-out) in under 2 s.
// 2. provider_slow gives outcome-unknown(timed-out) in under 2 s.
// 3. A tool whose start code loops gives not-dispatched(timed-out).
// 4. nap in a host call gives outcome-unknown(timed-out).
// 5. A tool whose start code loops fails build at the start limit.
// 6. A nap past its deadline is an overdue worker until it ends.
TEST(AgentToolsTest, Deadline) {
  TempDir Dir;
  ToolSpec Kit;
  Kit.Path = writeFile(Dir.Path / "kit.wasm", toolsKit());
  ToolSpec Provider;
  Provider.Path = writeFile(Dir.Path / "p04.wasm", provider04());
  const auto Under = [](std::chrono::steady_clock::time_point Begin,
                        std::chrono::seconds Limit = std::chrono::seconds(2)) {
    return std::chrono::steady_clock::now() - Begin < Limit;
  };

  // (component
  //   (core module $m
  //     (func $start (loop $forever (br $forever)))
  //     (start $start))
  //   (core instance (instantiate $m)))
  const std::array<uint8_t, 48> LoopStart = {
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x01, 0x20, 0x00, 0x61,
      0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60, 0x00, 0x00,
      0x03, 0x02, 0x01, 0x00, 0x08, 0x01, 0x00, 0x0a, 0x09, 0x01, 0x07, 0x00,
      0x03, 0x40, 0x0c, 0x00, 0x0b, 0x0b, 0x02, 0x04, 0x01, 0x00, 0x00, 0x00};

  // 1 and 2. spin and provider_slow end at the deadline.
  {
    auto Registry = registryOf({Kit, Provider});
    ASSERT_TRUE(Registry);
    Registry->setDeadline(std::chrono::milliseconds(1500));
    ASSERT_TRUE(waitFor(Registry->startList()));
    for (const auto *Name : {"spin", "provider_slow"}) {
      const auto Begin = std::chrono::steady_clock::now();
      auto Error = failure(*Registry, jsonCall(Name, "{}"));
      EXPECT_TRUE(Under(Begin, std::chrono::seconds(4))) << Name;
      EXPECT_TRUE(Error.Dispatched) << Name;
      EXPECT_EQ(Error.Unknown.Case, OutcomeError::Kind::TimedOut) << Name;
    }
  }

  // 3. A tool whose start code loops gives not-dispatched(timed-out).
  {
    auto Loaded = loadTool(Kit);
    ASSERT_TRUE(Loaded) << Loaded.error();
    std::vector<LoadedTool> Tools{std::move(*Loaded)};
    ASSERT_TRUE(nameTools(Tools));
    Tools[0].Bytes.assign(LoopStart.begin(), LoopStart.end());
    auto Registry = ToolRegistry::build(std::move(Tools));
    Registry->setDeadline(std::chrono::milliseconds(500));
    auto Error = failure(*Registry, jsonCall("convert", "{\"value\":1,"
                                                        "\"from\":\"celsius\","
                                                        "\"to\":\"kelvin\"}"));
    EXPECT_FALSE(Error.Dispatched);
    EXPECT_EQ(Error.NotDispatched.Case, DispatchError::Kind::TimedOut);
    const auto Begin = std::chrono::steady_clock::now();
    Registry.reset();
    EXPECT_TRUE(Under(Begin));
  }

  // 4. nap in a host call gives outcome-unknown(timed-out).
  {
    auto Registry = registryOf({Kit});
    ASSERT_TRUE(Registry);
    Registry->setDeadline(std::chrono::milliseconds(1500));
    const auto Called = std::chrono::steady_clock::now();
    auto Error = failure(*Registry, jsonCall("nap", R"({"ms":5000})"));
    EXPECT_TRUE(Error.Dispatched);
    EXPECT_EQ(Error.Unknown.Case, OutcomeError::Kind::TimedOut);
    const auto Begin = std::chrono::steady_clock::now();
    Registry.reset();
    EXPECT_TRUE(Under(Begin));
    // Let the detached worker end its nap before the process exits.
    std::this_thread::sleep_until(Called + std::chrono::milliseconds(7000));
  }

  // 5. A tool whose start code loops fails build at the start limit.
  {
    ToolSpec Loop;
    Loop.Path = writeFile(Dir.Path / "loop.wasm", LoopStart);
    const auto Begin = std::chrono::steady_clock::now();
    auto Registry =
        ToolRegistry::build({Loop}, UINT64_MAX, std::chrono::milliseconds(300));
    EXPECT_TRUE(Under(Begin));
    ASSERT_FALSE(Registry);
    EXPECT_EQ(Registry.error(), Loop.Path + " did not start within 300 ms");
  }

  // 6. A nap past its deadline is an overdue worker until it ends.
  {
    auto Registry = registryOf({Kit});
    ASSERT_TRUE(Registry);
    respond(*Registry, jsonCall("nap", R"({"ms":1})"));
    EXPECT_EQ(Registry->overdueWorkers(), 0U);
    Registry->setDeadline(std::chrono::milliseconds(500));
    auto Job = Registry->startCall(jsonCall("nap", R"({"ms":1500})"));
    ASSERT_TRUE(waitFor(Job));
    EXPECT_EQ(Registry->overdueWorkers(), 1U);
    const auto Until =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (Registry->overdueWorkers() != 0 &&
           std::chrono::steady_clock::now() < Until) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_EQ(Registry->overdueWorkers(), 0U);
  }
}

// Test a call after a trap.
// 1. crash gives outcome-unknown(upstream).
// 2. convert works after it.
TEST(AgentToolsTest, TrapThenCall) {
  TempDir Dir;
  ToolSpec Kit;
  Kit.Path = writeFile(Dir.Path / "kit.wasm", toolsKit());
  auto Registry = registryOf({Kit});
  ASSERT_TRUE(Registry);

  // 1. crash gives outcome-unknown(upstream).
  {
    auto Error = failure(*Registry, jsonCall("crash", "{}"));
    EXPECT_TRUE(Error.Dispatched);
    EXPECT_EQ(Error.Unknown.Case, OutcomeError::Kind::Upstream);
    EXPECT_NE(Error.Unknown.Text.find("unreachable"sv), std::string::npos)
        << Error.Unknown.Text;
  }

  // 2. convert works after it.
  {
    auto Response = respond(
        *Registry,
        jsonCall("convert",
                 R"({"value":212,"from":"fahrenheit","to":"celsius"})"));
    EXPECT_EQ(textOf(Response), R"({"value":100})"s);
  }
}

// Test the truncation of a response.
// 1. big of 30000 is cut to 64 KiB at a character boundary with a note.
// 2. big_error of 30000 keeps is-error, and the note is the last part.
// 3. A 40 KB list of dirs counts once and keeps structured.
// 4. A 70 KB list of dirs drops structured and keeps the cut text.
TEST(AgentToolsTest, Truncation) {
  TempDir Dir;
  std::filesystem::create_directories(Dir.Path / "data");
  ToolSpec Kit;
  Kit.Path = writeFile(Dir.Path / "kit.wasm", toolsKit());
  auto Registry = registryOf({Kit});
  ASSERT_TRUE(Registry);
  // A tool with Count grants of long guest paths, and the JSON of its dirs.
  const auto LongDirs = [&Dir, &Kit](int Count, std::string &Json) {
    ToolSpec Spec = Kit;
    Json = "[";
    for (int I = 0; I < Count; ++I) {
      const std::string Guest =
          "/" + std::string(1000, 'a') + std::to_string(I);
      Spec.Dirs.push_back({(Dir.Path / "data").string(), Guest, true});
      Json += (I == 0 ? "\""s : ",\""s) + Guest + "\"";
    }
    Json += "]";
    return registryOf({Spec});
  };

  // 1. big of 30000 is cut to 64 KiB at a character boundary with a note.
  {
    auto Response = respond(*Registry, jsonCall("big", R"({"n":30000})"));
    ASSERT_EQ(Response.Output.size(), 2U);
    const std::string Text = textOf(Response);
    EXPECT_LE(Text.size(), ToolRegistry::ResponseCap);
    EXPECT_EQ(Text.size(), 65535U);
    EXPECT_EQ(Text.substr(Text.size() - 3), "\u20ac"s);
    EXPECT_FALSE(Response.IsError);
    EXPECT_EQ(textOf(Response, 1),
              "the tool returned 90000 bytes, cut to 65536"s);
  }

  // 2. big_error of 30000 keeps is-error, and the note is the last part.
  {
    auto Response = respond(*Registry, jsonCall("big_error", R"({"n":30000})"));
    ASSERT_EQ(Response.Output.size(), 2U);
    EXPECT_TRUE(Response.IsError);
    EXPECT_EQ(textOf(Response).size(), 65535U);
    EXPECT_EQ(textOf(Response, 1),
              "the tool returned 90000 bytes, cut to 65536"s);
  }

  // 3. A 40 KB list of dirs counts once and keeps structured.
  {
    std::string Json;
    auto Dirs = LongDirs(40, Json);
    ASSERT_TRUE(Dirs);
    auto Response = respond(*Dirs, jsonCall("dirs", "{}"));
    ASSERT_EQ(Response.Output.size(), 1U);
    EXPECT_EQ(textOf(Response), Json);
    EXPECT_EQ(Response.Structured, std::optional(Json));
  }

  // 4. A 70 KB list of dirs drops structured and keeps the cut text.
  {
    std::string Json;
    auto Dirs = LongDirs(70, Json);
    ASSERT_TRUE(Dirs);
    auto Response = respond(*Dirs, jsonCall("dirs", "{}"));
    ASSERT_EQ(Response.Output.size(), 2U);
    EXPECT_EQ(textOf(Response), Json.substr(0, ToolRegistry::ResponseCap));
    EXPECT_EQ(textOf(Response, 1), "the tool returned " +
                                       std::to_string(Json.size()) +
                                       " bytes, cut to 65536");
    EXPECT_EQ(Response.Structured, std::nullopt);
  }
}

// Test the grants of a tool.
// 1. lookup of localhost fails with no grant.
// 2. lookup of localhost gives found with allow-host=localhost.
// 3. dirs gives the guest path of a dir= grant.
// 4. save through a dir= grant writes a new file and an existing file.
// 5. save through a dir= grant with :ro is refused and changes no file.
TEST(AgentToolsTest, Grants) {
  TempDir Dir;
  std::filesystem::create_directories(Dir.Path / "data");
  ToolSpec Kit;
  Kit.Path = writeFile(Dir.Path / "kit.wasm", toolsKit());

  // 1. lookup of localhost fails with no grant.
  {
    auto Registry = registryOf({Kit});
    ASSERT_TRUE(Registry);
    auto Response =
        respond(*Registry, jsonCall("lookup", R"({"host":"localhost"})"));
    EXPECT_TRUE(Response.IsError);
    EXPECT_EQ(textOf(Response), "access-denied"s);
  }

  // 2. lookup of localhost gives found with allow-host=localhost.
  {
    ToolSpec Spec = Kit;
    Spec.AllowHosts = {"localhost"};
    auto Registry = registryOf({Spec});
    ASSERT_TRUE(Registry);
    auto Response =
        respond(*Registry, jsonCall("lookup", R"({"host":"localhost"})"));
    EXPECT_FALSE(Response.IsError) << textOf(Response);
    EXPECT_EQ(textOf(Response), "found"s);
  }

  // 3. dirs gives the guest path of a dir= grant.
  {
    ToolSpec Spec = Kit;
    Spec.Dirs.push_back({(Dir.Path / "data").string(), "/data", true});
    auto Registry = registryOf({Spec});
    ASSERT_TRUE(Registry);
    auto Response = respond(*Registry, jsonCall("dirs", "{}"));
    EXPECT_EQ(textOf(Response), R"(["/data"])"s);
  }

  const auto Data = Dir.Path / "data";
  const auto Old = Data / "old.txt";
  const auto New = Data / "new.txt";
  const auto Save = [&Kit, &Data](std::string_view Suffix, std::string Name) {
    auto Spec = parseToolSpec(Kit.Path + ",dir=" + Data.string() + ":/data"s +
                              std::string(Suffix));
    if (!Spec) {
      ADD_FAILURE() << Spec.error();
      return ToolResponse{};
    }
    auto Registry = registryOf({*Spec});
    if (!Registry) {
      ADD_FAILURE() << "no registry";
      return ToolResponse{};
    }
    return respond(*Registry,
                   jsonCall("save", R"({"name":")" + Name +
                                        R"(","text":"from the tool"})"));
  };
  const auto ReadFile = [](const std::filesystem::path &Path) {
    std::ifstream In(Path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(In), {});
  };

  // 4. save through a dir= grant writes a new file and an existing file.
  {
    std::ofstream(Old) << "old";
    for (const auto &Path : {Old, New}) {
      auto Response = Save(""sv, Path.filename().string());
      EXPECT_FALSE(Response.IsError) << textOf(Response);
      EXPECT_EQ(textOf(Response), "saved"s);
      EXPECT_EQ(ReadFile(Path), "from the tool"s);
    }
  }

  // 5. save through a dir= grant with :ro is refused and changes no file.
  {
    std::ofstream(Old) << "old";
    std::filesystem::remove(New);
    for (const auto &Path : {Old, New}) {
      auto Response = Save(":ro"sv, Path.filename().string());
      EXPECT_TRUE(Response.IsError);
      EXPECT_EQ(textOf(Response), "not-permitted"s);
    }
    EXPECT_EQ(ReadFile(Old), "old"s);
    EXPECT_FALSE(std::filesystem::exists(New));
  }
}

// Test calls that run at the same time.
// 1. Two spin calls and one convert run in parallel; convert ends first.
// 2. Destroying the registry stops a running spin and cancels it.
TEST(AgentToolsTest, ParallelCalls) {
  TempDir Dir;
  ToolSpec Kit;
  Kit.Path = writeFile(Dir.Path / "kit.wasm", toolsKit());
  auto Registry = registryOf({Kit});
  ASSERT_TRUE(Registry);

  // 1. Two spin calls and one convert run in parallel; convert ends first.
  {
    auto Spin1 = Registry->startCall(jsonCall("spin", "{}"));
    auto Spin2 = Registry->startCall(jsonCall("spin", "{}"));
    std::this_thread::sleep_for(std::chrono::seconds(1));
    auto Convert = waitFor(Registry->startCall(jsonCall(
        "convert", R"({"value":212,"from":"fahrenheit","to":"celsius"})")));
    ASSERT_TRUE(Convert);
    ASSERT_TRUE(*Convert);
    EXPECT_EQ(textOf(**Convert), R"({"value":100})"s);
    EXPECT_FALSE(Spin1->done());
    EXPECT_FALSE(Spin2->done());
    for (const auto &Spin : {Spin1, Spin2}) {
      Spin->cancel();
      auto Result = waitFor(Spin);
      ASSERT_TRUE(Result);
      ASSERT_FALSE(*Result);
      EXPECT_TRUE(Result->error().Dispatched);
      EXPECT_EQ(Result->error().Unknown.Case, OutcomeError::Kind::Cancelled);
    }
  }

  // 2. Destroying the registry stops a running spin and cancels it.
  {
    auto Spin = Registry->startCall(jsonCall("spin", "{}"));
    std::this_thread::sleep_for(std::chrono::seconds(1));
    Registry.reset();
    ASSERT_TRUE(Spin->done());
    auto Result = Spin->take();
    ASSERT_FALSE(Result);
    EXPECT_TRUE(Result.error().Dispatched);
    EXPECT_EQ(Result.error().Unknown.Case, OutcomeError::Kind::Cancelled);
  }
}

} // namespace
