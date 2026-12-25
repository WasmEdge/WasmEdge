// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/common/configure.h - Configuration class -----------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the configuration class of proposals, pre-registration
/// host functions, etc.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/enum_ast.hpp"
#include "common/enum_configure.hpp"
#include "common/errcode.h"
#include "common/hash.h"

#include <atomic>
#include <bitset>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_set>
#include <utility>

namespace WasmEdge {

class CompilerConfigure {
public:
  CompilerConfigure() noexcept = default;
  CompilerConfigure(const CompilerConfigure &RHS) noexcept
      : OptLevel(RHS.OptLevel.load(std::memory_order_relaxed)),
        OFormat(RHS.OFormat.load(std::memory_order_relaxed)),
        DumpIR(RHS.DumpIR.load(std::memory_order_relaxed)),
        GenericBinary(RHS.GenericBinary.load(std::memory_order_relaxed)),
        Interruptible(RHS.Interruptible.load(std::memory_order_relaxed)),
        NativeLinker(RHS.NativeLinker.load(std::memory_order_relaxed)) {}

  /// AOT compiler optimization level enum class.
  enum class OptimizationLevel : uint8_t {
    // Disable as many optimizations as possible.
    O0,
    // Optimize quickly without destroying debuggability.
    O1,
    // Optimize for fast execution as much as possible without triggering
    // significant incremental compile time or code size growth.
    O2,
    // Optimize for fast execution as much as possible.
    O3,
    // Optimize for small code size as much as possible without triggering
    // significant incremental compile time or execution time slowdowns.
    Os,
    // Optimize for small code size as much as possible.
    Oz
  };
  void setOptimizationLevel(OptimizationLevel Level) noexcept {
    OptLevel.store(Level, std::memory_order_relaxed);
  }
  OptimizationLevel getOptimizationLevel() const noexcept {
    return OptLevel.load(std::memory_order_relaxed);
  }

  /// AOT compiler output binary format.
  enum class OutputFormat : uint8_t {
    // Native dynamic library format.
    Native,
    // WebAssembly with AOT compiled codes in custom sections.
    Wasm,
  };
  void setOutputFormat(OutputFormat Format) noexcept {
    OFormat.store(Format, std::memory_order_relaxed);
  }
  OutputFormat getOutputFormat() const noexcept {
    return OFormat.load(std::memory_order_relaxed);
  }

  void setDumpIR(bool IsDump) noexcept {
    DumpIR.store(IsDump, std::memory_order_relaxed);
  }

  bool isDumpIR() const noexcept {
    return DumpIR.load(std::memory_order_relaxed);
  }

  void setGenericBinary(bool IsGenericBinary) noexcept {
    GenericBinary.store(IsGenericBinary, std::memory_order_relaxed);
  }

  bool isGenericBinary() const noexcept {
    return GenericBinary.load(std::memory_order_relaxed);
  }

  void setInterruptible(bool IsInterruptible) noexcept {
    Interruptible.store(IsInterruptible, std::memory_order_relaxed);
  }

  bool isInterruptible() const noexcept {
    return Interruptible.load(std::memory_order_relaxed);
  }

  /// Request the native linker instead of lld. Builds without lld ignore this
  /// flag and always use the native linker.
  void setNativeLinker(bool IsNativeLinker) noexcept {
    NativeLinker.store(IsNativeLinker, std::memory_order_relaxed);
  }

  bool isNativeLinker() const noexcept {
    return NativeLinker.load(std::memory_order_relaxed);
  }

private:
  std::atomic<OptimizationLevel> OptLevel = OptimizationLevel::O3;
  std::atomic<OutputFormat> OFormat = OutputFormat::Wasm;
  std::atomic<bool> DumpIR = false;
  std::atomic<bool> GenericBinary = false;
  std::atomic<bool> Interruptible = false;
  std::atomic<bool> NativeLinker = false;
};

class RuntimeConfigure {
public:
  /// Stack budgets used when MaxStackSize is 0: the interpreter's heap stack
  /// and the native stack of compiled code.
  static constexpr uint64_t DefaultInterpreterStackSize = UINT64_C(8) << 20;
  static constexpr uint64_t DefaultCompiledStackSize = UINT64_C(512) << 10;

