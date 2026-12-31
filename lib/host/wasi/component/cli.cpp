// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "host/wasi/component/cli.h"

#include "host/wasi/component/node.h"

namespace WasmEdge {
namespace Host {
namespace WasiComponent {

namespace {

// Whether the standard stream Fd of Env is attached to a terminal.
bool isTerminalFd(const WASI::Environ &Env, __wasi_fd_t Fd) noexcept {
  auto Node = Env.getNodeOrNull(Fd);
  return Node && isTerminal(*Node);
}

} // namespace

Expect<std::vector<std::tuple<std::string, std::string>>>
GetEnvironment::body(const Runtime::Component::CallingFrame &) {
  std::vector<std::tuple<std::string, std::string>> Out;
  for (const auto &Entry : Env.getEnvironVariables()) {
    const auto Equal = Entry.find('=');
    if (Equal == std::string::npos) {
      Out.emplace_back(Entry, std::string());
    } else {
      Out.emplace_back(Entry.substr(0, Equal), Entry.substr(Equal + 1));
    }
  }
  return Out;
}

Expect<std::vector<std::string>>
GetArguments::body(const Runtime::Component::CallingFrame &) {
  return Env.getArguments();
}

Expect<std::optional<std::string>>
GetInitialCwd::body(const Runtime::Component::CallingFrame &) {
  return std::optional<std::string>();
}

Expect<void> Exit::body(
    const Runtime::Component::CallingFrame &,
    Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit> Status) {
  Env.procExit(Status.has_value() ? 0 : 1);
  return Unexpect(ErrCode::Value::Terminated);
}

Expect<void> ExitWithCode::body(const Runtime::Component::CallingFrame &,
                                uint8_t StatusCode) {
  Env.procExit(StatusCode);
  return Unexpect(ErrCode::Value::Terminated);
}

Expect<std::optional<Runtime::Component::Own<TerminalInput>>>
GetTerminalStdin::body(const Runtime::Component::CallingFrame &) {
  if (!isTerminalFd(Env, 0)) {
    return std::optional<Runtime::Component::Own<TerminalInput>>();
  }
  return std::optional<Runtime::Component::Own<TerminalInput>>(
      Runtime::Component::Own<TerminalInput>{1});
}

Expect<std::optional<Runtime::Component::Own<TerminalOutput>>>
GetTerminalStdout::body(const Runtime::Component::CallingFrame &) {
  if (!isTerminalFd(Env, 1)) {
    return std::optional<Runtime::Component::Own<TerminalOutput>>();
  }
  return std::optional<Runtime::Component::Own<TerminalOutput>>(
      Runtime::Component::Own<TerminalOutput>{1});
}

Expect<std::optional<Runtime::Component::Own<TerminalOutput>>>
GetTerminalStderr::body(const Runtime::Component::CallingFrame &) {
  if (!isTerminalFd(Env, 2)) {
    return std::optional<Runtime::Component::Own<TerminalOutput>>();
  }
  return std::optional<Runtime::Component::Own<TerminalOutput>>(
      Runtime::Component::Own<TerminalOutput>{1});
}

} // namespace WasiComponent
} // namespace Host
} // namespace WasmEdge
