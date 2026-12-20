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

#include "host/wasi/component/env.h"
#include "host/wasi/component/network.h"
#include "host/wasi/p2/http.h"
#include "host/wasi/p2/io.h"
#include "host/wasi/p2/sockets.h"
#include "host/wasi/p3/http.h"
#include "runtime/instance/component/component.h"

#include <memory>
#include <vector>

namespace WasmEdge {
namespace Host {
namespace WasiComponent {

/// The shared state behind the built-in WASI component instances.
class WasiHosts : public Runtime::Instance::ComponentInstance {
public:
  WasiHosts() noexcept
      : Runtime::Instance::ComponentInstance("wasi:hosts"), Io(Environment),
        Sockets(Io), Http(Io) {
    Sockets.Policy = &Network;
    Http.Policy = &Network;
    HttpP3.Policy = &Network;
  }

  Env &getEnv() noexcept { return Environment; }
  WasiP2::HttpHost &getHttp() noexcept { return Http; }
  NetworkPolicy &getNetwork() noexcept { return Network; }

  /// One component instance per WASI 0.2 and 0.3 interface over this state.
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
  newInstances();

private:
  Env Environment;
  WasiP2::IoHost Io;
  NetworkPolicy Network;
  WasiP2::SocketsHost Sockets;
  WasiP2::HttpHost Http;
  WasiP3::HttpHost HttpP3;
};

} // namespace WasiComponent
} // namespace Host
} // namespace WasmEdge
