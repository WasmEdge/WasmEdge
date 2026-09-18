// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/component_valtype.h"
#include "executor/component/executor.h"
#include "host/wasi/component/node.h"
#include "host/wasi/p3/cli.h"
#include "host/wasi/p3/future.h"
#include "system/poll.h"

#include <array>
#include <memory>
#include <optional>
#include <utility>

namespace WasmEdge {
namespace Host {
namespace WasiP3 {

namespace {

CliErrorCode getError(__wasi_errno_t Errno) noexcept {
  switch (Errno) {
  case __WASI_ERRNO_ILSEQ:
    return CliErrorCode::IllegalByteSequence;
  case __WASI_ERRNO_PIPE:
    return CliErrorCode::Pipe;
  default:
    return CliErrorCode::Io;
  }
}

} // namespace

Expect<std::vector<std::tuple<std::string, std::string>>>
GetEnvironment::body(Runtime::Component::CallingFrame &) {
  std::vector<std::tuple<std::string, std::string>> Out;
  for (const auto &Entry : Env.preview1().getEnvironVariables()) {
    const auto Eq = Entry.find('=');
    if (Eq == std::string::npos) {
      Out.emplace_back(Entry, std::string());
    } else {
      Out.emplace_back(Entry.substr(0, Eq), Entry.substr(Eq + 1));
    }
  }
  return Out;
}

Expect<std::vector<std::string>>
GetArguments::body(Runtime::Component::CallingFrame &) {
  return Env.preview1().getArguments();
}

Expect<std::optional<std::string>>
GetInitialCwd::body(Runtime::Component::CallingFrame &) {
  return std::optional<std::string>();
}

Expect<void> Exit::body(
    Runtime::Component::CallingFrame &,
    Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit> Status) {
  Env.preview1().procExit(Status.has_value() ? 0 : 1);
  return Unexpect(ErrCode::Value::Terminated);
}

Expect<void> ExitWithCode::body(Runtime::Component::CallingFrame &,
                                uint8_t StatusCode) {
  Env.preview1().procExit(StatusCode);
  return Unexpect(ErrCode::Value::Terminated);
}

void ReadViaStream::declare(
    const Runtime::Component::TypeMinter &Mint) noexcept {
  HostFunction::declare(Mint);
  ResultType = Runtime::Component::Wit<StdioResult>::type(Mint);
}

Expect<std::tuple<Runtime::Component::Stream<uint8_t>,
                  Runtime::Component::Future<StdioResult>>>
ReadViaStream::body(Runtime::Component::CallingFrame &Frame) {
  auto Node = Env.stdioNode(Fd);
  auto Data = Frame.getExecutor().newHostStream(
      Frame, false, ComponentValType(ComponentTypeCode::U8));
  auto Done = Frame.getExecutor().newHostStream(Frame, true, ResultType);
  std::tuple<Runtime::Component::Stream<uint8_t>,
             Runtime::Component::Future<StdioResult>>
      Ends{Runtime::Component::Stream<uint8_t>{Data.second},
           Runtime::Component::Future<StdioResult>{Done.second}};
  if (!Node) {
    Frame.getExecutor().dropStreamHandle(Frame, Data.first);
    resolveLater<StdioResult>(Frame, Done.first,
                              Unexpected<CliErrorCode>(CliErrorCode::Io));
    return Ends;
  }
  Frame.spawn([Node, Data, Done](
                  Runtime::Component::CallingFrame &Spawned) -> Expect<void> {
    std::vector<uint8_t> Buffer(65536);
    StdioResult Result{Runtime::Component::WitUnit{}};
    const auto Gone = [&Spawned, End = Data.first]() {
      return isPeerGone(Spawned, End);
    };
    while (true) {
      // Nothing is read for a reader that left: the input stays for the
      // next stream, and another stream may have taken what woke this one.
      EXPECTED_TRY(
          WasiComponent::waitReady(Spawned, *Node, false, std::nullopt, Gone));
      if (Gone()) {
        break;
      }
      if (!WasiComponent::isReady(*Node, false)) {
        continue;
      }
      std::array<Span<uint8_t>, 1> IOVs{Span<uint8_t>(Buffer)};
      __wasi_size_t Count = 0;
      if (auto Res = Node->fdRead(IOVs, Count); !Res) {
        if (WasiComponent::isPending(Res.error())) {
          continue;
        }
        Result = Unexpected<CliErrorCode>(getError(Res.error()));
        break;
      }
      if (Count == 0) {
        break;
      }
      EXPECTED_TRY(
          auto Outcome,
          Spawned.getExecutor().writeStream(
              Spawned, Data.first, Span<const uint8_t>(Buffer.data(), Count)));
      if (Outcome !=
          Runtime::Instance::Component::StreamInstance::CopyResult::Completed) {
        break;
      }
    }
    Spawned.getExecutor().dropStreamHandle(Spawned, Data.first);
    resolveLater<StdioResult>(Spawned, Done.first, std::move(Result));
    return {};
  });
  return Ends;
}

void WriteViaStream::declare(
    const Runtime::Component::TypeMinter &Mint) noexcept {
  HostFunction::declare(Mint);
  ResultType = Runtime::Component::Wit<StdioResult>::type(Mint);
}

Expect<Runtime::Component::Future<StdioResult>>
WriteViaStream::body(Runtime::Component::CallingFrame &Frame,
                     Runtime::Component::Stream<uint8_t> Data) {
  auto Node = Env.stdioNode(Fd);
  const uint32_t In = Data.HandleIdx;
  auto Done = Frame.getExecutor().newHostStream(Frame, true, ResultType);
  Runtime::Component::Future<StdioResult> DoneFuture{Done.second};
  Frame.spawn([Node, In, Done](
                  Runtime::Component::CallingFrame &Spawned) -> Expect<void> {
    CliErrorCode Failure = CliErrorCode::Io;
    EXPECTED_TRY(const bool Failed,
                 consumeStream(
                     Spawned, In, [&Node, &Failure](Span<const uint8_t> Bytes) {
                       if (!Node) {
                         return false;
                       }
                       if (auto Res = WasiComponent::writeAll(*Node, Bytes);
                           !Res) {
                         Failure = getError(Res.error());
                         return false;
                       }
                       return true;
                     }));
    resolveLater<StdioResult>(
        Spawned, Done.first,
        Failed ? StdioResult(Unexpected<CliErrorCode>(Failure))
               : StdioResult(Runtime::Component::WitUnit{}));
    return {};
  });
  return DoneFuture;
}

Expect<std::optional<Runtime::Component::Own<TerminalInput>>>
GetTerminalInput::body(Runtime::Component::CallingFrame &) {
  if (!Env.isTerminal(Fd)) {
    return std::optional<Runtime::Component::Own<TerminalInput>>();
  }
  return std::optional<Runtime::Component::Own<TerminalInput>>(
      Runtime::Component::Own<TerminalInput>{1});
}

Expect<std::optional<Runtime::Component::Own<TerminalOutput>>>
GetTerminalOutput::body(Runtime::Component::CallingFrame &) {
  if (!Env.isTerminal(Fd)) {
    return std::optional<Runtime::Component::Own<TerminalOutput>>();
  }
  return std::optional<Runtime::Component::Own<TerminalOutput>>(
      Runtime::Component::Own<TerminalOutput>{1});
}

EnvironmentInstance::EnvironmentInstance(WasiComponent::Env &Env)
    : ComponentInstance("wasi:cli/environment@0.3.3") {
  addHostFunc("get-environment", std::make_unique<GetEnvironment>(Env));
  addHostFunc("get-arguments", std::make_unique<GetArguments>(Env));
  addHostFunc("get-initial-cwd", std::make_unique<GetInitialCwd>());
}

ExitInstance::ExitInstance(WasiComponent::Env &Env)
    : ComponentInstance("wasi:cli/exit@0.3.3") {
  addHostFunc("exit", std::make_unique<Exit>(Env));
  addHostFunc("exit-with-code", std::make_unique<ExitWithCode>(Env));
}

CliTypesInstance::CliTypesInstance()
    : ComponentInstance("wasi:cli/types@0.3.3") {
  exportType("error-code",
             Runtime::Component::Wit<CliErrorCode>::type(getTypeMinter())
                 .getTypeIndex());
}

StdinInstance::StdinInstance(WasiComponent::Env &Env)
    : ComponentInstance("wasi:cli/stdin@0.3.3") {
  exportType("error-code",
             Runtime::Component::Wit<CliErrorCode>::type(getTypeMinter())
                 .getTypeIndex());
  addHostFunc("read-via-stream", std::make_unique<ReadViaStream>(Env, 0));
}

StdoutInstance::StdoutInstance(WasiComponent::Env &Env)
    : ComponentInstance("wasi:cli/stdout@0.3.3") {
  exportType("error-code",
             Runtime::Component::Wit<CliErrorCode>::type(getTypeMinter())
                 .getTypeIndex());
  addHostFunc("write-via-stream", std::make_unique<WriteViaStream>(Env, 1));
}

StderrInstance::StderrInstance(WasiComponent::Env &Env)
    : ComponentInstance("wasi:cli/stderr@0.3.3") {
  exportType("error-code",
             Runtime::Component::Wit<CliErrorCode>::type(getTypeMinter())
                 .getTypeIndex());
  addHostFunc("write-via-stream", std::make_unique<WriteViaStream>(Env, 2));
}

TerminalInputInstance::TerminalInputInstance()
    : ComponentInstance("wasi:cli/terminal-input@0.3.3") {
  exportType("terminal-input",
             addHostResourceType<TerminalInput>([](uint64_t) {}));
}

TerminalOutputInstance::TerminalOutputInstance()
    : ComponentInstance("wasi:cli/terminal-output@0.3.3") {
  exportType("terminal-output",
             addHostResourceType<TerminalOutput>([](uint64_t) {}));
}

TerminalStdinInstance::TerminalStdinInstance(
    WasiComponent::Env &Env,
    const Runtime::Instance::Component::ResourceTypeInstance *InputType)
    : ComponentInstance("wasi:cli/terminal-stdin@0.3.3") {
  exportType("terminal-input", addSharedResourceType<TerminalInput>(InputType));
  addHostFunc("get-terminal-stdin", std::make_unique<GetTerminalInput>(Env, 0));
}

TerminalStdoutInstance::TerminalStdoutInstance(
    WasiComponent::Env &Env,
    const Runtime::Instance::Component::ResourceTypeInstance *OutputType)
    : ComponentInstance("wasi:cli/terminal-stdout@0.3.3") {
  exportType("terminal-output",
             addSharedResourceType<TerminalOutput>(OutputType));
  addHostFunc("get-terminal-stdout",
              std::make_unique<GetTerminalOutput>(Env, 1));
}

TerminalStderrInstance::TerminalStderrInstance(
    WasiComponent::Env &Env,
    const Runtime::Instance::Component::ResourceTypeInstance *OutputType)
    : ComponentInstance("wasi:cli/terminal-stderr@0.3.3") {
  exportType("terminal-output",
             addSharedResourceType<TerminalOutput>(OutputType));
  addHostFunc("get-terminal-stderr",
              std::make_unique<GetTerminalOutput>(Env, 2));
}

std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newCliInstances(WasiComponent::Env &Env) {
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>> Out;
  auto Input = std::make_unique<TerminalInputInstance>();
  auto Output = std::make_unique<TerminalOutputInstance>();
  const auto *InputType = Input->findTypeResource("terminal-input");
  const auto *OutputType = Output->findTypeResource("terminal-output");
  Out.push_back(std::move(Input));
  Out.push_back(std::move(Output));
  Out.push_back(std::make_unique<CliTypesInstance>());
  Out.push_back(std::make_unique<EnvironmentInstance>(Env));
  Out.push_back(std::make_unique<ExitInstance>(Env));
  Out.push_back(std::make_unique<StdinInstance>(Env));
  Out.push_back(std::make_unique<StdoutInstance>(Env));
  Out.push_back(std::make_unique<StderrInstance>(Env));
  Out.push_back(std::make_unique<TerminalStdinInstance>(Env, InputType));
  Out.push_back(std::make_unique<TerminalStdoutInstance>(Env, OutputType));
  Out.push_back(std::make_unique<TerminalStderrInstance>(Env, OutputType));
  return Out;
}

} // namespace WasiP3
} // namespace Host
} // namespace WasmEdge