  RuntimeConfigure() noexcept = default;
  RuntimeConfigure(const RuntimeConfigure &RHS) noexcept
      : MaxModuleSize(RHS.MaxModuleSize.load(std::memory_order_relaxed)),
        MaxTypeCount(RHS.MaxTypeCount.load(std::memory_order_relaxed)),
        MaxImportCount(RHS.MaxImportCount.load(std::memory_order_relaxed)),
        MaxFuncCount(RHS.MaxFuncCount.load(std::memory_order_relaxed)),
        MaxTableCount(RHS.MaxTableCount.load(std::memory_order_relaxed)),
        MaxMemoryCount(RHS.MaxMemoryCount.load(std::memory_order_relaxed)),
        MaxGlobalCount(RHS.MaxGlobalCount.load(std::memory_order_relaxed)),
        MaxTagCount(RHS.MaxTagCount.load(std::memory_order_relaxed)),
        MaxExportCount(RHS.MaxExportCount.load(std::memory_order_relaxed)),
        MaxElementSegmentCount(
            RHS.MaxElementSegmentCount.load(std::memory_order_relaxed)),
        MaxDataSegmentCount(
            RHS.MaxDataSegmentCount.load(std::memory_order_relaxed)),
        MaxFuncParamCount(
            RHS.MaxFuncParamCount.load(std::memory_order_relaxed)),
        MaxFuncReturnCount(
            RHS.MaxFuncReturnCount.load(std::memory_order_relaxed)),
        MaxStructFieldCount(
            RHS.MaxStructFieldCount.load(std::memory_order_relaxed)),
        MaxFuncLocalCount(
            RHS.MaxFuncLocalCount.load(std::memory_order_relaxed)),
        MaxFuncSize(RHS.MaxFuncSize.load(std::memory_order_relaxed)),
        MaxElementSegmentLength(
            RHS.MaxElementSegmentLength.load(std::memory_order_relaxed)),
        MaxArrayNewFixedLength(
            RHS.MaxArrayNewFixedLength.load(std::memory_order_relaxed)),
        MaxMemPage(RHS.MaxMemPage.load(std::memory_order_relaxed)),
        MaxTableSize(RHS.MaxTableSize.load(std::memory_order_relaxed)),
        MaxStackSize(RHS.MaxStackSize.load(std::memory_order_relaxed)),
        TimeLimit(RHS.TimeLimit.load(std::memory_order_relaxed)),
        Mode(RHS.Mode.load(std::memory_order_relaxed)),
        AllowAFUNIX(RHS.AllowAFUNIX.load(std::memory_order_relaxed)),
        EnableCoredump(RHS.EnableCoredump.load(std::memory_order_relaxed)),
        CoredumpWasmgdb(RHS.CoredumpWasmgdb.load(std::memory_order_relaxed)),
        DeterministicProfile(
            RHS.DeterministicProfile.load(std::memory_order_relaxed)),
        CoredumpPath(RHS.getCoredumpPath()) {}

  /// \name Limits of a module.
  /// @{
  void setMaxModuleSize(const uint64_t Size) noexcept {
    MaxModuleSize.store(Size, std::memory_order_relaxed);
  }

  uint64_t getMaxModuleSize() const noexcept {
    return MaxModuleSize.load(std::memory_order_relaxed);
  }

  void setMaxTypeCount(const uint64_t Count) noexcept {
    MaxTypeCount.store(Count, std::memory_order_relaxed);
  }

  uint64_t getMaxTypeCount() const noexcept {
    return MaxTypeCount.load(std::memory_order_relaxed);
  }

  void setMaxImportCount(const uint64_t Count) noexcept {
    MaxImportCount.store(Count, std::memory_order_relaxed);
  }

  uint64_t getMaxImportCount() const noexcept {
    return MaxImportCount.load(std::memory_order_relaxed);
  }

  void setMaxFuncCount(const uint64_t Count) noexcept {
    MaxFuncCount.store(Count, std::memory_order_relaxed);
  }

  uint64_t getMaxFuncCount() const noexcept {
    return MaxFuncCount.load(std::memory_order_relaxed);
  }

  void setMaxTableCount(const uint64_t Count) noexcept {
    MaxTableCount.store(Count, std::memory_order_relaxed);
  }

