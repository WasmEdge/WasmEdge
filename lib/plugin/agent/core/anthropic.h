// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "core/models.h"
#include "core/provider.h"

#include <memory>

namespace WasmEdge {
namespace Agent {

std::unique_ptr<ProviderCodec>
makeAnthropicCodec(std::shared_ptr<const ModelHandle> Model);

} // namespace Agent
} // namespace WasmEdge
