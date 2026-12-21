// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "common/component_valtype.h"
#include "common/component_variant.h"
#include "common/configure.h"
#include "common/errcode.h"
#include "common/span.h"
#include "common/types.h"
#include "core/models.h"
#include "core/run.h"
#include "core/session.h"
#include "host/host.h"
#include "vm/component_vm.h"
#include "wit/lines.h"
#include "wit/types.h"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace Agent {
namespace AgentTest {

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

/// default bound to openai:Model at Url, with a test key. No Api leaves the
/// default of the command.
inline ModelRegistry makeModels(std::string Model, std::string Url,
                                std::optional<OpenAIApi> Api = std::nullopt) {
  ModelInfo Info;
  Info.Api = Api;
  Credentials Keys;
  Keys.OpenAI = "sk-test";
  return ModelRegistry({ModelBinding{"default", Provider::OpenAI,
                                     std::move(Model), std::move(Url)}},
                       {{"default", Info}}, std::move(Keys));
}

inline Configure agentConf() {
  Configure Conf;
  Conf.addProposal(Proposal::Component);
  Conf.addHostRegistration(HostRegistration::Wasi);
  return Conf;
}

// One session store, one AgentHost, and a VM with the instances of both
// lines registered.
class AgentRig {
public:
  explicit AgentRig(ModelRegistry Models) {
    using namespace std::literals;
    auto Opened = SessionStore::open(Dir.Path, "main"sv, "tester", false);
    if (!Opened) {
      ADD_FAILURE() << Opened.error();
      return;
    }
    Store = std::move(*Opened);
    Host =
        std::make_unique<AgentHost>(std::move(Models), *Store, "fixture/main");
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
    if (!VM) {
      return Unexpect(ErrCode::Value::WrongVMWorkflow);
    }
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
  /// When the reader dropped the events, with DropAfter.
  std::optional<std::chrono::steady_clock::time_point> DroppedAt;
};

// Run the fixture of line L with the message Text and read all it gives, or
// drop the events after DropAfter text events. OnEvent sees each event.
template <typename L>
RunResult runAgent(AgentRig &Rig, std::string RunId, std::string Text,
                   std::optional<std::string> Effort = std::nullopt,
                   std::optional<size_t> DropAfter = std::nullopt,
                   std::function<void(const RunEvent &)> OnEvent = {}) {
  using CopyResult = Runtime::Instance::Component::StreamInstance::CopyResult;
  RunResult Out;
  if (!Rig.VM) {
    ADD_FAILURE() << "no VM";
    return Out;
  }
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
  while (!DropAfter || Out.Texts.size() < *DropAfter) {
    auto Read = Rig.VM->readStream(Events, Vals, 1);
    EXPECT_TRUE(Read);
    if (!Read) {
      break;
    }
    for (const auto &Val : Vals) {
      auto Event = Runtime::Component::Wit<RunEvent>::from(Val);
      if (OnEvent) {
        OnEvent(Event);
      }
      if (Event.Case == RunEvent::Kind::TextDelta) {
        Out.Texts.push_back(std::move(Event.Text));
      }
    }
    if (Read->Result != CopyResult::Completed) {
      break;
    }
  }
  EXPECT_TRUE(Rig.VM->dropStream(Events));
  if (DropAfter) {
    Out.DroppedAt = std::chrono::steady_clock::now();
  }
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

} // namespace AgentTest
} // namespace Agent
} // namespace WasmEdge
