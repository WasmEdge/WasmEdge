// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/host/wasi/component/hosts.h - WASI host components -------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the built-in WASI 0.2 and 0.3 host components.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "host/wasi/environ.h"
#include "runtime/instance/component/component.h"

#include <memory>
#include <vector>

namespace WasmEdge {
namespace Host {

// The hosts are only named here: a source that needs the environment alone
// does not compile the function classes of their headers.
namespace WasiP2 {
class IoHost;
struct SocketsHost;
struct HttpHost;
} // namespace WasiP2

namespace WasiP3 {
struct HttpHost;
} // namespace WasiP3

namespace WasiComponent {

/// The shared state behind the built-in WASI component instances.
class WasiHosts : public Runtime::Instance::ComponentInstance {
public:
  WasiHosts() noexcept;
  ~WasiHosts() noexcept override;

  WASI::Environ &getEnv() noexcept { return Env; }
  WasiP2::HttpHost &getHttpP2() noexcept { return *HttpP2; }
  WasiP3::HttpHost &getHttpP3() noexcept { return *HttpP3; }

  /// One component instance per WASI 0.2 and 0.3 interface over this state.
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
  newInstances();

private:
  WASI::Environ Env;
  std::unique_ptr<WasiP2::IoHost> Io;
  std::unique_ptr<WasiP2::SocketsHost> Sockets;
  std::unique_ptr<WasiP2::HttpHost> HttpP2;
  std::unique_ptr<WasiP3::HttpHost> HttpP3;
};

} // namespace WasiComponent
} // namespace Host
} // namespace WasmEdge
