// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "host/wasi/p2/cli.h"

#include <memory>
#include <utility>

namespace WasmEdge {
namespace Host {
namespace WasiP2 {

Expect<Runtime::Component::Own<InputStream>>
GetStdin::body(const Runtime::Component::CallingFrame &) {
  auto Stream = std::make_unique<NodeInputStream>(Io.getEnv().getNodeOrNull(0),
                                                  InputKind::Fd);
  return Runtime::Component::Own<InputStream>{
      Io.getInputs().add(std::move(Stream))};
}

Expect<Runtime::Component::Own<OutputStream>>
GetStdout::body(const Runtime::Component::CallingFrame &) {
  auto Stream = std::make_unique<NodeOutputStream>(Io.getEnv().getNodeOrNull(1),
                                                   OutputKind::Fd);
  return Runtime::Component::Own<OutputStream>{
      Io.getOutputs().add(std::move(Stream))};
}

Expect<Runtime::Component::Own<OutputStream>>
GetStderr::body(const Runtime::Component::CallingFrame &) {
  auto Stream = std::make_unique<NodeOutputStream>(Io.getEnv().getNodeOrNull(2),
                                                   OutputKind::Fd);
  return Runtime::Component::Own<OutputStream>{
      Io.getOutputs().add(std::move(Stream))};
}

EnvironmentInstance::EnvironmentInstance(WASI::Environ &HostEnv)
    : ComponentInstance("wasi:cli/environment@0.2.12") {
  addHostFunc("get-environment",
              std::make_unique<WasiComponent::GetEnvironment>(HostEnv));
  addHostFunc("get-arguments",
              std::make_unique<WasiComponent::GetArguments>(HostEnv));
  addHostFunc("initial-cwd", std::make_unique<WasiComponent::GetInitialCwd>());
}

ExitInstance::ExitInstance(WASI::Environ &HostEnv)
    : ComponentInstance("wasi:cli/exit@0.2.12") {
  addHostFunc("exit", std::make_unique<WasiComponent::Exit>(HostEnv));
  addHostFunc("exit-with-code",
              std::make_unique<WasiComponent::ExitWithCode>(HostEnv));
}

StdinInstance::StdinInstance(IoHost &HostIo)
    : ComponentInstance("wasi:cli/stdin@0.2.12") {
  exportType("input-stream",
             addSharedResourceType<InputStream>(HostIo.InputType));
  addHostFunc("get-stdin", std::make_unique<GetStdin>(HostIo));
}

StdoutInstance::StdoutInstance(IoHost &HostIo)
    : ComponentInstance("wasi:cli/stdout@0.2.12") {
  exportType("output-stream",
             addSharedResourceType<OutputStream>(HostIo.OutputType));
  addHostFunc("get-stdout", std::make_unique<GetStdout>(HostIo));
}

StderrInstance::StderrInstance(IoHost &HostIo)
    : ComponentInstance("wasi:cli/stderr@0.2.12") {
  exportType("output-stream",
             addSharedResourceType<OutputStream>(HostIo.OutputType));
  addHostFunc("get-stderr", std::make_unique<GetStderr>(HostIo));
}

TerminalInputInstance::TerminalInputInstance()
    : ComponentInstance("wasi:cli/terminal-input@0.2.12") {
  exportType(
      "terminal-input",
      addHostResourceType<WasiComponent::TerminalInput>([](uint64_t) {}));
}

TerminalOutputInstance::TerminalOutputInstance()
    : ComponentInstance("wasi:cli/terminal-output@0.2.12") {
  exportType(
      "terminal-output",
      addHostResourceType<WasiComponent::TerminalOutput>([](uint64_t) {}));
}

TerminalStdinInstance::TerminalStdinInstance(
    WASI::Environ &HostEnv,
    const Runtime::Instance::Component::ResourceTypeInstance *InputType)
    : ComponentInstance("wasi:cli/terminal-stdin@0.2.12") {
  exportType("terminal-input",
             addSharedResourceType<WasiComponent::TerminalInput>(InputType));
  addHostFunc("get-terminal-stdin",
              std::make_unique<WasiComponent::GetTerminalStdin>(HostEnv));
}

TerminalStdoutInstance::TerminalStdoutInstance(
    WASI::Environ &HostEnv,
    const Runtime::Instance::Component::ResourceTypeInstance *OutputType)
    : ComponentInstance("wasi:cli/terminal-stdout@0.2.12") {
  exportType("terminal-output",
             addSharedResourceType<WasiComponent::TerminalOutput>(OutputType));
  addHostFunc("get-terminal-stdout",
              std::make_unique<WasiComponent::GetTerminalStdout>(HostEnv));
}

TerminalStderrInstance::TerminalStderrInstance(
    WASI::Environ &HostEnv,
    const Runtime::Instance::Component::ResourceTypeInstance *OutputType)
    : ComponentInstance("wasi:cli/terminal-stderr@0.2.12") {
  exportType("terminal-output",
             addSharedResourceType<WasiComponent::TerminalOutput>(OutputType));
  addHostFunc("get-terminal-stderr",
              std::make_unique<WasiComponent::GetTerminalStderr>(HostEnv));
}

std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newCliInstances(WASI::Environ &HostEnv, IoHost &HostIo) {
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>> Out;
  auto Input = std::make_unique<TerminalInputInstance>();
  auto Output = std::make_unique<TerminalOutputInstance>();
  const auto *InputType = Input->findTypeResource("terminal-input");
  const auto *OutputType = Output->findTypeResource("terminal-output");
  Out.push_back(std::move(Input));
  Out.push_back(std::move(Output));
  Out.push_back(std::make_unique<EnvironmentInstance>(HostEnv));
  Out.push_back(std::make_unique<ExitInstance>(HostEnv));
  Out.push_back(std::make_unique<StdinInstance>(HostIo));
  Out.push_back(std::make_unique<StdoutInstance>(HostIo));
  Out.push_back(std::make_unique<StderrInstance>(HostIo));
  Out.push_back(std::make_unique<TerminalStdinInstance>(HostEnv, InputType));
  Out.push_back(std::make_unique<TerminalStdoutInstance>(HostEnv, OutputType));
  Out.push_back(std::make_unique<TerminalStderrInstance>(HostEnv, OutputType));
  return Out;
}

} // namespace WasiP2
} // namespace Host
} // namespace WasmEdge
