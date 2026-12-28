// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "common/errcode.h"
#include "common/span.h"
#include "common/types.h"
#include "linker/output_file.h"

#include <cstdint>
#include <filesystem>

namespace WasmEdge {
namespace LLVM {
namespace Linker {

enum class ObjectFormat : uint8_t;
enum class Target : uint8_t;

namespace Internal {
bool isARMFloatABICompatible(ObjectFormat Format, Target TargetValue,
                             uint32_t Flags, bool HardFloatHost) noexcept;
/// Link for an explicit target and object format. NativeLinker::link calls
/// this with the host target and format.
Expect<void> linkForTarget(Span<const Byte> Object, Span<const Byte> Wasm,
                           const std::filesystem::path &Output, OutputKind Kind,
                           Target TargetValue, ObjectFormat Format) noexcept;
} // namespace Internal

class NativeLinker {
public:
  static Expect<void> link(Span<const Byte> Object, Span<const Byte> Wasm,
                           const std::filesystem::path &Output,
                           OutputKind Kind) noexcept;
};

} // namespace Linker
} // namespace LLVM
} // namespace WasmEdge
