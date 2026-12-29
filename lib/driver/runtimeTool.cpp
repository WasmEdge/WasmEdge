// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/component_valtype.h"
#include "common/component_variant.h"
#include "common/configure.h"
#include "common/filesystem.h"
#include "common/spdlog.h"
#include "common/types.h"
#include "common/version.h"
#include "driver/compiler.h"
#include "driver/tool.h"
#include "host/wasi/wasimodule.h"
#include "vm/component_vm.h"
#include "vm/vm.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

using namespace std::literals;

namespace WasmEdge {
namespace Driver {

std::string_view jitOptimizationLevelHelp() noexcept {
  static const std::string Help =
      "Optimization level of the LLVM IR passes of the JIT and the lazy "
      "JIT, one of " +
      std::string(optimizationLevelNames()) +
      ". The default is g with --debug-info, and 1 otherwise. The native "
      "code generator keeps its own level. Has an effect only on a core "
      "module with --run-mode=jit or --run-mode=lazyjit.";
  return Help;
}

JITOptimizationLevel
jitOptimizationLevel(bool DebugInfo,
                     const std::optional<std::string> &Name) noexcept {
  if (Name) {
    if (auto Level = findOptimizationLevel(*Name)) {
      return {*Level, {}};
    }
  }
  const auto Default = DebugInfo ? "g"sv : "1"sv;
  return {*findOptimizationLevel(Default), Name ? Default : ""sv};
}

std::optional<RunMode> parseRunModeArg(std::string_view S) noexcept {
  std::string Lower(S);
  std::transform(Lower.begin(), Lower.end(), Lower.begin(),
                 [](unsigned char C) -> char {
                   return static_cast<char>(std::tolower(C));
                 });
  if (Lower == "interpreter") {
    return RunMode::Interpreter;
  }
  if (Lower == "jit") {
    return RunMode::JIT;
  }
  if (Lower == "aot") {
    return RunMode::AOT;
  }
  if (Lower == "lazyjit") {
    return RunMode::LazyJIT;
  }
  return std::nullopt;
}

namespace {

// Helper template to parse numeric arguments and catch conversion exceptions
template <typename Converter, typename ValVec, typename TypeVec, typename TC>
bool parseNumericArg(const std::string &Value, size_t ParamIndex,
                     std::string_view TypeName, Converter Conv,
                     ValVec &FuncArgs, TypeVec &FuncArgTypes, TC TCode) {
  try {
    auto Out = Conv(Value);
    FuncArgs.emplace_back(Out);
    FuncArgTypes.emplace_back(TCode);
    return true;
  } catch (const std::invalid_argument &) {
    spdlog::error("Invalid argument '{}' for parameter {}: expected {}"sv,
                  Value, ParamIndex + 1, TypeName);
    return false;
  } catch (const std::out_of_range &) {
    spdlog::error("Argument '{}' for parameter {}: {} out of range"sv, Value,
                  ParamIndex + 1, TypeName);
    return false;
  }
}

// Helpers to convert the numeric arguments. The whole string must be a number
// in the range of the type.
int64_t toS64(const std::string &S) {
  std::size_t Pos = 0;
  const auto Val = std::stoll(S, &Pos);
  if (Pos != S.size()) {
    throw std::invalid_argument(S);
  }
  return Val;
}

uint64_t toU64(const std::string &S) {
  if (S.find('-') != std::string::npos) {
    throw std::out_of_range(S);
  }
  std::size_t Pos = 0;
  const auto Val = std::stoull(S, &Pos);
  if (Pos != S.size()) {
    throw std::invalid_argument(S);
  }
  return Val;
}

// The i32 and i64 parameters take both the signed and the unsigned ranges.
int64_t toI64(const std::string &S) {
  try {
    return toS64(S);
  } catch (const std::out_of_range &) {
    return static_cast<int64_t>(toU64(S));
  }
}

int32_t toI32(const std::string &S) {
  const auto Val = toS64(S);
  if (Val < std::numeric_limits<int32_t>::min() ||
      Val > std::numeric_limits<uint32_t>::max()) {
    throw std::out_of_range(S);
  }
  return static_cast<int32_t>(static_cast<uint32_t>(Val));
}

bool toBool(const std::string &S) {
  if (S == "true" || S == "1") {
    return true;
  }
  if (S == "false" || S == "0") {
    return false;
  }
  throw std::invalid_argument(S);
}

int8_t toS8(const std::string &S) {
  const auto Val = toS64(S);
  if (Val < std::numeric_limits<int8_t>::min() ||
      Val > std::numeric_limits<int8_t>::max()) {
    throw std::out_of_range(S);
  }
  return static_cast<int8_t>(Val);
}

uint8_t toU8(const std::string &S) {
  const auto Val = toU64(S);
  if (Val > std::numeric_limits<uint8_t>::max()) {
    throw std::out_of_range(S);
  }
  return static_cast<uint8_t>(Val);
}

int16_t toS16(const std::string &S) {
  const auto Val = toS64(S);
  if (Val < std::numeric_limits<int16_t>::min() ||
      Val > std::numeric_limits<int16_t>::max()) {
    throw std::out_of_range(S);
  }
  return static_cast<int16_t>(Val);
}

uint16_t toU16(const std::string &S) {
  const auto Val = toU64(S);
  if (Val > std::numeric_limits<uint16_t>::max()) {
    throw std::out_of_range(S);
  }
  return static_cast<uint16_t>(Val);
}

int32_t toS32(const std::string &S) {
  const auto Val = toS64(S);
  if (Val < std::numeric_limits<int32_t>::min() ||
      Val > std::numeric_limits<int32_t>::max()) {
    throw std::out_of_range(S);
  }
  return static_cast<int32_t>(Val);
}

uint32_t toU32(const std::string &S) {
  const auto Val = toU64(S);
  if (Val > std::numeric_limits<uint32_t>::max()) {
    throw std::out_of_range(S);
  }
  return static_cast<uint32_t>(Val);
}

template <typename T>
T toFloating(const std::string &S, T (&Conv)(const char *, char **)) {
  const char *Begin = S.c_str();
  char *End = nullptr;
  const auto SavedErrNo = std::exchange(errno, 0);
  const T Val = Conv(Begin, &End);
  const bool Overflow = errno == ERANGE && std::isinf(Val);
  errno = SavedErrNo;
  if (End == Begin || End != Begin + S.size()) {
    throw std::invalid_argument(S);
  }
  if (Overflow) {
    throw std::out_of_range(S);
  }
  return Val;
}

float toF32(const std::string &S) { return toFloating<float>(S, std::strtof); }

double toF64(const std::string &S) {
  return toFloating<double>(S, std::strtod);
}

// Helper to parse the arguments beyond the function parameters.
template <typename Converter, typename ValVec, typename TypeVec, typename TC>
bool parseExtraArgs(const std::vector<std::string> &Args, size_t ParamCount,
                    std::string_view TypeName, Converter Conv, ValVec &FuncArgs,
                    TypeVec &FuncArgTypes, TC TCode) {
  for (size_t I = ParamCount + 1; I < Args.size(); ++I) {
    if (!parseNumericArg(Args[I], I, TypeName, Conv, FuncArgs, FuncArgTypes,
                         TCode)) {
      return false;
    }
  }
  return true;
}

bool checkArgCount(const std::string &FuncName, size_t Expected,
                   const std::vector<std::string> &Args) {
  const size_t Got = Args.size() - 1;
  if (Got < Expected) {
    spdlog::error("function `{}` expects {} argument(s), got {}"sv, FuncName,
                  Expected, Got);
    return false;
  }
  return true;
}

// Helper to wait for the async execution until the timeout and get the result.
template <typename AsyncT>
auto getAsyncResult(
    AsyncT &&AsyncResult,
    const std::optional<std::chrono::system_clock::time_point> &Timeout) {
  if (Timeout.has_value()) {
    if (!AsyncResult.waitUntil(*Timeout)) {
      AsyncResult.cancel();
    }
  }
  return AsyncResult.get();
}

// Helper to get the exit code of a module execution that did not return.
int getFailedExitCode(const VM::VM &VM, const ErrCode &Err) {
  if (Err == ErrCode::Value::Terminated) {
    // The module exited with `proc_exit`.
    if (const auto *WasiMod = dynamic_cast<const Host::WasiModule *>(
            VM.getImportModule(HostRegistration::Wasi))) {
      return static_cast<int>(WasiMod->getExitCode());
    }
  }
  // It indicates that the execution of wasm has been aborted.
  return 128 + SIGABRT;
}

// Helper to find the type of an exported function in a validated module.
const AST::FunctionType *findExportedFuncType(const AST::Module &Mod,
                                              std::string_view Name) {
  for (const auto &ExpDesc : Mod.getExportSection().getContent()) {
    if (ExpDesc.getExternalType() != ExternalType::Function ||
        ExpDesc.getExternalName() != Name) {
      continue;
    }
    // The imported functions come first in the function index space.
    const auto Types = Mod.getTypeSection().getContent();
    uint32_t FuncIdx = ExpDesc.getExternalIndex();
    for (const auto &ImpDesc : Mod.getImportSection().getContent()) {
      if (ImpDesc.getExternalType() != ExternalType::Function) {
        continue;
      }
      if (FuncIdx == 0) {
        return &Types[ImpDesc.getExternalFuncTypeIdx()]
                    .getCompositeType()
                    .getFuncType();
      }
      --FuncIdx;
    }
    return &Types[Mod.getFunctionSection().getContent()[FuncIdx]]
                .getCompositeType()
                .getFuncType();
  }
  return nullptr;
}
} // namespace

static int
ToolOnModule(WasmEdge::VM::VM &VM, const std::string &FuncName,
             std::optional<std::chrono::system_clock::time_point> Timeout,
             struct DriverToolOptions &Opt,
             const AST::FunctionType &FuncType) noexcept {
  std::vector<ValVariant> FuncArgs;
  std::vector<ValType> FuncArgTypes;

  if (!checkArgCount(FuncName, FuncType.getParamTypes().size(),
                     Opt.Args.value())) {
    return EXIT_FAILURE;
  }

  for (size_t I = 0;
       I < FuncType.getParamTypes().size() && I + 1 < Opt.Args.value().size();
       ++I) {
    const auto TCode = FuncType.getParamTypes()[I].getCode();
    const auto &ArgValue = Opt.Args.value()[I + 1];

    switch (TCode) {
    case TypeCode::I32: {
      if (!parseNumericArg(ArgValue, I, "i32"sv, toI32, FuncArgs, FuncArgTypes,
                           TCode)) {
        return EXIT_FAILURE;
      }
      break;
    }
    case TypeCode::I64: {
      if (!parseNumericArg(ArgValue, I, "i64"sv, toI64, FuncArgs, FuncArgTypes,
                           TCode)) {
        return EXIT_FAILURE;
      }
      break;
    }
    case TypeCode::F32: {
      if (!parseNumericArg(ArgValue, I, "f32"sv, toF32, FuncArgs, FuncArgTypes,
                           TCode)) {
        return EXIT_FAILURE;
      }
      break;
    }
    case TypeCode::F64: {
      if (!parseNumericArg(ArgValue, I, "f64"sv, toF64, FuncArgs, FuncArgTypes,
                           TCode)) {
        return EXIT_FAILURE;
      }
      break;
    }
    // TODO: FuncRef and ExternRef
    default:
      break;
    }
  }
  if (!parseExtraArgs(Opt.Args.value(), FuncType.getParamTypes().size(),
                      "i64"sv, toI64, FuncArgs, FuncArgTypes, TypeCode::I64)) {
    return EXIT_FAILURE;
  }

  if (auto Result = getAsyncResult(
          VM.asyncExecute(FuncName, FuncArgs, FuncArgTypes), Timeout)) {
    // Print results.
    for (size_t I = 0; I < Result->size(); ++I) {
      switch ((*Result)[I].second.getCode()) {
      case TypeCode::I32:
        fmt::print("{}\n"sv, (*Result)[I].first.get<int32_t>());
        break;
      case TypeCode::I64:
        fmt::print("{}\n"sv, (*Result)[I].first.get<int64_t>());
        break;
      case TypeCode::F32:
        fmt::print("{}\n"sv, (*Result)[I].first.get<float>());
        break;
      case TypeCode::F64:
        fmt::print("{}\n"sv, (*Result)[I].first.get<double>());
        break;
      case TypeCode::V128:
        fmt::print("{}\n"sv, uint128((*Result)[I].first.get<uint128_t>()));
        break;
      case TypeCode::Ref: {
        if ((*Result)[I].second.isFuncRefType()) {
          fmt::print("<funcref>\n"sv);
        } else if ((*Result)[I].second.isExternRefType()) {
          fmt::print("<externref>\n"sv);
        } else {
          fmt::print("<anyref>\n"sv);
        }
        break;
      }
      case TypeCode::RefNull: {
        if ((*Result)[I].second.isFuncRefType()) {
          fmt::print("<null funcref>\n"sv);
        } else if ((*Result)[I].second.isExternRefType()) {
          fmt::print("<null externref>\n"sv);
        } else {
          fmt::print("<null anyref>\n"sv);
        }
        break;
      }
      default:
        break;
      }
    }
    return EXIT_SUCCESS;
  } else {
    return getFailedExitCode(VM, Result.error());
  }
}

static int
ToolOnComponent(WasmEdge::VM::ComponentVM &VM, const std::string &FuncName,
                std::optional<std::chrono::system_clock::time_point> Timeout,
                struct DriverToolOptions &Opt,
                const AST::Component::FuncType &FuncType) noexcept {
  std::vector<ComponentValVariant> FuncArgs;
  std::vector<ComponentValType> FuncArgTypes;

  const size_t Expected = FuncType.getParamList().size();
  const size_t Got = Opt.Args.value().size() - 1;
  if (Got != Expected) {
    spdlog::error("function `{}` expects {} argument(s), got {}"sv, FuncName,
                  Expected, Got);
    return EXIT_FAILURE;
  }

  for (size_t I = 0;
       I < FuncType.getParamList().size() && I + 1 < Opt.Args.value().size();
       ++I) {
    const auto TCode = FuncType.getParamList()[I].getValType().getCode();
    const auto &ArgValue = Opt.Args.value()[I + 1];

    switch (TCode) {
    case ComponentTypeCode::Bool: {
      if (!parseNumericArg(ArgValue, I, "bool"sv, toBool, FuncArgs,
                           FuncArgTypes, TCode)) {
        return EXIT_FAILURE;
      }
      break;
    }
    case ComponentTypeCode::S8: {
      if (!parseNumericArg(ArgValue, I, "s8"sv, toS8, FuncArgs, FuncArgTypes,
                           TCode)) {
        return EXIT_FAILURE;
      }
      break;
    }
    case ComponentTypeCode::U8: {
      if (!parseNumericArg(ArgValue, I, "u8"sv, toU8, FuncArgs, FuncArgTypes,
                           TCode)) {
        return EXIT_FAILURE;
      }
      break;
    }
    case ComponentTypeCode::S16: {
      if (!parseNumericArg(ArgValue, I, "s16"sv, toS16, FuncArgs, FuncArgTypes,
                           TCode)) {
        return EXIT_FAILURE;
      }
      break;
    }
    case ComponentTypeCode::U16: {
      if (!parseNumericArg(ArgValue, I, "u16"sv, toU16, FuncArgs, FuncArgTypes,
                           TCode)) {
        return EXIT_FAILURE;
      }
      break;
    }
    case ComponentTypeCode::S32: {
      if (!parseNumericArg(ArgValue, I, "s32"sv, toS32, FuncArgs, FuncArgTypes,
                           TCode)) {
        return EXIT_FAILURE;
      }
      break;
    }
    case ComponentTypeCode::U32: {
      if (!parseNumericArg(ArgValue, I, "u32"sv, toU32, FuncArgs, FuncArgTypes,
                           TCode)) {
        return EXIT_FAILURE;
      }
      break;
    }
    case ComponentTypeCode::S64: {
      if (!parseNumericArg(ArgValue, I, "s64"sv, toS64, FuncArgs, FuncArgTypes,
                           TCode)) {
        return EXIT_FAILURE;
      }
      break;
    }
    case ComponentTypeCode::U64: {
      if (!parseNumericArg(ArgValue, I, "u64"sv, toU64, FuncArgs, FuncArgTypes,
                           TCode)) {
        return EXIT_FAILURE;
      }
      break;
    }
    case ComponentTypeCode::F32: {
      if (!parseNumericArg(ArgValue, I, "f32"sv, toF32, FuncArgs, FuncArgTypes,
                           TCode)) {
        return EXIT_FAILURE;
      }
      break;
    }
    case ComponentTypeCode::F64: {
      if (!parseNumericArg(ArgValue, I, "f64"sv, toF64, FuncArgs, FuncArgTypes,
                           TCode)) {
        return EXIT_FAILURE;
      }
      break;
    }
    case ComponentTypeCode::String: {
      const std::string Value = Opt.Args.value()[I + 1];
      FuncArgs.emplace_back(Value);
      FuncArgTypes.emplace_back(TCode);
      break;
    }
    // TODO: COMPONENT - aggregate types cannot be spelled on the command line.
    default:
      spdlog::error(
          "function `{}` argument {} has a type that cannot be given on the command line"sv,
          FuncName, I);
      return EXIT_FAILURE;
    }
  }

  if (auto Result = getAsyncResult(
          VM.asyncExecute(FuncName, FuncArgs, FuncArgTypes), Timeout)) {
    // Print results.
    for (auto &&Val : *Result) {
      switch (Val.second.getCode()) {
      case ComponentTypeCode::Bool:
        fmt::print("{}\n"sv, std::get<bool>(Val.first));
        break;
      case ComponentTypeCode::S8:
        fmt::print("{}\n"sv, std::get<int8_t>(Val.first));
        break;
      case ComponentTypeCode::U8:
        fmt::print("{}\n"sv, std::get<uint8_t>(Val.first));
        break;
      case ComponentTypeCode::S16:
        fmt::print("{}\n"sv, std::get<int16_t>(Val.first));
        break;
      case ComponentTypeCode::U16:
        fmt::print("{}\n"sv, std::get<uint16_t>(Val.first));
        break;
      case ComponentTypeCode::S32:
        fmt::print("{}\n"sv, std::get<int32_t>(Val.first));
        break;
      case ComponentTypeCode::U32:
        fmt::print("{}\n"sv, std::get<uint32_t>(Val.first));
        break;
      case ComponentTypeCode::S64:
        fmt::print("{}\n"sv, std::get<int64_t>(Val.first));
        break;
      case ComponentTypeCode::U64:
        fmt::print("{}\n"sv, std::get<uint64_t>(Val.first));
        break;
      case ComponentTypeCode::F32:
        fmt::print("{}\n"sv, std::get<float>(Val.first));
        break;
      case ComponentTypeCode::F64:
        fmt::print("{}\n"sv, std::get<double>(Val.first));
        break;
      case ComponentTypeCode::String:
        fmt::print("{}\n"sv, std::get<std::string>(Val.first));
        break;
      default:
        break;
      }
    }

    return EXIT_SUCCESS;
  } else {
    // It indicates that the execution of wasm has been aborted.
    return 128 + SIGABRT;
  }
}

// Run a component on its own VM: the named exported function.
static int runComponent(
    const Configure &Conf, std::unique_ptr<AST::Component::Component> CompAST,
    struct DriverToolOptions &Opt,
    std::optional<std::chrono::system_clock::time_point> Timeout) noexcept {
  VM::ComponentVM CompVM(Conf);

  if (!registerLinkedModules(Opt, CompVM)) {
    return EXIT_FAILURE;
  }

  // Load, validate, and instantiate the component.
  if (auto Result = CompVM.loadWasm(std::move(CompAST)); !Result) {
    return EXIT_FAILURE;
  }
  if (auto Result = CompVM.validate(); !Result) {
    return EXIT_FAILURE;
  }
  if (auto Result = CompVM.instantiate(); !Result) {
    return EXIT_FAILURE;
  }

  // reactor mode
  if (Opt.Args.value().empty()) {
    fmt::print(stderr,
               "A function name is required when reactor mode is enabled.\n"sv);
    return EXIT_FAILURE;
  }
  const auto &FuncName = Opt.Args.value().front();
  const AST::Component::FuncType *FuncType = nullptr;
  for (const auto &Func : CompVM.getFunctionList()) {
    if (Func.first == FuncName) {
      FuncType = &Func.second;
    }
  }
  if (FuncType == nullptr) {
    fmt::print(stderr,
               "Function \"{}\" not found in the component export list.\n"sv,
               FuncName);
    return EXIT_FAILURE;
  }
  return ToolOnComponent(CompVM, FuncName, Timeout, Opt, *FuncType);
}

int Tool(struct DriverToolOptions &Opt) noexcept {
  std::ios::sync_with_stdio(false);

  Configure Conf = createConfigure(Opt);

  std::optional<std::chrono::system_clock::time_point> Timeout;
  if (Opt.TimeLim.value() > 0) {
    // A limit beyond the range of the clock never expires.
    const auto Now = std::chrono::system_clock::now();
    const auto Remain = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::time_point::max() - Now);
    if (Opt.TimeLim.value() < static_cast<uint64_t>(Remain.count())) {
      Timeout = Now + std::chrono::milliseconds(Opt.TimeLim.value());
    }
  }
  if (Opt.GasLim.value().size() > 0) {
    Conf.getStatisticsConfigure().setCostMeasuring(true);
    Conf.getStatisticsConfigure().setCostLimit(Opt.GasLim.value().back());
  }
  setMemoryPageLimit(Opt, Conf);
  setTableSizeLimit(Opt, Conf);
  Conf.getRuntimeConfigure().setMaxStackSize(Opt.StackLim.value());
  setStatisticsConfigure(Opt, Conf);
  // Determine the effective run mode.
  // Precedence: --run-mode > deprecated --enable-jit / --force-interpreter.
  RunMode RunModeFromFlag = RunMode::Interpreter;
  if (!Opt.ConfRunMode.value().empty()) {
    if (Opt.ConfEnableJIT.value() || Opt.ConfForceInterpreter.value()) {
      spdlog::warn("--run-mode overrides deprecated --enable-jit / "
                   "--force-interpreter."sv);
    }
    if (auto Mode = parseRunModeArg(Opt.ConfRunMode.value())) {
      RunModeFromFlag = *Mode;
    } else {
      spdlog::warn("Unknown --run-mode value: \"{}\"; using interpreter. "
                   "Valid values: interpreter, jit, aot, lazyjit."sv,
                   Opt.ConfRunMode.value());
      RunModeFromFlag = RunMode::Interpreter;
    }
  } else if (Opt.ConfEnableJIT.value()) {
    spdlog::warn("--enable-jit is deprecated, use --run-mode=jit instead."sv);
    RunModeFromFlag = RunMode::JIT;
  } else if (Opt.ConfForceInterpreter.value()) {
    spdlog::warn("--force-interpreter is deprecated, use "
                 "--run-mode=interpreter instead."sv);
    RunModeFromFlag = RunMode::Interpreter;
  }
  Conf.getRuntimeConfigure().setRunMode(RunModeFromFlag);
  const bool Compiled =
      RunModeFromFlag == RunMode::JIT || RunModeFromFlag == RunMode::LazyJIT;
  auto &CompilerConf = Conf.getCompilerConfigure();
  if (Opt.ConfDebugInfo.value()) {
#ifdef WASMEDGE_USE_LLVM
    if (Compiled) {
      CompilerConf.setDebugInfo(true);
    } else {
      spdlog::warn("--debug-info has an effect only with --run-mode=jit or "
                   "--run-mode=lazyjit."sv);
    }
#else
    spdlog::warn("--debug-info needs a WasmEdge built with LLVM, option "
                 "ignored."sv);
#endif
  }
  const auto &JITLevelName = Opt.PropOptimizationLevel.value();
  if (JITLevelName && !Compiled) {
    spdlog::warn("--optimize has an effect only with --run-mode=jit or "
                 "--run-mode=lazyjit."sv);
  }
  const auto JITLevel =
      jitOptimizationLevel(CompilerConf.isDebugInfo(), JITLevelName);
  if (Compiled) {
    CompilerConf.setOptimizationLevel(JITLevel.Level);
  }
  bool IsCoredumpEnabled =
      Opt.ConfEnableCoredump.value() || Opt.ConfCoredumpWasmgdb.value();
  if (IsCoredumpEnabled && RunModeFromFlag != RunMode::Interpreter) {
    spdlog::warn("The coredump generation is supported by the interpreter "
                 "only; the coredump is disabled. Use --run-mode=interpreter "
                 "to generate a coredump."sv);
    IsCoredumpEnabled = false;
  }
  if (IsCoredumpEnabled) {
    Conf.getRuntimeConfigure().setEnableCoredump(true);
    if (Opt.ConfCoredumpWasmgdb.value()) {
      Conf.getRuntimeConfigure().setCoredumpWasmgdb(true);
    }
  }
  if (Opt.ConfAFUNIX.value()) {
    Conf.getRuntimeConfigure().setAllowAFUNIX(true);
  }