  uint64_t getMaxTableCount() const noexcept {
    return MaxTableCount.load(std::memory_order_relaxed);
  }

  void setMaxMemoryCount(const uint64_t Count) noexcept {
    MaxMemoryCount.store(Count, std::memory_order_relaxed);
  }

  uint64_t getMaxMemoryCount() const noexcept {
    return MaxMemoryCount.load(std::memory_order_relaxed);
  }

  void setMaxGlobalCount(const uint64_t Count) noexcept {
    MaxGlobalCount.store(Count, std::memory_order_relaxed);
  }

  uint64_t getMaxGlobalCount() const noexcept {
    return MaxGlobalCount.load(std::memory_order_relaxed);
  }

  void setMaxTagCount(const uint64_t Count) noexcept {
    MaxTagCount.store(Count, std::memory_order_relaxed);
  }

  uint64_t getMaxTagCount() const noexcept {
    return MaxTagCount.load(std::memory_order_relaxed);
  }

  void setMaxExportCount(const uint64_t Count) noexcept {
    MaxExportCount.store(Count, std::memory_order_relaxed);
  }

  uint64_t getMaxExportCount() const noexcept {
    return MaxExportCount.load(std::memory_order_relaxed);
  }

  void setMaxElementSegmentCount(const uint64_t Count) noexcept {
    MaxElementSegmentCount.store(Count, std::memory_order_relaxed);
  }

  uint64_t getMaxElementSegmentCount() const noexcept {
    return MaxElementSegmentCount.load(std::memory_order_relaxed);
  }

  void setMaxDataSegmentCount(const uint64_t Count) noexcept {
    MaxDataSegmentCount.store(Count, std::memory_order_relaxed);
  }

  uint64_t getMaxDataSegmentCount() const noexcept {
    return MaxDataSegmentCount.load(std::memory_order_relaxed);
  }

  void setMaxFuncParamCount(const uint64_t Count) noexcept {
    MaxFuncParamCount.store(Count, std::memory_order_relaxed);
  }

  uint64_t getMaxFuncParamCount() const noexcept {
    return MaxFuncParamCount.load(std::memory_order_relaxed);
  }

  void setMaxFuncReturnCount(const uint64_t Count) noexcept {
    MaxFuncReturnCount.store(Count, std::memory_order_relaxed);
  }

  uint64_t getMaxFuncReturnCount() const noexcept {
    return MaxFuncReturnCount.load(std::memory_order_relaxed);
  }

  void setMaxStructFieldCount(const uint64_t Count) noexcept {
    MaxStructFieldCount.store(Count, std::memory_order_relaxed);
  }

  uint64_t getMaxStructFieldCount() const noexcept {
    return MaxStructFieldCount.load(std::memory_order_relaxed);
  }

  void setMaxFuncLocalCount(const uint64_t Count) noexcept {
    MaxFuncLocalCount.store(Count, std::memory_order_relaxed);
  }

  uint64_t getMaxFuncLocalCount() const noexcept {
    return MaxFuncLocalCount.load(std::memory_order_relaxed);
  }

  void setMaxFuncSize(const uint64_t Size) noexcept {
    MaxFuncSize.store(Size, std::memory_order_relaxed);
  }

  uint64_t getMaxFuncSize() const noexcept {
    return MaxFuncSize.load(std::memory_order_relaxed);
  }

  void setMaxElementSegmentLength(const uint64_t Length) noexcept {
    MaxElementSegmentLength.store(Length, std::memory_order_relaxed);
  }

  uint64_t getMaxElementSegmentLength() const noexcept {
    return MaxElementSegmentLength.load(std::memory_order_relaxed);
  }

  void setMaxArrayNewFixedLength(const uint64_t Length) noexcept {
    MaxArrayNewFixedLength.store(Length, std::memory_order_relaxed);
  }

  uint64_t getMaxArrayNewFixedLength() const noexcept {
    return MaxArrayNewFixedLength.load(std::memory_order_relaxed);
  }
  /// @}

  /// \name Limits of an instance.
  /// @{
  void setMaxMemoryPage(const uint64_t Page) noexcept {
    MaxMemPage.store(Page, std::memory_order_relaxed);
  }

  uint64_t getMaxMemoryPage() const noexcept {
    return MaxMemPage.load(std::memory_order_relaxed);
  }

