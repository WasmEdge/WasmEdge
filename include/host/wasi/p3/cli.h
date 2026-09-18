// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/host/wasi/p3/cli.h - wasi:cli host -----------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the host component instances of `wasi:cli@0.3.3`.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/component_valtype.h"
#include "common/errcode.h"
#include "common/expected.h"
#include "host/wasi/component/cli.h"
#include "host/wasi/environ.h"
#include "runtime/component/callingframe.h"
#include "runtime/component/hostfunc.h"
#include "runtime/component/wit.h"
#include "runtime/instance/component/component.h"
#include "runtime/instance/component/resource.h"

#include <cstdint>
#include <memory>
#include <tuple>
#include <vector>

namespace WasmEdge {
namespace Host {
namespace WasiP3 {

/// `wasi:cli/types@0.3.3` `error-code`
enum class CliErrorCode : uint32_t { Io, IllegalByteSequence, Pipe };

} // namespace WasiP3
} // namespace Host

namespace Runtime {
namespace Component {

template <>
struct Wit<Host::WasiP3::CliErrorCode> : WitEnum<Host::WasiP3::CliErrorCode> {
  static constexpr const char *Labels[] = {"io", "illegal-byte-sequence",
                                           "pipe"};
};

} // namespace Component
} // namespace Runtime

namespace Host {
namespace WasiP3 {

/// `stdin.read-via-stream`
class StdinReadViaStream
    : public WasiComponent::CliFunction<StdinReadViaStream> {
public:
  StdinReadViaStream(WASI::Environ &HostEnv) noexcept : CliFunction(HostEnv) {}
  void declare(const Runtime::Component::TypeMinter &Mint) noexcept override;
  Expect<std::tuple<Runtime::Component::Stream<uint8_t>,
                    Runtime::Component::Future<
                        Expected<Runtime::Component::WitUnit, CliErrorCode>>>>
  body(const Runtime::Component::CallingFrame &Frame);

private:
  ComponentValType ResultType;
};

/// `stdout.write-via-stream`
class StdoutWriteViaStream
    : public WasiComponent::CliFunction<StdoutWriteViaStream> {
public:
  static constexpr const char *ParamNames[] = {"data"};
  StdoutWriteViaStream(WASI::Environ &HostEnv) noexcept
      : CliFunction(HostEnv) {}
  void declare(const Runtime::Component::TypeMinter &Mint) noexcept override;
  Expect<Runtime::Component::Future<
      Expected<Runtime::Component::WitUnit, CliErrorCode>>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Stream<uint8_t> Data);

private:
  ComponentValType ResultType;
};

/// `stderr.write-via-stream`
class StderrWriteViaStream
    : public WasiComponent::CliFunction<StderrWriteViaStream> {
public:
  static constexpr const char *ParamNames[] = {"data"};
  StderrWriteViaStream(WASI::Environ &HostEnv) noexcept
      : CliFunction(HostEnv) {}
  void declare(const Runtime::Component::TypeMinter &Mint) noexcept override;
  Expect<Runtime::Component::Future<
      Expected<Runtime::Component::WitUnit, CliErrorCode>>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Stream<uint8_t> Data);

private:
  ComponentValType ResultType;
};

/// `wasi:cli/environment@0.3.3`
class EnvironmentInstance : public Runtime::Instance::ComponentInstance {
public:
  EnvironmentInstance(WASI::Environ &HostEnv);
};

/// `wasi:cli/exit@0.3.3`
class ExitInstance : public Runtime::Instance::ComponentInstance {
public:
  ExitInstance(WASI::Environ &HostEnv);
};

/// `wasi:cli/types@0.3.3`: type-only.
class CliTypesInstance : public Runtime::Instance::ComponentInstance {
public:
  CliTypesInstance();
};

/// `wasi:cli/stdin@0.3.3`
class StdinInstance : public Runtime::Instance::ComponentInstance {
public:
  StdinInstance(WASI::Environ &HostEnv);
};

/// `wasi:cli/stdout@0.3.3`
class StdoutInstance : public Runtime::Instance::ComponentInstance {
public:
  StdoutInstance(WASI::Environ &HostEnv);
};

/// `wasi:cli/stderr@0.3.3`
class StderrInstance : public Runtime::Instance::ComponentInstance {
public:
  StderrInstance(WASI::Environ &HostEnv);
};

/// `wasi:cli/terminal-input@0.3.3`: the resource type only.
class TerminalInputInstance : public Runtime::Instance::ComponentInstance {
public:
  TerminalInputInstance();
};

/// `wasi:cli/terminal-output@0.3.3`: the resource type only.
class TerminalOutputInstance : public Runtime::Instance::ComponentInstance {
public:
  TerminalOutputInstance();
};

/// `wasi:cli/terminal-stdin@0.3.3`
class TerminalStdinInstance : public Runtime::Instance::ComponentInstance {
public:
  TerminalStdinInstance(
      WASI::Environ &HostEnv,
      const Runtime::Instance::Component::ResourceTypeInstance *InputType);
};

/// `wasi:cli/terminal-stdout@0.3.3`
class TerminalStdoutInstance : public Runtime::Instance::ComponentInstance {
public:
  TerminalStdoutInstance(
      WASI::Environ &HostEnv,
      const Runtime::Instance::Component::ResourceTypeInstance *OutputType);
};

/// `wasi:cli/terminal-stderr@0.3.3`
class TerminalStderrInstance : public Runtime::Instance::ComponentInstance {
public:
  TerminalStderrInstance(
      WASI::Environ &HostEnv,
      const Runtime::Instance::Component::ResourceTypeInstance *OutputType);
};

/// The eleven instances of `wasi:cli@0.3.3`, the resource types first.
std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newCliInstances(WASI::Environ &HostEnv);

} // namespace WasiP3
} // namespace Host
} // namespace WasmEdge