  Conf.addHostRegistration(HostRegistration::Wasi);
  const auto InputPath = getInputPath(Opt);
  if (!InputPath) {
    return EXIT_FAILURE;
  }

  // Create VM and parse the WASM module or component.
  VM::VM VM(Conf);
  auto Unit = VM.getLoader().parseWasmUnit(*InputPath);
  if (!Unit) {
    return EXIT_FAILURE;
  }
  if (auto *CompAST =
          std::get_if<std::unique_ptr<AST::Component::Component>>(&*Unit)) {
    if (CompilerConf.isDebugInfo()) {
      spdlog::warn("--debug-info has no effect on a component, only on a core "
                   "module."sv);
    }
    if (JITLevelName && Compiled) {
      spdlog::warn("--optimize has no effect on a component, only on a core "
                   "module."sv);
    }
    return runComponent(Conf, std::move(*CompAST), Opt, Timeout);
  }
  if (Compiled && !JITLevel.Fallback.empty()) {
    spdlog::warn("Unknown --optimize value: \"{}\"; using {}. Valid values: "
                 "{}."sv,
                 *JITLevelName, JITLevel.Fallback, optimizationLevelNames());
  }
  auto &ModAST = std::get<std::unique_ptr<AST::Module>>(*Unit);
  const AST::Module &Mod = *ModAST;

