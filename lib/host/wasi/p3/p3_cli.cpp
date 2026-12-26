// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/component_valtype.h"
#include "executor/component/executor.h"
#include "host/wasi/component/node.h"
#include "host/wasi/p3/cli.h"
#include "host/wasi/p3/future.h"
#include "system/poll.h"

#include <algorithm>
#include <array>
#include <cstdint>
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

// The room of the read the guest waits in on the stream of the writer
// handle HandleIdx: none when no read waits, zero for an empty read.
std::optional<uint32_t>
getReaderRoom(const Runtime::Component::CallingFrame &Frame,
              uint32_t HandleIdx) noexcept {
  const auto *End =
      Frame.getInstance()->getRoot()->findHostStreamHandle(HandleIdx);
  if (End == nullptr) {
    return std::nullopt;
  }
  const auto *Reader = End->Stream->getPeer(End->Role);
  if (Reader == nullptr ||
      !Reader->isPending(
          Runtime::Instance::Component::StreamInstance::Role::Reader)) {
    return std::nullopt;
  }
  return Reader
      ->getBuffer(Runtime::Instance::Component::StreamInstance::Role::Reader)
      .getRemaining();
}

// Write what the guest sends through Data to Node from a host task: the
// future of the result.
Runtime::Component::Future<Expected<Runtime::Component::WitUnit, CliErrorCode>>
writeViaStream(Runtime::Component::CallingFrame &Frame,
               std::shared_ptr<WASI::VINode> Node,
               Runtime::Component::Stream<uint8_t> Data,
               const ComponentValType &ResultType) {
  const uint32_t DataIdx = Data.HandleIdx;
  const auto Result =
      Frame.getExecutor().newHostStream(Frame, true, ResultType);
  const uint32_t ResultIdx = Result.first;
  Frame.spawn([Node, DataIdx, ResultIdx](
                  Runtime::Component::CallingFrame &Spawned) -> Expect<void> {
    CliErrorCode Failure = CliErrorCode::Io;
    EXPECTED_TRY(
        const bool IsFailed,
        consumeStream(
            Spawned, DataIdx, [&Node, &Failure](Span<const uint8_t> Bytes) {
              if (!Node) {
                return false;
              }
              if (auto Res = WasiComponent::writeAll(*Node, Bytes); !Res) {
                Failure = getError(Res.error());
                return false;
              }
              return true;
            }));
    return writeFuture<Expected<Runtime::Component::WitUnit, CliErrorCode>>(
        Spawned, ResultIdx,
        IsFailed ? Expected<Runtime::Component::WitUnit, CliErrorCode>(
                       Unexpected<CliErrorCode>(Failure))
                 : Expected<Runtime::Component::WitUnit, CliErrorCode>(
                       Runtime::Component::WitUnit{}));
  });
  return Runtime::Component::Future<
      Expected<Runtime::Component::WitUnit, CliErrorCode>>{Result.second};
}

} // namespace

void StdinReadViaStream::declare(
    const Runtime::Component::TypeMinter &Mint) noexcept {
  HostFunction::declare(Mint);
  ResultType = Runtime::Component::Wit<
      Expected<Runtime::Component::WitUnit, CliErrorCode>>::type(Mint);
}

Expect<std::tuple<Runtime::Component::Stream<uint8_t>,
                  Runtime::Component::Future<
                      Expected<Runtime::Component::WitUnit, CliErrorCode>>>>
