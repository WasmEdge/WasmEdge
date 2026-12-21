// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "agentrig.h"
#include "common/errcode.h"
#include "common/span.h"
#include "common/types.h"
#include "core/models.h"
#include "core/run.h"
#include "core/session.h"
#include "fixtures.h"
#include "testserver.h"
#include "wit/lines.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace {

using namespace WasmEdge;
using namespace WasmEdge::Agent;
using namespace std::literals;
using AgentTest::agentFixture04;
using AgentTest::agentFixture05;
using AgentTest::AgentRig;
using AgentTest::makeModels;
using AgentTest::runAgent;
using AgentTest::TestServer;
using AgentTest::tooNewAgent;

// default bound to openai:gpt-5.2 on a port with no listener.
ModelRegistry refusedModels() {
  uint16_t Port = 0;
  {
    TestServer Closed;
    Port = Closed.port();
  }
  return makeModels("gpt-5.2",
                    "http://127.0.0.1:" + std::to_string(Port) + "/v1");
}

std::vector<SessionEntry> entries(AgentRig &Rig) {
  return Rig.Store->read(0, SessionStore::MaxReadPage);
}

template <typename L> void checkSession(Span<const Byte> Wasm) {
  AgentRig Rig(refusedModels());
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

  // A follow writer outlives a cancel until the run ends.
  {
    auto Res =
        runAgent<L>(Rig, "r5", "wind", std::nullopt, 1,
                    [&Rig](const RunEvent &) { Rig.Host->cancelCalls(); });
    ASSERT_EQ(Res.Texts.size(), 1U);
    EXPECT_EQ(Res.Texts[0], "wind");
    ASSERT_TRUE(Res.Outcome);
    EXPECT_TRUE(*Res.Outcome);
  }
}

TEST(AgentHostTest, Link) {
  // Test linking the agents against the instances.
  // 1. Both fixtures instantiate against one AgentHost.
  // 2. TooNewAgent fails with ComponentUnknownImport.
  AgentRig Rig(refusedModels());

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
  // 6. After a cancel, follow still gives the entry that wind commits.
  checkSession<Line04>(agentFixture04());
  checkSession<Line05>(agentFixture05());
}

TEST(AgentHostTest, Models) {
  // Test the models interface.
  // 1. describe with default bound to openai:gpt-5.2 gives gpt-5.2.
  // 2. nomodel gives no-model, and its text names missing.
  // 3. Any other text gives model-refused with temporarily-unavailable,
  //    as nothing listens at the port of default.
  AgentRig Rig(refusedModels());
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

  // A refused connection gives model-refused.
  {
    auto Res = runAgent<Line05>(Rig, "m3", "hello");
    ASSERT_TRUE(Res.Outcome);
    ASSERT_FALSE(*Res.Outcome);
    EXPECT_EQ(Res.Outcome->error().Case, RunError::Kind::ModelRefused);
    EXPECT_EQ(Res.Outcome->error().Refused.Case,
              RequestError::Kind::TemporarilyUnavailable);
  }
}

} // namespace
