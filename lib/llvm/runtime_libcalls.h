// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors
#pragma once

#include "common/errcode.h"

#include <string>
#include <string_view>

namespace WasmEdge {
namespace LLVM {

class Module;
class TargetMachine;

enum class ARMFloatABI { PureSoft, SoftFP, Hard };

struct ARMRuntimeLibcallProfile {
  bool ARM32;
  bool Linux;
  bool EABI;
  bool ARMv7;
  bool VFP;
  ARMFloatABI FloatABI;
};

ARMRuntimeLibcallProfile hostARMRuntimeLibcallProfile() noexcept;
bool supportsARMRuntimeLibcalls(
    const ARMRuntimeLibcallProfile &Profile) noexcept;
Expect<void>
addARMRuntimeLibcalls(Module &LLModule,
                      const ARMRuntimeLibcallProfile &Profile) noexcept;
Expect<void> validateARMRuntimeLibcallsForNativeLinker(
    const ARMRuntimeLibcallProfile &Profile) noexcept;
/// Rejects an ARM target triple whose float ABI differs from the WasmEdge
/// build, because the helpers and the host use the build's convention.
Expect<void> validateARMTargetFloatABI(const ARMRuntimeLibcallProfile &Profile,
                                       std::string_view Triple) noexcept;

/// The RISC-V extensions that the WasmEdge build itself requires.
struct RISCVFeatureProfile {
  /// Multiplication and division.
  bool M;
  bool A;
  bool F;
  bool D;
  bool C;
  /// Multiplication without division, used only when M is absent.
  bool Zmmul = false;
};

RISCVFeatureProfile hostRISCVFeatureProfile() noexcept;
/// LLVM target features for the given extensions, such as "+m,+a".
std::string riscvTargetFeatures(const RISCVFeatureProfile &Profile) noexcept;

/// Returns true when the target lowers the Wasm rounding operations to libm
/// calls: x86-64 without SSE4.1, s390x without the floating-point extension
/// facility, and RISC-V 64, which calls libm for the constrained rounding
/// intrinsics that inlining creates.
bool needsRoundingLibcalls(TargetMachine &TM) noexcept;
/// Defines ceil, floor, trunc, and roundeven for f32 and f64 in the module
/// with the C calling convention, so the native linker resolves those calls.
/// On s390x, it also defines nearbyint, which the compiler uses for nearest.
Expect<void> addRoundingLibcalls(Module &LLModule) noexcept;
/// Returns true when the target lowers the constrained minnum and maxnum,
/// which inlining a Wasm min or max into another function creates, to libm
/// calls: x86-64, RISC-V 64, and s390x before z14.
bool needsMinMaxLibcalls(TargetMachine &TM) noexcept;
/// Defines fmin, fmax, fminf, and fmaxf in the module with the C calling
/// convention, so either linker resolves those calls.
Expect<void> addMinMaxLibcalls(Module &LLModule) noexcept;

} // namespace LLVM
} // namespace WasmEdge
