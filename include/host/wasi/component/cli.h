// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/host/wasi/component/cli.h - Shared cli functions ---------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains what the 0.2 and 0.3 hosts of `wasi:cli` share.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/errcode.h"
#include "common/expected.h"
#include "host/wasi/environ.h"
#include "runtime/component/callingframe.h"
#include "runtime/component/hostfunc.h"
#include "runtime/component/wit.h"

#include <cstdint>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

namespace WasmEdge {
namespace Host {
namespace WasiComponent {

/// The `terminal-input` and `terminal-output` resources carry no state.
struct TerminalInput {};
struct TerminalOutput {};

/// The base of the `wasi:cli` functions over the environment.
template <typename T>
class CliFunction : public Runtime::Component::HostFunction<T> {
public:
  CliFunction(WASI::Environ &HostEnv) noexcept : Env(HostEnv) {}

protected:
  WASI::Environ &Env;
};

/// `environment.get-environment: func() -> list<tuple<string, string>>`
class GetEnvironment : public CliFunction<GetEnvironment> {
public:
  GetEnvironment(WASI::Environ &HostEnv) noexcept : CliFunction(HostEnv) {}
  Expect<std::vector<std::tuple<std::string, std::string>>>
  body(const Runtime::Component::CallingFrame &Frame);
};

/// `environment.get-arguments: func() -> list<string>`
class GetArguments : public CliFunction<GetArguments> {
public:
  GetArguments(WASI::Environ &HostEnv) noexcept : CliFunction(HostEnv) {}
  Expect<std::vector<std::string>>
  body(const Runtime::Component::CallingFrame &Frame);
};

/// `environment.get-initial-cwd: func() -> option<string>`
class GetInitialCwd : public Runtime::Component::HostFunction<GetInitialCwd> {
public:
  Expect<std::optional<std::string>>
  body(const Runtime::Component::CallingFrame &Frame);
};

/// `exit.exit: func(status: result)`
class Exit : public CliFunction<Exit> {
public:
  static constexpr const char *ParamNames[] = {"status"};
  Exit(WASI::Environ &HostEnv) noexcept : CliFunction(HostEnv) {}
  Expect<void>
  body(const Runtime::Component::CallingFrame &Frame,
       Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>
           Status);
};

/// `exit.exit-with-code: func(status-code: u8)`
class ExitWithCode : public CliFunction<ExitWithCode> {
public:
  static constexpr const char *ParamNames[] = {"status-code"};
  ExitWithCode(WASI::Environ &HostEnv) noexcept : CliFunction(HostEnv) {}
  Expect<void> body(const Runtime::Component::CallingFrame &Frame,
                    uint8_t StatusCode);
};

/// `terminal-stdin.get-terminal-stdin: func() -> option<terminal-input>`
class GetTerminalStdin : public CliFunction<GetTerminalStdin> {
public:
  GetTerminalStdin(WASI::Environ &HostEnv) noexcept : CliFunction(HostEnv) {}
  Expect<std::optional<Runtime::Component::Own<TerminalInput>>>
  body(const Runtime::Component::CallingFrame &Frame);
};

/// `terminal-stdout.get-terminal-stdout: func() -> option<terminal-output>`
class GetTerminalStdout : public CliFunction<GetTerminalStdout> {
public:
  GetTerminalStdout(WASI::Environ &HostEnv) noexcept : CliFunction(HostEnv) {}
  Expect<std::optional<Runtime::Component::Own<TerminalOutput>>>
  body(const Runtime::Component::CallingFrame &Frame);
};

/// `terminal-stderr.get-terminal-stderr: func() -> option<terminal-output>`
class GetTerminalStderr : public CliFunction<GetTerminalStderr> {
public:
  GetTerminalStderr(WASI::Environ &HostEnv) noexcept : CliFunction(HostEnv) {}
  Expect<std::optional<Runtime::Component::Own<TerminalOutput>>>
  body(const Runtime::Component::CallingFrame &Frame);
};

} // namespace WasiComponent
} // namespace Host
} // namespace WasmEdge