  // Get WASI module instance.
  Host::WasiModule *WasiMod = dynamic_cast<Host::WasiModule *>(
      VM.getImportModule(HostRegistration::Wasi));
  if (WasiMod == nullptr) {
    spdlog::error("Failed to create the WASI module."sv);
    return EXIT_FAILURE;
  }

  // Load and validate the WASM module.
  if (auto Result = VM.loadWasm(std::move(ModAST)); !Result) {
    return EXIT_FAILURE;
  }
  if (auto Result = VM.validate(); !Result) {
    return EXIT_FAILURE;
  }

  auto HasValidCommandModStartFunc = [&]() {
    const auto *StartType = findExportedFuncType(Mod, "_start"sv);
    if (StartType == nullptr) {
      return false;
    }
    if (StartType->getReturnTypes().empty() &&
        StartType->getParamTypes().empty()) {
      return true;
    }
    // The type of _start is not valid for command mode. Insert _start to enter
    // reactor mode.
    Opt.Args.value().insert(Opt.Args.value().begin(), "_start");
    return false;
  };

  const bool EnterCommandMode =
      !Opt.Reactor.value() && HasValidCommandModStartFunc();

  // Initialize WASI module before any start function can run.
  const std::string ProgramName =
      u8string(InputPath->filename().replace_extension(u8path("wasm"sv)));
  WasiMod->init(Opt.Dir.value(), ProgramName, Opt.Args.value(),
                Opt.Env.value());