StdinReadViaStream::body(Runtime::Component::CallingFrame &Frame) {
  auto Node = Env.getNodeOrNull(0);
  const auto Data = Frame.getExecutor().newHostStream(
      Frame, false, ComponentValType(ComponentTypeCode::U8));
  const auto Result =
      Frame.getExecutor().newHostStream(Frame, true, ResultType);
  const uint32_t DataIdx = Data.first;
  const uint32_t ResultIdx = Result.first;
  std::tuple<Runtime::Component::Stream<uint8_t>,
             Runtime::Component::Future<
                 Expected<Runtime::Component::WitUnit, CliErrorCode>>>
      Ends{Runtime::Component::Stream<uint8_t>{Data.second},
           Runtime::Component::Future<
               Expected<Runtime::Component::WitUnit, CliErrorCode>>{
               Result.second}};
  if (!Node) {
    Frame.getExecutor().dropStreamHandle(Frame, DataIdx);
    spawnFutureWrite<Expected<Runtime::Component::WitUnit, CliErrorCode>>(
        Frame, ResultIdx, Unexpected<CliErrorCode>(CliErrorCode::Io));
    return Ends;
  }
  Frame.spawn([Node, DataIdx, ResultIdx](
                  Runtime::Component::CallingFrame &Spawned) -> Expect<void> {
    std::vector<uint8_t> Buffer(65536);
    Expected<Runtime::Component::WitUnit, CliErrorCode> Status{
        Runtime::Component::WitUnit{}};
    const auto IsReaderGone = [&Spawned, DataIdx]() {
      return isPeerGone(Spawned, DataIdx);
    };
    while (true) {
      // An empty write waits for a read of the guest: input is taken only
      // for a read that waits, so a stream the guest drops loses none.
      EXPECTED_TRY(auto Outcome, Spawned.getExecutor().writeStream(
                                     Spawned, DataIdx, Span<const uint8_t>()));
      if (Outcome !=
          Runtime::Instance::Component::StreamInstance::CopyResult::Completed) {
        break;
      }
      EXPECTED_TRY(WasiComponent::waitReady(Spawned, *Node, false, std::nullopt,
                                            IsReaderGone));
      if (IsReaderGone()) {
        break;
      }
      // The read may be gone after the wait, and another stream may have
      // taken what woke this one.
      const auto Room = getReaderRoom(Spawned, DataIdx);
      if (!Room.has_value() || !WasiComponent::isReady(*Node, false)) {
        continue;
      }
      // An empty read asks whether input is there: a chunk read ahead of
      // the next read answers it.
      const size_t Limit = *Room == 0 ? Buffer.size() : *Room;
      std::array<Span<uint8_t>, 1> IOVs{
          Span<uint8_t>(Buffer).first(std::min(Limit, Buffer.size()))};
      __wasi_size_t Count = 0;
      if (auto Res = Node->fdRead(IOVs, Count); !Res) {
        if (WasiComponent::isPending(Res.error())) {
          continue;
        }
        Status = Unexpected<CliErrorCode>(getError(Res.error()));
        break;
      }
      if (Count == 0) {
        break;
      }
      EXPECTED_TRY(Outcome, Spawned.getExecutor().writeStream(
                                Spawned, DataIdx,
                                Span<const uint8_t>(Buffer.data(), Count)));
      if (Outcome !=
          Runtime::Instance::Component::StreamInstance::CopyResult::Completed) {
        break;
      }
    }
    Spawned.getExecutor().dropStreamHandle(Spawned, DataIdx);
    return writeFuture<Expected<Runtime::Component::WitUnit, CliErrorCode>>(
        Spawned, ResultIdx, std::move(Status));
  });
  return Ends;
}

void StdoutWriteViaStream::declare(
    const Runtime::Component::TypeMinter &Mint) noexcept {
  HostFunction::declare(Mint);
  ResultType = Runtime::Component::Wit<
      Expected<Runtime::Component::WitUnit, CliErrorCode>>::type(Mint);
}

Expect<Runtime::Component::Future<
    Expected<Runtime::Component::WitUnit, CliErrorCode>>>
StdoutWriteViaStream::body(Runtime::Component::CallingFrame &Frame,
                           Runtime::Component::Stream<uint8_t> Data) {
  return writeViaStream(Frame, Env.getNodeOrNull(1), Data, ResultType);
}

void StderrWriteViaStream::declare(
    const Runtime::Component::TypeMinter &Mint) noexcept {
  HostFunction::declare(Mint);
  ResultType = Runtime::Component::Wit<
      Expected<Runtime::Component::WitUnit, CliErrorCode>>::type(Mint);
}

Expect<Runtime::Component::Future<
    Expected<Runtime::Component::WitUnit, CliErrorCode>>>
StderrWriteViaStream::body(Runtime::Component::CallingFrame &Frame,
                           Runtime::Component::Stream<uint8_t> Data) {
  return writeViaStream(Frame, Env.getNodeOrNull(2), Data, ResultType);
}

EnvironmentInstance::EnvironmentInstance(WASI::Environ &HostEnv)
    : ComponentInstance("wasi:cli/environment@0.3.3") {
  addHostFunc("get-environment",
              std::make_unique<WasiComponent::GetEnvironment>(HostEnv));
  addHostFunc("get-arguments",
              std::make_unique<WasiComponent::GetArguments>(HostEnv));
  addHostFunc("get-initial-cwd",
              std::make_unique<WasiComponent::GetInitialCwd>());
}

ExitInstance::ExitInstance(WASI::Environ &HostEnv)
    : ComponentInstance("wasi:cli/exit@0.3.3") {
  addHostFunc("exit", std::make_unique<WasiComponent::Exit>(HostEnv));
  addHostFunc("exit-with-code",
              std::make_unique<WasiComponent::ExitWithCode>(HostEnv));
}