  void setMaxTableSize(const uint64_t Size) noexcept {
    MaxTableSize.store(Size, std::memory_order_relaxed);
  }

  uint64_t getMaxTableSize() const noexcept {
    return MaxTableSize.load(std::memory_order_relaxed);
  }
  /// @}

  /// \name Limits of an execution.
  /// @{
  void setMaxStackSize(const uint64_t Size) noexcept {
    MaxStackSize.store(Size, std::memory_order_relaxed);
  }

  uint64_t getMaxStackSize() const noexcept {
    return MaxStackSize.load(std::memory_order_relaxed);
  }

  void setTimeLimit(const uint64_t Milliseconds) noexcept {
    TimeLimit.store(Milliseconds, std::memory_order_relaxed);
  }

  uint64_t getTimeLimit() const noexcept {
    return TimeLimit.load(std::memory_order_relaxed);
  }
  /// @}

  /// \name Run mode.
  /// @{
  void setRunMode(RunMode M) noexcept {
    Mode.store(M, std::memory_order_relaxed);
  }

  RunMode getRunMode() const noexcept {
    return Mode.load(std::memory_order_relaxed);
  }
  /// @}

  /// \name Flags.
  /// @{
  void setAllowAFUNIX(bool IsAllowAFUNIX) noexcept {
    AllowAFUNIX.store(IsAllowAFUNIX, std::memory_order_relaxed);
  }

  bool isAllowAFUNIX() const noexcept {
    return AllowAFUNIX.load(std::memory_order_relaxed);
  }

  void setEnableCoredump(bool IsEnableCoredump) noexcept {
    EnableCoredump.store(IsEnableCoredump, std::memory_order_relaxed);
  }

  bool isEnableCoredump() const noexcept {
    return EnableCoredump.load(std::memory_order_relaxed);
  }

  void setCoredumpWasmgdb(bool IsCoredumpWasmgdb) noexcept {
    CoredumpWasmgdb.store(IsCoredumpWasmgdb, std::memory_order_relaxed);
  }

  bool isCoredumpWasmgdb() const noexcept {
    return CoredumpWasmgdb.load(std::memory_order_relaxed);
  }

  void setDeterministicProfile(bool IsDeterministicProfile) noexcept {
    DeterministicProfile.store(IsDeterministicProfile,
                               std::memory_order_relaxed);
  }

  bool isDeterministicProfile() const noexcept {
    return DeterministicProfile.load(std::memory_order_relaxed);
  }
  /// @}

  /// \name File of the coredump.
  /// @{
  void setCoredumpPath(std::string Path) noexcept {
    std::unique_lock Lock(Mutex);
    CoredumpPath = std::move(Path);
  }

  std::string getCoredumpPath() const noexcept {
    std::shared_lock Lock(Mutex);
    return CoredumpPath;
  }
  /// @}

private:
  /// \name Limits of a module.
  /// @{
  std::atomic<uint64_t> MaxModuleSize = std::numeric_limits<uint64_t>::max();
  std::atomic<uint64_t> MaxTypeCount = 1000000;
  std::atomic<uint64_t> MaxImportCount = 1000000;
  std::atomic<uint64_t> MaxFuncCount = 1000000;
  std::atomic<uint64_t> MaxTableCount = 100000;
  std::atomic<uint64_t> MaxMemoryCount = 100;
  std::atomic<uint64_t> MaxGlobalCount = 1000000;
  std::atomic<uint64_t> MaxTagCount = 1000000;
  std::atomic<uint64_t> MaxExportCount = 1000000;
  std::atomic<uint64_t> MaxElementSegmentCount = 100000;
  std::atomic<uint64_t> MaxDataSegmentCount = 100000;
  std::atomic<uint64_t> MaxFuncParamCount = 1000;
  std::atomic<uint64_t> MaxFuncReturnCount = 1000;
  std::atomic<uint64_t> MaxStructFieldCount = 10000;
  std::atomic<uint64_t> MaxFuncLocalCount = 50000;
  std::atomic<uint64_t> MaxFuncSize = 7654321;
  std::atomic<uint64_t> MaxElementSegmentLength = 10000000;
  std::atomic<uint64_t> MaxArrayNewFixedLength = 10000;
  /// @}

