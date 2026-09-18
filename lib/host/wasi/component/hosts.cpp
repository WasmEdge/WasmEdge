// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "host/wasi/component/hosts.h"

#include "host/wasi/p2/cli.h"
#include "host/wasi/p2/clocks.h"
#include "host/wasi/p2/filesystem.h"
#include "host/wasi/p2/http.h"
#include "host/wasi/p2/io.h"
#include "host/wasi/p2/random.h"
#include "host/wasi/p2/sockets.h"
#include "host/wasi/p3/cli.h"
#include "host/wasi/p3/clocks.h"
#include "host/wasi/p3/filesystem.h"
#include "host/wasi/p3/http.h"
#include "host/wasi/p3/random.h"
#include "host/wasi/p3/sockets.h"

#include <memory>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace Host {
namespace WasiComponent {

WasiHosts::WasiHosts() noexcept
    : Runtime::Instance::ComponentInstance("wasi:hosts"),
      Io(std::make_unique<WasiP2::IoHost>(Env)),
      Sockets(std::make_unique<WasiP2::SocketsHost>(*Io)),
      HttpP2(std::make_unique<WasiP2::HttpHost>(*Io)),
      HttpP3(std::make_unique<WasiP3::HttpHost>()) {}

// The io host goes first: the streams it lets finish may ask the http hosts,
// and no other host uses it as it goes.
WasiHosts::~WasiHosts() noexcept { Io.reset(); }

std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
WasiHosts::newInstances() {
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>> Insts;
  auto Append = [&Insts](auto &&Made) {
    for (auto &Inst : Made) {
      Insts.push_back(std::move(Inst));
    }
  };
  Append(WasiP2::newIoInstances(*Io));
  Append(WasiP2::newClocksInstances(*Io));
  Append(WasiP2::newRandomInstances());
  Append(WasiP2::newCliInstances(Env, *Io));
  Append(WasiP2::newFilesystemInstances(Env, *Io));
  Append(WasiP2::newSocketsInstances(*Sockets));
  Append(WasiP2::newHttpInstances(*HttpP2));
  Append(WasiP3::newClocksInstances());
  Append(WasiP3::newRandomInstances());
  Append(WasiP3::newCliInstances(Env));
  Append(WasiP3::newFilesystemInstances(Env));
  Append(WasiP3::newSocketsInstances());
  Append(WasiP3::newHttpInstances(*HttpP3));
  // The instances name the state held here, so they keep it alive, and
  // they form one tree: one store runs the tasks of every interface.
  for (auto &Inst : Insts) {
    Inst->addDependency(*this);
    Inst->setParent(*this);
  }
  return Insts;
}

} // namespace WasiComponent
} // namespace Host
} // namespace WasmEdge
