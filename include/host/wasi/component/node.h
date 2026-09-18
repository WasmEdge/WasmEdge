// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/host/wasi/component/node.h - Shared node operations ------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the node operations of the 0.2 and 0.3 hosts.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/span.h"
#include "host/wasi/error.h"
#include "host/wasi/vinode.h"
#include "runtime/component/callingframe.h"
#include "runtime/instance/component/stream.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>

namespace WasmEdge {
namespace Host {
namespace WasiComponent {

/// The file status of the open node Node.
WASI::WasiExpect<__wasi_filestat_t> getFdFilestat(WASI::VINode &Node) noexcept;

/// The file status of Path under the directory node Node.
WASI::WasiExpect<__wasi_filestat_t>
getPathFilestat(std::shared_ptr<WASI::VINode> Node,
                __wasi_lookupflags_t LookupFlags,
                std::string_view Path) noexcept;

/// Whether Node is ready for reading or writing now; true for a handle the
/// OS cannot wait on.
bool isReady(const WASI::VINode &Node, bool IsWrite) noexcept;

/// Park Frame until Node is ready for reading or writing, Until passes or
/// Ready() holds; a handle the OS cannot wait on is ready at once.
Expect<void> waitReady(
    Runtime::Component::CallingFrame &Frame, const WASI::VINode &Node,
    bool IsWrite,
    std::optional<std::chrono::steady_clock::time_point> Until = std::nullopt,
    std::function<bool()> Ready = nullptr) noexcept;

/// Have the copy body of Buffer asked again once Node is ready for reading
/// or writing; after a short while for a handle the OS cannot wait on.
void addInterest(Runtime::Instance::Component::StreamBuffer &Buffer,
                 const WASI::VINode &Node, bool IsWrite) noexcept;
/// The same for a host step, which waits in Wait.
void addInterest(Runtime::Component::HostWait &Wait, const WASI::VINode &Node,
                 bool IsWrite) noexcept;

/// Whether a non-blocking operation found nothing to do yet.
bool isPending(__wasi_errno_t Errno) noexcept;

/// Write all of Data to Node, holding the thread while it takes no more.
WASI::WasiExpect<void> writeAll(WASI::VINode &Node,
                                Span<const uint8_t> Data) noexcept;

/// Whether Node is attached to a terminal.
bool isTerminal(const WASI::VINode &Node) noexcept;

} // namespace WasiComponent
} // namespace Host
} // namespace WasmEdge