  /// \name Limits of an instance.
  /// @{
  std::atomic<uint64_t> MaxMemPage = 65536;
  std::atomic<uint64_t> MaxTableSize = 10000000;
  /// @}

  /// \name Limits of an execution.
  /// @{
  // Max stack bytes per execution: heap stack (interpreter) or native stack
  // (compiled). 0 selects the engine default.
  std::atomic<uint64_t> MaxStackSize = 0;
  // Max milliseconds per execution. UINT64_MAX is no limit.
  std::atomic<uint64_t> TimeLimit = std::numeric_limits<uint64_t>::max();
  /// @}

  /// \name Run mode.
  /// @{
  std::atomic<RunMode> Mode = RunMode::Interpreter;
  /// @}

  /// \name Flags.
  /// @{
  std::atomic<bool> AllowAFUNIX = false;
  std::atomic<bool> EnableCoredump = false;
  std::atomic<bool> CoredumpWasmgdb = false;
  std::atomic<bool> DeterministicProfile = false;
  /// @}

  /// \name File of the coredump.
  /// @{
  // Empty selects `coredump.<time>` in the working directory.
  mutable std::shared_mutex Mutex;
  std::string CoredumpPath;
  /// @}
};

class StatisticsConfigure {
public:
  StatisticsConfigure() noexcept = default;
  StatisticsConfigure(const StatisticsConfigure &RHS) noexcept
      : InstrCounting(RHS.InstrCounting.load(std::memory_order_relaxed)),
        CostMeasuring(RHS.CostMeasuring.load(std::memory_order_relaxed)),
        TimeMeasuring(RHS.TimeMeasuring.load(std::memory_order_relaxed)),
        CostLimit(RHS.CostLimit.load(std::memory_order_relaxed)) {}

  void setInstructionCounting(bool IsCount) noexcept {
    InstrCounting.store(IsCount, std::memory_order_relaxed);
  }

  bool isInstructionCounting() const noexcept {
    return InstrCounting.load(std::memory_order_relaxed);
  }

  void setCostMeasuring(bool IsMeasure) noexcept {
    CostMeasuring.store(IsMeasure, std::memory_order_relaxed);
  }

  bool isCostMeasuring() const noexcept {
    return CostMeasuring.load(std::memory_order_relaxed);
  }

  void setTimeMeasuring(bool IsTimeMeasure) noexcept {
    TimeMeasuring.store(IsTimeMeasure, std::memory_order_relaxed);
  }

  bool isTimeMeasuring() const noexcept {
    return TimeMeasuring.load(std::memory_order_relaxed);
  }

  void setCostLimit(uint64_t Cost) noexcept {
    CostLimit.store(Cost, std::memory_order_relaxed);
  }

  uint64_t getCostLimit() const noexcept {
    return CostLimit.load(std::memory_order_relaxed);
  }

private:
  std::atomic<bool> InstrCounting = false;
  std::atomic<bool> CostMeasuring = false;
  std::atomic<bool> TimeMeasuring = false;

  std::atomic<uint64_t> CostLimit = std::numeric_limits<uint64_t>::max();
};

class Configure {
public:
  Configure() noexcept {
    unsafeAddProposal(Proposal::ImportExportMutGlobals);
    unsafeAddProposal(Proposal::NonTrapFloatToIntConversions);
    unsafeAddProposal(Proposal::SignExtensionOperators);
    unsafeAddProposal(Proposal::MultiValue);
    unsafeAddProposal(Proposal::BulkMemoryOperations);
    unsafeAddProposal(Proposal::ReferenceTypes);
    unsafeAddProposal(Proposal::SIMD);
    unsafeAddProposal(Proposal::TailCall);
    unsafeAddProposal(Proposal::ExtendedConst);
    unsafeAddProposal(Proposal::FunctionReferences);
    unsafeAddProposal(Proposal::GC);
    unsafeAddProposal(Proposal::MultiMemories);
    unsafeAddProposal(Proposal::RelaxSIMD);
    // unsafeAddProposal(Proposal::Annotations);    Not implemented
    unsafeAddProposal(Proposal::ExceptionHandling);
    unsafeAddProposal(Proposal::Memory64);
  }
  template <typename... ArgsT> Configure(ArgsT... Args) noexcept : Configure() {
    (unsafeAddSet(Args), ...);
  }
  Configure(const Configure &RHS) noexcept
      : Proposals(RHS.Proposals), Hosts(RHS.Hosts),
        ForbiddenPlugins(RHS.ForbiddenPlugins), CompilerConf(RHS.CompilerConf),
        RuntimeConf(RHS.RuntimeConf), StatisticsConf(RHS.StatisticsConf),
        EnableWAT(RHS.isEnableWAT()) {}