CliTypesInstance::CliTypesInstance()
    : ComponentInstance("wasi:cli/types@0.3.3") {
  exportType("error-code",
             Runtime::Component::Wit<CliErrorCode>::type(getTypeMinter())
                 .getTypeIndex());
}

StdinInstance::StdinInstance(WASI::Environ &HostEnv)
    : ComponentInstance("wasi:cli/stdin@0.3.3") {
  exportType("error-code",
             Runtime::Component::Wit<CliErrorCode>::type(getTypeMinter())
                 .getTypeIndex());
  addHostFunc("read-via-stream", std::make_unique<StdinReadViaStream>(HostEnv));
}

StdoutInstance::StdoutInstance(WASI::Environ &HostEnv)
    : ComponentInstance("wasi:cli/stdout@0.3.3") {
  exportType("error-code",
             Runtime::Component::Wit<CliErrorCode>::type(getTypeMinter())
                 .getTypeIndex());
  addHostFunc("write-via-stream",
              std::make_unique<StdoutWriteViaStream>(HostEnv));
}

StderrInstance::StderrInstance(WASI::Environ &HostEnv)
    : ComponentInstance("wasi:cli/stderr@0.3.3") {
  exportType("error-code",
             Runtime::Component::Wit<CliErrorCode>::type(getTypeMinter())
                 .getTypeIndex());
  addHostFunc("write-via-stream",
              std::make_unique<StderrWriteViaStream>(HostEnv));
}

TerminalInputInstance::TerminalInputInstance()
    : ComponentInstance("wasi:cli/terminal-input@0.3.3") {
  exportType(
      "terminal-input",
      addHostResourceType<WasiComponent::TerminalInput>([](uint64_t) {}));
}

TerminalOutputInstance::TerminalOutputInstance()
    : ComponentInstance("wasi:cli/terminal-output@0.3.3") {
  exportType(
      "terminal-output",
      addHostResourceType<WasiComponent::TerminalOutput>([](uint64_t) {}));
}

TerminalStdinInstance::TerminalStdinInstance(
    WASI::Environ &HostEnv,
    const Runtime::Instance::Component::ResourceTypeInstance *InputType)
    : ComponentInstance("wasi:cli/terminal-stdin@0.3.3") {
  exportType("terminal-input",
             addSharedResourceType<WasiComponent::TerminalInput>(InputType));
  addHostFunc("get-terminal-stdin",
              std::make_unique<WasiComponent::GetTerminalStdin>(HostEnv));
}

TerminalStdoutInstance::TerminalStdoutInstance(
    WASI::Environ &HostEnv,
    const Runtime::Instance::Component::ResourceTypeInstance *OutputType)
    : ComponentInstance("wasi:cli/terminal-stdout@0.3.3") {
  exportType("terminal-output",
             addSharedResourceType<WasiComponent::TerminalOutput>(OutputType));
  addHostFunc("get-terminal-stdout",
              std::make_unique<WasiComponent::GetTerminalStdout>(HostEnv));
}

TerminalStderrInstance::TerminalStderrInstance(
    WASI::Environ &HostEnv,
    const Runtime::Instance::Component::ResourceTypeInstance *OutputType)
    : ComponentInstance("wasi:cli/terminal-stderr@0.3.3") {
  exportType("terminal-output",
             addSharedResourceType<WasiComponent::TerminalOutput>(OutputType));
  addHostFunc("get-terminal-stderr",
              std::make_unique<WasiComponent::GetTerminalStderr>(HostEnv));
}

std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newCliInstances(WASI::Environ &HostEnv) {
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>> Out;
  auto Input = std::make_unique<TerminalInputInstance>();
  auto Output = std::make_unique<TerminalOutputInstance>();
  const auto *InputType = Input->findTypeResource("terminal-input");
  const auto *OutputType = Output->findTypeResource("terminal-output");
  Out.push_back(std::move(Input));
  Out.push_back(std::move(Output));
  Out.push_back(std::make_unique<CliTypesInstance>());
  Out.push_back(std::make_unique<EnvironmentInstance>(HostEnv));
  Out.push_back(std::make_unique<ExitInstance>(HostEnv));
  Out.push_back(std::make_unique<StdinInstance>(HostEnv));
  Out.push_back(std::make_unique<StdoutInstance>(HostEnv));
  Out.push_back(std::make_unique<StderrInstance>(HostEnv));
  Out.push_back(std::make_unique<TerminalStdinInstance>(HostEnv, InputType));
  Out.push_back(std::make_unique<TerminalStdoutInstance>(HostEnv, OutputType));
  Out.push_back(std::make_unique<TerminalStderrInstance>(HostEnv, OutputType));
  return Out;
}

} // namespace WasiP3
} // namespace Host
} // namespace WasmEdge
