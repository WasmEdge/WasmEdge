// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "wasmedge/wasmedge.h"

#include "common/defines.h"
#include "driver/compiler.h"
#include "driver/tool.h"
#include "driver/unitool.h"
#include "experimental/scope.hpp"
#include "host/wasi/wasimodule.h"
#include "plugin/plugin.h"
#include "system/winapi.h"
#include "vm/vm.h"
#include "llvm/codegen.h"
#include "llvm/compiler.h"

#ifdef WASMEDGE_BUILD_FUZZING
#include "driver/fuzzPO.h"
#include "driver/fuzzTool.h"
#ifdef WASMEDGE_BUILD_WAT
#include "driver/fuzzWAT.h"
#endif
#endif

#ifdef WASMEDGE_BUILD_WASI_NN_RPC
#include "driver/wasiNNRPCServerTool.h"
#endif

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// WasmEdge_ConfigureContext implementation.
struct WasmEdge_ConfigureContext {
  WasmEdge::Configure Conf;
};

// WasmEdge_StatisticsContext implementation.
struct WasmEdge_StatisticsContext {};

// WasmEdge_ASTModuleContext implementation.
struct WasmEdge_ASTModuleContext {};

// WasmEdge_FunctionTypeContext implementation.
struct WasmEdge_FunctionTypeContext {};

// WasmEdge_TableTypeContext implementation.
struct WasmEdge_TableTypeContext {};

// WasmEdge_MemoryTypeContext implementation.
struct WasmEdge_MemoryTypeContext {};

// WasmEdge_TagTypeContext implementation.
struct WasmEdge_TagTypeContext {};

// WasmEdge_GlobalTypeContext implementation.
struct WasmEdge_GlobalTypeContext {};

// WasmEdge_ImportTypeContext implementation.
struct WasmEdge_ImportTypeContext {};

// WasmEdge_ExportTypeContext implementation.
struct WasmEdge_ExportTypeContext {};

// WasmEdge_CompilerContext implementation.
struct WasmEdge_CompilerContext {
#ifdef WASMEDGE_USE_LLVM
  WasmEdge_CompilerContext(const WasmEdge::Configure &Conf) noexcept
      : Compiler(Conf), CodeGen(Conf), Load(Conf), Valid(Conf) {}
  WasmEdge::LLVM::Compiler Compiler;
  WasmEdge::LLVM::CodeGen CodeGen;
  WasmEdge::Loader::Loader Load;
  WasmEdge::Validator::Validator Valid;
#endif
};

// WasmEdge_LoaderContext implementation.
struct WasmEdge_LoaderContext {};

// WasmEdge_ValidatorContext implementation.
struct WasmEdge_ValidatorContext {};

// WasmEdge_ExecutorContext implementation.
struct WasmEdge_ExecutorContext {};

// WasmEdge_StoreContext implementation.
struct WasmEdge_StoreContext {};

// WasmEdge_ModuleInstanceContext implementation.
struct WasmEdge_ModuleInstanceContext {};

// WasmEdge_FunctionInstanceContext implementation.
struct WasmEdge_FunctionInstanceContext {};

// WasmEdge_TableInstanceContext implementation.
struct WasmEdge_TableInstanceContext {};

// WasmEdge_MemoryInstanceContext implementation.
struct WasmEdge_MemoryInstanceContext {};

// WasmEdge_TagInstanceContext implementation.
struct WasmEdge_TagInstanceContext {};

// WasmEdge_GlobalInstanceContext implementation.
struct WasmEdge_GlobalInstanceContext {};

// WasmEdge_CallingFrameContext implementation.
struct WasmEdge_CallingFrameContext {};

// WasmEdge_Async implementation.
struct WasmEdge_Async {
  template <typename... Args>
  WasmEdge_Async(Args &&...Vals) noexcept
      : Async(std::forward<Args>(Vals)...) {}
  WasmEdge::Async<WasmEdge::Expect<
      std::vector<std::pair<WasmEdge::ValVariant, WasmEdge::ValType>>>>
      Async;
};

// WasmEdge_VMContext implementation.
struct WasmEdge_VMContext {
  template <typename... Args>
  WasmEdge_VMContext(Args &&...Vals) noexcept
      : VM(std::forward<Args>(Vals)...) {}
  WasmEdge::VM::VM VM;
};

// WasmEdge_PluginContext implementation.
struct WasmEdge_PluginContext {};

namespace {

using namespace WasmEdge;

// Helper function for returning a WasmEdge_Result by error code.
inline constexpr WasmEdge_Result
genWasmEdge_Result(const ErrCode::Value &Code) noexcept {
  return WasmEdge_Result{/* Code */ static_cast<uint32_t>(Code) & 0x00FFFFFFU};
}
inline constexpr WasmEdge_Result
genWasmEdge_Result(const ErrCode &Code) noexcept {
  return WasmEdge_Result{/* Code */ Code.operator uint32_t()};
}

// Helper function for returning a struct uint128_t / int128_t
// from class WasmEdge::uint128_t / WasmEdge::int128_t.
template <typename C>
inline constexpr ::uint128_t to_uint128_t(C Val) noexcept {
#if defined(__x86_64__) || defined(__aarch64__) ||                             \
    (defined(__riscv) && __riscv_xlen == 64) || defined(__s390x__)
#if defined(_WIN64)
  return {/* Low */ static_cast<uint64_t>(Val),
          /* High */ static_cast<uint64_t>(Val >> 64)};
#else
  return Val;
#endif
#else
  return {/* Low */ Val.low(), /* High */ static_cast<uint64_t>(Val.high())};
#endif
}
template <typename C> inline constexpr ::int128_t to_int128_t(C Val) noexcept {
#if defined(__x86_64__) || defined(__aarch64__) ||                             \
    (defined(__riscv) && __riscv_xlen == 64) || defined(__s390x__)
#if defined(_WIN64)
  return {/* Low */ static_cast<uint64_t>(Val),
          /* High */ static_cast<int64_t>(Val >> 64)};
#else
  return Val;
#endif
#else
  return {/* Low */ Val.low(), /* High */ Val.high()};
#endif
}

// Helper function for returning a class WasmEdge::uint128_t /
// WasmEdge::int128_t from struct uint128_t / int128_t.
template <typename C, typename T>
inline constexpr C to_WasmEdge_128_t(T Val) noexcept {
#if defined(__x86_64__) || defined(__aarch64__) ||                             \
    (defined(__riscv) && __riscv_xlen == 64) || defined(__s390x__)
#if defined(_WIN64)
  const WasmEdge::uint128_t High = static_cast<uint64_t>(Val.High);
  return static_cast<C>((High << 64) | Val.Low);
#else
  return Val;
#endif
#else
  return C(Val.High, Val.Low);
#endif
}

// Helper functions for returning a WasmEdge::ValType by WasmEdge_ValType.
inline ValType genValType(const WasmEdge_ValType &T) noexcept {
  std::array<uint8_t, 8> R;
  std::copy_n(T.Data, 8, R.begin());
  return ValType(R);
}

// Helper function for checking a value type from the C API.
inline bool isValType(const WasmEdge_ValType &T) noexcept {
  const ValType VT = genValType(T);
  return VT.isNumType() || VT.isRefType();
}

// Helper functions for checking the enumeration values from the C API.
inline constexpr bool isProposal(const WasmEdge_Proposal Prop) noexcept {
  return static_cast<uint32_t>(Prop) <
         static_cast<uint32_t>(WasmEdge::Proposal::Max);
}
inline constexpr bool isStandard(const WasmEdge_Standard Std) noexcept {
  return static_cast<uint32_t>(Std) <
         static_cast<uint32_t>(WasmEdge::Standard::Max);
}
inline constexpr bool
isHostRegistration(const WasmEdge_HostRegistration Host) noexcept {
  return static_cast<uint32_t>(Host) <
         static_cast<uint32_t>(WasmEdge::HostRegistration::Max);
}
inline constexpr bool isRunMode(const WasmEdge_RunMode Mode) noexcept {
  return static_cast<uint32_t>(Mode) <=
         static_cast<uint32_t>(WasmEdge_RunMode_LazyJIT);
}
inline constexpr bool
isOptimizationLevel(const WasmEdge_CompilerOptimizationLevel Level) noexcept {
  return static_cast<uint32_t>(Level) <=
         static_cast<uint32_t>(WasmEdge_CompilerOptimizationLevel_Og);
}
inline constexpr bool
isOutputFormat(const WasmEdge_CompilerOutputFormat Format) noexcept {
  return static_cast<uint32_t>(Format) <=
         static_cast<uint32_t>(WasmEdge_CompilerOutputFormat_Wasm);
}

inline std::filesystem::path genPath(const char *Path) {
  return (Path && *Path) ? std::filesystem::absolute(Path)
                         : std::filesystem::path();
}

// Helper functions for returning a WasmEdge_ValType by WasmEdge::ValType.
inline WasmEdge_ValType genWasmEdge_ValType(const ValType &T) noexcept {
  WasmEdge_ValType VT;
  std::copy_n(T.getRawData().cbegin(), 8, VT.Data);
  return VT;
}

// Helper functions for returning a WasmEdge_Value by various values.
template <typename T>
inline WasmEdge_Value genWasmEdge_Value(const T &Val) noexcept {
  return WasmEdge_Value{
      /* Value */ to_uint128_t(ValVariant(Val).unwrap()),
      /* Type */ genWasmEdge_ValType(WasmEdge::ValTypeFromType<T>())};
}
inline WasmEdge_Value genWasmEdge_Value(const RefVariant &Val,
                                        const ValType &T) noexcept {
  decltype(std::declval<const ValVariant &>().unwrap()) Bits{};
  std::memcpy(static_cast<void *>(&Bits), &Val, sizeof(RefVariant));
  return WasmEdge_Value{/* Value */ to_uint128_t(Bits),
                        /* Type */ genWasmEdge_ValType(T)};
}
inline WasmEdge_Value genWasmEdge_Value(const ValVariant &Val,
                                        const ValType &T) noexcept {
  if (T.isRefType()) {
    return genWasmEdge_Value(Val.get<RefVariant>(), T);
  }
  return WasmEdge_Value{/* Value */ to_uint128_t(Val.unwrap()),
                        /* Type */ genWasmEdge_ValType(T)};
}

// Helper function for converting a WasmEdge_Value array to a ValVariant
// vector.
inline std::pair<std::vector<ValVariant>, std::vector<ValType>>
genParamPair(const WasmEdge_Value *Val, const uint32_t Len) {
  // Nullable-value handling for reference-type checking is delegated to the
  // executor.
  std::vector<ValVariant> VVec;
  std::vector<ValType> TVec;
  if (Val == nullptr) {
    return {VVec, TVec};
  }
  VVec.resize(Len);
  TVec.resize(Len);
  for (uint32_t I = 0; I < Len; I++) {
    TVec[I] = genValType(Val[I].Type);
    switch (TVec[I].getCode()) {
    case TypeCode::I32:
      VVec[I] = ValVariant::wrap<uint32_t>(
          to_WasmEdge_128_t<WasmEdge::uint128_t>(Val[I].Value));
      break;
    case TypeCode::I64:
      VVec[I] = ValVariant::wrap<uint64_t>(
          to_WasmEdge_128_t<WasmEdge::uint128_t>(Val[I].Value));
      break;
    case TypeCode::F32:
      VVec[I] = ValVariant::wrap<float>(
          to_WasmEdge_128_t<WasmEdge::uint128_t>(Val[I].Value));
      break;
    case TypeCode::F64:
      VVec[I] = ValVariant::wrap<double>(
          to_WasmEdge_128_t<WasmEdge::uint128_t>(Val[I].Value));
      break;
    case TypeCode::V128:
      VVec[I] = ValVariant::wrap<WasmEdge::uint128_t>(
          to_WasmEdge_128_t<WasmEdge::uint128_t>(Val[I].Value));
      break;
    case TypeCode::Ref:
    case TypeCode::RefNull: {
      VVec[I] = ValVariant::wrap<RefVariant>(
          to_WasmEdge_128_t<WasmEdge::uint128_t>(Val[I].Value));
      break;
    }
    default:
      // The signature check of the executor rejects an unknown value type.
      break;
    }
  }
  return {VVec, TVec};
}

// Helper function for making a Span to a uint8_t array.
template <typename T>
inline constexpr Span<const T> genSpan(const T *Buf,
                                       const uint64_t Len) noexcept {
  if (Buf && Len > 0) {
    return Span<const T>(Buf, Len);
  }
  return Span<const T>();
}

// Helper functions for converting WasmEdge_String to std::String.
inline std::string_view genStrView(const WasmEdge_String S) noexcept {
  return std::string_view(S.Buf, S.Length);
}

// Helper functions for converting a ValVariant vector to a WasmEdge_Value
// array.
inline constexpr void
fillWasmEdge_ValueArr(Span<const std::pair<ValVariant, ValType>> Vec,
                      WasmEdge_Value *Val, const uint32_t Len) noexcept {
  if (Val == nullptr) {
    return;
  }
  for (uint32_t I = 0; I < Len && I < Vec.size(); I++) {
    Val[I] = genWasmEdge_Value(Vec[I].first, Vec[I].second);
  }
}

// Helper template to run and return result.
auto EmptyThen = [](auto &&) noexcept {};
template <typename T> inline bool isContext(T *Cxt) noexcept {
  return (Cxt != nullptr);
}
template <typename T, typename... Args>
inline bool isContext(T *Cxt, Args *...Cxts) noexcept {
  return isContext(Cxt) && isContext(Cxts...);
}
// Helper to log and convert exceptions at the C API boundary.
inline WasmEdge_Result handleCAPIError() noexcept {
  try {
    throw;
  } catch (const std::bad_alloc &) {
    spdlog::error("C API failed: memory allocation failure"sv);
  } catch (const std::exception &E) {
    spdlog::error("C API failed: {}"sv, E.what());
  } catch (...) {
    spdlog::error("C API failed: unknown exception"sv);
  }
  return genWasmEdge_Result(ErrCode::Value::RuntimeError);
}

template <typename T, typename U, typename... CxtT>
inline WasmEdge_Result wrap(T &&Proc, U &&Then, CxtT *...Cxts) noexcept {
  if (isContext(Cxts...)) {
    try {
      if (auto Res = Proc()) {
        Then(Res);
        return genWasmEdge_Result(ErrCode::Value::Success);
      } else {
        return genWasmEdge_Result(Res.error());
      }
    } catch (...) {
      return handleCAPIError();
    }
  } else {
    return genWasmEdge_Result(ErrCode::Value::WrongVMWorkflow);
  }
}

// Helper function for retrieving exported maps.
template <typename T>
inline uint32_t fillMap(const std::map<std::string, T *, std::less<>> &Map,
                        WasmEdge_String *Names, const uint32_t Len) noexcept {
  uint32_t I = 0;
  for (auto &&Pair : Map) {
    if (I >= Len) {
      break;
    }
    if (Names) {
      Names[I] = WasmEdge_String{
          /* Length */ static_cast<uint32_t>(Pair.first.length()),
          /* Buf */ Pair.first.data()};
    }
    I++;
  }
  return static_cast<uint32_t>(Map.size());
}

// Helper functions of context conversions.
#define CONVTO(SIMP, INST, NAME, QUANT)                                        \
  inline QUANT auto *to##SIMP##Cxt(QUANT INST *Cxt) noexcept {                 \
    return reinterpret_cast<QUANT WasmEdge_##NAME##Context *>(Cxt);            \
  }
CONVTO(Stat, Statistics::Statistics, Statistics, )
CONVTO(ASTMod, AST::Module, ASTModule, )
CONVTO(Limit, AST::Limit, Limit, )
CONVTO(Limit, AST::Limit, Limit, const)
CONVTO(FuncType, AST::FunctionType, FunctionType, )
CONVTO(FuncType, AST::FunctionType, FunctionType, const)
CONVTO(TabType, AST::TableType, TableType, )
CONVTO(TabType, AST::TableType, TableType, const)
CONVTO(MemType, AST::MemoryType, MemoryType, )
CONVTO(MemType, AST::MemoryType, MemoryType, const)
CONVTO(TagType, AST::TagType, TagType, const)
CONVTO(GlobType, AST::GlobalType, GlobalType, )
CONVTO(GlobType, AST::GlobalType, GlobalType, const)
CONVTO(ImpType, AST::ImportDesc, ImportType, const)
CONVTO(ExpType, AST::ExportDesc, ExportType, const)
CONVTO(Store, Runtime::StoreManager, Store, )
CONVTO(Loader, Loader::Loader, Loader, )
CONVTO(Validator, Validator::Validator, Validator, )
CONVTO(Executor, Executor::Executor, Executor, )
CONVTO(Mod, Runtime::Instance::ModuleInstance, ModuleInstance, )
CONVTO(Mod, Runtime::Instance::ModuleInstance, ModuleInstance, const)
CONVTO(Func, Runtime::Instance::FunctionInstance, FunctionInstance, )
CONVTO(Func, Runtime::Instance::FunctionInstance, FunctionInstance, const)
CONVTO(Tab, Runtime::Instance::TableInstance, TableInstance, )
CONVTO(Mem, Runtime::Instance::MemoryInstance, MemoryInstance, )
CONVTO(Tag, Runtime::Instance::TagInstance, TagInstance, )
CONVTO(Glob, Runtime::Instance::GlobalInstance, GlobalInstance, )
CONVTO(CallFrame, Runtime::CallingFrame, CallingFrame, const)
CONVTO(Plugin, Plugin::Plugin, Plugin, const)
#undef CONVTO

#define CONVFROM(SIMP, INST, NAME, QUANT)                                      \
  inline QUANT auto *from##SIMP##Cxt(                                          \
      QUANT WasmEdge_##NAME##Context *Cxt) noexcept {                          \
    return reinterpret_cast<QUANT INST *>(Cxt);                                \
  }
CONVFROM(Stat, Statistics::Statistics, Statistics, )
CONVFROM(Stat, Statistics::Statistics, Statistics, const)
CONVFROM(ASTMod, AST::Module, ASTModule, )
CONVFROM(ASTMod, AST::Module, ASTModule, const)
CONVFROM(Limit, AST::Limit, Limit, )
CONVFROM(Limit, AST::Limit, Limit, const)
CONVFROM(FuncType, AST::FunctionType, FunctionType, )
CONVFROM(FuncType, AST::FunctionType, FunctionType, const)
CONVFROM(TabType, AST::TableType, TableType, )
CONVFROM(TabType, AST::TableType, TableType, const)
CONVFROM(MemType, AST::MemoryType, MemoryType, )
CONVFROM(MemType, AST::MemoryType, MemoryType, const)
CONVFROM(TagType, AST::TagType, TagType, const)
CONVFROM(GlobType, AST::GlobalType, GlobalType, )
CONVFROM(GlobType, AST::GlobalType, GlobalType, const)
CONVFROM(ImpType, AST::ImportDesc, ImportType, const)
CONVFROM(ExpType, AST::ExportDesc, ExportType, const)
CONVFROM(Store, Runtime::StoreManager, Store, )
CONVFROM(Store, Runtime::StoreManager, Store, const)
CONVFROM(Loader, Loader::Loader, Loader, )
CONVFROM(Validator, Validator::Validator, Validator, )
CONVFROM(Executor, Executor::Executor, Executor, )
CONVFROM(Mod, Runtime::Instance::ModuleInstance, ModuleInstance, )
CONVFROM(Mod, Runtime::Instance::ModuleInstance, ModuleInstance, const)
CONVFROM(Func, Runtime::Instance::FunctionInstance, FunctionInstance, )
CONVFROM(Func, Runtime::Instance::FunctionInstance, FunctionInstance, const)
CONVFROM(Tab, Runtime::Instance::TableInstance, TableInstance, )
CONVFROM(Tab, Runtime::Instance::TableInstance, TableInstance, const)
CONVFROM(Mem, Runtime::Instance::MemoryInstance, MemoryInstance, )
CONVFROM(Mem, Runtime::Instance::MemoryInstance, MemoryInstance, const)
CONVFROM(Tag, Runtime::Instance::TagInstance, TagInstance, const)
CONVFROM(Glob, Runtime::Instance::GlobalInstance, GlobalInstance, )
CONVFROM(Glob, Runtime::Instance::GlobalInstance, GlobalInstance, const)
CONVFROM(CallFrame, Runtime::CallingFrame, CallingFrame, const)
CONVFROM(Plugin, Plugin::Plugin, Plugin, const)
#undef CONVFROM

// C API Host function class
class CAPIHostFunc : public Runtime::HostFunctionBase {
public:
  CAPIHostFunc(const AST::FunctionType *Type, WasmEdge_HostFunc_t FuncPtr,
               void *ExtData, const uint64_t FuncCost = 0)
      : Runtime::HostFunctionBase(FuncCost), Func(FuncPtr), Wrap(nullptr),
        Binding(nullptr), Data(ExtData) {
    DefType.getCompositeType().getFuncType() = *Type;
  }
  CAPIHostFunc(const AST::FunctionType *Type, WasmEdge_WrapFunc_t WrapPtr,
               void *BindingPtr, void *ExtData, const uint64_t FuncCost = 0)
      : Runtime::HostFunctionBase(FuncCost), Func(nullptr), Wrap(WrapPtr),
        Binding(BindingPtr), Data(ExtData) {
    DefType.getCompositeType().getFuncType() = *Type;
  }
  ~CAPIHostFunc() noexcept override = default;

