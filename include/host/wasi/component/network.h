// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/host/wasi/component/network.h - Network policy ----------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the network policy of the 0.2 and 0.3 hosts: an
/// allowlist of host names and IP literals for sockets, lookups and HTTP.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/span.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace WasmEdge {
namespace Host {
namespace WasiComponent {

/// The bytes of an IP literal: 4 for IPv4 (also for an IPv4-mapped IPv6
/// address), 16 for IPv6. Brackets around any literal are accepted.
std::optional<std::vector<uint8_t>> parseIpLiteral(std::string_view Text);

/// Open mode allows every operation. Closed mode allows the hosts of the
/// list, and the addresses that a lookup of such a host returned. The policy
/// is not thread-safe: the embedder configures it before the store runs.
class NetworkPolicy {
public:
  /// Switch to open mode and clear the list and the learned addresses.
  void allowAll() noexcept;
  /// Switch to closed mode with a new list. A bad entry gives false and an
  /// empty list.
  bool allowOnly(std::vector<std::string> Hosts);

  bool isOpen() const noexcept { return Open; }
  bool allowsSockets() const noexcept { return Open || !Empty; }
  bool allowsListen() const noexcept { return Open; }
  bool allowsName(std::string_view Name) const;
  /// \p Bytes holds 4 or 16 bytes.
  bool allowsAddress(Span<const uint8_t> Bytes) const;
  /// Remember an address that a lookup of an allowed name returned.
  void learn(Span<const uint8_t> Bytes);

private:
  static constexpr size_t MaxLearned = 256;

  bool Open = true;
  bool Empty = false;
  std::set<std::string> Names;
  std::set<std::vector<uint8_t>> Listed;
  std::set<std::vector<uint8_t>> Learned;
  std::deque<std::vector<uint8_t>> LearnedOrder;
};

} // namespace WasiComponent
} // namespace Host
} // namespace WasmEdge
