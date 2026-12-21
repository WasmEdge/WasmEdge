// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/component_valtype.h"
#include "common/component_variant.h"
#include "common/configure.h"
#include "common/errcode.h"
#include "common/types.h"
#include "core/models.h"
#include "core/run.h"
#include "core/session.h"
#include "fixtures.h"
#include "host/host.h"
#include "vm/component_vm.h"
#include "wit/lines.h"
#include "wit/types.h"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace WasmEdge;
using namespace WasmEdge::Agent;
using namespace std::literals;
using AgentTest::agentFixture04;
using AgentTest::agentFixture05;
using AgentTest::tooNewAgent;
using CopyResult = Runtime::Instance::Component::StreamInstance::CopyResult;

class TempDir {
public:
  TempDir() {
    std::random_device Device;
    std::uniform_int_distribution<uint64_t> Dist;
    Path = std::filesystem::temp_directory_path() /
           ("wasmedge-agent-host-" + std::to_string(Dist(Device)));
  }
  ~TempDir() {
    std::error_code Error;
    std::filesystem::remove_all(Path, Error);
  }
  std::filesystem::path Path;
};

ModelRegistry makeModels() {
  Credentials Keys;
  Keys.OpenAI = "sk-test";
  return ModelRegistry(
      {ModelBinding{"default", Provider::OpenAI, "gpt-5.2", std::nullopt}}, {},
      std::move(Keys));
}

Configure agentConf() {
  Configure Conf;
  Conf.addProposal(Proposal::Component);
  Conf.addHostRegistration(HostRegistration::Wasi);
  return Conf;
}

// One session store, one AgentHost, and a VM with the instances of both
// lines registered.
class AgentRig {
public:
  AgentRig() {
    auto Opened = SessionStore::open(Dir.Path, "main"sv, "tester", false);
    EXPECT_TRUE(Opened) << (Opened ? std::string() : Opened.error());
    Store = std::move(*Opened);
    Host = std::make_unique<AgentHost>(makeModels(), *Store, "fixture/main");
    Insts = Host->newInstances();
    VM = std::make_unique<VM::ComponentVM>(agentConf());
    for (auto &Inst : Insts) {
      EXPECT_TRUE(VM->registerComponent(*Inst));
    }
  }
  ~AgentRig() {
    VM.reset();
    for (auto &Inst : Insts) {
      Inst.release()->terminate();
    }
  }

  Expect<void> load(Span<const Byte> Wasm) {
    EXPECTED_TRY(VM->loadWasm(Wasm));
    EXPECTED_TRY(VM->validate());
    return VM->instantiate();
  }

  TempDir Dir;
  std::unique_ptr<SessionStore> Store;
  std::unique_ptr<AgentHost> Host;
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>> Insts;
  std::unique_ptr<VM::ComponentVM> VM;
};

struct RunResult {
  std::vector<std::string> Texts;
  std::optional<Expected<RunOutcome, RunError>> Outcome;
};

// Run the fixture of line L with the message Text and read all it gives.
template <typename L>
RunResult runAgent(AgentRig &Rig, std::string RunId, std::string Text,
                   std::optional<std::string> Effort = std::nullopt) {
  RunResult Out;
  UserMessage Message;
  Message.Content.emplace_back(TextContent{std::move(Text)});
  RunOptionsOf<L> Options;
  Options.Value.RunId = std::move(RunId);
  Options.Value.Effort = std::move(Effort);
  const std::array<ComponentValVariant, 2> Params{
      Runtime::Component::Wit<UserMessage>::into(std::move(Message)),
      Runtime::Component::Wit<RunOptionsOf<L>>::into(std::move(Options))};
  auto Started = Rig.VM->execute(interfaceName<L>("run") + "#run", Params);
  EXPECT_TRUE(Started);
  if (!Started) {
    return Out;
  }
  const auto &Result = getComponentVal<ResultVal>((*Started)[0].first);
  EXPECT_TRUE(Result.IsOk);
  if (!Result.IsOk) {
    return Out;
  }
  const auto &Ends = getComponentVal<TupleVal>(*Result.Payload).Values;
  const uint32_t Events = getComponentVal<StreamFutureVal>(Ends[0]).HandleIdx;
  const uint32_t Outcome = getComponentVal<StreamFutureVal>(Ends[1]).HandleIdx;
  std::vector<ComponentValVariant> Vals;
  while (true) {
    auto Read = Rig.VM->readStream(Events, Vals, 1);
    EXPECT_TRUE(Read);
    if (!Read) {
      break;
    }
    for (const auto &Val : Vals) {
      auto Event = Runtime::Component::Wit<RunEvent>::from(Val);
      if (Event.Case == RunEvent::Kind::TextDelta) {
        Out.Texts.push_back(std::move(Event.Text));
      }
    }
    if (Read->Result != CopyResult::Completed) {
      break;
    }
  }
  EXPECT_TRUE(Rig.VM->dropStream(Events));
  auto Read = Rig.VM->readStream(Outcome, Vals, 1);
  EXPECT_TRUE(Read);
  if (Read && Read->Result == CopyResult::Completed) {
    Out.Outcome =
        Runtime::Component::Wit<Expected<RunOutcome, RunError>>::from(Vals[0]);
  }
  EXPECT_TRUE(Rig.VM->dropStream(Outcome));
  Executor::Component::EmbedderWait Wait;
  Wait.Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  auto Settled = Rig.VM->settle(Wait);
  EXPECT_TRUE(Settled);
  return Out;
}

