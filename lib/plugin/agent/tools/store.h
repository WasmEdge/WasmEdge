// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "common/span.h"
#include "driver/gueststreams.h"
#include "experimental/expected.hpp"
#include "options/options.h"
#include "runtime/instance/component/component.h"
#include "vm/component_vm.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace WasmEdge {
namespace Agent {

/// One VM with the tool loaded and instantiated. One thread uses it at a time.
class ToolStore {
public:
  /// Loads, validates and instantiates Bytes, the tool of Spec, with WASI
  /// set up from the grants of Spec and the type instances of both lines.
  static cxx20::expected<std::unique_ptr<ToolStore>, std::string>
  open(const ToolSpec &Spec, Span<const uint8_t> Bytes);
  /// The steps of open before instantiation: the store can be stopped from
  /// here on.
  static cxx20::expected<std::unique_ptr<ToolStore>, std::string>
  create(const ToolSpec &Spec, Span<const uint8_t> Bytes);
  /// Instantiates the tool, which runs its start code.
  cxx20::expected<void, std::string> instantiate();

  ToolStore(const ToolStore &) = delete;
  ToolStore &operator=(const ToolStore &) = delete;
  ~ToolStore() noexcept;

  VM::ComponentVM &vm() noexcept { return *VM; }
  /// Any thread. Stops the code that runs in the VM.
  void stop() noexcept;

private:
  ToolStore() = default;

  std::string Path;
  GuestStreams Streams{"tool output"};
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>> Insts;
  std::unique_ptr<VM::ComponentVM> VM;
};

} // namespace Agent
} // namespace WasmEdge