  Expect<void> run(const Runtime::CallingFrame &CallFrame,
                   Span<const ValVariant> Args,
                   Span<ValVariant> Rets) override {
    auto &FuncType = DefType.getCompositeType().getFuncType();
    std::vector<WasmEdge_Value> Params(FuncType.getParamTypes().size()),
        Returns(FuncType.getReturnTypes().size());
    for (uint32_t I = 0; I < Args.size(); I++) {
      Params[I] = genWasmEdge_Value(Args[I], FuncType.getParamTypes()[I]);
    }
    WasmEdge_Value *PPtr = Params.size() ? (&Params[0]) : nullptr;
    WasmEdge_Value *RPtr = Returns.size() ? (&Returns[0]) : nullptr;
    auto *CallFrameCxt = toCallFrameCxt(&CallFrame);
    WasmEdge_Result Stat;
    if (Func) {
      Stat = Func(Data, CallFrameCxt, PPtr, RPtr);
    } else {
      Stat = Wrap(Binding, Data, CallFrameCxt, PPtr,
                  static_cast<uint32_t>(Params.size()), RPtr,
                  static_cast<uint32_t>(Returns.size()));
    }
    for (uint32_t I = 0; I < Rets.size(); I++) {
      Rets[I] = to_WasmEdge_128_t<WasmEdge::uint128_t>(Returns[I].Value);
    }
    if (WasmEdge_ResultOK(Stat)) {
      if (WasmEdge_ResultGetCode(Stat) == 0x01U) {
        return Unexpect(ErrCode::Value::Terminated);
      }
    } else {
      return Unexpect(
          static_cast<ErrCategory>(WasmEdge_ResultGetCategory(Stat)),
          WasmEdge_ResultGetCode(Stat));
    }
    return {};
  }
  void *getData() const noexcept { return Data; }

private:
  WasmEdge_HostFunc_t Func;
  WasmEdge_WrapFunc_t Wrap;
  void *Binding;
  void *Data;
};

#ifdef WASMEDGE_USE_LLVM
// Compile the module bytes Data into the file OutputPath. The file entry point
// and the buffer entry point share these stages: the parse, the validation,
// the binary that the output embeds, the compilation, and the code
// generation. Each entry point checks the compiler configuration first, so
// that the file entry point does not read the file for a configuration that
// the compiler does not support. Data must stay alive until the function
// returns. The function is not noexcept, so that an exception of a stage
// reaches the wrap() of the caller, which gives an error.
WasmEdge::Expect<void> compileBytes(WasmEdge_CompilerContext &Cxt,
                                    Span<const WasmEdge::Byte> Data,
                                    const std::filesystem::path &OutputPath) {
  EXPECTED_TRY(auto Input, Cxt.Load.parseCompileInput(Data));
  EXPECTED_TRY(Cxt.Valid.validate(*Input.Module));
  EXPECTED_TRY(auto Binary, Cxt.Load.compileBinary(Input));
  EXPECTED_TRY(auto Compiled,
               Cxt.Compiler.compile(
                   *Input.Module, WasmEdge::LLVM::Compiler::Consumer::CodeGen));
  return Cxt.CodeGen.codegen(Binary, std::move(Compiled), OutputPath);
}
#endif

} // namespace

#ifdef __cplusplus
extern "C" {
#endif

// >>>>>>>> WasmEdge version functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT const char *WasmEdge_VersionGet(void) noexcept {
  return WASMEDGE_VERSION;
}

WASMEDGE_CAPI_EXPORT uint32_t WasmEdge_VersionGetMajor(void) noexcept {
  return WASMEDGE_VERSION_MAJOR;
}

WASMEDGE_CAPI_EXPORT uint32_t WasmEdge_VersionGetMinor(void) noexcept {
  return WASMEDGE_VERSION_MINOR;
}

WASMEDGE_CAPI_EXPORT uint32_t WasmEdge_VersionGetPatch(void) noexcept {
  return WASMEDGE_VERSION_PATCH;
}

// <<<<<<<< WasmEdge version functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge logging functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT void WasmEdge_LogSetErrorLevel(void) noexcept {
  WasmEdge::Log::setErrorLoggingLevel();
}

WASMEDGE_CAPI_EXPORT void WasmEdge_LogSetDebugLevel(void) noexcept {
  WasmEdge::Log::setDebugLoggingLevel();
}