std::vector<SessionEntry> entries(AgentRig &Rig) {
  return Rig.Store->read(0, SessionStore::MaxReadPage);
}

template <typename L> void checkSession(Span<const Byte> Wasm) {
  AgentRig Rig;
  ASSERT_TRUE(Rig.load(Wasm));

  // A run with id r1 leaves one fixture.run entry with data r1.
  {
    runAgent<L>(Rig, "r1", "hello");
    const auto Log = entries(Rig);
    ASSERT_EQ(Log.size(), 1U);
    EXPECT_EQ(Log[0].Kind, "fixture.run");
    EXPECT_EQ(std::string(Log[0].Data.begin(), Log[0].Data.end()), "r1");
  }

  // A second run with id r1 leaves no second entry.
  {
    runAgent<L>(Rig, "r1", "hello");
    EXPECT_EQ(entries(Rig).size(), 1U);
  }

  // follow gives the kind of the first entry.
  {
    auto Res = runAgent<L>(Rig, "r2", "follow");
    ASSERT_EQ(Res.Texts.size(), 1U);
    EXPECT_EQ(Res.Texts[0], "fixture.run");
    ASSERT_TRUE(Res.Outcome);
    EXPECT_TRUE(*Res.Outcome);
  }

  // clear empties the store.
  {
    auto Res = runAgent<L>(Rig, "r3", "clear");
    ASSERT_EQ(Res.Texts.size(), 1U);
    EXPECT_EQ(Res.Texts[0], "cleared");
    EXPECT_TRUE(entries(Rig).empty());
  }

  // A parked follow writer ends on a clear.
  {
    auto Res = runAgent<L>(Rig, "r4", "followclear");
    ASSERT_EQ(Res.Texts.size(), 1U);
    EXPECT_EQ(Res.Texts[0], "ended");
  }
}

TEST(AgentHostTest, Link) {
  // Test linking the agents against the instances.
  // 1. Both fixtures instantiate against one AgentHost.
  // 2. TooNewAgent fails with ComponentUnknownImport.
  AgentRig Rig;

  // Both fixtures instantiate against one AgentHost.
  EXPECT_TRUE(Rig.load(agentFixture04()));
  EXPECT_TRUE(Rig.load(agentFixture05()));

  // TooNewAgent fails: its tool-types names media-type, which 0.5.0 lacks.
  {
    auto Res = Rig.load(tooNewAgent());
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentUnknownImport);
  }
}

TEST(AgentHostTest, Session) {
  // Test the session interface, for both fixtures.
  // 1. A run with id r1 leaves one fixture.run entry with data r1.
  // 2. A second run with id r1 leaves no second entry.
  // 3. follow gives text-delta("fixture.run").
  // 4. clear gives text-delta("cleared") and empties the store.
  // 5. followclear gives text-delta("ended").
  checkSession<Line04>(agentFixture04());
  checkSession<Line05>(agentFixture05());
}

TEST(AgentHostTest, Models) {
  // Test the models interface.
  // 1. describe with default bound to openai:gpt-5.2 gives gpt-5.2.
  // 2. nomodel gives no-model, and its text names missing.
  // 3. Any other text gives model-refused with other("chat is not
  //    available").
  AgentRig Rig;
  ASSERT_TRUE(Rig.load(agentFixture05()));

  // describe gives the model of default.
  {
    auto Res = runAgent<Line05>(Rig, "m1", "describe");
    ASSERT_EQ(Res.Texts.size(), 1U);
    EXPECT_EQ(Res.Texts[0], "gpt-5.2");
  }

  // nomodel gives no-model naming missing.
  {
    auto Res = runAgent<Line05>(Rig, "m2", "nomodel");
    ASSERT_TRUE(Res.Outcome);
    ASSERT_FALSE(*Res.Outcome);
    EXPECT_EQ(Res.Outcome->error().Case, RunError::Kind::NoModel);
    EXPECT_NE(Res.Outcome->error().Text.find("missing"), std::string::npos);
  }

  // Any other text gives model-refused.
  {
    auto Res = runAgent<Line05>(Rig, "m3", "hello");
    ASSERT_TRUE(Res.Outcome);
    ASSERT_FALSE(*Res.Outcome);
    EXPECT_EQ(Res.Outcome->error().Case, RunError::Kind::ModelRefused);
    EXPECT_EQ(Res.Outcome->error().Refused.Case, RequestError::Kind::Other);
    EXPECT_EQ(Res.Outcome->error().Refused.Text, "chat is not available");
  }
}

} // namespace