  /// Add a proposal and the proposals it depends on. Returns the proposals
  /// added implicitly.
  std::bitset<static_cast<uint8_t>(Proposal::Max)>
  addProposal(const Proposal Type) noexcept {
    std::unique_lock Lock(Mutex);
    const auto Prev = Proposals;
    unsafeAddProposal(Type);
    return (Prev ^ Proposals).reset(static_cast<uint8_t>(Type));
  }

  /// Remove a proposal and the proposals depending on it. Returns the
  /// proposals removed implicitly.
  std::bitset<static_cast<uint8_t>(Proposal::Max)>
  removeProposal(const Proposal Type) noexcept {
    std::unique_lock Lock(Mutex);
    const auto Prev = Proposals;
    unsafeRemoveProposal(Type);
    return (Prev ^ Proposals).reset(static_cast<uint8_t>(Type));
  }

  void setWASMStandard(const Standard Std) noexcept {
    std::unique_lock Lock(Mutex);
    switch (Std) {
    case Standard::WASM_1:
      Proposals.reset();
      unsafeAddProposal(Proposal::ImportExportMutGlobals);
      break;
    case Standard::WASM_2:
      Proposals.reset();
      unsafeAddProposal(Proposal::ImportExportMutGlobals);
      unsafeAddProposal(Proposal::NonTrapFloatToIntConversions);
      unsafeAddProposal(Proposal::SignExtensionOperators);
      unsafeAddProposal(Proposal::MultiValue);
      unsafeAddProposal(Proposal::BulkMemoryOperations);
      unsafeAddProposal(Proposal::ReferenceTypes);
      unsafeAddProposal(Proposal::SIMD);
      break;
    case Standard::WASM_3:
      Proposals.reset();
      unsafeAddProposal(Proposal::ImportExportMutGlobals);
      unsafeAddProposal(Proposal::NonTrapFloatToIntConversions);
      unsafeAddProposal(Proposal::SignExtensionOperators);
      unsafeAddProposal(Proposal::MultiValue);
      unsafeAddProposal(Proposal::BulkMemoryOperations);
      unsafeAddProposal(Proposal::ReferenceTypes);
      unsafeAddProposal(Proposal::SIMD);
      unsafeAddProposal(Proposal::TailCall);
      unsafeAddProposal(Proposal::ExtendedConst);
      unsafeAddProposal(Proposal::FunctionReferences);
      unsafeAddProposal(Proposal::GC);
      unsafeAddProposal(Proposal::MultiMemories);
      unsafeAddProposal(Proposal::RelaxSIMD);
      // unsafeAddProposal(Proposal::Annotations);    Not implemented
      unsafeAddProposal(Proposal::ExceptionHandling);
      unsafeAddProposal(Proposal::Memory64);
      break;
    default:
      break;
    }
  }

  bool hasProposal(const Proposal Type) const noexcept {
    std::shared_lock Lock(Mutex);
    return Proposals.test(static_cast<uint8_t>(Type));
  }

  void addHostRegistration(const HostRegistration Host) noexcept {
    std::unique_lock Lock(Mutex);
    Hosts.set(static_cast<uint8_t>(Host));
  }

  void removeHostRegistration(const HostRegistration Host) noexcept {
    std::unique_lock Lock(Mutex);
    Hosts.reset(static_cast<uint8_t>(Host));
  }

  void addForbiddenPlugins(std::string PluginName) noexcept {
    std::unique_lock Lock(Mutex);
    ForbiddenPlugins.emplace(std::move(PluginName));
  }

  void removeForbiddenPlugins(const std::string &PluginName) noexcept {
    std::unique_lock Lock(Mutex);
    ForbiddenPlugins.erase(PluginName);
  }

