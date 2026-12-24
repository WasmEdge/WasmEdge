// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors
#pragma once

#include "llvm/compiler.h"

#include "debuginfo/debug_info.h"
#include "llvm.h"
#include "wiretypes.h"

#include "aot/version.h"
#include "system/allocator.h"

#include <array>
#include <cstdint>
#include <functional>
#include <optional>

#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace WasmEdge::LLVM {

// XXX: Misalignment handler not implemented yet, forcing unalignment
// force unalignment load/store
inline constexpr const bool kForceUnalignment = true;

// force checking div/rem on zero
inline constexpr const bool kForceDivCheck = true;

// Size of a ValVariant
inline constexpr const uint32_t kValSize = sizeof(WasmEdge::ValVariant);

LLVM::Type toLLVMType(LLVM::Context LLContext,
                      const WasmEdge::ValType &ValType) noexcept;

struct Compiler::CompileContext {
  LLVM::Context LLContext;
  std::reference_wrapper<LLVM::Module> LLModule;
  LLVM::Attribute Cold;
  LLVM::Attribute NoAlias;
  LLVM::Attribute NoBuiltins;
  LLVM::Attribute NoInline;
  LLVM::Attribute NoReturn;
  LLVM::Attribute ReadOnly;
  LLVM::Attribute StrictFP;
  LLVM::Attribute UWTable;
  LLVM::Attribute NoStackArgProbe;
  LLVM::Type VoidTy;
  LLVM::Type Int8Ty;
  LLVM::Type Int16Ty;
  LLVM::Type Int32Ty;
  LLVM::Type Int64Ty;
  LLVM::Type Int128Ty;
  LLVM::Type FloatTy;
  LLVM::Type DoubleTy;
  LLVM::Type Int8x16Ty;
  LLVM::Type Int16x8Ty;
  LLVM::Type Int32x4Ty;
  LLVM::Type Floatx4Ty;
  LLVM::Type Int64x2Ty;
  LLVM::Type Doublex2Ty;
  LLVM::Type Int128x1Ty;
  LLVM::Type RefTy;
  LLVM::Type Int8PtrTy;
  LLVM::Type Int32PtrTy;
  LLVM::Type Int64PtrTy;
  LLVM::Type Int128PtrTy;
  LLVM::Type Int8PtrPtrTy;
  LLVM::Type ModCtxTy;
  LLVM::Type ModCtxPtrTy;
  LLVM::Type ExecCtxTy;
  LLVM::Type ExecCtxPtrTy;
  /// Layout of `GC::ShadowFrame`.
  LLVM::Type ShadowFrameTy;
  LLVM::Type IntrinsicsTableTy;
  LLVM::Type IntrinsicsTablePtrTy;
  LLVM::Message SubtargetFeatures;

#if defined(__x86_64__)
  bool SupportXOP = false;
  bool SupportSSE4_1 = false;
  bool SupportSSSE3 = false;
#endif

