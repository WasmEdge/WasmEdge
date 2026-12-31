// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- test/host/wasi/WasiP3CliTest.cpp - wasi:cli@0.3.3 host functions --===//

#include "common/component_valtype.h"
#include "common/component_variant.h"
#include "common/defines.h"
#include "host/wasi/component/node.h"
#include "host/wasi/environ.h"
#include "host/wasi/p3/cli.h"
#include "hostcall.h"
#include "runtime/component/wit.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#if !WASMEDGE_OS_WINDOWS
#include <unistd.h>
#endif

namespace {

using namespace WasmEdge;
using HostTest::call;

void initEnv(Host::WASI::Environ &Env, std::vector<std::string> Args,
             std::vector<std::string> Envs) {
  Env.init({}, "prog", Args, Envs);
}

TEST(WasiP3CliTest, InstancesAndTypes) {
  // Test the instances of wasi:cli and the types they export.
  //
  //   1.  Each instance is named by its interface id.
  //   2.  The types instance exports the `error-code` enum.
  //   3.  stdin exports `error-code` too.
  //   4.  The terminal interfaces share their resource types.
  Host::WASI::Environ Env;
  auto Insts = Host::WasiP3::newCliInstances(Env);

  // 1. The ids of WASI 0.3.3, in the order of the instances.
  {
    std::vector<std::string> Names;
    for (const auto &Inst : Insts) {
      Names.emplace_back(Inst->getComponentName());
    }
    EXPECT_EQ(Names, (std::vector<std::string>{
                         "wasi:cli/terminal-input@0.3.3",
                         "wasi:cli/terminal-output@0.3.3",
                         "wasi:cli/types@0.3.3",
                         "wasi:cli/environment@0.3.3",
                         "wasi:cli/exit@0.3.3",
                         "wasi:cli/stdin@0.3.3",
                         "wasi:cli/stdout@0.3.3",
                         "wasi:cli/stderr@0.3.3",
                         "wasi:cli/terminal-stdin@0.3.3",
                         "wasi:cli/terminal-stdout@0.3.3",
                         "wasi:cli/terminal-stderr@0.3.3",
                     }));
  }

  // 2. The labels of the enum.
  {
    Host::WasiP3::CliTypesInstance Types;
    const auto *Ty = Types.findType("error-code");
    ASSERT_NE(Ty, nullptr);
    ASSERT_TRUE(Ty->getDefValType().isEnumTy());
    EXPECT_EQ(
        Ty->getDefValType().getEnum().Labels,
        (std::vector<std::string>{"io", "illegal-byte-sequence", "pipe"}));
  }

  // 3. The type of the errors of its stream.
  {
    Host::WasiP3::StdinInstance In(Env);
    EXPECT_NE(In.findType("error-code"), nullptr);
  }

  // 4. The same resource objects, also the one get-terminal-stdin returns.
  {
    const auto *InputType = Insts[0]->findTypeResource("terminal-input");
    ASSERT_NE(InputType, nullptr);
    EXPECT_EQ(Insts[8]->findTypeResource("terminal-input"), InputType);
    const auto *OutputType = Insts[1]->findTypeResource("terminal-output");
    ASSERT_NE(OutputType, nullptr);
    EXPECT_EQ(Insts[9]->findTypeResource("terminal-output"), OutputType);
    EXPECT_EQ(Insts[10]->findTypeResource("terminal-output"), OutputType);
    auto *Get = Insts[8]->findFunction("get-terminal-stdin");
    ASSERT_NE(Get, nullptr);
    const auto *Opt =
        *Insts[8]->getType(Get->getFuncType().getResult()->getTypeIndex());
    ASSERT_TRUE(Opt->getDefValType().isOptionTy());
    const auto *Own = *Insts[8]->getType(
        Opt->getDefValType().getOption().ValTy.getTypeIndex());
    ASSERT_TRUE(Own->getDefValType().isOwnTy());
    EXPECT_EQ(*Insts[8]->getTypeResource(Own->getDefValType().getOwn().Idx),
              InputType);
  }
}

TEST(WasiP3CliTest, EnvironmentReportsArgumentsAndVariables) {
  Host::WASI::Environ Env;
  initEnv(Env, {"one", "two"}, {"A=1", "B=x=y", "C"});
  Host::WasiP3::EnvironmentInstance Inst(Env);
  auto Args = call(Inst, "get-arguments", {});
  ASSERT_TRUE(Args);
  EXPECT_EQ(Runtime::Component::Wit<std::vector<std::string>>::from((*Args)[0]),
            (std::vector<std::string>{"prog", "one", "two"}));
  auto Vars = call(Inst, "get-environment", {});
  ASSERT_TRUE(Vars);
  using Entry = std::tuple<std::string, std::string>;
  EXPECT_EQ(Runtime::Component::Wit<std::vector<Entry>>::from((*Vars)[0]),
            (std::vector<Entry>{{"A", "1"}, {"B", "x=y"}, {"C", ""}}));
  auto Cwd = call(Inst, "get-initial-cwd", {});
  ASSERT_TRUE(Cwd);
  EXPECT_FALSE(
      Runtime::Component::Wit<std::optional<std::string>>::from((*Cwd)[0]));
}

TEST(WasiP3CliTest, ExitRecordsCodeAndTerminates) {
  Host::WASI::Environ Env;
  initEnv(Env, {}, {});
  Host::WasiP3::ExitInstance Inst(Env);
  auto Ok = call(
      Inst, "exit",
      {Runtime::Component::Wit<
          Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>::
           into(Runtime::Component::WitUnit{})});
  ASSERT_FALSE(Ok);
  EXPECT_EQ(Ok.error(), ErrCode::Value::Terminated);
  EXPECT_EQ(Env.getExitCode(), 0u);
  auto Err = call(
      Inst, "exit",
      {Runtime::Component::Wit<
          Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>::
           into(Unexpected<Runtime::Component::WitUnit>(
               Runtime::Component::WitUnit{}))});
  ASSERT_FALSE(Err);
  EXPECT_EQ(Err.error(), ErrCode::Value::Terminated);
  EXPECT_EQ(Env.getExitCode(), 1u);
  auto Code = call(Inst, "exit-with-code", {ComponentValVariant{uint8_t(42)}});
  ASSERT_FALSE(Code);
  EXPECT_EQ(Code.error(), ErrCode::Value::Terminated);
  EXPECT_EQ(Env.getExitCode(), 42u);
}

#if !WASMEDGE_OS_WINDOWS
TEST(WasiP3CliTest, TerminalsAreAbsentOnPipes) {
  int In[2];
  int Out[2];
  ASSERT_EQ(::pipe(In), 0);
  ASSERT_EQ(::pipe(Out), 0);
  Host::WASI::Environ Env;
  ASSERT_TRUE(Env.initWithFds({}, "prog", {}, {}, In[0], Out[1], Out[1]));
  auto Insts = Host::WasiP3::newCliInstances(Env);
  for (auto [Idx, Name] :
       {std::pair{8, "get-terminal-stdin"}, std::pair{9, "get-terminal-stdout"},
        std::pair{10, "get-terminal-stderr"}}) {
    auto Res = call(*Insts[static_cast<size_t>(Idx)], Name, {});
    ASSERT_TRUE(Res) << Name;
    const auto &Opt = getComponentVal<OptionVal>((*Res)[0]);
    EXPECT_FALSE(Opt.Value.has_value()) << Name;
  }
  EXPECT_FALSE(Host::WasiComponent::isTerminal(*Env.getNodeOrNull(0)));
  EXPECT_FALSE(Host::WasiComponent::isTerminal(*Env.getNodeOrNull(1)));
  ::close(In[0]);
  ::close(In[1]);
  ::close(Out[0]);
  ::close(Out[1]);
}
#endif

} // namespace