  bool isForbiddenPlugins(const std::string &PluginName) const noexcept {
    std::shared_lock Lock(Mutex);
    return ForbiddenPlugins.find(PluginName) != ForbiddenPlugins.end();
  }

  /// The WebAssembly text format loader is experimental. The loader reads
  /// WAT text only when this flag is on. The default is off, and
  /// setWASMStandard does not change it. An empty input is a binary module.
  /// A build without the WAT loader keeps the flag, but it reads only the
  /// binary format.
  void setEnableWAT(bool IsEnableWAT) noexcept {
    std::unique_lock Lock(Mutex);
    EnableWAT = IsEnableWAT;
  }

  bool isEnableWAT() const noexcept {
    std::shared_lock Lock(Mutex);
    return EnableWAT;
  }

  bool hasHostRegistration(const HostRegistration Host) const noexcept {
    std::shared_lock Lock(Mutex);
    return Hosts.test(static_cast<uint8_t>(Host));
  }

  const CompilerConfigure &getCompilerConfigure() const noexcept {
    return CompilerConf;
  }
  CompilerConfigure &getCompilerConfigure() noexcept { return CompilerConf; }

  const RuntimeConfigure &getRuntimeConfigure() const noexcept {
    return RuntimeConf;
  }
  RuntimeConfigure &getRuntimeConfigure() noexcept { return RuntimeConf; }

  const StatisticsConfigure &getStatisticsConfigure() const noexcept {
    return StatisticsConf;
  }
  StatisticsConfigure &getStatisticsConfigure() noexcept {
    return StatisticsConf;
  }

  /// Helper function for checking instruction proposals.
  std::optional<Proposal> isInstrNeedProposal(OpCode Code) const noexcept {
    if (Code >= OpCode::I64__add128 && Code <= OpCode::I64__mul_wide_u &&
        !hasProposal(Proposal::WideArithmetic)) {
      return Proposal::WideArithmetic;
    }
    if (Code >= OpCode::I32__trunc_sat_f32_s &&
        Code <= OpCode::I64__trunc_sat_f64_u) {
      // These instructions are for NonTrapFloatToIntConversions proposal.
      if (unlikely(!hasProposal(Proposal::NonTrapFloatToIntConversions))) {
        return Proposal::NonTrapFloatToIntConversions;
      }
    } else if (Code >= OpCode::I32__extend8_s &&
               Code <= OpCode::I64__extend32_s) {
      // These instructions are for SignExtensionOperators proposal.
      if (unlikely(!hasProposal(Proposal::SignExtensionOperators))) {
        return Proposal::SignExtensionOperators;
      }
    } else if ((Code >= OpCode::Table__init && Code <= OpCode::Table__copy) ||
               (Code >= OpCode::Memory__init && Code <= OpCode::Memory__fill)) {
      // These instructions are for BulkMemoryOperations proposal.
      if (unlikely(!hasProposal(Proposal::BulkMemoryOperations))) {
        return Proposal::BulkMemoryOperations;
      }
    } else if (Code == OpCode::Select_t ||
               (Code >= OpCode::Ref__null && Code <= OpCode::Ref__func) ||
               (Code >= OpCode::Table__get && Code <= OpCode::Table__set) ||
               (Code >= OpCode::Table__grow && Code <= OpCode::Table__fill)) {
      // These instructions are for ReferenceTypes proposal.
      if (unlikely(!hasProposal(Proposal::ReferenceTypes))) {
        return Proposal::ReferenceTypes;
      }
    } else if (Code >= OpCode::V128__load &&
               Code <= OpCode::F64x2__convert_low_i32x4_u) {
      // These instructions are for SIMD proposal.
      if (unlikely(!hasProposal(Proposal::SIMD))) {
        return Proposal::SIMD;
      }
    } else if (Code >= OpCode::I8x16__relaxed_swizzle &&
               Code <= OpCode::I32x4__relaxed_dot_i8x16_i7x16_add_s) {
      // These instructions are for Relaxed SIMD proposal.
      if (unlikely(!hasProposal(Proposal::RelaxSIMD))) {
        return Proposal::RelaxSIMD;
      }
    } else if (Code == OpCode::Return_call ||
               Code == OpCode::Return_call_indirect) {
      // These instructions are for TailCall proposal.
      if (unlikely(!hasProposal(Proposal::TailCall))) {
        return Proposal::TailCall;
      }
    } else if (Code >= OpCode::Memory__atomic__notify &&
               Code <= OpCode::I64__atomic__rmw32__cmpxchg_u) {
      // These instructions are for Thread proposal.
      if (!hasProposal(Proposal::Threads)) {
        return Proposal::Threads;
      }
    } else if (Code == OpCode::Call_ref || Code == OpCode::Return_call_ref ||
               Code == OpCode::Ref__as_non_null || Code == OpCode::Br_on_null ||
               Code == OpCode::Br_on_non_null) {
      // These instructions are for TypedFunctionReferences proposal.
      if (unlikely(!hasProposal(Proposal::FunctionReferences))) {
        return Proposal::FunctionReferences;
      }
      if (Code == OpCode::Return_call_ref && !hasProposal(Proposal::TailCall)) {
        return Proposal::TailCall;
      }
    } else if (Code == OpCode::Ref__eq ||
               (Code >= OpCode::Struct__new && Code <= OpCode::I31__get_u)) {
      // These instructions are for GC proposal.
      if (unlikely(!hasProposal(Proposal::GC))) {
        return Proposal::GC;
      }
    } else if (Code == OpCode::Throw || Code == OpCode::Throw_ref ||
               Code == OpCode::Try_table) {
      // These instructions are for ExceptionHandling proposal.
      if (unlikely(!hasProposal(Proposal::ExceptionHandling))) {
        return Proposal::ExceptionHandling;
      }
    }
    return {};
  }

private:
  void unsafeAddSet(const Proposal P) noexcept { unsafeAddProposal(P); }
  void unsafeAddSet(const HostRegistration H) noexcept {
    unsafeAddHostRegistration(H);
  }