  std::vector<const AST::CompositeType *> CompositeTypes;
  std::vector<LLVM::Value> FunctionWrappers;
  std::vector<std::tuple<uint32_t, LLVM::FunctionCallee,
                         const WasmEdge::AST::CodeSegment *>>
      Functions;
  DebugInfo::ModuleDebugInfo *DI = nullptr;
  std::vector<LLVM::Value> LazyJITCacheVars;
  /// Functions that call a function through the runtime, for a lazy call that
  /// finds no code.
  std::vector<LLVM::Value> LazyJITFallbacks;
  uint32_t ImportCount = 0;
  uint32_t ImportedMemoryCount = 0;
  uint32_t ImportedGlobalCount = 0;
  std::vector<LLVM::Type> MemoryAddrTypes;
  std::vector<LLVM::Type> TableAddrTypes;
  std::vector<ValType> TableTypes;
  std::vector<ValType> Globals;
  std::vector<uint32_t> Tags;
  LLVM::Value IntrinsicsTable;
  LLVM::FunctionCallee Trap;
  /// Address mode of the global heap that the code decodes offsets of. It is
  /// set only if the code may decode heap offsets.
  std::optional<Runtime::HeapMode> HeapMode;
  /// Whether the code decodes heap offsets, which ties it to `HeapMode`.
  bool DecodesHeapOffsets = false;
  CompileContext(LLVM::Context C, LLVM::Module &M, bool IsGenericBinary,
                 std::optional<Runtime::HeapMode> Mode) noexcept;
  LLVM::Value getMemory(LLVM::Builder &Builder, LLVM::Value ModCtx,
                        uint32_t Index) noexcept {
    auto Array = Builder.createExtractValue(ModCtx, 0);
#if WASMEDGE_ALLOCATOR_IS_STABLE
    auto VPtr = Builder.createLoad(
        Int8PtrTy, Builder.createInBoundsGEP1(Int8PtrTy, Array,
                                              LLContext.getInt64(Index)));
    VPtr.setMetadata(LLContext, LLVM::Core::InvariantGroup,
                     LLVM::Metadata(LLContext, {}));
#else
    auto VPtrPtr = Builder.createLoad(
        Int8PtrPtrTy, Builder.createInBoundsGEP1(Int8PtrPtrTy, Array,
                                                 LLContext.getInt64(Index)));
    VPtrPtr.setMetadata(LLContext, LLVM::Core::InvariantGroup,
                        LLVM::Metadata(LLContext, {}));
    auto VPtr = Builder.createLoad(
        Int8PtrTy,
        Builder.createInBoundsGEP1(Int8PtrTy, VPtrPtr, LLContext.getInt64(0)));
#endif
    return Builder.createBitCast(VPtr, Int8PtrTy);
  }
  LLVM::Value getMemorySize(LLVM::Builder &Builder, LLVM::Value ModCtx,
                            uint32_t Index) noexcept {
    auto Array = Builder.createExtractValue(ModCtx, 1);
    auto VPtr = Builder.createLoad(
        Int64PtrTy, Builder.createInBoundsGEP1(Int64PtrTy, Array,
                                               LLContext.getInt64(Index)));
    VPtr.setMetadata(LLContext, LLVM::Core::InvariantGroup,
                     LLVM::Metadata(LLContext, {}));
    return Builder.createLoad(Int64Ty, VPtr);
  }
  LLVM::Value getTable(LLVM::Builder &Builder, LLVM::Value ModCtx,
                       uint32_t Index) noexcept {
    auto RefPtrTy = RefTy.getPointerTo();
    auto Array = Builder.createExtractValue(ModCtx, 2);
    auto VPtrPtr = Builder.createLoad(
        RefPtrTy.getPointerTo(),
        Builder.createInBoundsGEP1(RefPtrTy.getPointerTo(), Array,
                                   LLContext.getInt64(Index)));
    VPtrPtr.setMetadata(LLContext, LLVM::Core::InvariantGroup,
                        LLVM::Metadata(LLContext, {}));
    return Builder.createLoad(
        RefPtrTy,
        Builder.createInBoundsGEP1(RefPtrTy, VPtrPtr, LLContext.getInt64(0)));
  }
  LLVM::Value getTableSize(LLVM::Builder &Builder, LLVM::Value ModCtx,
                           uint32_t Index) noexcept {
    auto Array = Builder.createExtractValue(ModCtx, 3);
    auto VPtr = Builder.createLoad(
        Int64PtrTy, Builder.createInBoundsGEP1(Int64PtrTy, Array,
                                               LLContext.getInt64(Index)));
    VPtr.setMetadata(LLContext, LLVM::Core::InvariantGroup,
                     LLVM::Metadata(LLContext, {}));
    return Builder.createLoad(Int64Ty, VPtr);
  }
  LLVM::Value getModuleInst(LLVM::Builder &Builder,
                            LLVM::Value ModCtx) noexcept {
    return Builder.createExtractValue(ModCtx, 5);
  }
  /// Define a function with the type `TypeIdx` that calls the function
  /// `FuncIndex` of the module through the runtime.
  LLVM::FunctionCallee addCallThunk(uint32_t FuncIndex, uint32_t TypeIdx,
                                    const char *Name) noexcept;
  std::pair<LLVM::Type, LLVM::Value> getGlobal(LLVM::Builder &Builder,
                                               LLVM::Value ModCtx,
                                               uint32_t Index) noexcept {
    auto Ty = toLLVMType(LLContext, Globals[Index]);
    auto Array = Builder.createExtractValue(ModCtx, 4);
    auto VPtr = Builder.createLoad(
        Int128PtrTy, Builder.createInBoundsGEP1(Int128PtrTy, Array,
                                                LLContext.getInt64(Index)));
    VPtr.setMetadata(LLContext, LLVM::Core::InvariantGroup,
                     LLVM::Metadata(LLContext, {}));
    auto Ptr = Builder.createBitCast(VPtr, Ty.getPointerTo());
    return {Ty, Ptr};
  }
  LLVM::Value getTag(LLVM::Builder &Builder, LLVM::Value ModCtx,
                     uint32_t Index) noexcept {
    auto Array = Builder.createExtractValue(ModCtx, 6);
    auto VPtr = Builder.createLoad(
        Int8PtrTy, Builder.createInBoundsGEP1(Int8PtrTy, Array,
                                              LLContext.getInt64(Index)));
    VPtr.setMetadata(LLContext, LLVM::Core::InvariantGroup,
                     LLVM::Metadata(LLContext, {}));
    return VPtr;
  }
  LLVM::Value getPendingExnTagAddr(LLVM::Builder &Builder,
                                   LLVM::Value ExecCtx) noexcept {
    return Builder.createExtractValue(ExecCtx, 5);
  }
  LLVM::Value getInstrCount(LLVM::Builder &Builder,
                            LLVM::Value ExecCtx) noexcept {
    return Builder.createExtractValue(ExecCtx, 0);
  }
  LLVM::Value getCostTable(LLVM::Builder &Builder,
                           LLVM::Value ExecCtx) noexcept {
    return Builder.createExtractValue(ExecCtx, 1);
  }
  LLVM::Value getGas(LLVM::Builder &Builder, LLVM::Value ExecCtx) noexcept {
    return Builder.createExtractValue(ExecCtx, 2);
  }
  LLVM::Value getGasLimit(LLVM::Builder &Builder,
                          LLVM::Value ExecCtx) noexcept {
    return Builder.createExtractValue(ExecCtx, 3);
  }
  /// Load the address of the stop state that applies now. The field can change
  /// in a call, so this takes the address of the context.
  LLVM::Value getStop(LLVM::Builder &Builder, LLVM::Value ExecCtxPtr) noexcept {
    return Builder.createLoad(
        Int8PtrTy,
        Builder.createInBoundsGEP2(ExecCtxTy, ExecCtxPtr, LLContext.getInt64(0),
                                   LLContext.getInt32(4)));
  }
  LLVM::Value getStackLimit(LLVM::Builder &Builder,
                            LLVM::Value ExecCtx) noexcept {
    return Builder.createExtractValue(ExecCtx, 6);
  }
  LLVM::Value getRefHeap(LLVM::Builder &Builder, LLVM::Value ExecCtx) noexcept {
    return Builder.createExtractValue(ExecCtx, 7);
  }
  /// Address of the head of the list of the shadow frames of the thread.
  LLVM::Value getShadowHead(LLVM::Builder &Builder,
                            LLVM::Value ExecCtx) noexcept {
    return Builder.createExtractValue(ExecCtx, 8);
  }
  /// Load the address of the word that a safepoint poll reads. It is the same
  /// for each compiled function that the thread runs.
  LLVM::Value getGCStopFlag(LLVM::Builder &Builder,
                            LLVM::Value ExecCtxPtr) noexcept {
    auto Flag = Builder.createLoad(
        Int32PtrTy,
        Builder.createInBoundsGEP2(ExecCtxTy, ExecCtxPtr, LLContext.getInt64(0),
                                   LLContext.getInt32(9)));
    Flag.setMetadata(LLContext, LLVM::Core::InvariantGroup,
                     LLVM::Metadata(LLContext, {}));
    return Flag;
  }
  template <typename T> LLVM::Type getWireType() const noexcept {
    if constexpr (std::is_void_v<T>) {
      return VoidTy;
    } else if constexpr (std::is_same_v<T, uint32_t>) {
      return Int32Ty;
    } else if constexpr (std::is_same_v<T, uint64_t>) {
      return Int64Ty;
    } else {
      static_assert(std::is_pointer_v<T>);
      return Int8PtrTy;
    }
  }
  template <typename RetT, typename... ArgsT>
  LLVM::Type getWireFunctionType(RetT (*)(ArgsT...)) const noexcept {
    return LLVM::Type::getFunctionType(
        getWireType<RetT>(),
        std::array<LLVM::Type, sizeof...(ArgsT)>{getWireType<ArgsT>()...});
  }
  /// Get an intrinsic that has a row in the table of the wire types.
  template <Executable::Intrinsics Index>
  LLVM::FunctionCallee getIntrinsic(LLVM::Builder &Builder) noexcept {
    using Wire = typename IntrinsicWire<Index>::Type;
    return getIntrinsic(Builder, Index,
                        getWireFunctionType(static_cast<Wire *>(nullptr)));
  }
  LLVM::FunctionCallee getIntrinsic(LLVM::Builder &Builder,
                                    Executable::Intrinsics Index,
                                    LLVM::Type Ty) noexcept {
    const auto Value = static_cast<uint32_t>(Index);
    auto PtrTy = Ty.getPointerTo();
    auto PtrPtrTy = PtrTy.getPointerTo();
    auto IT = Builder.createLoad(IntrinsicsTablePtrTy, IntrinsicsTable);
    IT.setMetadata(LLContext, LLVM::Core::InvariantGroup,
                   LLVM::Metadata(LLContext, {}));
    auto VPtr =
        Builder.createInBoundsGEP2(IntrinsicsTableTy, IT, LLContext.getInt64(0),
                                   LLContext.getInt64(Value));
    auto Ptr = Builder.createBitCast(VPtr, PtrPtrTy);
    return {Ty, Builder.createLoad(PtrTy, Ptr)};
  }
  void compileTrap() noexcept {
    LLVM::Builder Builder(LLContext);
    Builder.positionAtEnd(
        LLVM::BasicBlock::create(LLContext, Trap.Fn, "entry"));
    auto FnTy = LLVM::Type::getFunctionType(VoidTy, {Int32Ty});
    auto CallTrap = Builder.createCall(
        getIntrinsic(Builder, Executable::Intrinsics::kTrap, FnTy),
        {Trap.Fn.getFirstParam()});
    CallTrap.addCallSiteAttribute(NoReturn);
    Builder.createUnreachable();
  }
  /// Add the `version` global and return its AOT binary version. The version
  /// names the heap mode only if the code decodes heap offsets, so a binary
  /// that does not runs on a heap of either mode.
  uint32_t addVersionGlobal() noexcept {
    const uint32_t Version =
        AOT::getBinaryVersion(DecodesHeapOffsets ? HeapMode : std::nullopt);
    LLModule.get().addGlobal(Int32Ty, true, LLVMExternalLinkage,
                             LLVM::Value::getConstInt(Int32Ty, Version),
                             "version");
    return Version;
  }
  /// Add the exported marker of code that can join a collection. Only its
  /// presence has a meaning.
  void addGCCapableGlobal() noexcept {
    LLModule.get().addGlobal(Int32Ty, true, LLVMExternalLinkage,
                             LLVM::Value::getConstInt(Int32Ty, UINT32_C(1)),
                             "gc.capable");
  }
  void finalizeIntrinsicsTable() noexcept {
    if (auto Table = LLModule.get().getNamedGlobal("intrinsics")) {
      Table.setInitializer(LLVM::Value::getConstNull(IntrinsicsTablePtrTy));
      Table.setGlobalConstant(false);
    } else {
      LLModule.get().addGlobal(IntrinsicsTablePtrTy, false, LLVMExternalLinkage,
                               LLVM::Value::getConstNull(IntrinsicsTablePtrTy),
                               "intrinsics");
    }
  }
  std::pair<std::vector<ValType>, std::vector<ValType>>
  resolveBlockType(const BlockType &BType) const noexcept {
    using VecT = std::vector<ValType>;
    using RetT = std::pair<VecT, VecT>;
    if (BType.isEmpty()) {
      return RetT{};
    }
    if (BType.isValType()) {
      return RetT{{}, {BType.getValType()}};
    } else {
      // Type index case. t2* = type[index].returns
      const uint32_t TypeIdx = BType.getTypeIndex();
      const auto &FType = CompositeTypes[TypeIdx]->getFuncType();
      return RetT{
          VecT(FType.getParamTypes().begin(), FType.getParamTypes().end()),
          VecT(FType.getReturnTypes().begin(), FType.getReturnTypes().end())};
    }
  }
};

bool isVoidReturn(WasmEdge::Span<const WasmEdge::ValType> ValTypes) noexcept;
LLVM::Type toLLVMType(LLVM::Context LLContext, LLVM::Type ModCtxPtrTy,
                      LLVM::Type ExecCtxPtrTy,
                      const WasmEdge::AST::FunctionType &FuncType) noexcept;
LLVM::Value toLLVMConstantZero(LLVM::Context LLContext,
                               const WasmEdge::ValType &ValType) noexcept;
LLVM::Type toLLVMType(LLVM::Context LLContext,
                      const WasmEdge::AddressType AddrType) noexcept;
std::vector<LLVM::Type>
toLLVMTypeVector(LLVM::Context LLContext,
                 WasmEdge::Span<const WasmEdge::ValType> ValTypes) noexcept;

} // namespace WasmEdge::LLVM
