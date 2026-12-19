// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors
#pragma once

#include "common/errcode.h"

#include <llvm/Config/llvm-config.h>

#include <string>
#include <string_view>

namespace WasmEdge {
namespace LLVM {

class Module;
class PassManager;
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

ARMRuntimeLibcallProfile getHostARMRuntimeLibcallProfile() noexcept;
bool supportsARMRuntimeLibcalls(
    const ARMRuntimeLibcallProfile &Profile) noexcept;
Expect<void>
addARMRuntimeLibcalls(Module &LLModule,
                      const ARMRuntimeLibcallProfile &Profile) noexcept;
/// LLVM target features of the ARMv7 baseline for the given profile. Empty for
/// other targets. The default triple of some distributions names no version.
std::string
getARMTargetFeatures(const ARMRuntimeLibcallProfile &Profile) noexcept;
Expect<void> validateARMRuntimeLibcallsForNativeLinker(
    const ARMRuntimeLibcallProfile &Profile) noexcept;
/// Reject an ARM target triple whose float ABI differs from the WasmEdge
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

RISCVFeatureProfile getHostRISCVFeatureProfile() noexcept;
/// LLVM target features for the given extensions, such as "+m,+a".
std::string getRISCVTargetFeatures(const RISCVFeatureProfile &Profile) noexcept;

/// Return true when the target calls libm for the Wasm rounding operations:
/// x86-64 without SSE4.1, s390x without the FP extension facility, RISC-V 64.
bool needsRoundingLibcalls(TargetMachine &TM) noexcept;
/// Define ceil, floor, trunc, roundeven, and on s390x nearbyint, for f32 and
/// f64 with the C calling convention, so the native linker resolves them.
Expect<void> addRoundingLibcalls(Module &LLModule) noexcept;
/// Return true when the target calls libm for the constrained minnum and
/// maxnum from inlined Wasm min and max: x86-64, RISC-V 64, s390x before z14.
bool needsMinMaxLibcalls(TargetMachine &TM) noexcept;
/// Define fmin, fmax, fminf, and fmaxf in the module with the C calling
/// convention, so either linker resolves those calls.
Expect<void> addMinMaxLibcalls(Module &LLModule) noexcept;
#if LLVM_VERSION_MAJOR < 10
/// Stop the passes from creating library calls such as memset. LLVM 9 does
/// not read the "no-builtins" attribute of a function.
void disableLibraryCalls(Module &LLModule, PassManager &PM) noexcept;
#endif

} // namespace LLVM
} // namespace WasmEdge