  if (!registerLinkedModules(Opt, VM)) {
    return EXIT_FAILURE;
  }
  if (auto Result = VM.instantiate(); !Result) {
    return EXIT_FAILURE;
  }

  if (EnterCommandMode) {
    // command mode
    if (auto Result = getAsyncResult(VM.asyncExecute("_start"sv), Timeout)) {
      return static_cast<int>(WasiMod->getExitCode());
    } else {
      return getFailedExitCode(VM, Result.error());
    }
  }

  // reactor mode
  if (Opt.Args.value().empty()) {
    fmt::print(stderr,
               "A function name is required when reactor mode is enabled.\n"sv);
    return EXIT_FAILURE;
  }
  const auto &FuncName = Opt.Args.value().front();

  // Check the exported function name and function type first.
  const auto InitFunc = "_initialize"s;
  bool HasInit = false;
  const AST::FunctionType *FuncType = nullptr;
  for (const auto &Func : VM.getFunctionList()) {
    if (Func.first == InitFunc) {
      // Found the init function.
      HasInit = true;
    }
    if (Func.first == FuncName) {
      // Found the function to invoke.
      FuncType = &Func.second;
    }
  }

  if (FuncType == nullptr) {
    fmt::print(stderr,
               "Function \"{}\" not found in the module export list.\n"sv,
               FuncName);
    return EXIT_FAILURE;
  }

  // If the initialize function was found and is not being called
  // explicitly, invoke it first.
  if (HasInit && FuncName != InitFunc) {
    if (auto Result = getAsyncResult(VM.asyncExecute(InitFunc), Timeout);
        unlikely(!Result)) {
      return getFailedExitCode(VM, Result.error());
    }
  }
  return ToolOnModule(VM, FuncName, Timeout, Opt, *FuncType);
}

} // namespace Driver
} // namespace WasmEdge