WASMEDGE_CAPI_EXPORT void WasmEdge_LogOff(void) noexcept {
  WasmEdge::Log::setLogOff();
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_LogSetLevel(WasmEdge_LogLevel Level) noexcept {
  switch (Level) {
  case WasmEdge_LogLevel_Trace:
    WasmEdge::Log::setTraceLoggingLevel();
    break;
  case WasmEdge_LogLevel_Debug:
    WasmEdge::Log::setDebugLoggingLevel();
    break;
  case WasmEdge_LogLevel_Info:
    WasmEdge::Log::setInfoLoggingLevel();
    break;
  case WasmEdge_LogLevel_Warn:
    WasmEdge::Log::setWarnLoggingLevel();
    break;
  case WasmEdge_LogLevel_Error:
    WasmEdge::Log::setErrorLoggingLevel();
    break;
  case WasmEdge_LogLevel_Critical:
    WasmEdge::Log::setCriticalLoggingLevel();
    break;
  }
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_LogSetCallback(WasmEdge_LogCallback_t Callback) noexcept {
  if (Callback) {
    WasmEdge::Log::setLoggingCallback(
        [Callback](const spdlog::details::log_msg &Msg) {
          WasmEdge_LogMessage Message;

          Message.Message = WasmEdge_String{
              /* Length */ static_cast<uint32_t>(Msg.payload.size()),
              /* Buf */ Msg.payload.data()};
          Message.LoggerName = WasmEdge_String{
              /* Length */ static_cast<uint32_t>(Msg.logger_name.size()),
              /* Buf */ Msg.logger_name.data()};
          Message.Level = static_cast<WasmEdge_LogLevel>(Msg.level);
          Message.Time = std::chrono::system_clock::to_time_t(Msg.time);
          Message.ThreadId = static_cast<uint64_t>(Msg.thread_id);

          Callback(&Message);
        });
  } else {
    WasmEdge::Log::setLoggingCallback({});
  }
}

// <<<<<<<< WasmEdge logging functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge valtype functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT WasmEdge_ValType WasmEdge_ValTypeGenI32(void) noexcept {
  return genWasmEdge_ValType(ValType(TypeCode::I32));
}

WASMEDGE_CAPI_EXPORT WasmEdge_ValType WasmEdge_ValTypeGenI64(void) noexcept {
  return genWasmEdge_ValType(ValType(TypeCode::I64));
}

WASMEDGE_CAPI_EXPORT WasmEdge_ValType WasmEdge_ValTypeGenF32(void) noexcept {
  return genWasmEdge_ValType(ValType(TypeCode::F32));
}

WASMEDGE_CAPI_EXPORT WasmEdge_ValType WasmEdge_ValTypeGenF64(void) noexcept {
  return genWasmEdge_ValType(ValType(TypeCode::F64));
}

WASMEDGE_CAPI_EXPORT WasmEdge_ValType WasmEdge_ValTypeGenV128(void) noexcept {
  return genWasmEdge_ValType(ValType(TypeCode::V128));
}

WASMEDGE_CAPI_EXPORT WasmEdge_ValType
WasmEdge_ValTypeGenFuncRef(void) noexcept {
  return genWasmEdge_ValType(ValType(TypeCode::FuncRef));
}

WASMEDGE_CAPI_EXPORT WasmEdge_ValType
WasmEdge_ValTypeGenExternRef(void) noexcept {
  return genWasmEdge_ValType(ValType(TypeCode::ExternRef));
}

WASMEDGE_CAPI_EXPORT bool
WasmEdge_ValTypeIsEqual(const WasmEdge_ValType ValType1,
                        const WasmEdge_ValType ValType2) noexcept {
  return genValType(ValType1) == genValType(ValType2);
}

WASMEDGE_CAPI_EXPORT bool
WasmEdge_ValTypeIsI32(const WasmEdge_ValType ValType) noexcept {
  return genValType(ValType).getCode() == WasmEdge::TypeCode::I32;
}

WASMEDGE_CAPI_EXPORT bool
WasmEdge_ValTypeIsI64(const WasmEdge_ValType ValType) noexcept {
  return genValType(ValType).getCode() == WasmEdge::TypeCode::I64;
}

WASMEDGE_CAPI_EXPORT bool
WasmEdge_ValTypeIsF32(const WasmEdge_ValType ValType) noexcept {
  return genValType(ValType).getCode() == WasmEdge::TypeCode::F32;
}

WASMEDGE_CAPI_EXPORT bool
WasmEdge_ValTypeIsF64(const WasmEdge_ValType ValType) noexcept {
  return genValType(ValType).getCode() == WasmEdge::TypeCode::F64;
}

WASMEDGE_CAPI_EXPORT bool
WasmEdge_ValTypeIsV128(const WasmEdge_ValType ValType) noexcept {
  return genValType(ValType).getCode() == WasmEdge::TypeCode::V128;
}

WASMEDGE_CAPI_EXPORT bool
WasmEdge_ValTypeIsFuncRef(const WasmEdge_ValType ValType) noexcept {
  return genValType(ValType).isFuncRefType();
}

WASMEDGE_CAPI_EXPORT bool
WasmEdge_ValTypeIsExternRef(const WasmEdge_ValType ValType) noexcept {
  return genValType(ValType).isExternRefType();
}

WASMEDGE_CAPI_EXPORT bool
WasmEdge_ValTypeIsRef(const WasmEdge_ValType ValType) noexcept {
  return genValType(ValType).isRefType();
}

WASMEDGE_CAPI_EXPORT bool
WasmEdge_ValTypeIsRefNull(const WasmEdge_ValType ValType) noexcept {
  return genValType(ValType).isNullableRefType();
}

// <<<<<<<< WasmEdge valtype functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge value functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT WasmEdge_Value
WasmEdge_ValueGenI32(const int32_t Val) noexcept {
  return genWasmEdge_Value(Val);
}

WASMEDGE_CAPI_EXPORT WasmEdge_Value
WasmEdge_ValueGenI64(const int64_t Val) noexcept {
  return genWasmEdge_Value(Val);
}

WASMEDGE_CAPI_EXPORT WasmEdge_Value
WasmEdge_ValueGenF32(const float Val) noexcept {
  return genWasmEdge_Value(Val);
}

WASMEDGE_CAPI_EXPORT WasmEdge_Value
WasmEdge_ValueGenF64(const double Val) noexcept {
  return genWasmEdge_Value(Val);
}

WASMEDGE_CAPI_EXPORT WasmEdge_Value
WasmEdge_ValueGenV128(const ::int128_t Val) noexcept {
  return genWasmEdge_Value(to_WasmEdge_128_t<WasmEdge::int128_t>(Val));
}

WASMEDGE_CAPI_EXPORT WasmEdge_Value
WasmEdge_ValueGenFuncRef(const WasmEdge_FunctionInstanceContext *Cxt) noexcept {
  return genWasmEdge_Value(WasmEdge::RefVariant::makeFunc(fromFuncCxt(Cxt)),
                           TypeCode::FuncRef);
}

WASMEDGE_CAPI_EXPORT WasmEdge_Value
WasmEdge_ValueGenExternRef(void *Ref) noexcept {
  return genWasmEdge_Value(WasmEdge::RefVariant::makeExtern(Ref),
                           TypeCode::ExternRef);
}

WASMEDGE_CAPI_EXPORT int32_t
WasmEdge_ValueGetI32(const WasmEdge_Value Val) noexcept {
  return WasmEdge::ValVariant::wrap<int32_t>(
             to_WasmEdge_128_t<WasmEdge::uint128_t>(Val.Value))
      .get<int32_t>();
}

WASMEDGE_CAPI_EXPORT int64_t
WasmEdge_ValueGetI64(const WasmEdge_Value Val) noexcept {
  return WasmEdge::ValVariant::wrap<int64_t>(
             to_WasmEdge_128_t<WasmEdge::uint128_t>(Val.Value))
      .get<int64_t>();
}

WASMEDGE_CAPI_EXPORT float
WasmEdge_ValueGetF32(const WasmEdge_Value Val) noexcept {
  return WasmEdge::ValVariant::wrap<float>(
             to_WasmEdge_128_t<WasmEdge::uint128_t>(Val.Value))
      .get<float>();
}

WASMEDGE_CAPI_EXPORT double
WasmEdge_ValueGetF64(const WasmEdge_Value Val) noexcept {
  return WasmEdge::ValVariant::wrap<double>(
             to_WasmEdge_128_t<WasmEdge::uint128_t>(Val.Value))
      .get<double>();
}

WASMEDGE_CAPI_EXPORT ::int128_t
WasmEdge_ValueGetV128(const WasmEdge_Value Val) noexcept {
  return to_int128_t(WasmEdge::ValVariant::wrap<WasmEdge::int128_t>(
                         to_WasmEdge_128_t<WasmEdge::uint128_t>(Val.Value))
                         .get<WasmEdge::int128_t>());
}

WASMEDGE_CAPI_EXPORT bool
WasmEdge_ValueIsNullRef(const WasmEdge_Value Val) noexcept {
  if (!WasmEdge_ValTypeIsRef(Val.Type)) {
    return false;
  }
  return WasmEdge::ValVariant::wrap<WasmEdge::RefVariant>(
             to_WasmEdge_128_t<WasmEdge::uint128_t>(Val.Value))
      .get<WasmEdge::RefVariant>()
      .isNull();
}

WASMEDGE_CAPI_EXPORT const WasmEdge_FunctionInstanceContext *
WasmEdge_ValueGetFuncRef(const WasmEdge_Value Val) noexcept {
  if (const auto Type = genValType(Val.Type);
      !Type.isRefType() || (Type.isAbsHeapType() && !Type.isFuncRefType())) {
    return nullptr;
  }
  return toFuncCxt(WasmEdge::retrieveFuncRef(
      WasmEdge::ValVariant::wrap<WasmEdge::RefVariant>(
          to_WasmEdge_128_t<WasmEdge::uint128_t>(Val.Value))
          .get<WasmEdge::RefVariant>()));
}

WASMEDGE_CAPI_EXPORT void *
WasmEdge_ValueGetExternRef(const WasmEdge_Value Val) noexcept {
  const WasmEdge::RefVariant Ref =
      WasmEdge::ValVariant::wrap<WasmEdge::RefVariant>(
          to_WasmEdge_128_t<WasmEdge::uint128_t>(Val.Value))
          .get<WasmEdge::RefVariant>();
  if (!genValType(Val.Type).isExternRefType()) {
    return nullptr;
  }
  return WasmEdge::retrieveExternRef<void>(Ref);
}

// <<<<<<<< WasmEdge value functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge string functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT WasmEdge_String
WasmEdge_StringCreateByCString(const char *Str) noexcept {
  if (Str) {
    return WasmEdge_StringCreateByBuffer(
        Str, static_cast<uint32_t>(std::strlen(Str)));
  }
  return WasmEdge_String{/* Length */ 0, /* Buf */ nullptr};
}

WASMEDGE_CAPI_EXPORT WasmEdge_String
WasmEdge_StringCreateByBuffer(const char *Buf, const uint32_t Len) noexcept {
  try {
    if (Buf && Len) {
      char *Str = new char[Len];
      std::copy_n(Buf, Len, Str);
      return WasmEdge_String{/* Length */ Len, /* Buf */ Str};
    }
  } catch (...) {
    handleCAPIError();
  }
  return WasmEdge_String{/* Length */ 0, /* Buf */ nullptr};
}

WASMEDGE_CAPI_EXPORT WasmEdge_String
WasmEdge_StringWrap(const char *Buf, const uint32_t Len) noexcept {
  return WasmEdge_String{/* Length */ Len, /* Buf */ Buf};
}

WASMEDGE_CAPI_EXPORT bool
WasmEdge_StringIsEqual(const WasmEdge_String Str1,
                       const WasmEdge_String Str2) noexcept {
  if (Str1.Length != Str2.Length) {
    return false;
  }
  return std::equal(Str1.Buf, Str1.Buf + Str1.Length, Str2.Buf);
}

WASMEDGE_CAPI_EXPORT uint32_t WasmEdge_StringCopy(const WasmEdge_String Str,
                                                  char *Buf,
                                                  const uint32_t Len) noexcept {
  uint32_t RealLength = std::min(Len, Str.Length);
  if (Buf) {
    std::memset(Buf, 0, Len);
    if (RealLength > 0) {
      std::copy_n(Str.Buf, RealLength, Buf);
    }
  }
  return RealLength;
}

WASMEDGE_CAPI_EXPORT void WasmEdge_StringDelete(WasmEdge_String Str) noexcept {
  if (Str.Buf) {
    delete[] Str.Buf;
  }
}

// <<<<<<<< WasmEdge string functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge bytes functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT WasmEdge_Bytes
WasmEdge_BytesCreate(const uint8_t *Buf, const uint32_t Len) noexcept {
  try {
    if (Buf && Len) {
      uint8_t *Str = new uint8_t[Len];
      std::copy_n(Buf, Len, Str);
      return WasmEdge_Bytes{/* Length */ Len, /* Buf */ Str};
    }
  } catch (...) {
    handleCAPIError();
  }
  return WasmEdge_Bytes{/* Length */ 0, /* Buf */ nullptr};
}

WASMEDGE_CAPI_EXPORT WasmEdge_Bytes
WasmEdge_BytesWrap(const uint8_t *Buf, const uint32_t Len) noexcept {
  return WasmEdge_Bytes{/* Length */ Len, /* Buf */ Buf};
}

WASMEDGE_CAPI_EXPORT void WasmEdge_BytesDelete(WasmEdge_Bytes Bytes) noexcept {
  if (Bytes.Buf) {
    delete[] Bytes.Buf;
  }
}

// <<<<<<<< WasmEdge bytes functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge result functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT bool
WasmEdge_ResultOK(const WasmEdge_Result Res) noexcept {
  if (WasmEdge_ResultGetCategory(Res) == WasmEdge_ErrCategory_WASM &&
      (static_cast<WasmEdge::ErrCode::Value>(WasmEdge_ResultGetCode(Res)) ==
           WasmEdge::ErrCode::Value::Success ||
       static_cast<WasmEdge::ErrCode::Value>(WasmEdge_ResultGetCode(Res)) ==
           WasmEdge::ErrCode::Value::Terminated)) {
    return true;
  } else {
    return false;
  }
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_ResultGen(
    const enum WasmEdge_ErrCategory Category, const uint32_t Code) noexcept {
  return WasmEdge_Result{/* Code */ (static_cast<uint32_t>(Category) << 24) +
                         (Code & 0x00FFFFFFU)};
}

WASMEDGE_CAPI_EXPORT uint32_t
WasmEdge_ResultGetCode(const WasmEdge_Result Res) noexcept {
  return Res.Code & 0x00FFFFFFU;
}

WASMEDGE_CAPI_EXPORT WasmEdge_ErrCategory
WasmEdge_ResultGetCategory(const WasmEdge_Result Res) noexcept {
  return static_cast<WasmEdge_ErrCategory>(Res.Code >> 24);
}

WASMEDGE_CAPI_EXPORT const char *
WasmEdge_ResultGetMessage(const WasmEdge_Result Res) noexcept {
  if (WasmEdge_ResultGetCategory(Res) == WasmEdge_ErrCategory_WASM) {
    if (auto Iter = WasmEdge::ErrCodeStr.find(
            static_cast<WasmEdge::ErrCode::Value>(WasmEdge_ResultGetCode(Res)));
        Iter != WasmEdge::ErrCodeStr.end()) {
      return Iter->second.data();
    }
  }
  return WasmEdge::ErrCodeStr[WasmEdge::ErrCode::Value::UserDefinedError]
      .data();
}

// <<<<<<<< WasmEdge result functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge configure functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT WasmEdge_ConfigureContext *
WasmEdge_ConfigureCreate(void) noexcept {
  try {
    return new WasmEdge_ConfigureContext;
  } catch (...) {
    handleCAPIError();
    return nullptr;
  }
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_ConfigureAddProposal(WasmEdge_ConfigureContext *Cxt,
                              const enum WasmEdge_Proposal Prop) noexcept {
  if (Cxt && isProposal(Prop)) {
    const auto Type = static_cast<WasmEdge::Proposal>(Prop);
    const auto Implied = Cxt->Conf.addProposal(Type);
    for (size_t I = 0; I < Implied.size(); I++) {
      if (Implied.test(I)) {
        spdlog::warn("Adding the {} proposal also adds the {} proposal."sv,
                     WasmEdge::ProposalStr[Type],
                     WasmEdge::ProposalStr[static_cast<WasmEdge::Proposal>(I)]);
      }
    }
  }
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_ConfigureRemoveProposal(WasmEdge_ConfigureContext *Cxt,
                                 const enum WasmEdge_Proposal Prop) noexcept {
  if (Cxt && isProposal(Prop)) {
    const auto Type = static_cast<WasmEdge::Proposal>(Prop);
    const auto Implied = Cxt->Conf.removeProposal(Type);
    for (size_t I = 0; I < Implied.size(); I++) {
      if (Implied.test(I)) {
        spdlog::warn("Removing the {} proposal also removes the {} proposal."sv,
                     WasmEdge::ProposalStr[Type],
                     WasmEdge::ProposalStr[static_cast<WasmEdge::Proposal>(I)]);
      }
    }
  }
}

WASMEDGE_CAPI_EXPORT bool
WasmEdge_ConfigureHasProposal(const WasmEdge_ConfigureContext *Cxt,
                              const enum WasmEdge_Proposal Prop) noexcept {
  if (Cxt && isProposal(Prop)) {
    return Cxt->Conf.hasProposal(static_cast<WasmEdge::Proposal>(Prop));
  }
  return false;
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_ConfigureSetWASMStandard(WasmEdge_ConfigureContext *Cxt,
                                  const enum WasmEdge_Standard Std) noexcept {
  if (Cxt && isStandard(Std)) {
    Cxt->Conf.setWASMStandard(static_cast<WasmEdge::Standard>(Std));
  }
}

WASMEDGE_CAPI_EXPORT void WasmEdge_ConfigureAddHostRegistration(
    WasmEdge_ConfigureContext *Cxt,
    const enum WasmEdge_HostRegistration Host) noexcept {
  if (Cxt && isHostRegistration(Host)) {
    Cxt->Conf.addHostRegistration(
        static_cast<WasmEdge::HostRegistration>(Host));
  }
}

WASMEDGE_CAPI_EXPORT void WasmEdge_ConfigureRemoveHostRegistration(
    WasmEdge_ConfigureContext *Cxt,
    const enum WasmEdge_HostRegistration Host) noexcept {
  if (Cxt && isHostRegistration(Host)) {
    Cxt->Conf.removeHostRegistration(
        static_cast<WasmEdge::HostRegistration>(Host));
  }
}

WASMEDGE_CAPI_EXPORT bool WasmEdge_ConfigureHasHostRegistration(
    const WasmEdge_ConfigureContext *Cxt,
    const enum WasmEdge_HostRegistration Host) noexcept {
  if (Cxt && isHostRegistration(Host)) {
    return Cxt->Conf.hasHostRegistration(
        static_cast<WasmEdge::HostRegistration>(Host));
  }
  return false;
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_ConfigureAddForbiddenPlugin(WasmEdge_ConfigureContext *Cxt,
                                     const WasmEdge_String Name) noexcept {
  if (Cxt) {
    Cxt->Conf.addForbiddenPlugins(std::string(genStrView(Name)));
  }
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_ConfigureRemoveForbiddenPlugin(WasmEdge_ConfigureContext *Cxt,
                                        const WasmEdge_String Name) noexcept {
  if (Cxt) {
    Cxt->Conf.removeForbiddenPlugins(std::string(genStrView(Name)));
  }
}

WASMEDGE_CAPI_EXPORT bool
WasmEdge_ConfigureHasForbiddenPlugin(const WasmEdge_ConfigureContext *Cxt,
                                     const WasmEdge_String Name) noexcept {
  if (Cxt) {
    return Cxt->Conf.isForbiddenPlugins(std::string(genStrView(Name)));
  }
  return false;
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_ConfigureSetFlag(WasmEdge_ConfigureContext *Cxt,
                          const enum WasmEdge_ConfigureFlag Flag,
                          const bool IsEnable) noexcept {
  if (Cxt) {
    switch (Flag) {
    case WasmEdge_ConfigureFlag_WAT:
      Cxt->Conf.setEnableWAT(IsEnable);
      break;
    case WasmEdge_ConfigureFlag_AllowAFUNIX:
      Cxt->Conf.getRuntimeConfigure().setAllowAFUNIX(IsEnable);
      break;
    case WasmEdge_ConfigureFlag_Coredump:
      Cxt->Conf.getRuntimeConfigure().setEnableCoredump(IsEnable);
      break;
    case WasmEdge_ConfigureFlag_CoredumpWasmgdb:
      Cxt->Conf.getRuntimeConfigure().setCoredumpWasmgdb(IsEnable);
      break;
    case WasmEdge_ConfigureFlag_CompilerDumpIR:
      Cxt->Conf.getCompilerConfigure().setDumpIR(IsEnable);
      break;
    case WasmEdge_ConfigureFlag_CompilerGenericBinary:
      Cxt->Conf.getCompilerConfigure().setGenericBinary(IsEnable);
      break;
    case WasmEdge_ConfigureFlag_CompilerInterruptible:
      Cxt->Conf.getCompilerConfigure().setInterruptible(IsEnable);
      break;
    case WasmEdge_ConfigureFlag_CompilerNativeLinker:
      Cxt->Conf.getCompilerConfigure().setNativeLinker(IsEnable);
      break;
    case WasmEdge_ConfigureFlag_CompilerDebugInfo:
      Cxt->Conf.getCompilerConfigure().setDebugInfo(IsEnable);
      break;
    case WasmEdge_ConfigureFlag_StatisticsInstructionCounting:
      Cxt->Conf.getStatisticsConfigure().setInstructionCounting(IsEnable);
      break;
    case WasmEdge_ConfigureFlag_StatisticsCostMeasuring:
      Cxt->Conf.getStatisticsConfigure().setCostMeasuring(IsEnable);
      break;
    case WasmEdge_ConfigureFlag_StatisticsTimeMeasuring:
      Cxt->Conf.getStatisticsConfigure().setTimeMeasuring(IsEnable);
      break;
    }
  }
}

WASMEDGE_CAPI_EXPORT bool
WasmEdge_ConfigureGetFlag(const WasmEdge_ConfigureContext *Cxt,
                          const enum WasmEdge_ConfigureFlag Flag) noexcept {
  if (Cxt) {
    switch (Flag) {
    case WasmEdge_ConfigureFlag_WAT:
      return Cxt->Conf.isEnableWAT();
    case WasmEdge_ConfigureFlag_AllowAFUNIX:
      return Cxt->Conf.getRuntimeConfigure().isAllowAFUNIX();
    case WasmEdge_ConfigureFlag_Coredump:
      return Cxt->Conf.getRuntimeConfigure().isEnableCoredump();
    case WasmEdge_ConfigureFlag_CoredumpWasmgdb:
      return Cxt->Conf.getRuntimeConfigure().isCoredumpWasmgdb();
    case WasmEdge_ConfigureFlag_CompilerDumpIR:
      return Cxt->Conf.getCompilerConfigure().isDumpIR();
    case WasmEdge_ConfigureFlag_CompilerGenericBinary:
      return Cxt->Conf.getCompilerConfigure().isGenericBinary();
    case WasmEdge_ConfigureFlag_CompilerInterruptible:
      return Cxt->Conf.getCompilerConfigure().isInterruptible();
    case WasmEdge_ConfigureFlag_CompilerNativeLinker:
      return Cxt->Conf.getCompilerConfigure().isNativeLinker();
    case WasmEdge_ConfigureFlag_CompilerDebugInfo:
      return Cxt->Conf.getCompilerConfigure().isDebugInfo();
    case WasmEdge_ConfigureFlag_StatisticsInstructionCounting:
      return Cxt->Conf.getStatisticsConfigure().isInstructionCounting();
    case WasmEdge_ConfigureFlag_StatisticsCostMeasuring:
      return Cxt->Conf.getStatisticsConfigure().isCostMeasuring();
    case WasmEdge_ConfigureFlag_StatisticsTimeMeasuring:
      return Cxt->Conf.getStatisticsConfigure().isTimeMeasuring();
    }
  }
  return false;
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_ConfigureSetLimit(WasmEdge_ConfigureContext *Cxt,
                           const enum WasmEdge_ConfigureLimit Limit,
                           const uint64_t Value) noexcept {
  if (Cxt) {
    switch (Limit) {
    case WasmEdge_ConfigureLimit_ModuleSize:
      Cxt->Conf.getRuntimeConfigure().setMaxModuleSize(Value);
      break;
    case WasmEdge_ConfigureLimit_TypeCount:
      Cxt->Conf.getRuntimeConfigure().setMaxTypeCount(Value);
      break;
    case WasmEdge_ConfigureLimit_ImportCount:
      Cxt->Conf.getRuntimeConfigure().setMaxImportCount(Value);
      break;
    case WasmEdge_ConfigureLimit_FuncCount:
      Cxt->Conf.getRuntimeConfigure().setMaxFuncCount(Value);
      break;
    case WasmEdge_ConfigureLimit_TableCount:
      Cxt->Conf.getRuntimeConfigure().setMaxTableCount(Value);
      break;
    case WasmEdge_ConfigureLimit_MemoryCount:
      Cxt->Conf.getRuntimeConfigure().setMaxMemoryCount(Value);
      break;
    case WasmEdge_ConfigureLimit_GlobalCount:
      Cxt->Conf.getRuntimeConfigure().setMaxGlobalCount(Value);
      break;
    case WasmEdge_ConfigureLimit_TagCount:
      Cxt->Conf.getRuntimeConfigure().setMaxTagCount(Value);
      break;
    case WasmEdge_ConfigureLimit_ExportCount:
      Cxt->Conf.getRuntimeConfigure().setMaxExportCount(Value);
      break;
    case WasmEdge_ConfigureLimit_ElementSegmentCount:
      Cxt->Conf.getRuntimeConfigure().setMaxElementSegmentCount(Value);
      break;
    case WasmEdge_ConfigureLimit_DataSegmentCount:
      Cxt->Conf.getRuntimeConfigure().setMaxDataSegmentCount(Value);
      break;
    case WasmEdge_ConfigureLimit_FuncParamCount:
      Cxt->Conf.getRuntimeConfigure().setMaxFuncParamCount(Value);
      break;
    case WasmEdge_ConfigureLimit_FuncReturnCount:
      Cxt->Conf.getRuntimeConfigure().setMaxFuncReturnCount(Value);
      break;
    case WasmEdge_ConfigureLimit_StructFieldCount:
      Cxt->Conf.getRuntimeConfigure().setMaxStructFieldCount(Value);
      break;
    case WasmEdge_ConfigureLimit_FuncLocalCount:
      Cxt->Conf.getRuntimeConfigure().setMaxFuncLocalCount(Value);
      break;
    case WasmEdge_ConfigureLimit_FuncSize:
      Cxt->Conf.getRuntimeConfigure().setMaxFuncSize(Value);
      break;
    case WasmEdge_ConfigureLimit_ElementSegmentLength:
      Cxt->Conf.getRuntimeConfigure().setMaxElementSegmentLength(Value);
      break;
    case WasmEdge_ConfigureLimit_ArrayNewFixedLength:
      Cxt->Conf.getRuntimeConfigure().setMaxArrayNewFixedLength(Value);
      break;
    case WasmEdge_ConfigureLimit_MemoryPage:
      Cxt->Conf.getRuntimeConfigure().setMaxMemoryPage(Value);
      break;
    case WasmEdge_ConfigureLimit_TableSize:
      Cxt->Conf.getRuntimeConfigure().setMaxTableSize(Value);
      break;
    case WasmEdge_ConfigureLimit_StackSize:
      Cxt->Conf.getRuntimeConfigure().setMaxStackSize(Value);
      break;
    case WasmEdge_ConfigureLimit_Cost:
      Cxt->Conf.getStatisticsConfigure().setCostLimit(Value);
      break;
    }
  }
}

WASMEDGE_CAPI_EXPORT uint64_t
WasmEdge_ConfigureGetLimit(const WasmEdge_ConfigureContext *Cxt,
                           const enum WasmEdge_ConfigureLimit Limit) noexcept {
  if (Cxt) {
    switch (Limit) {
    case WasmEdge_ConfigureLimit_ModuleSize:
      return Cxt->Conf.getRuntimeConfigure().getMaxModuleSize();
    case WasmEdge_ConfigureLimit_TypeCount:
      return Cxt->Conf.getRuntimeConfigure().getMaxTypeCount();
    case WasmEdge_ConfigureLimit_ImportCount:
      return Cxt->Conf.getRuntimeConfigure().getMaxImportCount();
    case WasmEdge_ConfigureLimit_FuncCount:
      return Cxt->Conf.getRuntimeConfigure().getMaxFuncCount();
    case WasmEdge_ConfigureLimit_TableCount:
      return Cxt->Conf.getRuntimeConfigure().getMaxTableCount();
    case WasmEdge_ConfigureLimit_MemoryCount:
      return Cxt->Conf.getRuntimeConfigure().getMaxMemoryCount();
    case WasmEdge_ConfigureLimit_GlobalCount:
      return Cxt->Conf.getRuntimeConfigure().getMaxGlobalCount();
    case WasmEdge_ConfigureLimit_TagCount:
      return Cxt->Conf.getRuntimeConfigure().getMaxTagCount();
    case WasmEdge_ConfigureLimit_ExportCount:
      return Cxt->Conf.getRuntimeConfigure().getMaxExportCount();
    case WasmEdge_ConfigureLimit_ElementSegmentCount:
      return Cxt->Conf.getRuntimeConfigure().getMaxElementSegmentCount();
    case WasmEdge_ConfigureLimit_DataSegmentCount:
      return Cxt->Conf.getRuntimeConfigure().getMaxDataSegmentCount();
    case WasmEdge_ConfigureLimit_FuncParamCount:
      return Cxt->Conf.getRuntimeConfigure().getMaxFuncParamCount();
    case WasmEdge_ConfigureLimit_FuncReturnCount:
      return Cxt->Conf.getRuntimeConfigure().getMaxFuncReturnCount();
    case WasmEdge_ConfigureLimit_StructFieldCount:
      return Cxt->Conf.getRuntimeConfigure().getMaxStructFieldCount();
    case WasmEdge_ConfigureLimit_FuncLocalCount:
      return Cxt->Conf.getRuntimeConfigure().getMaxFuncLocalCount();
    case WasmEdge_ConfigureLimit_FuncSize:
      return Cxt->Conf.getRuntimeConfigure().getMaxFuncSize();
    case WasmEdge_ConfigureLimit_ElementSegmentLength:
      return Cxt->Conf.getRuntimeConfigure().getMaxElementSegmentLength();
    case WasmEdge_ConfigureLimit_ArrayNewFixedLength:
      return Cxt->Conf.getRuntimeConfigure().getMaxArrayNewFixedLength();
    case WasmEdge_ConfigureLimit_MemoryPage:
      return Cxt->Conf.getRuntimeConfigure().getMaxMemoryPage();
    case WasmEdge_ConfigureLimit_TableSize:
      return Cxt->Conf.getRuntimeConfigure().getMaxTableSize();
    case WasmEdge_ConfigureLimit_StackSize:
      return Cxt->Conf.getRuntimeConfigure().getMaxStackSize();
    case WasmEdge_ConfigureLimit_Cost:
      return Cxt->Conf.getStatisticsConfigure().getCostLimit();
    }
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_ConfigureSetEnableWAT(WasmEdge_ConfigureContext *Cxt,
                               const bool IsEnable) noexcept {
  if (Cxt) {
    Cxt->Conf.setEnableWAT(IsEnable);
  }
}

WASMEDGE_CAPI_EXPORT bool
WasmEdge_ConfigureIsEnableWAT(const WasmEdge_ConfigureContext *Cxt) noexcept {
  if (Cxt) {
    return Cxt->Conf.isEnableWAT();
  }
  return false;
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_ConfigureSetMaxMemoryPage(WasmEdge_ConfigureContext *Cxt,
                                   const uint64_t Page) noexcept {
  if (Cxt) {
    Cxt->Conf.getRuntimeConfigure().setMaxMemoryPage(Page);
  }
}

WASMEDGE_CAPI_EXPORT uint64_t WasmEdge_ConfigureGetMaxMemoryPage(
    const WasmEdge_ConfigureContext *Cxt) noexcept {
  if (Cxt) {
    return Cxt->Conf.getRuntimeConfigure().getMaxMemoryPage();
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_ConfigureSetMaxTableSize(WasmEdge_ConfigureContext *Cxt,
                                  const uint64_t Size) noexcept {
  if (Cxt) {
    Cxt->Conf.getRuntimeConfigure().setMaxTableSize(Size);
  }
}

WASMEDGE_CAPI_EXPORT uint64_t WasmEdge_ConfigureGetMaxTableSize(
    const WasmEdge_ConfigureContext *Cxt) noexcept {
  if (Cxt) {
    return Cxt->Conf.getRuntimeConfigure().getMaxTableSize();
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_ConfigureSetMaxStackSize(WasmEdge_ConfigureContext *Cxt,
                                  const uint64_t Size) noexcept {
  if (Cxt) {
    Cxt->Conf.getRuntimeConfigure().setMaxStackSize(Size);
  }
}

WASMEDGE_CAPI_EXPORT uint64_t WasmEdge_ConfigureGetMaxStackSize(
    const WasmEdge_ConfigureContext *Cxt) noexcept {
  if (Cxt) {
    return Cxt->Conf.getRuntimeConfigure().getMaxStackSize();
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_ConfigureSetRunMode(WasmEdge_ConfigureContext *Cxt,
                             const enum WasmEdge_RunMode Mode) noexcept {
  if (Cxt && isRunMode(Mode)) {
    Cxt->Conf.getRuntimeConfigure().setRunMode(
        static_cast<WasmEdge::RunMode>(Mode));
  }
}

WASMEDGE_CAPI_EXPORT enum WasmEdge_RunMode
WasmEdge_ConfigureGetRunMode(const WasmEdge_ConfigureContext *Cxt) noexcept {
  if (Cxt) {
    return static_cast<WasmEdge_RunMode>(
        Cxt->Conf.getRuntimeConfigure().getRunMode());
  }
  return WasmEdge_RunMode_Interpreter;
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_ConfigureSetForceInterpreter(WasmEdge_ConfigureContext *Cxt,
                                      const bool IsForceInterpreter) noexcept {
  if (Cxt) {
    if (IsForceInterpreter) {
      Cxt->Conf.getRuntimeConfigure().setRunMode(
          WasmEdge::RunMode::Interpreter);
    }
    // Passing `false` is a no-op, preserving the historical "don't force"
    // semantic.
  }
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_ConfigureSetAllowAFUNIX(WasmEdge_ConfigureContext *Cxt,
                                 const bool EnableAFUNIX) noexcept {
  if (Cxt) {
    Cxt->Conf.getRuntimeConfigure().setAllowAFUNIX(EnableAFUNIX);
  }
}

WASMEDGE_CAPI_EXPORT bool
WasmEdge_ConfigureIsAllowAFUNIX(const WasmEdge_ConfigureContext *Cxt) noexcept {
  if (Cxt) {
    return Cxt->Conf.getRuntimeConfigure().isAllowAFUNIX();
  }
  return false;
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_ConfigureSetCoredumpPath(WasmEdge_ConfigureContext *Cxt,
                                  const char *Path) noexcept {
  if (Cxt) {
    Cxt->Conf.getRuntimeConfigure().setCoredumpPath(Path ? Path : "");
  }
}

WASMEDGE_CAPI_EXPORT uint32_t
WasmEdge_ConfigureGetCoredumpPath(const WasmEdge_ConfigureContext *Cxt,
                                  char *Buf, const uint32_t Len) noexcept {
  if (Cxt) {
    const std::string Path = Cxt->Conf.getRuntimeConfigure().getCoredumpPath();
    if (Buf) {
      std::memset(Buf, 0, Len);
      std::copy_n(Path.data(), std::min<size_t>(Len, Path.size()), Buf);
    }
    return static_cast<uint32_t>(Path.size());
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT bool WasmEdge_ConfigureIsForceInterpreter(
    const WasmEdge_ConfigureContext *Cxt) noexcept {
  if (Cxt) {
    return Cxt->Conf.getRuntimeConfigure().getRunMode() ==
           WasmEdge::RunMode::Interpreter;
  }
  return false;
}

WASMEDGE_CAPI_EXPORT void WasmEdge_ConfigureCompilerSetOptimizationLevel(
    WasmEdge_ConfigureContext *Cxt,
    const enum WasmEdge_CompilerOptimizationLevel Level) noexcept {
  if (Cxt && isOptimizationLevel(Level)) {
    Cxt->Conf.getCompilerConfigure().setOptimizationLevel(
        static_cast<WasmEdge::CompilerConfigure::OptimizationLevel>(Level));
  }
}

WASMEDGE_CAPI_EXPORT enum WasmEdge_CompilerOptimizationLevel
WasmEdge_ConfigureCompilerGetOptimizationLevel(
    const WasmEdge_ConfigureContext *Cxt) noexcept {
  if (Cxt) {
    return static_cast<WasmEdge_CompilerOptimizationLevel>(
        Cxt->Conf.getCompilerConfigure().getOptimizationLevel());
  }
  return WasmEdge_CompilerOptimizationLevel_O0;
}

WASMEDGE_CAPI_EXPORT void WasmEdge_ConfigureCompilerSetOutputFormat(
    WasmEdge_ConfigureContext *Cxt,
    const enum WasmEdge_CompilerOutputFormat Format) noexcept {
  if (Cxt && isOutputFormat(Format)) {
    Cxt->Conf.getCompilerConfigure().setOutputFormat(
        static_cast<WasmEdge::CompilerConfigure::OutputFormat>(Format));
  }
}

WASMEDGE_CAPI_EXPORT enum WasmEdge_CompilerOutputFormat
WasmEdge_ConfigureCompilerGetOutputFormat(
    const WasmEdge_ConfigureContext *Cxt) noexcept {
  if (Cxt) {
    return static_cast<WasmEdge_CompilerOutputFormat>(
        Cxt->Conf.getCompilerConfigure().getOutputFormat());
  }
  return WasmEdge_CompilerOutputFormat_Wasm;
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_ConfigureCompilerSetDumpIR(WasmEdge_ConfigureContext *Cxt,
                                    const bool IsDump) noexcept {
  if (Cxt) {
    Cxt->Conf.getCompilerConfigure().setDumpIR(IsDump);
  }
}

WASMEDGE_CAPI_EXPORT bool WasmEdge_ConfigureCompilerIsDumpIR(
    const WasmEdge_ConfigureContext *Cxt) noexcept {
  if (Cxt) {
    return Cxt->Conf.getCompilerConfigure().isDumpIR();
  }
  return false;
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_ConfigureCompilerSetGenericBinary(WasmEdge_ConfigureContext *Cxt,
                                           const bool IsGeneric) noexcept {
  if (Cxt) {
    Cxt->Conf.getCompilerConfigure().setGenericBinary(IsGeneric);
  }
}

WASMEDGE_CAPI_EXPORT bool WasmEdge_ConfigureCompilerIsGenericBinary(
    const WasmEdge_ConfigureContext *Cxt) noexcept {
  if (Cxt) {
    return Cxt->Conf.getCompilerConfigure().isGenericBinary();
  }
  return false;
}

WASMEDGE_CAPI_EXPORT void WasmEdge_ConfigureCompilerSetInterruptible(
    WasmEdge_ConfigureContext *Cxt, const bool IsInterruptible) noexcept {
  if (Cxt) {
    Cxt->Conf.getCompilerConfigure().setInterruptible(IsInterruptible);
  }
}

WASMEDGE_CAPI_EXPORT bool WasmEdge_ConfigureCompilerIsInterruptible(
    const WasmEdge_ConfigureContext *Cxt) noexcept {
  if (Cxt) {
    return Cxt->Conf.getCompilerConfigure().isInterruptible();
  }
  return false;
}

WASMEDGE_CAPI_EXPORT void WasmEdge_ConfigureStatisticsSetInstructionCounting(
    WasmEdge_ConfigureContext *Cxt, const bool IsCount) noexcept {
  if (Cxt) {
    Cxt->Conf.getStatisticsConfigure().setInstructionCounting(IsCount);
  }
}

WASMEDGE_CAPI_EXPORT bool WasmEdge_ConfigureStatisticsIsInstructionCounting(
    const WasmEdge_ConfigureContext *Cxt) noexcept {
  if (Cxt) {
    return Cxt->Conf.getStatisticsConfigure().isInstructionCounting();
  }
  return false;
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_ConfigureStatisticsSetCostMeasuring(WasmEdge_ConfigureContext *Cxt,
                                             const bool IsMeasure) noexcept {
  if (Cxt) {
    Cxt->Conf.getStatisticsConfigure().setCostMeasuring(IsMeasure);
  }
}

WASMEDGE_CAPI_EXPORT bool WasmEdge_ConfigureStatisticsIsCostMeasuring(
    const WasmEdge_ConfigureContext *Cxt) noexcept {
  if (Cxt) {
    return Cxt->Conf.getStatisticsConfigure().isCostMeasuring();
  }
  return false;
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_ConfigureStatisticsSetTimeMeasuring(WasmEdge_ConfigureContext *Cxt,
                                             const bool IsMeasure) noexcept {
  if (Cxt) {
    Cxt->Conf.getStatisticsConfigure().setTimeMeasuring(IsMeasure);
  }
}

WASMEDGE_CAPI_EXPORT bool WasmEdge_ConfigureStatisticsIsTimeMeasuring(
    const WasmEdge_ConfigureContext *Cxt) noexcept {
  if (Cxt) {
    return Cxt->Conf.getStatisticsConfigure().isTimeMeasuring();
  }
  return false;
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_ConfigureDelete(WasmEdge_ConfigureContext *Cxt) noexcept {
  delete Cxt;
}

// <<<<<<<< WasmEdge configure functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge statistics functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT WasmEdge_StatisticsContext *
WasmEdge_StatisticsCreate(void) noexcept {
  try {
    return toStatCxt(new WasmEdge::Statistics::Statistics);
  } catch (...) {
    handleCAPIError();
    return nullptr;
  }
}

WASMEDGE_CAPI_EXPORT uint64_t WasmEdge_StatisticsGetInstrCount(
    const WasmEdge_StatisticsContext *Cxt) noexcept {
  if (Cxt) {
    return fromStatCxt(Cxt)->getInstrCount();
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT double WasmEdge_StatisticsGetInstrPerSecond(
    const WasmEdge_StatisticsContext *Cxt) noexcept {
  if (Cxt) {
    return fromStatCxt(Cxt)->getInstrPerSecond();
  }
  return 0.0;
}

WASMEDGE_CAPI_EXPORT uint64_t WasmEdge_StatisticsGetTotalCost(
    const WasmEdge_StatisticsContext *Cxt) noexcept {
  if (Cxt) {
    return fromStatCxt(Cxt)->getTotalCost();
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_StatisticsSetCostTable(WasmEdge_StatisticsContext *Cxt,
                                uint64_t *CostArr,
                                const uint32_t Len) noexcept {
  if (Cxt) {
    fromStatCxt(Cxt)->setCostTable(genSpan(CostArr, Len));
  }
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_StatisticsSetCostLimit(WasmEdge_StatisticsContext *Cxt,
                                const uint64_t Limit) noexcept {
  if (Cxt) {
    fromStatCxt(Cxt)->setCostLimit(Limit);
  }
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_StatisticsClear(WasmEdge_StatisticsContext *Cxt) noexcept {
  if (Cxt) {
    fromStatCxt(Cxt)->clear();
  }
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_StatisticsDelete(WasmEdge_StatisticsContext *Cxt) noexcept {
  delete fromStatCxt(Cxt);
}

// <<<<<<<< WasmEdge statistics functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge AST module functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT uint32_t WasmEdge_ASTModuleListImportsLength(
    const WasmEdge_ASTModuleContext *Cxt) noexcept {
  if (Cxt) {
    return static_cast<uint32_t>(
        fromASTModCxt(Cxt)->getImportSection().getContent().size());
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT uint32_t WasmEdge_ASTModuleListImports(
    const WasmEdge_ASTModuleContext *Cxt,
    const WasmEdge_ImportTypeContext **Imports, const uint32_t Len) noexcept {
  if (Cxt) {
    const auto &ImpSec = fromASTModCxt(Cxt)->getImportSection().getContent();
    if (Imports) {
      for (uint32_t I = 0; I < Len && I < ImpSec.size(); I++) {
        Imports[I] = toImpTypeCxt(&ImpSec[I]);
      }
    }
    return static_cast<uint32_t>(ImpSec.size());
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT uint32_t WasmEdge_ASTModuleListExportsLength(
    const WasmEdge_ASTModuleContext *Cxt) noexcept {
  if (Cxt) {
    return static_cast<uint32_t>(
        fromASTModCxt(Cxt)->getExportSection().getContent().size());
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT uint32_t WasmEdge_ASTModuleListExports(
    const WasmEdge_ASTModuleContext *Cxt,
    const WasmEdge_ExportTypeContext **Exports, const uint32_t Len) noexcept {
  if (Cxt) {
    const auto &ExpSec = fromASTModCxt(Cxt)->getExportSection().getContent();
    if (Exports) {
      for (uint32_t I = 0; I < Len && I < ExpSec.size(); I++) {
        Exports[I] = toExpTypeCxt(&ExpSec[I]);
      }
    }
    return static_cast<uint32_t>(ExpSec.size());
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_ASTModuleDelete(WasmEdge_ASTModuleContext *Cxt) noexcept {
  std::unique_ptr<WasmEdge::AST::Module> Own(fromASTModCxt(Cxt));
}

// <<<<<<<< WasmEdge AST module functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge limit functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT WasmEdge_LimitContext *
WasmEdge_LimitCreate(const uint64_t Min, const bool Is64Bit) noexcept {
  try {
    return toLimitCxt(new WasmEdge::AST::Limit(Min, Is64Bit));
  } catch (...) {
    handleCAPIError();
    return nullptr;
  }
}

WASMEDGE_CAPI_EXPORT WasmEdge_LimitContext *
WasmEdge_LimitCreateWithMax(const uint64_t Min, const uint64_t Max,
                            const bool Is64Bit, const bool IsShared) noexcept {
  try {
    return toLimitCxt(new WasmEdge::AST::Limit(Min, Max, Is64Bit, IsShared));
  } catch (...) {
    handleCAPIError();
    return nullptr;
  }
}

WASMEDGE_CAPI_EXPORT uint64_t
WasmEdge_LimitGetMin(const WasmEdge_LimitContext *Cxt) noexcept {
  if (Cxt) {
    return fromLimitCxt(Cxt)->getMin();
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT uint64_t
WasmEdge_LimitGetMax(const WasmEdge_LimitContext *Cxt) noexcept {
  if (Cxt) {
    return fromLimitCxt(Cxt)->getMax();
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT bool
WasmEdge_LimitHasMax(const WasmEdge_LimitContext *Cxt) noexcept {
  if (Cxt) {
    return fromLimitCxt(Cxt)->hasMax();
  }
  return false;
}

WASMEDGE_CAPI_EXPORT bool
WasmEdge_LimitIsShared(const WasmEdge_LimitContext *Cxt) noexcept {
  if (Cxt) {
    return fromLimitCxt(Cxt)->isShared();
  }
  return false;
}

WASMEDGE_CAPI_EXPORT bool
WasmEdge_LimitIs64Bit(const WasmEdge_LimitContext *Cxt) noexcept {
  if (Cxt) {
    return fromLimitCxt(Cxt)->is64();
  }
  return false;
}

WASMEDGE_CAPI_EXPORT bool
WasmEdge_LimitIsEqual(const WasmEdge_LimitContext *Cxt1,
                      const WasmEdge_LimitContext *Cxt2) noexcept {
  if (Cxt1 && Cxt2) {
    const auto *Lim1 = fromLimitCxt(Cxt1);
    const auto *Lim2 = fromLimitCxt(Cxt2);
    if (Lim1->hasMax() && Lim2->hasMax()) {
      return Lim1->getMin() == Lim2->getMin() &&
             Lim1->getMax() == Lim2->getMax() &&
             Lim1->getAddrType() == Lim2->getAddrType() &&
             Lim1->isShared() == Lim2->isShared();
    } else {
      return Lim1->hasMax() == Lim2->hasMax() &&
             Lim1->getMin() == Lim2->getMin() &&
             Lim1->getAddrType() == Lim2->getAddrType() &&
             Lim1->isShared() == Lim2->isShared();
    }
  }
  return false;
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_LimitDelete(WasmEdge_LimitContext *Cxt) noexcept {
  delete fromLimitCxt(Cxt);
}

// <<<<<<<< WasmEdge limit functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge function type functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT WasmEdge_FunctionTypeContext *WasmEdge_FunctionTypeCreate(
    const WasmEdge_ValType *ParamList, const uint32_t ParamLen,
    const WasmEdge_ValType *ReturnList, const uint32_t ReturnLen) noexcept {
  try {
    if (!std::all_of(ParamList, ParamList + ParamLen, isValType) ||
        !std::all_of(ReturnList, ReturnList + ReturnLen, isValType)) {
      return nullptr;
    }
    auto *Cxt = new WasmEdge::AST::FunctionType;
    if (ParamLen > 0) {
      Cxt->getParamTypes().resize(ParamLen);
    }
    for (uint32_t I = 0; I < ParamLen; I++) {
      Cxt->getParamTypes()[I] = genValType(ParamList[I]);
    }
    if (ReturnLen > 0) {
      Cxt->getReturnTypes().resize(ReturnLen);
    }
    for (uint32_t I = 0; I < ReturnLen; I++) {
      Cxt->getReturnTypes()[I] = genValType(ReturnList[I]);
    }
    return toFuncTypeCxt(Cxt);
  } catch (...) {
    handleCAPIError();
    return nullptr;
  }
}

WASMEDGE_CAPI_EXPORT uint32_t WasmEdge_FunctionTypeGetParametersLength(
    const WasmEdge_FunctionTypeContext *Cxt) noexcept {
  if (Cxt) {
    return static_cast<uint32_t>(fromFuncTypeCxt(Cxt)->getParamTypes().size());
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT uint32_t WasmEdge_FunctionTypeGetParameters(
    const WasmEdge_FunctionTypeContext *Cxt, WasmEdge_ValType *List,
    const uint32_t Len) noexcept {
  if (Cxt) {
    for (uint32_t I = 0;
         I < fromFuncTypeCxt(Cxt)->getParamTypes().size() && I < Len; I++) {
      List[I] = genWasmEdge_ValType(fromFuncTypeCxt(Cxt)->getParamTypes()[I]);
    }
    return static_cast<uint32_t>(fromFuncTypeCxt(Cxt)->getParamTypes().size());
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT uint32_t WasmEdge_FunctionTypeGetReturnsLength(
    const WasmEdge_FunctionTypeContext *Cxt) noexcept {
  if (Cxt) {
    return static_cast<uint32_t>(fromFuncTypeCxt(Cxt)->getReturnTypes().size());
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT uint32_t WasmEdge_FunctionTypeGetReturns(
    const WasmEdge_FunctionTypeContext *Cxt, WasmEdge_ValType *List,
    const uint32_t Len) noexcept {
  if (Cxt) {
    for (uint32_t I = 0;
         I < fromFuncTypeCxt(Cxt)->getReturnTypes().size() && I < Len; I++) {
      List[I] = genWasmEdge_ValType(fromFuncTypeCxt(Cxt)->getReturnTypes()[I]);
    }
    return static_cast<uint32_t>(fromFuncTypeCxt(Cxt)->getReturnTypes().size());
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_FunctionTypeDelete(WasmEdge_FunctionTypeContext *Cxt) noexcept {
  delete fromFuncTypeCxt(Cxt);
}

// <<<<<<<< WasmEdge function type functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge table type functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT WasmEdge_TableTypeContext *
WasmEdge_TableTypeCreate(const WasmEdge_ValType RefType,
                         const WasmEdge_LimitContext *Limit) noexcept {
  try {
    WasmEdge::ValType RT = genValType(RefType);
    if (Limit && RT.isRefType()) {
      return toTabTypeCxt(
          new WasmEdge::AST::TableType(RT, *fromLimitCxt(Limit)));
    }
  } catch (...) {
    handleCAPIError();
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT WasmEdge_ValType
WasmEdge_TableTypeGetRefType(const WasmEdge_TableTypeContext *Cxt) noexcept {
  if (Cxt) {
    return genWasmEdge_ValType(fromTabTypeCxt(Cxt)->getRefType());
  }
  return WasmEdge_ValTypeGenFuncRef();
}

WASMEDGE_CAPI_EXPORT const WasmEdge_LimitContext *
WasmEdge_TableTypeGetLimit(const WasmEdge_TableTypeContext *Cxt) noexcept {
  if (Cxt) {
    return toLimitCxt(&fromTabTypeCxt(Cxt)->getLimit());
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_TableTypeDelete(WasmEdge_TableTypeContext *Cxt) noexcept {
  delete fromTabTypeCxt(Cxt);
}

// <<<<<<<< WasmEdge table type functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge memory type functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT WasmEdge_MemoryTypeContext *
WasmEdge_MemoryTypeCreate(const WasmEdge_LimitContext *Limit) noexcept {
  try {
    if (Limit) {
      return toMemTypeCxt(new WasmEdge::AST::MemoryType(*fromLimitCxt(Limit)));
    }
  } catch (...) {
    handleCAPIError();
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT const WasmEdge_LimitContext *
WasmEdge_MemoryTypeGetLimit(const WasmEdge_MemoryTypeContext *Cxt) noexcept {
  if (Cxt) {
    return toLimitCxt(&fromMemTypeCxt(Cxt)->getLimit());
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_MemoryTypeDelete(WasmEdge_MemoryTypeContext *Cxt) noexcept {
  delete fromMemTypeCxt(Cxt);
}

// <<<<<<<< WasmEdge memory type functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge tag type functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT const WasmEdge_FunctionTypeContext *
WasmEdge_TagTypeGetFunctionType(const WasmEdge_TagTypeContext *Cxt) noexcept {
  if (Cxt && fromTagTypeCxt(Cxt)->hasDefType()) {
    const auto &CompType = fromTagTypeCxt(Cxt)->getDefType().getCompositeType();
    if (CompType.isFunc()) {
      return toFuncTypeCxt(&CompType.getFuncType());
    }
  }
  return nullptr;
}

// <<<<<<<< WasmEdge tag type functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge global type functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT WasmEdge_GlobalTypeContext *
WasmEdge_GlobalTypeCreate(const WasmEdge_ValType ValType,
                          const enum WasmEdge_Mutability Mut) noexcept {
  try {
    if (isValType(ValType) &&
        (Mut == WasmEdge_Mutability_Const || Mut == WasmEdge_Mutability_Var)) {
      return toGlobTypeCxt(new WasmEdge::AST::GlobalType(
          genValType(ValType), static_cast<WasmEdge::ValMut>(Mut)));
    }
  } catch (...) {
    handleCAPIError();
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT WasmEdge_ValType
WasmEdge_GlobalTypeGetValType(const WasmEdge_GlobalTypeContext *Cxt) noexcept {
  if (Cxt) {
    return genWasmEdge_ValType(fromGlobTypeCxt(Cxt)->getValType());
  }
  return WasmEdge_ValTypeGenI32();
}

WASMEDGE_CAPI_EXPORT enum WasmEdge_Mutability WasmEdge_GlobalTypeGetMutability(
    const WasmEdge_GlobalTypeContext *Cxt) noexcept {
  if (Cxt) {
    return static_cast<WasmEdge_Mutability>(fromGlobTypeCxt(Cxt)->getValMut());
  }
  return WasmEdge_Mutability_Const;
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_GlobalTypeDelete(WasmEdge_GlobalTypeContext *Cxt) noexcept {
  delete fromGlobTypeCxt(Cxt);
}

// <<<<<<<< WasmEdge global type functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge import type functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT enum WasmEdge_ExternalType
WasmEdge_ImportTypeGetExternalType(
    const WasmEdge_ImportTypeContext *Cxt) noexcept {
  if (Cxt) {
    return static_cast<WasmEdge_ExternalType>(
        fromImpTypeCxt(Cxt)->getExternalType());
  }
  return WasmEdge_ExternalType_Function;
}

WASMEDGE_CAPI_EXPORT WasmEdge_String WasmEdge_ImportTypeGetModuleName(
    const WasmEdge_ImportTypeContext *Cxt) noexcept {
  if (Cxt) {
    auto StrView = fromImpTypeCxt(Cxt)->getModuleName();
    return WasmEdge_String{/* Length */ static_cast<uint32_t>(StrView.length()),
                           /* Buf */ StrView.data()};
  }
  return WasmEdge_String{/* Length */ 0, /* Buf */ nullptr};
}

WASMEDGE_CAPI_EXPORT WasmEdge_String WasmEdge_ImportTypeGetExternalName(
    const WasmEdge_ImportTypeContext *Cxt) noexcept {
  if (Cxt) {
    auto StrView = fromImpTypeCxt(Cxt)->getExternalName();
    return WasmEdge_String{/* Length */ static_cast<uint32_t>(StrView.length()),
                           /* Buf */ StrView.data()};
  }
  return WasmEdge_String{/* Length */ 0, /* Buf */ nullptr};
}

WASMEDGE_CAPI_EXPORT const WasmEdge_FunctionTypeContext *
WasmEdge_ImportTypeGetFunctionType(
    const WasmEdge_ASTModuleContext *ASTCxt,
    const WasmEdge_ImportTypeContext *Cxt) noexcept {
  if (ASTCxt && Cxt &&
      fromImpTypeCxt(Cxt)->getExternalType() ==
          WasmEdge::ExternalType::Function) {
    uint32_t Idx = fromImpTypeCxt(Cxt)->getExternalFuncTypeIdx();
    auto SubTypes = fromASTModCxt(ASTCxt)->getTypeSection().getContent();
    if (Idx < SubTypes.size() && SubTypes[Idx].getCompositeType().isFunc()) {
      return toFuncTypeCxt(&(SubTypes[Idx].getCompositeType().getFuncType()));
    }
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT const WasmEdge_TableTypeContext *
WasmEdge_ImportTypeGetTableType(
    const WasmEdge_ASTModuleContext *ASTCxt,
    const WasmEdge_ImportTypeContext *Cxt) noexcept {
  if (ASTCxt && Cxt &&
      fromImpTypeCxt(Cxt)->getExternalType() == WasmEdge::ExternalType::Table) {
    return toTabTypeCxt(&fromImpTypeCxt(Cxt)->getExternalTableType());
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT const WasmEdge_MemoryTypeContext *
WasmEdge_ImportTypeGetMemoryType(
    const WasmEdge_ASTModuleContext *ASTCxt,
    const WasmEdge_ImportTypeContext *Cxt) noexcept {
  if (ASTCxt && Cxt &&
      fromImpTypeCxt(Cxt)->getExternalType() ==
          WasmEdge::ExternalType::Memory) {
    return toMemTypeCxt(&fromImpTypeCxt(Cxt)->getExternalMemoryType());
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT const WasmEdge_TagTypeContext *
WasmEdge_ImportTypeGetTagType(const WasmEdge_ASTModuleContext *ASTCxt,
                              const WasmEdge_ImportTypeContext *Cxt) noexcept {
  if (ASTCxt && Cxt &&
      fromImpTypeCxt(Cxt)->getExternalType() == WasmEdge::ExternalType::Tag) {
    return toTagTypeCxt(&fromImpTypeCxt(Cxt)->getExternalTagType());
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT const WasmEdge_GlobalTypeContext *
WasmEdge_ImportTypeGetGlobalType(
    const WasmEdge_ASTModuleContext *ASTCxt,
    const WasmEdge_ImportTypeContext *Cxt) noexcept {
  if (ASTCxt && Cxt &&
      fromImpTypeCxt(Cxt)->getExternalType() ==
          WasmEdge::ExternalType::Global) {
    return toGlobTypeCxt(&fromImpTypeCxt(Cxt)->getExternalGlobalType());
  }
  return nullptr;
}

// <<<<<<<< WasmEdge import type functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge export type functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT enum WasmEdge_ExternalType
WasmEdge_ExportTypeGetExternalType(
    const WasmEdge_ExportTypeContext *Cxt) noexcept {
  if (Cxt) {
    return static_cast<WasmEdge_ExternalType>(
        fromExpTypeCxt(Cxt)->getExternalType());
  }
  return WasmEdge_ExternalType_Function;
}

WASMEDGE_CAPI_EXPORT WasmEdge_String WasmEdge_ExportTypeGetExternalName(
    const WasmEdge_ExportTypeContext *Cxt) noexcept {
  if (Cxt) {
    auto StrView = fromExpTypeCxt(Cxt)->getExternalName();
    return WasmEdge_String{/* Length */ static_cast<uint32_t>(StrView.length()),
                           /* Buf */ StrView.data()};
  }
  return WasmEdge_String{/* Length */ 0, /* Buf */ nullptr};
}

WASMEDGE_CAPI_EXPORT const WasmEdge_FunctionTypeContext *
WasmEdge_ExportTypeGetFunctionType(
    const WasmEdge_ASTModuleContext *ASTCxt,
    const WasmEdge_ExportTypeContext *Cxt) noexcept {
  try {
    if (ASTCxt && Cxt &&
        fromExpTypeCxt(Cxt)->getExternalType() ==
            WasmEdge::ExternalType::Function) {
      auto ImpDescs = fromASTModCxt(ASTCxt)->getImportSection().getContent();
      auto FuncIdxs = fromASTModCxt(ASTCxt)->getFunctionSection().getContent();
      uint32_t ExtIdx = fromExpTypeCxt(Cxt)->getExternalIndex();

      // Indexing the import descriptions.
      std::vector<uint32_t> ImpFuncs;
      ImpFuncs.reserve(ImpDescs.size());
      for (uint32_t I = 0; I < ImpDescs.size(); I++) {
        if (ImpDescs[I].getExternalType() == WasmEdge::ExternalType::Function) {
          ImpFuncs.push_back(I);
        }
      }
      // Get the function type index.
      uint32_t TypeIdx = 0;
      if (ExtIdx < ImpFuncs.size()) {
        // Imported function. Get the function type index from the import desc.
        TypeIdx = ImpDescs[ImpFuncs[ExtIdx]].getExternalFuncTypeIdx();
      } else if (ExtIdx < ImpFuncs.size() + FuncIdxs.size()) {
        // Module owned function. Get the function type index from the section.
        TypeIdx = FuncIdxs[ExtIdx - ImpFuncs.size()];
      } else {
        // Invalid function index.
        return nullptr;
      }
      // Get the function type.
      auto SubTypes = fromASTModCxt(ASTCxt)->getTypeSection().getContent();
      if (TypeIdx < SubTypes.size() &&
          SubTypes[TypeIdx].getCompositeType().isFunc()) {
        return toFuncTypeCxt(
            &(SubTypes[TypeIdx].getCompositeType().getFuncType()));
      }
    }
  } catch (...) {
    handleCAPIError();
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT const WasmEdge_TableTypeContext *
WasmEdge_ExportTypeGetTableType(
    const WasmEdge_ASTModuleContext *ASTCxt,
    const WasmEdge_ExportTypeContext *Cxt) noexcept {
  try {
    if (ASTCxt && Cxt &&
        fromExpTypeCxt(Cxt)->getExternalType() ==
            WasmEdge::ExternalType::Table) {
      auto ImpDescs = fromASTModCxt(ASTCxt)->getImportSection().getContent();
      auto TabDescs = fromASTModCxt(ASTCxt)->getTableSection().getContent();
      uint32_t ExtIdx = fromExpTypeCxt(Cxt)->getExternalIndex();

      // Indexing the import descriptions.
      std::vector<uint32_t> ImpTabs;
      ImpTabs.reserve(ImpDescs.size());
      for (uint32_t I = 0; I < ImpDescs.size(); I++) {
        if (ImpDescs[I].getExternalType() == WasmEdge::ExternalType::Table) {
          ImpTabs.push_back(I);
        }
      }
      // Get the table type.
      if (ExtIdx < ImpTabs.size()) {
        // Imported table. Get the table type from the import desc.
        return toTabTypeCxt(&ImpDescs[ImpTabs[ExtIdx]].getExternalTableType());
      } else if (ExtIdx < ImpTabs.size() + TabDescs.size()) {
        // Module owned table. Get the table type from the section.
        return toTabTypeCxt(&TabDescs[ExtIdx - ImpTabs.size()].getTableType());
      } else {
        // Invalid table type index.
        return nullptr;
      }
    }
  } catch (...) {
    handleCAPIError();
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT const WasmEdge_MemoryTypeContext *
WasmEdge_ExportTypeGetMemoryType(
    const WasmEdge_ASTModuleContext *ASTCxt,
    const WasmEdge_ExportTypeContext *Cxt) noexcept {
  try {
    if (ASTCxt && Cxt &&
        fromExpTypeCxt(Cxt)->getExternalType() ==
            WasmEdge::ExternalType::Memory) {
      auto ImpDescs = fromASTModCxt(ASTCxt)->getImportSection().getContent();
      auto MemTypes = fromASTModCxt(ASTCxt)->getMemorySection().getContent();
      uint32_t ExtIdx = fromExpTypeCxt(Cxt)->getExternalIndex();

      // Indexing the import descriptions.
      std::vector<uint32_t> ImpMems;
      ImpMems.reserve(ImpDescs.size());
      for (uint32_t I = 0; I < ImpDescs.size(); I++) {
        if (ImpDescs[I].getExternalType() == WasmEdge::ExternalType::Memory) {
          ImpMems.push_back(I);
        }
      }
      // Get the memory type.
      if (ExtIdx < ImpMems.size()) {
        // Imported memory. Get the memory type from the import desc.
        return toMemTypeCxt(&ImpDescs[ImpMems[ExtIdx]].getExternalMemoryType());
      } else if (ExtIdx < ImpMems.size() + MemTypes.size()) {
        // Module owned memory. Get the memory type from the section.
        return toMemTypeCxt(&MemTypes[ExtIdx - ImpMems.size()]);
      } else {
        // Invalid memory type index.
        return nullptr;
      }
    }
  } catch (...) {
    handleCAPIError();
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT const WasmEdge_TagTypeContext *
WasmEdge_ExportTypeGetTagType(const WasmEdge_ASTModuleContext *ASTCxt,
                              const WasmEdge_ExportTypeContext *Cxt) noexcept {
  if (ASTCxt && Cxt &&
      fromExpTypeCxt(Cxt)->getExternalType() == WasmEdge::ExternalType::Tag) {
    uint32_t ExtIdx = fromExpTypeCxt(Cxt)->getExternalIndex();
    const auto &ImpDescs =
        fromASTModCxt(ASTCxt)->getImportSection().getContent();
    for (auto &&ImpDesc : ImpDescs) {
      if (ImpDesc.getExternalType() == WasmEdge::ExternalType::Tag) {
        if (ExtIdx == 0) {
          return toTagTypeCxt(&ImpDesc.getExternalTagType());
        }
        ExtIdx--;
      }
    }
    // Get the tag type.
    const auto &TagDescs = fromASTModCxt(ASTCxt)->getTagSection().getContent();
    if (ExtIdx >= TagDescs.size()) {
      return nullptr;
    }
    return toTagTypeCxt(&TagDescs[ExtIdx]);
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT const WasmEdge_GlobalTypeContext *
WasmEdge_ExportTypeGetGlobalType(
    const WasmEdge_ASTModuleContext *ASTCxt,
    const WasmEdge_ExportTypeContext *Cxt) noexcept {
  try {
    if (ASTCxt && Cxt &&
        fromExpTypeCxt(Cxt)->getExternalType() ==
            WasmEdge::ExternalType::Global) {
      auto ImpDescs = fromASTModCxt(ASTCxt)->getImportSection().getContent();
      auto GlobDescs = fromASTModCxt(ASTCxt)->getGlobalSection().getContent();
      uint32_t ExtIdx = fromExpTypeCxt(Cxt)->getExternalIndex();

      // Indexing the import descriptions.
      std::vector<uint32_t> ImpGlobs;
      ImpGlobs.reserve(ImpDescs.size());
      for (uint32_t I = 0; I < ImpDescs.size(); I++) {
        if (ImpDescs[I].getExternalType() == WasmEdge::ExternalType::Global) {
          ImpGlobs.push_back(I);
        }
      }
      // Get the global type.
      if (ExtIdx < ImpGlobs.size()) {
        // Imported global. Get the global type from the import desc.
        return toGlobTypeCxt(
            &ImpDescs[ImpGlobs[ExtIdx]].getExternalGlobalType());
      } else if (ExtIdx < ImpGlobs.size() + GlobDescs.size()) {
        // Module owned global. Get the global type from the section.
        return toGlobTypeCxt(
            &GlobDescs[ExtIdx - ImpGlobs.size()].getGlobalType());
      } else {
        // Invalid global type index.
        return nullptr;
      }
    }
  } catch (...) {
    handleCAPIError();
  }
  return nullptr;
}

// <<<<<<<< WasmEdge export type functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge AOT compiler functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT WasmEdge_CompilerContext *
WasmEdge_CompilerCreate(const WasmEdge_ConfigureContext *ConfCxt
                        [[maybe_unused]]) noexcept {
#ifdef WASMEDGE_USE_LLVM
  try {
    // Set force interpreter here to load instructions of function body
    // forcibly.
    if (ConfCxt) {
      WasmEdge::Configure CopyConf(ConfCxt->Conf);
      CopyConf.getRuntimeConfigure().setRunMode(WasmEdge::RunMode::Interpreter);
      return new WasmEdge_CompilerContext(CopyConf);
    } else {
      WasmEdge::Configure CopyConf;
      CopyConf.getRuntimeConfigure().setRunMode(WasmEdge::RunMode::Interpreter);
      return new WasmEdge_CompilerContext(CopyConf);
    }
  } catch (...) {
    handleCAPIError();
    return nullptr;
  }
#else
  return nullptr;
#endif
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result
WasmEdge_CompilerCompile(WasmEdge_CompilerContext *Cxt [[maybe_unused]],
                         const char *InPath [[maybe_unused]],
                         const char *OutPath [[maybe_unused]]) noexcept {
#ifdef WASMEDGE_USE_LLVM
  return wrap(
      [&]() -> WasmEdge::Expect<void> {
        EXPECTED_TRY(Cxt->Compiler.checkConfigure());
        EXPECTED_TRY(auto Data, Cxt->Load.loadFile(genPath(InPath)));
        return compileBytes(*Cxt, Data, genPath(OutPath));
      },
      EmptyThen, Cxt);
#else
  return genWasmEdge_Result(ErrCode::Value::AOTDisabled);
#endif
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_CompilerCompileFromBuffer(
    WasmEdge_CompilerContext *Cxt, const uint8_t *InBuffer,
    const uint64_t InBufferLen, const char *OutPath) noexcept {
  return WasmEdge_CompilerCompileFromBytes(
      Cxt, WasmEdge_BytesWrap(InBuffer, static_cast<uint32_t>(InBufferLen)),
      OutPath);
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_CompilerCompileFromBytes(
    WasmEdge_CompilerContext *Cxt [[maybe_unused]],
    const WasmEdge_Bytes Bytes [[maybe_unused]],
    const char *OutPath [[maybe_unused]]) noexcept {
#ifdef WASMEDGE_USE_LLVM
  return wrap(
      [&]() -> WasmEdge::Expect<void> {
        EXPECTED_TRY(Cxt->Compiler.checkConfigure());
        return compileBytes(*Cxt, genSpan(Bytes.Buf, Bytes.Length),
                            genPath(OutPath));
      },
      EmptyThen, Cxt);
#else
  return genWasmEdge_Result(ErrCode::Value::AOTDisabled);
#endif
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_CompilerDelete(WasmEdge_CompilerContext *Cxt) noexcept {
  delete Cxt;
}

// <<<<<<<< WasmEdge AOT compiler functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge loader functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT WasmEdge_LoaderContext *
WasmEdge_LoaderCreate(const WasmEdge_ConfigureContext *ConfCxt) noexcept {
  try {
    if (ConfCxt) {
      return toLoaderCxt(new WasmEdge::Loader::Loader(
          ConfCxt->Conf, &WasmEdge::Executor::Executor::Intrinsics));
    } else {
      return toLoaderCxt(new WasmEdge::Loader::Loader(
          WasmEdge::Configure(), &WasmEdge::Executor::Executor::Intrinsics));
    }
  } catch (...) {
    handleCAPIError();
    return nullptr;
  }
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_LoaderParseFromFile(
    WasmEdge_LoaderContext *Cxt, WasmEdge_ASTModuleContext **Module,
    const char *Path) noexcept {
  return wrap([&]() { return fromLoaderCxt(Cxt)->parseModule(genPath(Path)); },
              [&](auto &&Res) { *Module = toASTModCxt((*Res).release()); }, Cxt,
              Module);
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_LoaderParseFromBuffer(
    WasmEdge_LoaderContext *Cxt, WasmEdge_ASTModuleContext **Module,
    const uint8_t *Buf, const uint32_t BufLen) noexcept {
  return WasmEdge_LoaderParseFromBytes(Cxt, Module,
                                       WasmEdge_BytesWrap(Buf, BufLen));
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_LoaderParseFromBytes(
    WasmEdge_LoaderContext *Cxt, WasmEdge_ASTModuleContext **Module,
    const WasmEdge_Bytes Bytes) noexcept {
  return wrap(
      [&]() {
        return fromLoaderCxt(Cxt)->parseModule(
            genSpan(Bytes.Buf, Bytes.Length));
      },
      [&](auto &&Res) { *Module = toASTModCxt((*Res).release()); }, Cxt,
      Module);
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_LoaderSerializeASTModule(
    WasmEdge_LoaderContext *Cxt, const WasmEdge_ASTModuleContext *ASTCxt,
    WasmEdge_Bytes *Buf) noexcept {
  return wrap(
      [&]() {
        return fromLoaderCxt(Cxt)->serializeModule(*fromASTModCxt(ASTCxt));
      },
      [&](auto &&Res) {
        uint32_t Size = static_cast<uint32_t>((*Res).size());
        uint8_t *Bytes = new uint8_t[Size];
        std::copy_n((*Res).begin(), Size, Bytes);
        Buf->Length = Size;
        Buf->Buf = Bytes;
      },
      Cxt, ASTCxt, Buf);
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_LoaderDelete(WasmEdge_LoaderContext *Cxt) noexcept {
  delete fromLoaderCxt(Cxt);
}

// <<<<<<<< WasmEdge loader functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge validator functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT WasmEdge_ValidatorContext *
WasmEdge_ValidatorCreate(const WasmEdge_ConfigureContext *ConfCxt) noexcept {
  try {
    if (ConfCxt) {
      return toValidatorCxt(new WasmEdge::Validator::Validator(ConfCxt->Conf));
    } else {
      return toValidatorCxt(
          new WasmEdge::Validator::Validator(WasmEdge::Configure()));
    }
  } catch (...) {
    handleCAPIError();
    return nullptr;
  }
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_ValidatorValidate(
    WasmEdge_ValidatorContext *Cxt,
    const WasmEdge_ASTModuleContext *ModuleCxt) noexcept {
  return wrap(
      [&]() {
        return fromValidatorCxt(Cxt)->validate(*fromASTModCxt(ModuleCxt));
      },
      EmptyThen, Cxt, ModuleCxt);
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_ValidatorDelete(WasmEdge_ValidatorContext *Cxt) noexcept {
  delete fromValidatorCxt(Cxt);
}

// <<<<<<<< WasmEdge validator functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge executor functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT WasmEdge_ExecutorContext *
WasmEdge_ExecutorCreate(const WasmEdge_ConfigureContext *ConfCxt,
                        WasmEdge_StatisticsContext *StatCxt) noexcept {
  try {
    if (ConfCxt) {
      if (StatCxt) {
        return toExecutorCxt(new WasmEdge::Executor::Executor(
            ConfCxt->Conf, fromStatCxt(StatCxt)));
      } else {
        return toExecutorCxt(new WasmEdge::Executor::Executor(ConfCxt->Conf));
      }
    } else {
      if (StatCxt) {
        return toExecutorCxt(new WasmEdge::Executor::Executor(
            WasmEdge::Configure(), fromStatCxt(StatCxt)));
      } else {
        return toExecutorCxt(
            new WasmEdge::Executor::Executor(WasmEdge::Configure()));
      }
    }
  } catch (...) {
    handleCAPIError();
    return nullptr;
  }
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_ExecutorInstantiate(
    WasmEdge_ExecutorContext *Cxt, WasmEdge_ModuleInstanceContext **ModuleCxt,
    WasmEdge_StoreContext *StoreCxt,
    const WasmEdge_ASTModuleContext *ASTCxt) noexcept {
  return wrap(
      [&]() {
        return fromExecutorCxt(Cxt)->instantiateModule(*fromStoreCxt(StoreCxt),
                                                       *fromASTModCxt(ASTCxt));
      },
      [&](auto &&Res) { *ModuleCxt = toModCxt((*Res).release()); }, Cxt,
      ModuleCxt, StoreCxt, ASTCxt);
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_ExecutorRegister(
    WasmEdge_ExecutorContext *Cxt, WasmEdge_ModuleInstanceContext **ModuleCxt,
    WasmEdge_StoreContext *StoreCxt, const WasmEdge_ASTModuleContext *ASTCxt,
    const WasmEdge_String ModuleName) noexcept {
  return wrap(
      [&]() {
        return fromExecutorCxt(Cxt)->registerModule(*fromStoreCxt(StoreCxt),
                                                    *fromASTModCxt(ASTCxt),
                                                    genStrView(ModuleName));
      },
      [&](auto &&Res) { *ModuleCxt = toModCxt((*Res).release()); }, Cxt,
      ModuleCxt, StoreCxt, ASTCxt);
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_ExecutorRegisterImport(
    WasmEdge_ExecutorContext *Cxt, WasmEdge_StoreContext *StoreCxt,
    const WasmEdge_ModuleInstanceContext *ImportCxt) noexcept {
  return wrap(
      [&]() {
        return fromExecutorCxt(Cxt)->registerModule(*fromStoreCxt(StoreCxt),
                                                    *fromModCxt(ImportCxt));
      },
      EmptyThen, Cxt, StoreCxt, ImportCxt);
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_ExecutorRegisterImportWithAlias(
    WasmEdge_ExecutorContext *Cxt, WasmEdge_StoreContext *StoreCxt,
    const WasmEdge_ModuleInstanceContext *ImportCxt,
    const WasmEdge_String ModuleName) noexcept {
  return wrap(
      [&]() {
        return fromExecutorCxt(Cxt)->registerModule(*fromStoreCxt(StoreCxt),
                                                    *fromModCxt(ImportCxt),
                                                    genStrView(ModuleName));
      },
      EmptyThen, Cxt, StoreCxt, ImportCxt);
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_ExecutorInvoke(
    WasmEdge_ExecutorContext *Cxt,
    const WasmEdge_FunctionInstanceContext *FuncCxt,
    const WasmEdge_Value *Params, const uint32_t ParamLen,
    WasmEdge_Value *Returns, const uint32_t ReturnLen) noexcept {
  try {
    auto ParamPair = genParamPair(Params, ParamLen);
    return wrap(
        [&]() -> WasmEdge::Expect<std::vector<
                  std::pair<WasmEdge::ValVariant, WasmEdge::ValType>>> {
          return fromExecutorCxt(Cxt)->invoke(
              fromFuncCxt(FuncCxt), ParamPair.first, ParamPair.second);
        },
        [&](auto &&Res) { fillWasmEdge_ValueArr(*Res, Returns, ReturnLen); },
        Cxt, FuncCxt);
  } catch (...) {
    return handleCAPIError();
  }
}

WASMEDGE_CAPI_EXPORT WasmEdge_Async *
WasmEdge_ExecutorAsyncInvoke(WasmEdge_ExecutorContext *Cxt,
                             const WasmEdge_FunctionInstanceContext *FuncCxt,
                             const WasmEdge_Value *Params,
                             const uint32_t ParamLen) noexcept {
  try {
    if (Cxt && FuncCxt) {
      auto ParamPair = genParamPair(Params, ParamLen);
      return new WasmEdge_Async(fromExecutorCxt(Cxt)->asyncInvoke(
          fromFuncCxt(FuncCxt), ParamPair.first, ParamPair.second));
    }
  } catch (...) {
    handleCAPIError();
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_ExecutorDelete(WasmEdge_ExecutorContext *Cxt) noexcept {
  delete fromExecutorCxt(Cxt);
}

// <<<<<<<< WasmEdge executor functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge store functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT WasmEdge_StoreContext *
WasmEdge_StoreCreate(void) noexcept {
  try {
    return toStoreCxt(new WasmEdge::Runtime::StoreManager);
  } catch (...) {
    handleCAPIError();
    return nullptr;
  }
}

WASMEDGE_CAPI_EXPORT const WasmEdge_ModuleInstanceContext *
WasmEdge_StoreFindModule(const WasmEdge_StoreContext *Cxt,
                         const WasmEdge_String Name) noexcept {
  if (Cxt) {
    return toModCxt(fromStoreCxt(Cxt)->findModule(genStrView(Name)));
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT uint32_t
WasmEdge_StoreListModuleLength(const WasmEdge_StoreContext *Cxt) noexcept {
  if (Cxt) {
    return fromStoreCxt(Cxt)->getModuleListSize();
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT uint32_t
WasmEdge_StoreListModule(const WasmEdge_StoreContext *Cxt,
                         WasmEdge_String *Names, const uint32_t Len) noexcept {
  if (Cxt) {
    return fromStoreCxt(Cxt)->getModuleList(
        [&](auto &Map) { return fillMap(Map, Names, Len); });
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_StoreDelete(WasmEdge_StoreContext *Cxt) noexcept {
  delete fromStoreCxt(Cxt);
}

// <<<<<<<< WasmEdge store functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge module instance functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT WasmEdge_ModuleInstanceContext *
WasmEdge_ModuleInstanceCreate(const WasmEdge_String ModuleName) noexcept {
  try {
    return toModCxt(new WasmEdge::Runtime::Instance::ModuleInstance(
        genStrView(ModuleName)));
  } catch (...) {
    handleCAPIError();
    return nullptr;
  }
}

WASMEDGE_CAPI_EXPORT WasmEdge_ModuleInstanceContext *
WasmEdge_ModuleInstanceCreateWASIWithFds(
    const char *const *Args, const uint32_t ArgLen, const char *const *Envs,
    const uint32_t EnvLen, const char *const *Preopens,
    const uint32_t PreopenLen, const int32_t StdInFd, const int32_t StdOutFd,
    const int32_t StdErrFd) noexcept {
  try {
    auto WasiMod = std::make_unique<WasmEdge::Host::WasiModule>();
    if (const auto Err = WasiMod->getHostAddError()) {
      spdlog::error(*Err);
      return nullptr;
    }
    WasmEdge_ModuleInstanceInitWASIWithFds(
        toModCxt(WasiMod.get()), Args, ArgLen, Envs, EnvLen, Preopens,
        PreopenLen, StdInFd, StdOutFd, StdErrFd);
    return toModCxt(WasiMod.release());
  } catch (...) {
    handleCAPIError();
    return nullptr;
  }
}

WASMEDGE_CAPI_EXPORT WasmEdge_ModuleInstanceContext *
WasmEdge_ModuleInstanceCreateWASI(const char *const *Args,
                                  const uint32_t ArgLen,
                                  const char *const *Envs,
                                  const uint32_t EnvLen,
                                  const char *const *Preopens,
                                  const uint32_t PreopenLen) noexcept {
  try {
    auto WasiMod = std::make_unique<WasmEdge::Host::WasiModule>();
    if (const auto Err = WasiMod->getHostAddError()) {
      spdlog::error(*Err);
      return nullptr;
    }
    WasmEdge_ModuleInstanceInitWASI(toModCxt(WasiMod.get()), Args, ArgLen, Envs,
                                    EnvLen, Preopens, PreopenLen);
    return toModCxt(WasiMod.release());
  } catch (...) {
    handleCAPIError();
    return nullptr;
  }
}

WASMEDGE_CAPI_EXPORT extern WasmEdge_ModuleInstanceContext *
WasmEdge_ModuleInstanceCreateWithData(const WasmEdge_String ModuleName,
                                      void *HostData,
                                      void (*Finalizer)(void *)) noexcept {
  try {
    return toModCxt(new WasmEdge::Runtime::Instance::ModuleInstance(
        genStrView(ModuleName), HostData, Finalizer));
  } catch (...) {
    handleCAPIError();
    return nullptr;
  }
}

WASMEDGE_CAPI_EXPORT void WasmEdge_ModuleInstanceInitWASI(
    WasmEdge_ModuleInstanceContext *Cxt, const char *const *Args,
    const uint32_t ArgLen, const char *const *Envs, const uint32_t EnvLen,
    const char *const *Preopens, const uint32_t PreopenLen) noexcept {
  if (!Cxt) {
    return;
  }
  auto *WasiMod = dynamic_cast<WasmEdge::Host::WasiModule *>(fromModCxt(Cxt));
  if (!WasiMod) {
    return;
  }
  try {
    std::vector<std::string> ArgVec, EnvVec, DirVec;
    std::string ProgName;
    if (Args) {
      if (ArgLen > 0) {
        ProgName = Args[0];
      }
      for (uint32_t I = 1; I < ArgLen; I++) {
        ArgVec.emplace_back(Args[I]);
      }
    }
    if (Envs) {
      for (uint32_t I = 0; I < EnvLen; I++) {
        EnvVec.emplace_back(Envs[I]);
      }
    }
    if (Preopens) {
      for (uint32_t I = 0; I < PreopenLen; I++) {
        DirVec.emplace_back(Preopens[I]);
      }
    }
    WasiMod->init(DirVec, ProgName, ArgVec, EnvVec);
  } catch (...) {
    handleCAPIError();
  }
}

WASMEDGE_CAPI_EXPORT void WasmEdge_ModuleInstanceInitWASIWithFds(
    WasmEdge_ModuleInstanceContext *Cxt, const char *const *Args,
    const uint32_t ArgLen, const char *const *Envs, const uint32_t EnvLen,
    const char *const *Preopens, const uint32_t PreopenLen,
    const int32_t StdInFd, const int32_t StdOutFd,
    const int32_t StdErrFd) noexcept {
  if (!Cxt) {
    return;
  }
  auto *WasiMod = dynamic_cast<WasmEdge::Host::WasiModule *>(fromModCxt(Cxt));
  if (!WasiMod) {
    return;
  }
  try {
    std::vector<std::string> ArgVec, EnvVec, DirVec;
    std::string ProgName;
    if (Args) {
      if (ArgLen > 0) {
        ProgName = Args[0];
      }
      for (uint32_t I = 1; I < ArgLen; I++) {
        ArgVec.emplace_back(Args[I]);
      }
    }
    if (Envs) {
      for (uint32_t I = 0; I < EnvLen; I++) {
        EnvVec.emplace_back(Envs[I]);
      }
    }
    if (Preopens) {
      for (uint32_t I = 0; I < PreopenLen; I++) {
        DirVec.emplace_back(Preopens[I]);
      }
    }
    auto Result = WasiMod->initWithFds(DirVec, ProgName, ArgVec, EnvVec,
                                       StdInFd, StdOutFd, StdErrFd);
    if (!Result) {
      spdlog::error("    Failed to initialize WASI environment: {}"sv,
                    Result.error());
    }
  } catch (...) {
    handleCAPIError();
  }
}

WASMEDGE_CAPI_EXPORT extern uint32_t
WasmEdge_ModuleInstanceWASIGetNativeHandler(
    const WasmEdge_ModuleInstanceContext *Cxt, int32_t Fd,
    uint64_t *NativeHandler) noexcept {
  if (!Cxt) {
    return 1;
  }
  auto *WasiMod =
      dynamic_cast<const WasmEdge::Host::WasiModule *>(fromModCxt(Cxt));
  if (!WasiMod) {
    return 2;
  }
  auto Handler = WasiMod->getNativeHandler(Fd);
  if (!Handler) {
    return 2;
  }
  *NativeHandler = *Handler;
  return 0;
}

WASMEDGE_CAPI_EXPORT uint32_t WasmEdge_ModuleInstanceWASIGetExitCode(
    const WasmEdge_ModuleInstanceContext *Cxt) noexcept {
  if (!Cxt) {
    return EXIT_FAILURE;
  }
  auto *WasiMod =
      dynamic_cast<const WasmEdge::Host::WasiModule *>(fromModCxt(Cxt));
  if (!WasiMod) {
    return EXIT_FAILURE;
  }
  return WasiMod->getExitCode();
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_ModuleInstanceInitWasmEdgeProcess(const char *const *AllowedCmds,
                                           const uint32_t CmdsLen,
                                           const bool AllowAll) noexcept {
  using namespace std::literals::string_view_literals;
  if (const auto *Plugin =
          WasmEdge::Plugin::Plugin::find("wasmedge_process"sv)) {
    PO::ArgumentParser Parser;
    Plugin->registerOptions(Parser);
    Parser.set_raw_value<std::vector<std::string>>(
        "allow-command"sv,
        std::vector<std::string>(AllowedCmds, AllowedCmds + CmdsLen));
    if (AllowAll) {
      Parser.set_raw_value("allow-command-all"sv);
    }
  }
}

WASMEDGE_CAPI_EXPORT WasmEdge_String WasmEdge_ModuleInstanceGetModuleName(
    const WasmEdge_ModuleInstanceContext *Cxt) noexcept {
  if (Cxt) {
    auto StrView = fromModCxt(Cxt)->getModuleName();
    return WasmEdge_String{/* Length */ static_cast<uint32_t>(StrView.length()),
                           /* Buf */ StrView.data()};
  }
  return WasmEdge_String{/* Length */ 0, /* Buf */ nullptr};
}

WASMEDGE_CAPI_EXPORT void *WasmEdge_ModuleInstanceGetHostData(
    const WasmEdge_ModuleInstanceContext *Cxt) noexcept {
  if (Cxt) {
    return fromModCxt(Cxt)->getHostData();
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT WasmEdge_FunctionInstanceContext *
WasmEdge_ModuleInstanceFindFunction(const WasmEdge_ModuleInstanceContext *Cxt,
                                    const WasmEdge_String Name) noexcept {
  if (Cxt) {
    return toFuncCxt(fromModCxt(Cxt)->findFuncExports(genStrView(Name)));
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT WasmEdge_TableInstanceContext *
WasmEdge_ModuleInstanceFindTable(const WasmEdge_ModuleInstanceContext *Cxt,
                                 const WasmEdge_String Name) noexcept {
  if (Cxt) {
    return toTabCxt(fromModCxt(Cxt)->findTableExports(genStrView(Name)));
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT WasmEdge_MemoryInstanceContext *
WasmEdge_ModuleInstanceFindMemory(const WasmEdge_ModuleInstanceContext *Cxt,
                                  const WasmEdge_String Name) noexcept {
  if (Cxt) {
    return toMemCxt(fromModCxt(Cxt)->findMemoryExports(genStrView(Name)));
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT WasmEdge_TagInstanceContext *
WasmEdge_ModuleInstanceFindTag(const WasmEdge_ModuleInstanceContext *Cxt,
                               const WasmEdge_String Name) noexcept {
  if (Cxt) {
    return toTagCxt(fromModCxt(Cxt)->findTagExports(genStrView(Name)));
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT WasmEdge_GlobalInstanceContext *
WasmEdge_ModuleInstanceFindGlobal(const WasmEdge_ModuleInstanceContext *Cxt,
                                  const WasmEdge_String Name) noexcept {
  if (Cxt) {
    return toGlobCxt(fromModCxt(Cxt)->findGlobalExports(genStrView(Name)));
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT uint32_t WasmEdge_ModuleInstanceListFunctionLength(
    const WasmEdge_ModuleInstanceContext *Cxt) noexcept {
  if (Cxt) {
    return fromModCxt(Cxt)->getFuncExportNum();
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT extern uint32_t
WasmEdge_ModuleInstanceListFunction(const WasmEdge_ModuleInstanceContext *Cxt,
                                    WasmEdge_String *Names,
                                    const uint32_t Len) noexcept {
  if (Cxt) {
    return fromModCxt(Cxt)->getFuncExports(
        [&](auto &Map) { return fillMap(Map, Names, Len); });
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT uint32_t WasmEdge_ModuleInstanceListTableLength(
    const WasmEdge_ModuleInstanceContext *Cxt) noexcept {
  if (Cxt) {
    return fromModCxt(Cxt)->getTableExportNum();
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT uint32_t WasmEdge_ModuleInstanceListTable(
    const WasmEdge_ModuleInstanceContext *Cxt, WasmEdge_String *Names,
    const uint32_t Len) noexcept {
  if (Cxt) {
    return fromModCxt(Cxt)->getTableExports(
        [&](auto &Map) { return fillMap(Map, Names, Len); });
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT uint32_t WasmEdge_ModuleInstanceListMemoryLength(
    const WasmEdge_ModuleInstanceContext *Cxt) noexcept {
  if (Cxt) {
    return fromModCxt(Cxt)->getMemoryExportNum();
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT uint32_t WasmEdge_ModuleInstanceListMemory(
    const WasmEdge_ModuleInstanceContext *Cxt, WasmEdge_String *Names,
    const uint32_t Len) noexcept {
  if (Cxt) {
    return fromModCxt(Cxt)->getMemoryExports(
        [&](auto &Map) { return fillMap(Map, Names, Len); });
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT uint32_t WasmEdge_ModuleInstanceListTagLength(
    const WasmEdge_ModuleInstanceContext *Cxt) noexcept {
  if (Cxt) {
    return fromModCxt(Cxt)->getTagExportNum();
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT uint32_t WasmEdge_ModuleInstanceListTag(
    const WasmEdge_ModuleInstanceContext *Cxt, WasmEdge_String *Names,
    const uint32_t Len) noexcept {
  if (Cxt) {
    return fromModCxt(Cxt)->getTagExports(
        [&](auto &Map) { return fillMap(Map, Names, Len); });
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT uint32_t WasmEdge_ModuleInstanceListGlobalLength(
    const WasmEdge_ModuleInstanceContext *Cxt) noexcept {
  if (Cxt) {
    return fromModCxt(Cxt)->getGlobalExportNum();
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT uint32_t WasmEdge_ModuleInstanceListGlobal(
    const WasmEdge_ModuleInstanceContext *Cxt, WasmEdge_String *Names,
    const uint32_t Len) noexcept {
  if (Cxt) {
    return fromModCxt(Cxt)->getGlobalExports(
        [&](auto &Map) { return fillMap(Map, Names, Len); });
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_ModuleInstanceAddFunction(
    WasmEdge_ModuleInstanceContext *Cxt, const WasmEdge_String Name,
    WasmEdge_FunctionInstanceContext *FuncCxt) noexcept {
  if (Cxt && !FuncCxt) {
    fromModCxt(Cxt)->recordHostAddError(ErrCode::Value::WrongInstanceAddress);
  }
  return wrap(
      [&]() -> WasmEdge::Expect<void> {
        auto Inst = WasmEdge::Runtime::RefHeap::getGlobal()->adopt(
            fromFuncCxt(FuncCxt));
        if (!Inst) {
          fromModCxt(Cxt)->recordHostAddError(
              ErrCode::Value::WrongInstanceAddress);
          return Unexpect(ErrCode::Value::WrongInstanceAddress);
        }
        cxx20::scope_exit KeepCallerOwner(
            [&Inst]() noexcept { static_cast<void>(Inst.release()); });
        return fromModCxt(Cxt)->addHostFunc(genStrView(Name), std::move(Inst));
      },
      EmptyThen, Cxt, FuncCxt);
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_ModuleInstanceAddTable(
    WasmEdge_ModuleInstanceContext *Cxt, const WasmEdge_String Name,
    WasmEdge_TableInstanceContext *TableCxt) noexcept {
  return wrap(
      [&]() -> WasmEdge::Expect<void> {
        std::unique_ptr<WasmEdge::Runtime::Instance::TableInstance> Inst(
            fromTabCxt(TableCxt));
        auto Res =
            fromModCxt(Cxt)->addHostTable(genStrView(Name), std::move(Inst));
        if (!Res) {
          static_cast<void>(Inst.release());
        }
        return Res;
      },
      EmptyThen, Cxt, TableCxt);
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_ModuleInstanceAddMemory(
    WasmEdge_ModuleInstanceContext *Cxt, const WasmEdge_String Name,
    WasmEdge_MemoryInstanceContext *MemoryCxt) noexcept {
  return wrap(
      [&]() -> WasmEdge::Expect<void> {
        std::unique_ptr<WasmEdge::Runtime::Instance::MemoryInstance> Inst(
            fromMemCxt(MemoryCxt));
        auto Res =
            fromModCxt(Cxt)->addHostMemory(genStrView(Name), std::move(Inst));
        if (!Res) {
          static_cast<void>(Inst.release());
        }
        return Res;
      },
      EmptyThen, Cxt, MemoryCxt);
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_ModuleInstanceAddGlobal(
    WasmEdge_ModuleInstanceContext *Cxt, const WasmEdge_String Name,
    WasmEdge_GlobalInstanceContext *GlobalCxt) noexcept {
  return wrap(
      [&]() -> WasmEdge::Expect<void> {
        std::unique_ptr<WasmEdge::Runtime::Instance::GlobalInstance> Inst(
            fromGlobCxt(GlobalCxt));
        auto Res =
            fromModCxt(Cxt)->addHostGlobal(genStrView(Name), std::move(Inst));
        if (!Res) {
          static_cast<void>(Inst.release());
        }
        return Res;
      },
      EmptyThen, Cxt, GlobalCxt);
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_ModuleInstanceDelete(WasmEdge_ModuleInstanceContext *Cxt) noexcept {
  auto *Mod = fromModCxt(Cxt);
  if (Mod) {
    Mod->terminate();
  }
}

// <<<<<<<< WasmEdge module instance functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge function instance functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT WasmEdge_FunctionInstanceContext *
WasmEdge_FunctionInstanceCreate(const WasmEdge_FunctionTypeContext *Type,
                                WasmEdge_HostFunc_t HostFunc, void *Data,
                                const uint64_t Cost) noexcept {
  try {
    if (Type && HostFunc) {
      if (auto Inst = WasmEdge::Runtime::Instance::FunctionInstance::create(
              std::make_unique<CAPIHostFunc>(fromFuncTypeCxt(Type), HostFunc,
                                             Data, Cost))) {
        return toFuncCxt(Inst->release());
      }
    }
  } catch (...) {
    handleCAPIError();
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT WasmEdge_FunctionInstanceContext *
WasmEdge_FunctionInstanceCreateBinding(const WasmEdge_FunctionTypeContext *Type,
                                       WasmEdge_WrapFunc_t WrapFunc,
                                       void *Binding, void *Data,
                                       const uint64_t Cost) noexcept {
  try {
    if (Type && WrapFunc) {
      if (auto Inst = WasmEdge::Runtime::Instance::FunctionInstance::create(
              std::make_unique<CAPIHostFunc>(fromFuncTypeCxt(Type), WrapFunc,
                                             Binding, Data, Cost))) {
        return toFuncCxt(Inst->release());
      }
    }
  } catch (...) {
    handleCAPIError();
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT const WasmEdge_FunctionTypeContext *
WasmEdge_FunctionInstanceGetFunctionType(
    const WasmEdge_FunctionInstanceContext *Cxt) noexcept {
  if (Cxt) {
    return toFuncTypeCxt(&fromFuncCxt(Cxt)->getFuncType());
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT extern const void *WasmEdge_FunctionInstanceGetData(
    const WasmEdge_FunctionInstanceContext *Cxt) noexcept {
  if (Cxt && fromFuncCxt(Cxt)->isHostFunction()) {
    if (auto *HostFunc =
            dynamic_cast<CAPIHostFunc *>(&fromFuncCxt(Cxt)->getHostFunc())) {
      return HostFunc->getData();
    }
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT void WasmEdge_FunctionInstanceDelete(
    WasmEdge_FunctionInstanceContext *Cxt) noexcept {
  if (Cxt) {
    WasmEdge::Runtime::RefHeap::getGlobal()->adopt(fromFuncCxt(Cxt)).reset();
  }
}

// <<<<<<<< WasmEdge function instance functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge table instance functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT WasmEdge_TableInstanceContext *
WasmEdge_TableInstanceCreate(
    const WasmEdge_TableTypeContext *TabType) noexcept {
  return WasmEdge_TableInstanceCreateWithSizeLimit(
      TabType, WasmEdge::getMaxAddress(WasmEdge::AddressType::I64));
}

WASMEDGE_CAPI_EXPORT extern WasmEdge_TableInstanceContext *
WasmEdge_TableInstanceCreateWithInit(const WasmEdge_TableTypeContext *TabType,
                                     const WasmEdge_Value Value) noexcept {
  return WasmEdge_TableInstanceCreateWithInitAndSizeLimit(
      TabType, Value, WasmEdge::getMaxAddress(WasmEdge::AddressType::I64));
}

WASMEDGE_CAPI_EXPORT WasmEdge_TableInstanceContext *
WasmEdge_TableInstanceCreateWithSizeLimit(
    const WasmEdge_TableTypeContext *TabType,
    const uint64_t SizeLimit) noexcept {
  try {
    if (TabType) {
      const AST::TableType &TType = *fromTabTypeCxt(TabType);
      if (!TType.getRefType().isNullableRefType()) {
        spdlog::error(WasmEdge::ErrCode::Value::NonNullRequired);
        return nullptr;
      }
      if (!TType.getRefType().isAbsHeapType()) {
        // The null reference of a defined type has no type out of a module.
        spdlog::error(WasmEdge::ErrCode::Value::RefTypeMismatch);
        return nullptr;
      }
      auto TabInst =
          std::make_unique<WasmEdge::Runtime::Instance::TableInstance>(
              TType, SizeLimit);
      if (TabInst->getSize() !=
          std::min(TType.getLimit().getMin(), SizeLimit)) {
        spdlog::error(WasmEdge::ErrCode::Value::AllocationFailed);
        return nullptr;
      }
      return toTabCxt(TabInst.release());
    }
  } catch (...) {
    handleCAPIError();
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT WasmEdge_TableInstanceContext *
WasmEdge_TableInstanceCreateWithInitAndSizeLimit(
    const WasmEdge_TableTypeContext *TabType, const WasmEdge_Value Value,
    const uint64_t SizeLimit) noexcept {
  try {
    if (TabType) {
      // A reference matches by its value. The new table is out of any module.
      const AST::TableType &TType = *fromTabTypeCxt(TabType);
      WasmEdge::ValType GotType = genValType(Value.Type);
      auto Val = WasmEdge::ValVariant(
                     to_WasmEdge_128_t<WasmEdge::uint128_t>(Value.Value))
                     .get<WasmEdge::RefVariant>();
      if (!GotType.isRefType() ||
          (!Val.isNull() && !WasmEdge::Runtime::Matcher::matchRef(
                                nullptr, TType.getRefType(), Val, GotType))) {
        spdlog::error(WasmEdge::ErrCode::Value::RefTypeMismatch);
        spdlog::error(
            WasmEdge::ErrInfo::InfoMismatch(TType.getRefType(), GotType));
        return nullptr;
      }
      if (!TType.getRefType().isNullableRefType() && Val.isNull()) {
        spdlog::error(WasmEdge::ErrCode::Value::NonNullRequired);
        return nullptr;
      }
      auto TabInst =
          std::make_unique<WasmEdge::Runtime::Instance::TableInstance>(
              TType, Val, SizeLimit);
      if (TabInst->getSize() !=
          std::min(TType.getLimit().getMin(), SizeLimit)) {
        spdlog::error(WasmEdge::ErrCode::Value::AllocationFailed);
        return nullptr;
      }
      return toTabCxt(TabInst.release());
    }
  } catch (...) {
    handleCAPIError();
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT const WasmEdge_TableTypeContext *
WasmEdge_TableInstanceGetTableType(
    const WasmEdge_TableInstanceContext *Cxt) noexcept {
  if (Cxt) {
    return toTabTypeCxt(&fromTabCxt(Cxt)->getTableType());
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_TableInstanceGetData(
    const WasmEdge_TableInstanceContext *Cxt, WasmEdge_Value *Data,
    const uint64_t Offset) noexcept {
  return wrap([&]() { return fromTabCxt(Cxt)->getRefAddr(Offset); },
              [&Data, &Cxt](auto &&Res) {
                *Data = genWasmEdge_Value(
                    *Res, fromTabCxt(Cxt)->getTableType().getRefType());
              },
              Cxt, Data);
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_TableInstanceSetData(
    WasmEdge_TableInstanceContext *Cxt, WasmEdge_Value Data,
    const uint64_t Offset) noexcept {
  return wrap(
      [&]() -> WasmEdge::Expect<void> {
        // A reference matches by its value in the module defining the table.
        WasmEdge::ValType ExpType =
            fromTabCxt(Cxt)->getTableType().getRefType();
        WasmEdge::ValType GotType = genValType(Data.Type);
        auto Val = WasmEdge::ValVariant(
                       to_WasmEdge_128_t<WasmEdge::uint128_t>(Data.Value))
                       .get<WasmEdge::RefVariant>();
        if (!GotType.isRefType() ||
            (!Val.isNull() &&
             !WasmEdge::Runtime::Matcher::matchRef(fromTabCxt(Cxt)->getModule(),
                                                   ExpType, Val, GotType))) {
          spdlog::error(WasmEdge::ErrCode::Value::RefTypeMismatch);
          spdlog::error(WasmEdge::ErrInfo::InfoMismatch(ExpType, GotType));
          return Unexpect(WasmEdge::ErrCode::Value::RefTypeMismatch);
        }
        if (!ExpType.isNullableRefType() && Val.isNull()) {
          // If this table is not a nullable ref type, the data should not be
          // null.
          spdlog::error(WasmEdge::ErrCode::Value::NonNullRequired);
          return Unexpect(WasmEdge::ErrCode::Value::NonNullRequired);
        }
        return fromTabCxt(Cxt)->setRefAddr(Offset, Val);
      },
      EmptyThen, Cxt);
}

WASMEDGE_CAPI_EXPORT uint64_t WasmEdge_TableInstanceGetSize(
    const WasmEdge_TableInstanceContext *Cxt) noexcept {
  if (Cxt) {
    return fromTabCxt(Cxt)->getSize();
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_TableInstanceGrow(
    WasmEdge_TableInstanceContext *Cxt, const uint64_t Size) noexcept {
  return wrap(
      [&]() -> WasmEdge::Expect<void> {
        if (fromTabCxt(Cxt)->growTable(Size)) {
          return {};
        } else {
          spdlog::error(WasmEdge::ErrCode::Value::TableOutOfBounds);
          return WasmEdge::Unexpect(WasmEdge::ErrCode::Value::TableOutOfBounds);
        }
      },
      EmptyThen, Cxt);
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_TableInstanceDelete(WasmEdge_TableInstanceContext *Cxt) noexcept {
  delete fromTabCxt(Cxt);
}

// <<<<<<<< WasmEdge table instance functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge memory instance functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT WasmEdge_MemoryInstanceContext *
WasmEdge_MemoryInstanceCreate(
    const WasmEdge_MemoryTypeContext *MemType) noexcept {
  return WasmEdge_MemoryInstanceCreateWithPageLimit(
      MemType, WasmEdge::Runtime::Instance::MemoryInstance::kPageLimit64);
}

WASMEDGE_CAPI_EXPORT WasmEdge_MemoryInstanceContext *
WasmEdge_MemoryInstanceCreateWithPageLimit(
    const WasmEdge_MemoryTypeContext *MemType,
    const uint64_t PageLimit) noexcept {
  try {
    if (MemType) {
      auto MemInst =
          std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
              *fromMemTypeCxt(MemType), PageLimit);
      if (MemInst->getDataPtr() == nullptr) {
        spdlog::error(WasmEdge::ErrCode::Value::AllocationFailed);
        return nullptr;
      }
      return toMemCxt(MemInst.release());
    }
  } catch (...) {
    handleCAPIError();
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT const WasmEdge_MemoryTypeContext *
WasmEdge_MemoryInstanceGetMemoryType(
    const WasmEdge_MemoryInstanceContext *Cxt) noexcept {
  if (Cxt) {
    return toMemTypeCxt(&fromMemCxt(Cxt)->getMemoryType());
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_MemoryInstanceGetData(
    const WasmEdge_MemoryInstanceContext *Cxt, uint8_t *Data,
    const uint64_t Offset, const uint64_t Length) noexcept {
  return wrap([&]() { return fromMemCxt(Cxt)->getBytes(Offset, Length); },
              [&](auto &&Res) { std::copy_n((*Res).begin(), Length, Data); },
              Cxt, Data);
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_MemoryInstanceSetData(
    WasmEdge_MemoryInstanceContext *Cxt, const uint8_t *Data,
    const uint64_t Offset, const uint64_t Length) noexcept {
  return wrap(
      [&]() {
        return fromMemCxt(Cxt)->setBytes(genSpan(Data, Length), Offset, 0,
                                         Length);
      },
      EmptyThen, Cxt, Data);
}

WASMEDGE_CAPI_EXPORT uint8_t *
WasmEdge_MemoryInstanceGetPointer(WasmEdge_MemoryInstanceContext *Cxt,
                                  const uint64_t Offset,
                                  const uint64_t Length) noexcept {
  if (Cxt) {
    const auto S = fromMemCxt(Cxt)->getSpan<uint8_t>(Offset, Length);
    if (S.size() == Length) {
      return S.data();
    }
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT const uint8_t *WasmEdge_MemoryInstanceGetPointerConst(
    const WasmEdge_MemoryInstanceContext *Cxt, const uint64_t Offset,
    const uint64_t Length) noexcept {
  if (Cxt) {
    const auto S = fromMemCxt(Cxt)->getSpan<const uint8_t>(Offset, Length);
    if (S.size() == Length) {
      return S.data();
    }
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT uint64_t WasmEdge_MemoryInstanceGetPageSize(
    const WasmEdge_MemoryInstanceContext *Cxt) noexcept {
  if (Cxt) {
    return fromMemCxt(Cxt)->getPageSize();
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_MemoryInstanceGrowPage(
    WasmEdge_MemoryInstanceContext *Cxt, const uint64_t Page) noexcept {
  return wrap(
      [&]() -> WasmEdge::Expect<void> {
        if (fromMemCxt(Cxt)->growPage(Page)) {
          return {};
        } else {
          spdlog::error(WasmEdge::ErrCode::Value::MemoryOutOfBounds);
          return WasmEdge::Unexpect(
              WasmEdge::ErrCode::Value::MemoryOutOfBounds);
        }
      },
      EmptyThen, Cxt);
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_MemoryInstanceDelete(WasmEdge_MemoryInstanceContext *Cxt) noexcept {
  delete fromMemCxt(Cxt);
}

// <<<<<<<< WasmEdge memory instance functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge tag instance functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT const WasmEdge_TagTypeContext *
WasmEdge_TagInstanceGetTagType(
    const WasmEdge_TagInstanceContext *Cxt) noexcept {
  if (Cxt) {
    return toTagTypeCxt(&fromTagCxt(Cxt)->getTagType());
  }
  return nullptr;
}

// <<<<<<<< WasmEdge tag instance functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge global instance functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT WasmEdge_GlobalInstanceContext *
WasmEdge_GlobalInstanceCreate(const WasmEdge_GlobalTypeContext *GlobType,
                              const WasmEdge_Value Value) noexcept {
  try {
    if (GlobType) {
      // A reference matches by its value. The new global is out of any module.
      const AST::GlobalType &GType = *fromGlobTypeCxt(GlobType);
      WasmEdge::ValType ExpType = GType.getValType();
      WasmEdge::ValType GotType = genValType(Value.Type);
      WasmEdge::ValVariant Val =
          to_WasmEdge_128_t<WasmEdge::uint128_t>(Value.Value);
      if (ExpType.isRefType()) {
        const auto &Ref = Val.get<WasmEdge::RefVariant>();
        if (!GotType.isRefType() ||
            (!Ref.isNull() && !WasmEdge::Runtime::Matcher::matchRef(
                                  nullptr, ExpType, Ref, GotType))) {
          spdlog::error(WasmEdge::ErrCode::Value::SetValueTypeMismatch);
          spdlog::error(WasmEdge::ErrInfo::InfoMismatch(ExpType, GotType));
          return nullptr;
        }
      } else {
        if (ExpType != GotType) {
          spdlog::error(WasmEdge::ErrCode::Value::SetValueTypeMismatch);
          return nullptr;
        }
      }

      if (ExpType.isRefType()) {
        // Reference type case.
        if (!ExpType.isNullableRefType() &&
            Val.get<WasmEdge::RefVariant>().isNull()) {
          // If this global is not a nullable ref type, the data should not be
          // null.
          spdlog::error(WasmEdge::ErrCode::Value::NonNullRequired);
          return nullptr;
        }
      }
      return toGlobCxt(
          new WasmEdge::Runtime::Instance::GlobalInstance(GType, Val));
    }
  } catch (...) {
    handleCAPIError();
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT const WasmEdge_GlobalTypeContext *
WasmEdge_GlobalInstanceGetGlobalType(
    const WasmEdge_GlobalInstanceContext *Cxt) noexcept {
  if (Cxt) {
    return toGlobTypeCxt(&fromGlobCxt(Cxt)->getGlobalType());
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT WasmEdge_Value WasmEdge_GlobalInstanceGetValue(
    const WasmEdge_GlobalInstanceContext *Cxt) noexcept {
  if (Cxt) {
    return genWasmEdge_Value(fromGlobCxt(Cxt)->getValue(),
                             fromGlobCxt(Cxt)->getGlobalType().getValType());
  }
  return genWasmEdge_Value(
      WasmEdge::ValVariant(static_cast<WasmEdge::uint128_t>(0U)),
      TypeCode::I32);
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_GlobalInstanceSetValue(
    WasmEdge_GlobalInstanceContext *Cxt, const WasmEdge_Value Value) noexcept {
  return wrap(
      [&]() -> WasmEdge::Expect<void> {
        const auto &GlobType = fromGlobCxt(Cxt)->getGlobalType();
        if (GlobType.getValMut() != WasmEdge::ValMut::Var) {
          spdlog::error(WasmEdge::ErrCode::Value::SetValueToConst);
          return Unexpect(WasmEdge::ErrCode::Value::SetValueToConst);
        }

        // A reference matches by its value in the module defining the global.
        WasmEdge::ValType ExpType = GlobType.getValType();
        WasmEdge::ValType GotType = genValType(Value.Type);
        WasmEdge::ValVariant Val =
            to_WasmEdge_128_t<WasmEdge::uint128_t>(Value.Value);
        if (ExpType.isRefType()) {
          const auto &Ref = Val.get<WasmEdge::RefVariant>();
          if (!GotType.isRefType() ||
              (!Ref.isNull() &&
               !WasmEdge::Runtime::Matcher::matchRef(
                   fromGlobCxt(Cxt)->getModule(), ExpType, Ref, GotType))) {
            spdlog::error(WasmEdge::ErrCode::Value::RefTypeMismatch);
            spdlog::error(WasmEdge::ErrInfo::InfoMismatch(ExpType, GotType));
            return Unexpect(WasmEdge::ErrCode::Value::RefTypeMismatch);
          }
        }

        if (ExpType.isRefType()) {
          // Reference type case.
          if (!ExpType.isNullableRefType() &&
              Val.get<WasmEdge::RefVariant>().isNull()) {
            // If this global is not a nullable ref type, the data should not be
            // null.
            spdlog::error(WasmEdge::ErrCode::Value::NonNullRequired);
            return Unexpect(WasmEdge::ErrCode::Value::NonNullRequired);
          }
        } else {
          // Number type case.
          if (ExpType != GotType) {
            spdlog::error(WasmEdge::ErrCode::Value::SetValueTypeMismatch);
            return Unexpect(WasmEdge::ErrCode::Value::SetValueTypeMismatch);
          }
        }
        fromGlobCxt(Cxt)->setValue(Val);
        return {};
      },
      EmptyThen, Cxt);
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_GlobalInstanceDelete(WasmEdge_GlobalInstanceContext *Cxt) noexcept {
  delete fromGlobCxt(Cxt);
}

// <<<<<<<< WasmEdge global instance functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge calling frame functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT WasmEdge_ExecutorContext *WasmEdge_CallingFrameGetExecutor(
    const WasmEdge_CallingFrameContext *Cxt) noexcept {
  if (Cxt) {
    return toExecutorCxt(fromCallFrameCxt(Cxt)->getExecutor());
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT const WasmEdge_ModuleInstanceContext *
WasmEdge_CallingFrameGetModuleInstance(
    const WasmEdge_CallingFrameContext *Cxt) noexcept {
  if (Cxt) {
    return toModCxt(fromCallFrameCxt(Cxt)->getModule());
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT WasmEdge_MemoryInstanceContext *
WasmEdge_CallingFrameGetMemoryInstance(const WasmEdge_CallingFrameContext *Cxt,
                                       const uint32_t Idx) noexcept {
  if (Cxt) {
    return toMemCxt(fromCallFrameCxt(Cxt)->getMemoryByIndex(Idx));
  }
  return nullptr;
}

// <<<<<<<< WasmEdge calling frame functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge Async functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT void
WasmEdge_AsyncWait(const WasmEdge_Async *Cxt) noexcept {
  if (Cxt) {
    Cxt->Async.wait();
  }
}

WASMEDGE_CAPI_EXPORT bool
WasmEdge_AsyncWaitFor(const WasmEdge_Async *Cxt,
                      uint64_t Milliseconds) noexcept {
  if (Cxt) {
    return Cxt->Async.waitFor(std::chrono::milliseconds(Milliseconds));
  }
  return false;
}

WASMEDGE_CAPI_EXPORT void WasmEdge_AsyncCancel(WasmEdge_Async *Cxt) noexcept {
  if (Cxt) {
    Cxt->Async.cancel();
  }
}

WASMEDGE_CAPI_EXPORT uint32_t
WasmEdge_AsyncGetReturnsLength(const WasmEdge_Async *Cxt) noexcept {
  if (Cxt) {
    if (auto Res = Cxt->Async.get()) {
      return static_cast<uint32_t>((*Res).size());
    }
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result
WasmEdge_AsyncGet(const WasmEdge_Async *Cxt, WasmEdge_Value *Returns,
                  const uint32_t ReturnLen) noexcept {
  return wrap(
      [&]() { return Cxt->Async.get(); },
      [&](auto Res) { fillWasmEdge_ValueArr(*Res, Returns, ReturnLen); }, Cxt);
}

WASMEDGE_CAPI_EXPORT void WasmEdge_AsyncDelete(WasmEdge_Async *Cxt) noexcept {
  delete Cxt;
}

// <<<<<<<< WasmEdge Async functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge VM functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT WasmEdge_VMContext *
WasmEdge_VMCreate(const WasmEdge_ConfigureContext *ConfCxt,
                  WasmEdge_StoreContext *StoreCxt) noexcept {
  try {
    if (ConfCxt) {
      if (StoreCxt) {
        return new WasmEdge_VMContext(ConfCxt->Conf, *fromStoreCxt(StoreCxt));
      } else {
        return new WasmEdge_VMContext(ConfCxt->Conf);
      }
    } else {
      if (StoreCxt) {
        return new WasmEdge_VMContext(WasmEdge::Configure(),
                                      *fromStoreCxt(StoreCxt));
      } else {
        return new WasmEdge_VMContext(WasmEdge::Configure());
      }
    }
  } catch (...) {
    handleCAPIError();
    return nullptr;
  }
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_VMRegisterModuleFromFile(
    WasmEdge_VMContext *Cxt, const WasmEdge_String ModuleName,
    const char *Path) noexcept {
  return wrap(
      [&]() {
        return Cxt->VM.registerModule(genStrView(ModuleName), genPath(Path));
      },
      EmptyThen, Cxt);
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_VMRegisterModuleFromBuffer(
    WasmEdge_VMContext *Cxt, const WasmEdge_String ModuleName,
    const uint8_t *Buf, const uint32_t BufLen) noexcept {
  return WasmEdge_VMRegisterModuleFromBytes(Cxt, ModuleName,
                                            WasmEdge_BytesWrap(Buf, BufLen));
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_VMRegisterModuleFromBytes(
    WasmEdge_VMContext *Cxt, const WasmEdge_String ModuleName,
    const WasmEdge_Bytes Bytes) noexcept {
  return wrap(
      [&]() {
        return Cxt->VM.registerModule(genStrView(ModuleName),
                                      genSpan(Bytes.Buf, Bytes.Length));
      },
      EmptyThen, Cxt);
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_VMRegisterModuleFromASTModule(
    WasmEdge_VMContext *Cxt, const WasmEdge_String ModuleName,
    const WasmEdge_ASTModuleContext *ASTCxt) noexcept {
  return wrap(
      [&]() {
        return Cxt->VM.registerModule(genStrView(ModuleName),
                                      *fromASTModCxt(ASTCxt));
      },
      EmptyThen, Cxt, ASTCxt);
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_VMRegisterModuleFromImport(
    WasmEdge_VMContext *Cxt,
    const WasmEdge_ModuleInstanceContext *ImportCxt) noexcept {
  return wrap([&]() { return Cxt->VM.registerModule(*fromModCxt(ImportCxt)); },
              EmptyThen, Cxt, ImportCxt);
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result
WasmEdge_VMRegisterModuleFromImportWithAlias(
    WasmEdge_VMContext *Cxt, const WasmEdge_String ModuleName,
    const WasmEdge_ModuleInstanceContext *ImportCxt) noexcept {
  return wrap(
      [&]() {
        return Cxt->VM.registerModule(genStrView(ModuleName),
                                      *fromModCxt(ImportCxt));
      },
      EmptyThen, Cxt, ImportCxt);
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_VMRunWasmFromFile(
    WasmEdge_VMContext *Cxt, const char *Path, const WasmEdge_String FuncName,
    const WasmEdge_Value *Params, const uint32_t ParamLen,
    WasmEdge_Value *Returns, const uint32_t ReturnLen) noexcept {
  try {
    auto ParamPair = genParamPair(Params, ParamLen);
    return wrap(
        [&]() {
          return Cxt->VM.runWasmFile(genPath(Path), genStrView(FuncName),
                                     ParamPair.first, ParamPair.second);
        },
        [&](auto Res) { fillWasmEdge_ValueArr(*Res, Returns, ReturnLen); },
        Cxt);
  } catch (...) {
    return handleCAPIError();
  }
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_VMRunWasmFromBuffer(
    WasmEdge_VMContext *Cxt, const uint8_t *Buf, const uint32_t BufLen,
    const WasmEdge_String FuncName, const WasmEdge_Value *Params,
    const uint32_t ParamLen, WasmEdge_Value *Returns,
    const uint32_t ReturnLen) noexcept {
  return WasmEdge_VMRunWasmFromBytes(Cxt, WasmEdge_BytesWrap(Buf, BufLen),
                                     FuncName, Params, ParamLen, Returns,
                                     ReturnLen);
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_VMRunWasmFromBytes(
    WasmEdge_VMContext *Cxt, const WasmEdge_Bytes Bytes,
    const WasmEdge_String FuncName, const WasmEdge_Value *Params,
    const uint32_t ParamLen, WasmEdge_Value *Returns,
    const uint32_t ReturnLen) noexcept {
  try {
    auto ParamPair = genParamPair(Params, ParamLen);
    return wrap(
        [&]() {
          return Cxt->VM.runWasmFile(genSpan(Bytes.Buf, Bytes.Length),
                                     genStrView(FuncName), ParamPair.first,
                                     ParamPair.second);
        },
        [&](auto &&Res) { fillWasmEdge_ValueArr(*Res, Returns, ReturnLen); },
        Cxt);
  } catch (...) {
    return handleCAPIError();
  }
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_VMRunWasmFromASTModule(
    WasmEdge_VMContext *Cxt, const WasmEdge_ASTModuleContext *ASTCxt,
    const WasmEdge_String FuncName, const WasmEdge_Value *Params,
    const uint32_t ParamLen, WasmEdge_Value *Returns,
    const uint32_t ReturnLen) noexcept {
  try {
    auto ParamPair = genParamPair(Params, ParamLen);
    return wrap(
        [&]() {
          return Cxt->VM.runWasmFile(*fromASTModCxt(ASTCxt),
                                     genStrView(FuncName), ParamPair.first,
                                     ParamPair.second);
        },
        [&](auto &&Res) { fillWasmEdge_ValueArr(*Res, Returns, ReturnLen); },
        Cxt, ASTCxt);
  } catch (...) {
    return handleCAPIError();
  }
}

WASMEDGE_CAPI_EXPORT WasmEdge_Async *WasmEdge_VMAsyncRunWasmFromFile(
    WasmEdge_VMContext *Cxt, const char *Path, const WasmEdge_String FuncName,
    const WasmEdge_Value *Params, const uint32_t ParamLen) noexcept {
  try {
    auto ParamPair = genParamPair(Params, ParamLen);
    if (Cxt) {
      return new WasmEdge_Async(
          Cxt->VM.asyncRunWasmFile(genPath(Path), genStrView(FuncName),
                                   ParamPair.first, ParamPair.second));
    }
  } catch (...) {
    handleCAPIError();
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT WasmEdge_Async *WasmEdge_VMAsyncRunWasmFromBuffer(
    WasmEdge_VMContext *Cxt, const uint8_t *Buf, const uint32_t BufLen,
    const WasmEdge_String FuncName, const WasmEdge_Value *Params,
    const uint32_t ParamLen) noexcept {
  return WasmEdge_VMAsyncRunWasmFromBytes(Cxt, WasmEdge_BytesWrap(Buf, BufLen),
                                          FuncName, Params, ParamLen);
}

WASMEDGE_CAPI_EXPORT WasmEdge_Async *WasmEdge_VMAsyncRunWasmFromBytes(
    WasmEdge_VMContext *Cxt, const WasmEdge_Bytes Bytes,
    const WasmEdge_String FuncName, const WasmEdge_Value *Params,
    const uint32_t ParamLen) noexcept {
  try {
    auto ParamPair = genParamPair(Params, ParamLen);
    if (Cxt) {
      return new WasmEdge_Async(Cxt->VM.asyncRunWasmFile(
          genSpan(Bytes.Buf, Bytes.Length), genStrView(FuncName),
          ParamPair.first, ParamPair.second));
    }
  } catch (...) {
    handleCAPIError();
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT WasmEdge_Async *WasmEdge_VMAsyncRunWasmFromASTModule(
    WasmEdge_VMContext *Cxt, const WasmEdge_ASTModuleContext *ASTCxt,
    const WasmEdge_String FuncName, const WasmEdge_Value *Params,
    const uint32_t ParamLen) noexcept {
  try {
    auto ParamPair = genParamPair(Params, ParamLen);
    if (Cxt && ASTCxt) {
      return new WasmEdge_Async(
          Cxt->VM.asyncRunWasmFile(*fromASTModCxt(ASTCxt), genStrView(FuncName),
                                   ParamPair.first, ParamPair.second));
    }
  } catch (...) {
    handleCAPIError();
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_VMLoadWasmFromFile(
    WasmEdge_VMContext *Cxt, const char *Path) noexcept {
  return wrap([&]() { return Cxt->VM.loadWasm(genPath(Path)); }, EmptyThen,
              Cxt);
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result
WasmEdge_VMLoadWasmFromBuffer(WasmEdge_VMContext *Cxt, const uint8_t *Buf,
                              const uint32_t BufLen) noexcept {
  return WasmEdge_VMLoadWasmFromBytes(Cxt, WasmEdge_BytesWrap(Buf, BufLen));
}

WASMEDGE_CAPI_EXPORT extern WasmEdge_Result
WasmEdge_VMLoadWasmFromBytes(WasmEdge_VMContext *Cxt,
                             const WasmEdge_Bytes Bytes) noexcept {
  return wrap(
      [&]() { return Cxt->VM.loadWasm(genSpan(Bytes.Buf, Bytes.Length)); },
      EmptyThen, Cxt);
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_VMLoadWasmFromASTModule(
    WasmEdge_VMContext *Cxt, const WasmEdge_ASTModuleContext *ASTCxt) noexcept {
  return wrap([&]() { return Cxt->VM.loadWasm(*fromASTModCxt(ASTCxt)); },
              EmptyThen, Cxt, ASTCxt);
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result
WasmEdge_VMValidate(WasmEdge_VMContext *Cxt) noexcept {
  return wrap([&]() { return Cxt->VM.validate(); }, EmptyThen, Cxt);
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result
WasmEdge_VMInstantiate(WasmEdge_VMContext *Cxt) noexcept {
  return wrap([&]() { return Cxt->VM.instantiate(); }, EmptyThen, Cxt);
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result
WasmEdge_VMExecute(WasmEdge_VMContext *Cxt, const WasmEdge_String FuncName,
                   const WasmEdge_Value *Params, const uint32_t ParamLen,
                   WasmEdge_Value *Returns, const uint32_t ReturnLen) noexcept {
  try {
    auto ParamPair = genParamPair(Params, ParamLen);
    return wrap(
        [&]() {
          return Cxt->VM.execute(genStrView(FuncName), ParamPair.first,
                                 ParamPair.second);
        },
        [&](auto &&Res) { fillWasmEdge_ValueArr(*Res, Returns, ReturnLen); },
        Cxt);
  } catch (...) {
    return handleCAPIError();
  }
}

WASMEDGE_CAPI_EXPORT WasmEdge_Result WasmEdge_VMExecuteRegistered(
    WasmEdge_VMContext *Cxt, const WasmEdge_String ModuleName,
    const WasmEdge_String FuncName, const WasmEdge_Value *Params,
    const uint32_t ParamLen, WasmEdge_Value *Returns,
    const uint32_t ReturnLen) noexcept {
  try {
    auto ParamPair = genParamPair(Params, ParamLen);
    return wrap(
        [&]() {
          return Cxt->VM.execute(genStrView(ModuleName), genStrView(FuncName),
                                 ParamPair.first, ParamPair.second);
        },
        [&](auto &&Res) { fillWasmEdge_ValueArr(*Res, Returns, ReturnLen); },
        Cxt);
  } catch (...) {
    return handleCAPIError();
  }
}

WASMEDGE_CAPI_EXPORT WasmEdge_Async *
WasmEdge_VMAsyncExecute(WasmEdge_VMContext *Cxt, const WasmEdge_String FuncName,
                        const WasmEdge_Value *Params,
                        const uint32_t ParamLen) noexcept {
  try {
    auto ParamPair = genParamPair(Params, ParamLen);
    if (Cxt) {
      return new WasmEdge_Async(Cxt->VM.asyncExecute(
          genStrView(FuncName), ParamPair.first, ParamPair.second));
    }
  } catch (...) {
    handleCAPIError();
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT WasmEdge_Async *WasmEdge_VMAsyncExecuteRegistered(
    WasmEdge_VMContext *Cxt, const WasmEdge_String ModuleName,
    const WasmEdge_String FuncName, const WasmEdge_Value *Params,
    const uint32_t ParamLen) noexcept {
  try {
    auto ParamPair = genParamPair(Params, ParamLen);
    if (Cxt) {
      return new WasmEdge_Async(
          Cxt->VM.asyncExecute(genStrView(ModuleName), genStrView(FuncName),
                               ParamPair.first, ParamPair.second));
    }
  } catch (...) {
    handleCAPIError();
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT const WasmEdge_FunctionTypeContext *
WasmEdge_VMGetFunctionType(const WasmEdge_VMContext *Cxt,
                           const WasmEdge_String FuncName) noexcept {
  try {
    if (Cxt) {
      const auto FuncList = Cxt->VM.getFunctionList();
      for (const auto &It : FuncList) {
        if (It.first == genStrView(FuncName)) {
          return toFuncTypeCxt(&It.second);
        }
      }
    }
  } catch (...) {
    handleCAPIError();
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT const WasmEdge_FunctionTypeContext *
WasmEdge_VMGetFunctionTypeRegistered(const WasmEdge_VMContext *Cxt,
                                     const WasmEdge_String ModuleName,
                                     const WasmEdge_String FuncName) noexcept {
  if (Cxt) {
    const auto *ModInst =
        Cxt->VM.getStoreManager().findModule(genStrView(ModuleName));
    if (ModInst != nullptr) {
      const auto *FuncInst = ModInst->findFuncExports(genStrView(FuncName));
      if (FuncInst != nullptr) {
        return toFuncTypeCxt(&FuncInst->getFuncType());
      }
    }
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT void WasmEdge_VMCleanup(WasmEdge_VMContext *Cxt) noexcept {
  if (Cxt) {
    Cxt->VM.cleanup();
  }
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_VMDeleteRegisteredModule(const WasmEdge_VMContext *Cxt,
                                  const WasmEdge_String ModuleName) noexcept {
  if (!Cxt || !ModuleName.Buf) {
    return; // Invalid input
  }

  auto &VM = const_cast<WasmEdge_VMContext *>(Cxt)->VM;
  auto &StoreMgr = VM.getStoreManager();
  auto NameStr = genStrView(ModuleName);

  // Unregister from VM
  VM.unregisterModule(NameStr);

  if (StoreMgr.findModule(NameStr)) {
    // Unregister from StoreManager
    StoreMgr.unregisterModule(NameStr);
  }
}

WASMEDGE_CAPI_EXPORT void WasmEdge_VMForceDeleteRegisteredModule(
    const WasmEdge_VMContext *Cxt, const WasmEdge_String ModuleName) noexcept {
  WasmEdge_VMDeleteRegisteredModule(Cxt, ModuleName);
}

WASMEDGE_CAPI_EXPORT uint32_t
WasmEdge_VMGetFunctionListLength(const WasmEdge_VMContext *Cxt) noexcept {
  try {
    if (Cxt) {
      return static_cast<uint32_t>(Cxt->VM.getFunctionList().size());
    }
  } catch (...) {
    handleCAPIError();
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT uint32_t WasmEdge_VMGetFunctionList(
    const WasmEdge_VMContext *Cxt, WasmEdge_String *Names,
    const WasmEdge_FunctionTypeContext **FuncTypes,
    const uint32_t Len) noexcept {
  if (Cxt) {
    // Do not use VM::getFunctionList() here because it would allocate the
    // returned function name strings.
    const auto *ModInst = Cxt->VM.getActiveModule();
    if (ModInst != nullptr) {
      return ModInst->getFuncExports([&](const auto &FuncExp) {
        uint32_t I = 0;
        for (auto It = FuncExp.cbegin(); It != FuncExp.cend() && I < Len;
             It++, I++) {
          const auto *FuncInst = It->second;
          const auto &FuncType = FuncInst->getFuncType();
          if (Names) {
            Names[I] = WasmEdge_String{
                /* Length */ static_cast<uint32_t>(It->first.length()),
                /* Buf */ It->first.data()};
          }
          if (FuncTypes) {
            FuncTypes[I] = toFuncTypeCxt(&FuncType);
          }
        }
        return static_cast<uint32_t>(FuncExp.size());
      });
    }
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT WasmEdge_ModuleInstanceContext *
WasmEdge_VMGetImportModuleContext(
    const WasmEdge_VMContext *Cxt,
    const enum WasmEdge_HostRegistration Reg) noexcept {
  if (Cxt && isHostRegistration(Reg)) {
    return toModCxt(
        Cxt->VM.getImportModule(static_cast<WasmEdge::HostRegistration>(Reg)));
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT uint32_t
WasmEdge_VMListRegisteredModuleLength(const WasmEdge_VMContext *Cxt) noexcept {
  if (Cxt) {
    return Cxt->VM.getStoreManager().getModuleListSize();
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT uint32_t WasmEdge_VMListRegisteredModule(
    const WasmEdge_VMContext *Cxt, WasmEdge_String *Names,
    const uint32_t Len) noexcept {
  if (Cxt) {
    return Cxt->VM.getStoreManager().getModuleList(
        [&](auto &Map) { return fillMap(Map, Names, Len); });
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT const WasmEdge_ModuleInstanceContext *
WasmEdge_VMGetRegisteredModule(const WasmEdge_VMContext *Cxt,
                               const WasmEdge_String ModuleName) noexcept {
  if (Cxt) {
    return toModCxt(
        Cxt->VM.getStoreManager().findModule(genStrView(ModuleName)));
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT const WasmEdge_ModuleInstanceContext *
WasmEdge_VMGetActiveModule(const WasmEdge_VMContext *Cxt) noexcept {
  if (Cxt) {
    return toModCxt(Cxt->VM.getActiveModule());
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT WasmEdge_StoreContext *
WasmEdge_VMGetStoreContext(WasmEdge_VMContext *Cxt) noexcept {
  if (Cxt) {
    return toStoreCxt(&Cxt->VM.getStoreManager());
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT WasmEdge_LoaderContext *
WasmEdge_VMGetLoaderContext(WasmEdge_VMContext *Cxt) noexcept {
  if (Cxt) {
    return toLoaderCxt(&Cxt->VM.getLoader());
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT WasmEdge_ValidatorContext *
WasmEdge_VMGetValidatorContext(WasmEdge_VMContext *Cxt) noexcept {
  if (Cxt) {
    return toValidatorCxt(&Cxt->VM.getValidator());
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT WasmEdge_ExecutorContext *
WasmEdge_VMGetExecutorContext(WasmEdge_VMContext *Cxt) noexcept {
  if (Cxt) {
    return toExecutorCxt(&Cxt->VM.getExecutor());
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT WasmEdge_StatisticsContext *
WasmEdge_VMGetStatisticsContext(WasmEdge_VMContext *Cxt) noexcept {
  if (Cxt) {
    return toStatCxt(&Cxt->VM.getStatistics());
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT void WasmEdge_VMDelete(WasmEdge_VMContext *Cxt) noexcept {
  delete Cxt;
}

// <<<<<<<< WasmEdge VM functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge Driver functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

#if WASMEDGE_OS_WINDOWS
WASMEDGE_CAPI_EXPORT const char **
WasmEdge_Driver_ArgvCreate(int Argc, const wchar_t *Argv[]) noexcept {
  try {
    const Span<const wchar_t *> Args(Argv, static_cast<size_t>(Argc));
    const size_t PointerArraySize = static_cast<size_t>(Argc) * sizeof(char *);
    size_t StringBufferSize = 0;
    for (auto Arg : Args) {
      const auto Res = std::max<size_t>(
          static_cast<size_t>(winapi::WideCharToMultiByte(
              winapi::CP_UTF8_, 0, Arg, -1, nullptr, 0, nullptr, nullptr)),
          1u);
      StringBufferSize += Res;
    }
    auto Buffer = std::make_unique<char[]>(PointerArraySize + StringBufferSize);
    Span<char *> PointerArray(reinterpret_cast<char **>(Buffer.get()),
                              static_cast<size_t>(Argc));
    Span<char> StringBuffer(Buffer.get() + PointerArraySize, StringBufferSize);
    for (auto Arg : Args) {
      PointerArray[0] = StringBuffer.data();
      PointerArray = PointerArray.subspan(1);
      const auto Res = std::max<size_t>(
          static_cast<size_t>(winapi::WideCharToMultiByte(
              winapi::CP_UTF8_, 0, Arg, -1, StringBuffer.data(),
              static_cast<int>(StringBuffer.size()), nullptr, nullptr)),
          1);
      StringBuffer = StringBuffer.subspan(Res);
    }

    return reinterpret_cast<const char **>(Buffer.release());
  } catch (...) {
    handleCAPIError();
    return nullptr;
  }
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_Driver_ArgvDelete(const char *Argv[]) noexcept {
  std::unique_ptr<char[]> Buffer(reinterpret_cast<char *>(Argv));
  Buffer.reset();
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_Driver_SetConsoleOutputCPtoUTF8(void) noexcept {
#if WINAPI_PARTITION_DESKTOP
  winapi::SetConsoleOutputCP(winapi::CP_UTF8_);
#endif
}
#endif

WASMEDGE_CAPI_EXPORT int WasmEdge_Driver_Compiler(int Argc,
                                                  const char *Argv[]) noexcept {
  try {
    return WasmEdge::Driver::UniTool(Argc, Argv,
                                     WasmEdge::Driver::ToolType::Compiler);
  } catch (...) {
    handleCAPIError();
    return EXIT_FAILURE;
  }
}

WASMEDGE_CAPI_EXPORT int WasmEdge_Driver_Tool(int Argc,
                                              const char *Argv[]) noexcept {
  try {
    return WasmEdge::Driver::UniTool(Argc, Argv,
                                     WasmEdge::Driver::ToolType::Tool);
  } catch (...) {
    handleCAPIError();
    return EXIT_FAILURE;
  }
}

#ifdef WASMEDGE_BUILD_WASI_NN_RPC
WASMEDGE_CAPI_EXPORT int
WasmEdge_Driver_WasiNNRPCServer(int Argc, const char *Argv[]) noexcept {
  try {
    return WasmEdge::Driver::WasiNNRPCServer(Argc, Argv);
  } catch (...) {
    handleCAPIError();
    return EXIT_FAILURE;
  }
}
#endif

WASMEDGE_CAPI_EXPORT int WasmEdge_Driver_UniTool(int Argc,
                                                 const char *Argv[]) noexcept {
  try {
    return WasmEdge::Driver::UniTool(Argc, Argv,
                                     WasmEdge::Driver::ToolType::All);
  } catch (...) {
    handleCAPIError();
    return EXIT_FAILURE;
  }
}

#ifdef WASMEDGE_BUILD_FUZZING
WASMEDGE_CAPI_EXPORT extern "C" int
WasmEdge_Driver_FuzzTool(const uint8_t *Data, size_t Size) noexcept {
  try {
    return WasmEdge::Driver::FuzzTool(Data, Size);
  } catch (...) {
    handleCAPIError();
    return EXIT_FAILURE;
  }
}

WASMEDGE_CAPI_EXPORT extern "C" int
WasmEdge_Driver_FuzzPO(const uint8_t *Data, size_t Size) noexcept {
  try {
    return WasmEdge::Driver::FuzzPO(Data, Size);
  } catch (...) {
    handleCAPIError();
    return EXIT_FAILURE;
  }
}

#ifdef WASMEDGE_BUILD_WAT
WASMEDGE_CAPI_EXPORT extern "C" int
WasmEdge_Driver_FuzzWAT(const uint8_t *Data, size_t Size) noexcept {
  try {
    return WasmEdge::Driver::FuzzWAT(Data, Size);
  } catch (...) {
    handleCAPIError();
    return EXIT_FAILURE;
  }
}
#endif
#endif

// <<<<<<<< WasmEdge Driver functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge Plugin functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT void WasmEdge_PluginLoadWithDefaultPaths(void) noexcept {
  WasmEdge::Plugin::Plugin::loadFromDefaultPaths();
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_PluginLoadFromPath(const char *Path) noexcept {
  // Not genPath(): this is noexcept and absolute() can throw.
  WasmEdge::Plugin::Plugin::load(std::filesystem::path(Path ? Path : ""));
}

WASMEDGE_CAPI_EXPORT uint32_t WasmEdge_PluginListPluginsLength(void) noexcept {
  return static_cast<uint32_t>(WasmEdge::Plugin::Plugin::plugins().size());
}

WASMEDGE_CAPI_EXPORT uint32_t WasmEdge_PluginListPlugins(
    WasmEdge_String *Names, const uint32_t Len) noexcept {
  const auto &PList = WasmEdge::Plugin::Plugin::plugins();
  if (Names) {
    for (uint32_t I = 0; I < Len && I < PList.size(); I++) {
      Names[I] = WasmEdge_String{
          /* Length */ static_cast<uint32_t>(std::strlen(PList[I].name())),
          /* Buf */ PList[I].name()};
    }
  }
  return static_cast<uint32_t>(PList.size());
}

WASMEDGE_CAPI_EXPORT const WasmEdge_PluginContext *
WasmEdge_PluginFind(const WasmEdge_String Name) noexcept {
  return toPluginCxt(WasmEdge::Plugin::Plugin::find(genStrView(Name)));
}

WASMEDGE_CAPI_EXPORT WasmEdge_String
WasmEdge_PluginGetPluginName(const WasmEdge_PluginContext *Cxt) noexcept {
  if (Cxt) {
    const char *Name = fromPluginCxt(Cxt)->name();
    return WasmEdge_String{
        /* Length */ static_cast<uint32_t>(std::strlen(Name)),
        /* Buf */ Name};
  }
  return WasmEdge_String{/* Length */ 0, /* Buf */ nullptr};
}

WASMEDGE_CAPI_EXPORT uint32_t
WasmEdge_PluginListModuleLength(const WasmEdge_PluginContext *Cxt) noexcept {
  if (Cxt) {
    return static_cast<uint32_t>(fromPluginCxt(Cxt)->modules().size());
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT uint32_t
WasmEdge_PluginListModule(const WasmEdge_PluginContext *Cxt,
                          WasmEdge_String *Names, const uint32_t Len) noexcept {
  if (Cxt) {
    auto MList = fromPluginCxt(Cxt)->modules();
    if (Names) {
      for (uint32_t I = 0; I < Len && I < MList.size(); I++) {
        Names[I] = WasmEdge_String{
            /* Length */ static_cast<uint32_t>(std::strlen(MList[I].name())),
            /* Buf */ MList[I].name()};
      }
    }
    return static_cast<uint32_t>(MList.size());
  }
  return 0;
}

WASMEDGE_CAPI_EXPORT WasmEdge_ModuleInstanceContext *
WasmEdge_PluginCreateModule(const WasmEdge_PluginContext *Cxt,
                            const WasmEdge_String ModuleName) noexcept {
  try {
    if (Cxt) {
      if (const auto *PMod =
              fromPluginCxt(Cxt)->findModule(genStrView(ModuleName));
          PMod) {
        return toModCxt(PMod->create().release());
      }
    }
  } catch (...) {
    handleCAPIError();
  }
  return nullptr;
}

WASMEDGE_CAPI_EXPORT void
WasmEdge_PluginInitWASINN(const char *const *NNPreloads,
                          const uint32_t PreloadsLen) noexcept {
  try {
    using namespace std::literals::string_view_literals;
    if (const auto *Plugin = WasmEdge::Plugin::Plugin::find("wasi_nn"sv)) {
      PO::ArgumentParser Parser;
      Plugin->registerOptions(Parser);
      Parser.set_raw_value<std::vector<std::string>>(
          "nn-preload"sv,
          std::vector<std::string>(NNPreloads, NNPreloads + PreloadsLen));
    }
  } catch (...) {
    handleCAPIError();
  }
}

// <<<<<<<< WasmEdge Plugin functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> WasmEdge Experimental functions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

WASMEDGE_CAPI_EXPORT void WasmEdge_ExecutorExperimentalRegisterPreHostFunction(
    WasmEdge_ExecutorContext *Cxt, void *Data, void (*Func)(void *)) noexcept {
  if (!Cxt) {
    return;
  }
  fromExecutorCxt(Cxt)->registerPreHostFunction(Data, Func);
}

WASMEDGE_CAPI_EXPORT void WasmEdge_ExecutorExperimentalRegisterPostHostFunction(
    WasmEdge_ExecutorContext *Cxt, void *Data, void (*Func)(void *)) noexcept {
  if (!Cxt) {
    return;
  }
  fromExecutorCxt(Cxt)->registerPostHostFunction(Data, Func);
}

// <<<<<<<< WasmEdge Experimental Functions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<
#ifdef __cplusplus
} // extern "C"
#endif