  void unsafeAddProposal(const Proposal Type) noexcept {
    Proposals.set(static_cast<uint8_t>(Type));
    // Proposal dependency: adding a proposal adds the proposals it depends on.
    switch (Type) {
    case Proposal::GC:
      Proposals.set(static_cast<uint8_t>(Proposal::FunctionReferences));
      [[fallthrough]];
    case Proposal::FunctionReferences:
    case Proposal::ExceptionHandling:
      Proposals.set(static_cast<uint8_t>(Proposal::ReferenceTypes));
      [[fallthrough]];
    case Proposal::ReferenceTypes:
      Proposals.set(static_cast<uint8_t>(Proposal::BulkMemoryOperations));
      break;
    case Proposal::RelaxSIMD:
      Proposals.set(static_cast<uint8_t>(Proposal::SIMD));
      break;
    default:
      break;
    }
  }

  void unsafeRemoveProposal(const Proposal Type) noexcept {
    Proposals.reset(static_cast<uint8_t>(Type));
    // Proposal dependency: removing a proposal removes the proposals depending
    // on it.
    switch (Type) {
    case Proposal::BulkMemoryOperations:
      Proposals.reset(static_cast<uint8_t>(Proposal::ReferenceTypes));
      [[fallthrough]];
    case Proposal::ReferenceTypes:
      Proposals.reset(static_cast<uint8_t>(Proposal::ExceptionHandling));
      Proposals.reset(static_cast<uint8_t>(Proposal::FunctionReferences));
      [[fallthrough]];
    case Proposal::FunctionReferences:
      Proposals.reset(static_cast<uint8_t>(Proposal::GC));
      break;
    case Proposal::SIMD:
      Proposals.reset(static_cast<uint8_t>(Proposal::RelaxSIMD));
      break;
    default:
      break;
    }
  }

  void unsafeAddHostRegistration(const HostRegistration Host) noexcept {
    Hosts.set(static_cast<uint8_t>(Host));
  }

  mutable std::shared_mutex Mutex;
  std::bitset<static_cast<uint8_t>(Proposal::Max)> Proposals;
  std::bitset<static_cast<uint8_t>(HostRegistration::Max)> Hosts;
  std::unordered_set<std::string, Hash::Hash> ForbiddenPlugins;

  CompilerConfigure CompilerConf;
  RuntimeConfigure RuntimeConf;
  StatisticsConfigure StatisticsConf;
  bool EnableWAT = false;
};

} // namespace WasmEdge
