// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/host/wasi/p2/cli.h - wasi:cli host -----------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the host component instances of `wasi:cli@0.2.12`.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/errcode.h"
#include "host/wasi/component/cli.h"
#include "host/wasi/environ.h"
#include "host/wasi/p2/io.h"
#include "runtime/component/callingframe.h"
#include "runtime/component/hostfunc.h"
#include "runtime/instance/component/component.h"
#include "runtime/instance/component/resource.h"

#include <memory>
#include <vector>

namespace WasmEdge {
namespace Host {
namespace WasiP2 {

/// `stdin.get-stdin: func() -> input-stream`
class GetStdin : public IoFunction<GetStdin> {
public:
  GetStdin(IoHost &HostIo) noexcept : IoFunction(HostIo) {}
  Expect<Runtime::Component::Own<InputStream>>
  body(const Runtime::Component::CallingFrame &Frame);
};

/// `stdout.get-stdout: func() -> output-stream`
class GetStdout : public IoFunction<GetStdout> {
public:
  GetStdout(IoHost &HostIo) noexcept : IoFunction(HostIo) {}
  Expect<Runtime::Component::Own<OutputStream>>
  body(const Runtime::Component::CallingFrame &Frame);
};

/// `stderr.get-stderr: func() -> output-stream`
class GetStderr : public IoFunction<GetStderr> {
public:
  GetStderr(IoHost &HostIo) noexcept : IoFunction(HostIo) {}
  Expect<Runtime::Component::Own<OutputStream>>
  body(const Runtime::Component::CallingFrame &Frame);
};

/// `wasi:cli/environment@0.2.12`
class EnvironmentInstance : public Runtime::Instance::ComponentInstance {
public:
  EnvironmentInstance(WASI::Environ &HostEnv);
};

/// `wasi:cli/exit@0.2.12`
class ExitInstance : public Runtime::Instance::ComponentInstance {
public:
  ExitInstance(WASI::Environ &HostEnv);
};

/// `wasi:cli/stdin@0.2.12`
class StdinInstance : public Runtime::Instance::ComponentInstance {
public:
  StdinInstance(IoHost &HostIo);
};

/// `wasi:cli/stdout@0.2.12`
class StdoutInstance : public Runtime::Instance::ComponentInstance {
public:
  StdoutInstance(IoHost &HostIo);
};

/// `wasi:cli/stderr@0.2.12`
class StderrInstance : public Runtime::Instance::ComponentInstance {
public:
  StderrInstance(IoHost &HostIo);
};

/// `wasi:cli/terminal-input@0.2.12`: the resource type only.
class TerminalInputInstance : public Runtime::Instance::ComponentInstance {
public:
  TerminalInputInstance();
};

/// `wasi:cli/terminal-output@0.2.12`: the resource type only.
class TerminalOutputInstance : public Runtime::Instance::ComponentInstance {
public:
  TerminalOutputInstance();
};

/// `wasi:cli/terminal-stdin@0.2.12`
class TerminalStdinInstance : public Runtime::Instance::ComponentInstance {
public:
  TerminalStdinInstance(
      WASI::Environ &HostEnv,
      const Runtime::Instance::Component::ResourceTypeInstance *InputType);
};

/// `wasi:cli/terminal-stdout@0.2.12`
class TerminalStdoutInstance : public Runtime::Instance::ComponentInstance {
public:
  TerminalStdoutInstance(
      WASI::Environ &HostEnv,
      const Runtime::Instance::Component::ResourceTypeInstance *OutputType);
};

/// `wasi:cli/terminal-stderr@0.2.12`
class TerminalStderrInstance : public Runtime::Instance::ComponentInstance {
public:
  TerminalStderrInstance(
      WASI::Environ &HostEnv,
      const Runtime::Instance::Component::ResourceTypeInstance *OutputType);
};

/// The ten instances of `wasi:cli@0.2.12`, the resource types first.
std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newCliInstances(WASI::Environ &HostEnv, IoHost &HostIo);

} // namespace WasiP2
} // namespace Host
} // namespace WasmEdge
