// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/runtime/instance/module.h - Module Instance definition ---===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the module instance definition in store manager.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "ast/component/component.h"
#include "ast/module.h"
#include "common/errcode.h"
#include "gc/controller.h"
#include "gc/moduleregistry.h"
#include "runtime/hostfunc.h"
#include "runtime/instance/data.h"
#include "runtime/instance/elem.h"
#include "runtime/instance/exception.h"
#include "runtime/instance/function.h"
#include "runtime/instance/global.h"
#include "runtime/instance/memory.h"
#include "runtime/instance/table.h"
#include "runtime/instance/tag.h"
#include "runtime/refheap.h"
#include "runtime/typetable.h"
#include "system/allocator.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace WasmEdge {

namespace Executor {
class Executor;
class ComponentExecutor;
} // namespace Executor

namespace Host {
class FileSystem;
}

namespace Runtime {

class StoreManager;
class CallingFrame;
struct StoreHandle;

/// Id of one registration, unique in its store. 0 is no registration.
using RegistrationId = uint64_t;

namespace Instance {

namespace {
/// Return true if T is an entity that can be exported or imported.
template <typename T>
inline constexpr const bool IsEntityV =
    std::is_same_v<T, Instance::FunctionInstance> ||
    std::is_same_v<T, Instance::TableInstance> ||
    std::is_same_v<T, Instance::MemoryInstance> ||
    std::is_same_v<T, Instance::GlobalInstance> ||
    std::is_same_v<T, Instance::TagInstance>;

/// Return true if T is an instance.
template <typename T>
inline constexpr const bool IsInstanceV =
    IsEntityV<T> || std::is_same_v<T, Instance::ElementInstance> ||
    std::is_same_v<T, Instance::DataInstance>;
} // namespace

class ComponentInstance;

/// Module instances use a dependency-pinned lifetime: each importer pins the
/// instances it imports from (see GC::ModuleGraph) and releases them when
/// destroyed, so a heap instance torn down via terminate() is deleted only
/// after its owner, all importers, and all holders release. The collector owns
/// the record of that lifetime, the node of the instance.
///
/// An instance that is made while the reference heap cannot start, or whose
/// node cannot be allocated, has no node. It takes no pin and imports from no
/// other instance, no store takes it, and terminate() deletes it at once.
///
/// A pin defers only terminate(). A provider that ends in another way, such as
/// a stack object, a member, or a plain delete, must outlive its importers,
/// its holders, and the calls that run it by name: declare a host module before
/// the VM or StoreManager that imports it. The destructor asserts that no pin
/// is left.
///
/// An importer that escaped can outlive the VM. So a host module whose
/// importers can escape must be a heap object that ends through terminate().
class ModuleInstance {
public:
  /// `Finalizer` runs in the destructor, on any thread that drops the last
  /// owner of the instance. It can call functions of a VM and launch async
  /// calls. These uses of a VM or an executor are not possible in it: the end
  /// of one, a cleanup of a VM, and a wait for an async call. It must not wait
  /// for work of the host that needs the finalizer to return first. It must not
  /// launch a call to its own instance or take a holder of it, because nothing
  /// can keep the instance any longer.
  ///
  /// The same limits apply to the destructors of the host functions of the
  /// instance. So a host function must not own a VM or an executor: the process
  /// aborts if the end of the instance destroys the function. Such a destructor
  /// must not look up anything in the instance, because the lists of the
  /// instance can name parts that are gone.
  ModuleInstance(std::string_view Name, void *Data = nullptr,
                 std::function<void(void *)> Finalizer = nullptr)
      : NodeOwner(this), ModName(Name), HostData(Data),
        HostDataFinalizer(Finalizer) {}
  virtual ~ModuleInstance() noexcept {
    const GC::FinalizerScope Finalizing;
    // Fallback for instances torn down outside terminate() (e.g.
    // stack-allocated).
    unlinkAllStores();
    auto *const Node = NodeOwner.getNode();
    if (Node != nullptr) {
      NodeOwner.getRegistry()->beginDelete(*Node);
    }
    if (HostDataFinalizer.operator bool()) {
      HostDataFinalizer(HostData);
    }
    OwnedElemInsts.clear();
    OwnedGlobInsts.clear();
    OwnedTabInsts.clear();
    OwnedFuncInsts.clear();
    OwnedExceptionInsts.clear();
    OwnedTagInsts.clear();
    if (Node != nullptr) {
      endNode(*Node);
    }
  }

  void terminate() noexcept {
    unlinkAllStores();
    auto *const Node = NodeOwner.getNode();
    if (Node == nullptr || NodeOwner.getRegistry()->releaseOwner(*Node)) {
      const GC::FinalizerScope Finalizing;
      delete this;
    }
  }

  /// Keep a heap instance alive for a holder outside the store, such as a
  /// host reference to one of its functions. Fails with RuntimeInitFailed if
  /// the instance has no node, or with ModulePinLimit if it has too many pins.
  Expect<void> addHolder() noexcept {
    auto *const Node = NodeOwner.getNode();
    if (unlikely(Node == nullptr)) {
      return Unexpect(ErrCode::Value::RuntimeInitFailed);
    }
    return NodeOwner.getRegistry()->addHolder(*Node);
  }

  /// Release a holder that `addHolder` added. Deletes the instance if its owner
  /// terminated it and no holder or importer remains.
  void releaseHolder() noexcept {
    auto *const Node = NodeOwner.getNode();
    assuming(Node != nullptr);
    if (NodeOwner.getRegistry()->releaseDependent(*Node)) {
      const GC::FinalizerScope Finalizing;
      delete this;
    }
  }

  /// Keep a heap instance alive for a call that runs one of its functions.
  /// Fails with RuntimeInitFailed if the instance has no node, with
  /// ModuleReleased if its owner terminated it, or with ModulePinLimit if it
  /// has too many pins.
  Expect<void> addAsyncPin() const noexcept {
    auto *const Node = NodeOwner.getNode();
    if (unlikely(Node == nullptr)) {
      return Unexpect(ErrCode::Value::RuntimeInitFailed);
    }
    return NodeOwner.getRegistry()->addAsyncPin(*Node);
  }

  /// Release a pin that `addAsyncPin` added. Never deletes the instance. If its
  /// owner terminated it and no pin remains, it waits for a module collection.
  /// Another thread can delete the instance at once, so the caller does not use
  /// it again.
  void releaseAsyncPin() const noexcept {
    auto *const Node = NodeOwner.getNode();
    assuming(Node != nullptr);
    NodeOwner.getRegistry()->releaseAsyncPin(*Node);
  }

  /// The node of this instance, or null if it has none.
  const GC::ModuleNode *getNode() const noexcept { return NodeOwner.getNode(); }

  /// Mark this module instance finalized (immutable). Idempotent, thread-safe.
  void finalizeInstantiation() const noexcept {
    if (InstantiateFinalized.load(std::memory_order_acquire)) {
      return;
    }
    std::unique_lock Lock(Mutex);
    InstantiateFinalized.store(true, std::memory_order_release);
  }

  /// The error of the first host function that could not be added, if any.
  /// A host module with such an error lacks an export that it declares.
  std::optional<ErrCode> getHostAddError() const noexcept {
    std::shared_lock Lock(Mutex);
    return HostAddError;
  }
  /// Record that a host function of this module could not be made, so that
  /// the module counts as lacking an export. A finalized module records
  /// nothing, because it cannot take an export.
  void recordHostAddError(ErrCode Code) noexcept {
    std::unique_lock Lock(Mutex);
    if (!InstantiateFinalized.load(std::memory_order_acquire)) {
      static_cast<void>(unsafeRecordHostAddError(Code));
    }
  }

  /// Return true if this module instance has been finalized (immutable).
  bool isInstantiateFinalized() const noexcept {
    return InstantiateFinalized.load(std::memory_order_acquire);
  }

  std::string_view getModuleName() const noexcept {
    std::shared_lock Lock(Mutex);
    return ModName;
  }

  /// Get the canonical type id of a defined type.
  uint32_t getCanonicalTypeId(uint32_t Idx) const noexcept {
    assuming(Idx < CanonTypeIds.size());
    return CanonTypeIds[Idx];
  }

  void *getHostData() const noexcept { return HostData; }

  /// Get the defined type by index.
  Expect<const AST::SubType *> getType(uint32_t Idx) const noexcept {
    std::shared_lock Lock(Mutex);
    if (unlikely(Idx >= Types.size())) {
      // Error logging needs to be handled by the caller.
      return Unexpect(ErrCode::Value::WrongInstanceIndex);
    }
    return unsafeGetType(Idx);
  }

  /// Get defined type list.
  Span<const AST::SubType *const> getTypeList() const noexcept { return Types; }

  Span<const FunctionInstance *const> getFunctionInstances() const noexcept {
    return Span<const FunctionInstance *const>(
        const_cast<const FunctionInstance *const *>(FuncInsts.data()),
        FuncInsts.size());
  }

  Span<const MemoryInstance *const> getMemoryInstances() const noexcept {
    return Span<const MemoryInstance *const>(
        const_cast<const MemoryInstance *const *>(MemInsts.data()),
        MemInsts.size());
  }

  Span<MemoryInstance *const> getMemoryInstances() noexcept { return MemInsts; }

  Span<const GlobalInstance *const> getGlobalInstances() const noexcept {
    return Span<const GlobalInstance *const>(
        const_cast<const GlobalInstance *const *>(GlobInsts.data()),
        GlobInsts.size());
  }

  Span<GlobalInstance *const> getGlobalInstances() noexcept {
    return GlobInsts;
  }

  Span<const TableInstance *const> getTableInstances() const noexcept {
    return Span<const TableInstance *const>(
        const_cast<const TableInstance *const *>(TabInsts.data()),
        TabInsts.size());
  }

  Span<TableInstance *const> getTableInstances() noexcept { return TabInsts; }

  Span<const ElementInstance *const> getElemInstances() const noexcept {
    return Span<const ElementInstance *const>(
        const_cast<const ElementInstance *const *>(ElemInsts.data()),
        ElemInsts.size());
  }

  Span<ElementInstance *const> getElemInstances() noexcept { return ElemInsts; }

  Span<const DataInstance *const> getOwnedDataInstances() const noexcept {
    return Span<const DataInstance *const>(
        const_cast<const DataInstance *const *>(DataInsts.data()),
        DataInsts.size());
  }

  Span<DataInstance *const> getOwnedDataInstances() noexcept {
    return DataInsts;
  }

  /// Check whether this module instance owns the instance.
  bool owns(const TableInstance *Instance) const noexcept {
    return std::any_of(
        OwnedTabInsts.begin(), OwnedTabInsts.end(),
        [Instance](const auto &Owned) { return Owned.get() == Instance; });
  }
  bool owns(const GlobalInstance *Instance) const noexcept {
    return std::any_of(
        OwnedGlobInsts.begin(), OwnedGlobInsts.end(),
        [Instance](const auto &Owned) { return Owned.get() == Instance; });
  }

  /// Add existing instances and move ownership with the export name.
  ///
  /// These functions fail with `ErrCode::Value::WrongVMWorkflow` if the module
  /// instance has already been finalized. Its first registration in a store
  /// finalizes it, and so does the first call of one of its host functions. On
  /// failure the passed-in `unique_ptr` is not moved from, so the caller
  /// retains ownership of the instance. A finalized module also leaves the
  /// type, the module, and the node index of the instance as they are.
  ///
  /// `addHostFunc` also fails with `ErrCode::Value::ModuleReleased`, and
  /// changes nothing, if the owner terminated the module. The caller owns the
  /// module during the call, so no other thread terminates it meanwhile.
  ///
  /// The second `addHostFunc` adopts a function that no module owns. If a
  /// reference to it already passed `markEscaped`, this module escapes. The
  /// adoption never changes the canonical type of the function. It fails with
  /// `ErrCode::Value::TypeMismatch` if a type index in the type of the function
  /// names another type in this module. The function then stays as it is, and
  /// the module records the error.
  ///
  /// A reference to a function of this module that a table or a global holds
  /// before `addHostTable` or `addHostGlobal` adds it makes this module escape.
  Expect<void> addHostFunc(std::string_view Name,
                           std::unique_ptr<HostFunctionBase> &&Func) {
    std::unique_lock Lock(Mutex);
    return unsafeAddHostFunc(
        Name, Func->getDefinedType(),
        [&](uint32_t TypeIdx) -> Expect<UniqueHeapPtr<FunctionInstance>> {
          EXPECTED_TRY(auto Inst, FunctionInstance::create(this, TypeIdx,
                                                           std::move(Func)));
          setNodeIndex(*Inst);
          return Inst;
        });
  }
  Expect<void> addHostFunc(std::string_view Name,
                           UniqueHeapPtr<FunctionInstance> &&Func) {
    std::unique_lock Lock(Mutex);
    assuming(Func->isHostFunction());
    return unsafeAddHostFunc(
        Name, Func->getHostFunc().getDefinedType(),
        [&](uint32_t TypeIdx) -> Expect<UniqueHeapPtr<FunctionInstance>> {
          if (const auto TypeId = Func->getHostCanonicalTypeId();
              unlikely(TypeId && *TypeId != CanonTypeIds[TypeIdx])) {
            return Unexpect(ErrCode::Value::TypeMismatch);
          }
          Func->linkDefinedType(this, TypeIdx);
          setNodeIndex(*Func);
          return std::move(Func);
        });
  }

  Expect<void> addHostTable(std::string_view Name,
                            std::unique_ptr<TableInstance> &&Tab) {
    std::unique_lock Lock(Mutex);
    if (unlikely(InstantiateFinalized.load(std::memory_order_acquire))) {
      return Unexpect(ErrCode::Value::WrongVMWorkflow);
    }
    EXPECTED_TRY(auto Export, unsafeStageHostInstance(Name, OwnedTabInsts,
                                                      TabInsts, ExpTables));
    Tab->getContainerRecord().adopt(*this);
    unsafeAddHostInstance(std::move(Export), OwnedTabInsts, TabInsts, ExpTables,
                          std::move(Tab));
    return {};
  }
  Expect<void> addHostMemory(std::string_view Name,
                             std::unique_ptr<MemoryInstance> &&Mem) {
    std::unique_lock Lock(Mutex);
    if (unlikely(InstantiateFinalized.load(std::memory_order_acquire))) {
      return Unexpect(ErrCode::Value::WrongVMWorkflow);
    }
    EXPECTED_TRY(auto Export, unsafeStageHostInstance(Name, OwnedMemInsts,
                                                      MemInsts, ExpMems));
    unsafeAddHostInstance(std::move(Export), OwnedMemInsts, MemInsts, ExpMems,
                          std::move(Mem));
    return {};
  }
  Expect<void> addHostGlobal(std::string_view Name,
                             std::unique_ptr<GlobalInstance> &&Glob) {
    std::unique_lock Lock(Mutex);
    if (unlikely(InstantiateFinalized.load(std::memory_order_acquire))) {
      return Unexpect(ErrCode::Value::WrongVMWorkflow);
    }
    EXPECTED_TRY(auto Export, unsafeStageHostInstance(Name, OwnedGlobInsts,
                                                      GlobInsts, ExpGlobals));
    Glob->getContainerRecord().adopt(*this);
    unsafeAddHostInstance(std::move(Export), OwnedGlobInsts, GlobInsts,
                          ExpGlobals, std::move(Glob));
    return {};
  }

  /// Find and get the exported instance by name.
  FunctionInstance *findFuncExports(std::string_view ExtName) const noexcept {
    std::shared_lock Lock(Mutex);
    return unsafeFindExports(ExpFuncs, ExtName);
  }
  TableInstance *findTableExports(std::string_view ExtName) const noexcept {
    std::shared_lock Lock(Mutex);
    return unsafeFindExports(ExpTables, ExtName);
  }
  MemoryInstance *findMemoryExports(std::string_view ExtName) const noexcept {
    std::shared_lock Lock(Mutex);
    return unsafeFindExports(ExpMems, ExtName);
  }
  TagInstance *findTagExports(std::string_view ExtName) const noexcept {
    std::shared_lock Lock(Mutex);
    return unsafeFindExports(ExpTags, ExtName);
  }
  GlobalInstance *findGlobalExports(std::string_view ExtName) const noexcept {
    std::shared_lock Lock(Mutex);
    return unsafeFindExports(ExpGlobals, ExtName);
  }

  /// Get the exported instances count.
  uint32_t getFuncExportNum() const noexcept {
    std::shared_lock Lock(Mutex);
    return static_cast<uint32_t>(ExpFuncs.size());
  }
  uint32_t getTableExportNum() const noexcept {
    std::shared_lock Lock(Mutex);
    return static_cast<uint32_t>(ExpTables.size());
  }
  uint32_t getMemoryExportNum() const noexcept {
    std::shared_lock Lock(Mutex);
    return static_cast<uint32_t>(ExpMems.size());
  }
  uint32_t getTagExportNum() const noexcept {
    std::shared_lock Lock(Mutex);
    return static_cast<uint32_t>(ExpTags.size());
  }
  uint32_t getGlobalExportNum() const noexcept {
    std::shared_lock Lock(Mutex);
    return static_cast<uint32_t>(ExpGlobals.size());
  }

  /// Get the exported instances maps.
  template <typename CallbackT>
  auto getFuncExports(CallbackT &&CallBack) const noexcept {
    std::shared_lock Lock(Mutex);
    return std::forward<CallbackT>(CallBack)(ExpFuncs);
  }
  template <typename CallbackT>
  auto getTableExports(CallbackT &&CallBack) const noexcept {
    std::shared_lock Lock(Mutex);
    return std::forward<CallbackT>(CallBack)(ExpTables);
  }
  template <typename CallbackT>
  auto getMemoryExports(CallbackT &&CallBack) const noexcept {
    std::shared_lock Lock(Mutex);
    return std::forward<CallbackT>(CallBack)(ExpMems);
  }
  template <typename CallbackT>
  auto getTagExports(CallbackT &&CallBack) const noexcept {
    std::shared_lock Lock(Mutex);
    return std::forward<CallbackT>(CallBack)(ExpTags);
  }
  template <typename CallbackT>
  auto getGlobalExports(CallbackT &&CallBack) const noexcept {
    std::shared_lock Lock(Mutex);
    return std::forward<CallbackT>(CallBack)(ExpGlobals);
  }

protected:
  friend struct WasmEdge::LayoutDigest;
  friend class Executor::Executor;
  friend class Executor::ComponentExecutor;
  friend class ComponentInstance;
  friend class Runtime::CallingFrame;
  friend class Runtime::ContainerRecord;
  friend class GC::Allocator;

  /// Create and copy the defined type to this module instance.
  Expect<void> addDefinedType(const AST::SubType &SType) {
    struct Request {
      const AST::SubType &SType;
      std::unique_ptr<AST::SubType> Owned;
    } Req{SType, nullptr};
    if (!Allocator::tryAllocate(
            [](void *Data) {
              auto &R = *static_cast<Request *>(Data);
              R.Owned = std::make_unique<AST::SubType>(R.SType);
            },
            &Req)) {
      return Unexpect(ErrCode::Value::TypeTableFull);
    }
    auto Owned = std::move(Req.Owned);
    std::unique_lock Lock(Mutex);
    const auto Info = SType.getRecursiveInfo();
    const bool LastInGroup = Info.Index + 1 >= Info.RecTypeSize;
    if (!reserveMore(OwnedTypes, 1) || !reserveMore(Types, 1) ||
        (LastInGroup &&
         !reserveMore(CanonTypeIds, Types.size() + 1 - CanonTypeIds.size()))) {
      return Unexpect(ErrCode::Value::TypeTableFull);
    }
    OwnedTypes.push_back(std::move(Owned));
    Types.push_back(OwnedTypes.back().get());
    if (!LastInGroup) {
      return {};
    }
    const auto Start = static_cast<uint32_t>(Types.size()) - Info.RecTypeSize;
    assuming(CanonTypeIds.size() == Start);
    auto First = CanonicalTypeTable::getGlobal().registerRecGroup(
        Span<const AST::SubType *const>(Types).subspan(Start), Start,
        CanonTypeIds);
    if (!First) {
      Types.resize(Start);
      OwnedTypes.resize(OwnedTypes.size() - Info.RecTypeSize);
      return Unexpect(First);
    }
    for (uint32_t I = 0; I < Info.RecTypeSize; ++I) {
      CanonTypeIds.push_back(*First + I);
    }
    return {};
  }

  /// Create and add instances to this module instance.
  template <typename... Args> Expect<void> addFunc(Args &&...Values) {
    std::unique_lock Lock(Mutex);
    assuming(!isInstantiateFinalized());
    if (!reserveMore(OwnedFuncInsts, 1) || !reserveMore(FuncInsts, 1)) {
      return Unexpect(ErrCode::Value::RefHeapFull);
    }
    EXPECTED_TRY(auto Inst,
                 FunctionInstance::create(this, std::forward<Args>(Values)...));
    setNodeIndex(*Inst);
    OwnedFuncInsts.push_back(std::move(Inst));
    FuncInsts.push_back(OwnedFuncInsts.back().get());
    return {};
  }
  template <typename... Args> void addTable(Args &&...Values) {
    std::unique_lock Lock(Mutex);
    unsafeAddInstance(OwnedTabInsts, TabInsts, this,
                      std::forward<Args>(Values)...);
  }
  template <typename... Args> void addMemory(Args &&...Values) {
    std::unique_lock Lock(Mutex);
    unsafeAddInstance(OwnedMemInsts, MemInsts, std::forward<Args>(Values)...);
  }
  template <typename... Args> void addTag(Args &&...Values) {
    std::unique_lock Lock(Mutex);
    unsafeAddInstance(OwnedTagInsts, TagInsts, this,
                      std::forward<Args>(Values)...);
  }
  template <typename... Args> void addGlobal(Args &&...Values) {
    std::unique_lock Lock(Mutex);
    unsafeAddInstance(OwnedGlobInsts, GlobInsts, this,
                      std::forward<Args>(Values)...);
  }
  template <typename... Args> void addElem(Args &&...Values) {
    std::unique_lock Lock(Mutex);
    unsafeAddInstance(OwnedElemInsts, ElemInsts, this,
                      std::forward<Args>(Values)...);
  }
  template <typename... Args> void addData(Args &&...Values) {
    std::unique_lock Lock(Mutex);
    unsafeAddInstance(OwnedDataInsts, DataInsts, std::forward<Args>(Values)...);
  }
  /// Make an exception instance that this module owns, with a copy of
  /// `Payload`. Fails with RefHeapFull if the instance, its payload, or its
  /// owner entry cannot be allocated.
  Expect<ExceptionInstance *> newException(TagInstance *Tag,
                                           Span<const ValVariant> Payload);

  /// Import instances into this module instance.
  void importFunction(FunctionInstance *Func) {
    std::unique_lock Lock(Mutex);
    unsafeImportInstance(FuncInsts, Func);
  }
  /// Import a host function (FunctionInstance owned elsewhere). Registers
  /// the host function's defined type into this module's Types list so that
  /// downstream matchType() walks find it, and re-links the FunctionInstance
  /// to point at the new TypeIdx. Use this when a host function is bridged
  /// into a different module than the one that originally created it (e.g.,
  /// the inline-instance machinery in component instantiation).
  ///
  /// The node index of the function stays 0, because this module does not own
  /// it. A component owns both, and at its end it deletes its canonical
  /// functions before its modules. This module ends before the function only if
  /// its own creation fails. The instantiation of the component then fails too,
  /// and nothing uses the module pointer of the function again.
  Expect<void> importHostFunction(FunctionInstance *Func) {
    std::unique_lock Lock(Mutex);
    assuming(Func->isHostFunction());
    if (!reserveMore(FuncInsts, 1)) {
      return unsafeRecordHostAddError(ErrCode::Value::AllocationFailed);
    }
    if (auto Res =
            unsafeImportDefinedType(Func->getHostFunc().getDefinedType());
        unlikely(!Res)) {
      return unsafeRecordHostAddError(Res.error());
    }
    Func->linkDefinedType(this, static_cast<uint32_t>(Types.size()) - 1);
    unsafeImportInstance(FuncInsts, Func);
    return {};
  }
  void importTable(TableInstance *Tab) {
    std::unique_lock Lock(Mutex);
    Tab->getContainerRecord().prepareImport();
    unsafeImportInstance(TabInsts, Tab);
  }
  void importMemory(MemoryInstance *Mem) {
    std::unique_lock Lock(Mutex);
    unsafeImportInstance(MemInsts, Mem);
  }
  void importTag(TagInstance *Tg) {
    std::unique_lock Lock(Mutex);
    unsafeImportInstance(TagInsts, Tg);
  }
  void importGlobal(GlobalInstance *Glob) {
    std::unique_lock Lock(Mutex);
    ImpGlobalNum++;
    Glob->getContainerRecord().prepareImport();
    unsafeImportInstance(GlobInsts, Glob);
  }

  /// Export instances with name from this module instance.
  void exportFunction(std::string_view Name, uint32_t Idx) {
    std::unique_lock Lock(Mutex);
    ExpFuncs.insert_or_assign(std::string(Name), FuncInsts[Idx]);
  }
  void exportTable(std::string_view Name, uint32_t Idx) {
    std::unique_lock Lock(Mutex);
    ExpTables.insert_or_assign(std::string(Name), TabInsts[Idx]);
  }
  void exportMemory(std::string_view Name, uint32_t Idx) {
    std::unique_lock Lock(Mutex);
    ExpMems.insert_or_assign(std::string(Name), MemInsts[Idx]);
  }
  void exportGlobal(std::string_view Name, uint32_t Idx) {
    std::unique_lock Lock(Mutex);
    ExpGlobals.insert_or_assign(std::string(Name), GlobInsts[Idx]);
  }
  void exportTag(std::string_view Name, uint32_t Idx) {
    std::unique_lock Lock(Mutex);
    ExpTags.insert_or_assign(std::string(Name), TagInsts[Idx]);
  }

  /// Get instance pointer by index.
  const AST::SubType *unsafeGetType(uint32_t Idx) const noexcept {
    return Types[Idx];
  }
  Expect<FunctionInstance *> getFunc(uint32_t Idx) const noexcept {
    std::shared_lock Lock(Mutex);
    if (Idx >= FuncInsts.size()) {
      // Error logging needs to be handled by the caller.
      return Unexpect(ErrCode::Value::WrongInstanceIndex);
    }
    return unsafeGetFunction(Idx);
  }
  FunctionInstance *unsafeGetFunction(uint32_t Idx) const noexcept {
    return FuncInsts[Idx];
  }
  Expect<TableInstance *> getTable(uint32_t Idx) const noexcept {
    std::shared_lock Lock(Mutex);
    if (Idx >= TabInsts.size()) {
      // Error logging needs to be handled by the caller.
      return Unexpect(ErrCode::Value::WrongInstanceIndex);
    }
    return unsafeGetTable(Idx);
  }
  TableInstance *unsafeGetTable(uint32_t Idx) const noexcept {
    return TabInsts[Idx];
  }
  Expect<MemoryInstance *> getMemory(uint32_t Idx) const noexcept {
    std::shared_lock Lock(Mutex);
    if (Idx >= MemInsts.size()) {
      // Error logging needs to be handled by the caller.
      return Unexpect(ErrCode::Value::WrongInstanceIndex);
    }
    return unsafeGetMemory(Idx);
  }
  MemoryInstance *unsafeGetMemory(uint32_t Idx) const noexcept {
    return MemInsts[Idx];
  }
  TagInstance *unsafeGetTag(uint32_t Idx) const noexcept {
    return TagInsts[Idx];
  }
  Expect<GlobalInstance *> getGlobal(uint32_t Idx) const noexcept {
    std::shared_lock Lock(Mutex);
    if (Idx >= GlobInsts.size()) {
      // Error logging needs to be handled by the caller.
      return Unexpect(ErrCode::Value::WrongInstanceIndex);
    }
    return unsafeGetGlobal(Idx);
  }
  GlobalInstance *unsafeGetGlobal(uint32_t Idx) const noexcept {
    return GlobInsts[Idx];
  }
  Expect<ElementInstance *> getElem(uint32_t Idx) const noexcept {
    std::shared_lock Lock(Mutex);
    if (Idx >= ElemInsts.size()) {
      // Error logging needs to be handled by the caller.
      return Unexpect(ErrCode::Value::WrongInstanceIndex);
    }
    return unsafeGetElem(Idx);
  }
  ElementInstance *unsafeGetElem(uint32_t Idx) const noexcept {
    return ElemInsts[Idx];
  }
  Expect<DataInstance *> getData(uint32_t Idx) const noexcept {
    std::shared_lock Lock(Mutex);
    if (Idx >= DataInsts.size()) {
      // Error logging needs to be handled by the caller.
      return Unexpect(ErrCode::Value::WrongInstanceIndex);
    }
    return unsafeGetData(Idx);
  }
  DataInstance *unsafeGetData(uint32_t Idx) const noexcept {
    return DataInsts[Idx];
  }

  /// Get the instances count.
  uint32_t getFuncNum() const noexcept {
    std::shared_lock Lock(Mutex);
    return static_cast<uint32_t>(FuncInsts.size());
  }
  uint32_t getTableNum() const noexcept {
    std::shared_lock Lock(Mutex);
    return static_cast<uint32_t>(TabInsts.size());
  }
  uint32_t getMemoryNum() const noexcept {
    std::shared_lock Lock(Mutex);
    return static_cast<uint32_t>(MemInsts.size());
  }
  uint32_t getGlobalNum() const noexcept {
    std::shared_lock Lock(Mutex);
    return static_cast<uint32_t>(GlobInsts.size());
  }

  /// Get imported global instances count.
  uint32_t getGlobalImportNum() const noexcept { return ImpGlobalNum; }

  /// Set the start function index and find the function instance.
  void setStartIdx(uint32_t Idx) noexcept {
    std::unique_lock Lock(Mutex);
    StartFunc = FuncInsts[Idx];
  }

  /// Get start function address in Store.
  const FunctionInstance *getStartFunc() const noexcept {
    std::shared_lock Lock(Mutex);
    return StartFunc;
  }

  /// Set the target imported WASI module during instantiation.
  void setWASIModule(const ModuleInstance *Mod) noexcept {
    std::unique_lock Lock(Mutex);
    WASIModInst = Mod;
  }

  /// Get the target imported WASI module during instantiation.
  const ModuleInstance *getWASIModule() const noexcept {
    std::shared_lock Lock(Mutex);
    return WASIModInst;
  }

  /// Set the filesystem which this module provides as a WASI module.
  void setFileSystem(const Host::FileSystem *FS) noexcept {
    std::unique_lock Lock(Mutex);
    FileSys = FS;
  }

  /// Get the filesystem which this module provides as a WASI module. Null for
  /// the other modules.
  const Host::FileSystem *getFileSystem() const noexcept {
    std::shared_lock Lock(Mutex);
    return FileSys;
  }

  /// Unsafely import an instance into this module. Only valid before
  /// finalization: buildContext() caches the instance vectors' buffers, which a
  /// later push_back may reallocate.
  template <typename T>
  std::enable_if_t<IsEntityV<T>, void>
  unsafeImportInstance(std::vector<T *> &Vec, T *Ptr) {
    assuming(!isInstantiateFinalized());
    Vec.push_back(Ptr);
  }

  /// Keep `Code` if it is the first host function error, and return it.
  Unexpected<ErrCode> unsafeRecordHostAddError(ErrCode Code) noexcept {
    if (!HostAddError) {
      HostAddError = Code;
    }
    return Unexpect(Code);
  }

  /// Unsafely import a defined type from a host function into this module.
  Expect<void> unsafeImportDefinedType(const AST::SubType &SType) {
    const auto Idx = static_cast<uint32_t>(Types.size());
    assuming(CanonTypeIds.size() == Idx);
    if (!reserveMore(Types, 1) || !reserveMore(CanonTypeIds, 1)) {
      return Unexpect(ErrCode::Value::TypeTableFull);
    }
    const AST::SubType *Group[] = {&SType};
    EXPECTED_TRY(auto Id, CanonicalTypeTable::getGlobal().registerRecGroup(
                              Group, Idx, CanonTypeIds));
    Types.push_back(&SType);
    const_cast<AST::SubType *>(Types.back())->setTypeIndex(Idx);
    CanonTypeIds.push_back(Id);
    return {};
  }
  /// Remove the type that unsafeImportDefinedType added last.
  void unsafeDropLastType() noexcept {
    Types.pop_back();
    CanonTypeIds.pop_back();
  }

  /// Unsafely create and add the instance to this module. Only valid before
  /// finalization: buildContext() caches the instance vectors' buffers, which a
  /// later push_back may reallocate.
  template <typename T, typename... Args>
  std::enable_if_t<IsInstanceV<T>, void>
  unsafeAddInstance(std::vector<std::unique_ptr<T>> &OwnedInstsVec,
                    std::vector<T *> &InstsVec, Args &&...Values) {
    assuming(!isInstantiateFinalized());
    OwnedInstsVec.push_back(std::make_unique<T>(std::forward<Args>(Values)...));
    InstsVec.push_back(OwnedInstsVec.back().get());
  }

  /// Make room for `Count` more elements in `Vec`, so that the next `Count`
  /// push_back calls do not throw. Returns false if the room cannot be
  /// allocated.
  template <typename T>
  static bool reserveMore(std::vector<T> &Vec, size_t Count) noexcept {
    if (Vec.capacity() - Vec.size() >= Count) {
      return true;
    }
    struct Request {
      std::vector<T> &Vec;
      size_t Count;
    } Req{Vec, Count};
    return Allocator::tryAllocate(
        [](void *Data) {
          auto &R = *static_cast<Request *>(Data);
          R.Vec.reserve(R.Vec.size() + std::max(R.Vec.size(), R.Count));
        },
        &Req);
  }

  /// The export of a host instance that unsafeStageHostInstance prepared:
  /// the existing entry of the name, or a new entry to insert.
  template <typename T> struct HostExport {
    T **Existing = nullptr;
    typename std::map<std::string, T *, std::less<>>::node_type Entry;
  };

  /// Allocate what adding a host instance needs, so that unsafeAddHostInstance
  /// cannot throw. Returns the export for unsafeAddHostInstance, or
  /// AllocationFailed.
  template <typename T, typename OwnerT>
  static Expect<HostExport<T>> unsafeStageHostInstance(
      std::string_view Name, std::vector<OwnerT> &OwnedInstsVec,
      std::vector<T *> &InstsVec,
      std::map<std::string, T *, std::less<>> &InstsMap) noexcept {
    if (!reserveMore(OwnedInstsVec, 1) || !reserveMore(InstsVec, 1)) {
      return Unexpect(ErrCode::Value::AllocationFailed);
    }
    if (auto It = InstsMap.find(Name); It != InstsMap.end()) {
      return HostExport<T>{&It->second, {}};
    }
    struct Staging {
      std::string_view Name;
      HostExport<T> Export;
    } S{Name, {}};
    if (!Allocator::tryAllocate(
            [](void *Data) {
              auto &St = *static_cast<Staging *>(Data);
              std::map<std::string, T *, std::less<>> Staged;
              Staged.emplace(std::string(St.Name), nullptr);
              St.Export.Entry = Staged.extract(Staged.begin());
            },
            &S)) {
      return Unexpect(ErrCode::Value::AllocationFailed);
    }
    return std::move(S.Export);
  }

  /// Unsafely add and export the existing instance to this module, with the
  /// export from unsafeStageHostInstance.
  template <typename T, typename OwnerT>
  std::enable_if_t<IsEntityV<T>, void>
  unsafeAddHostInstance(HostExport<T> &&Export,
                        std::vector<OwnerT> &OwnedInstsVec,
                        std::vector<T *> &InstsVec,
                        std::map<std::string, T *, std::less<>> &InstsMap,
                        OwnerT &&Inst) noexcept {
    OwnedInstsVec.push_back(std::move(Inst));
    InstsVec.push_back(OwnedInstsVec.back().get());
    if (Export.Existing) {
      *Export.Existing = InstsVec.back();
    } else {
      Export.Entry.mapped() = InstsVec.back();
      InstsMap.insert(std::move(Export.Entry));
    }
  }

  /// Unsafely add the host function that `Make` makes with the index of its
  /// defined type `Type`, and export it as `Name`. If a step fails, the type
  /// is removed again and the error is recorded.
  template <typename MakeT>
  Expect<void> unsafeAddHostFunc(std::string_view Name,
                                 const AST::SubType &Type, MakeT &&Make) {
    if (unlikely(InstantiateFinalized.load(std::memory_order_acquire))) {
      return Unexpect(ErrCode::Value::WrongVMWorkflow);
    }
    if (const auto *Node = NodeOwner.getNode();
        unlikely(Node != nullptr && !Node->Word.load().Owner)) {
      return Unexpect(ErrCode::Value::ModuleReleased);
    }
    if (auto Res = unsafeImportDefinedType(Type); unlikely(!Res)) {
      return unsafeRecordHostAddError(Res.error());
    }
    auto Export =
        unsafeStageHostInstance(Name, OwnedFuncInsts, FuncInsts, ExpFuncs);
    if (unlikely(!Export)) {
      unsafeDropLastType();
      return unsafeRecordHostAddError(Export.error());
    }
    auto Inst = Make(static_cast<uint32_t>(Types.size()) - 1);
    if (unlikely(!Inst)) {
      unsafeDropLastType();
      return unsafeRecordHostAddError(Inst.error());
    }
    unsafeAddHostInstance(std::move(*Export), OwnedFuncInsts, FuncInsts,
                          ExpFuncs, std::move(*Inst));
    return {};
  }

  /// Unsafely find and get the exported instance by name.
  template <typename T>
  std::enable_if_t<IsEntityV<T>, T *>
  unsafeFindExports(const std::map<std::string, T *, std::less<>> &Map,
                    std::string_view ExtName) const noexcept {
    auto Iter = Map.find(ExtName);
    if (likely(Iter != Map.cend())) {
      return Iter->second;
    }
    return nullptr;
  }

  /// Owner of the node. The first data member, so that its destructor, which
  /// frees the node, runs last.
  GC::ModuleNodeOwner NodeOwner;

  /// \name Data for compiled functions.
  /// @{
#if WASMEDGE_ALLOCATOR_IS_STABLE
  std::vector<uint8_t *> MemoryPtrs;
#else
  std::vector<uint8_t **> MemoryPtrs;
#endif
  std::vector<const uint64_t *> MemorySizePtrs;
  std::vector<const uint64_t *> TableSizePtrs;
  std::vector<RefVariant **> TableRefPtrs;
  std::vector<ValVariant *> GlobalPtrs;
  /// @}

  struct ModuleContext {
#if WASMEDGE_ALLOCATOR_IS_STABLE
    uint8_t *const *Memories;
#else
    uint8_t **const *Memories;
#endif
    const uint64_t *const *MemorySizes;
    RefVariant **const *TableRefs;
    const uint64_t *const *TableSizes;
    ValVariant *const *Globals;
    const void *ModuleInst;
    void *const *Tags;
  };

  /// Compiled code reads this struct by field index through the mirrored ModCtx
  /// type built in lib/llvm/compiler/context.cpp. Keep both in the same order.
  static_assert(sizeof(ModuleContext) == 7 * sizeof(void *));
  static_assert(offsetof(ModuleContext, Memories) == 0 * sizeof(void *));
  static_assert(offsetof(ModuleContext, MemorySizes) == 1 * sizeof(void *));
  static_assert(offsetof(ModuleContext, TableRefs) == 2 * sizeof(void *));
  static_assert(offsetof(ModuleContext, TableSizes) == 3 * sizeof(void *));
  static_assert(offsetof(ModuleContext, Globals) == 4 * sizeof(void *));
  static_assert(offsetof(ModuleContext, ModuleInst) == 5 * sizeof(void *));
  static_assert(offsetof(ModuleContext, Tags) == 6 * sizeof(void *));

  ModuleContext ModCtx{};

  /// Snapshot the instance vectors' buffers for compiled code. Call once, after
  /// the last instance is added and before the segments are initialized; adding
  /// an instance afterwards may reallocate and leave the context dangling.
  void buildContext() noexcept {
    ModCtx.Memories = MemoryPtrs.data();
    ModCtx.MemorySizes = MemorySizePtrs.data();
    ModCtx.TableRefs = TableRefPtrs.data();
    ModCtx.TableSizes = TableSizePtrs.data();
    ModCtx.Globals = GlobalPtrs.data();
    ModCtx.ModuleInst = this;
    ModCtx.Tags = reinterpret_cast<void *const *>(TagInsts.data());
  }

  /// Whether buildContext() ran, so that the segments and the start function
  /// can publish references to the instances of this module.
  bool isContextBuilt() const noexcept { return ModCtx.ModuleInst != nullptr; }

  friend class Runtime::StoreManager;
  /// Link to the store of `Handle` during the registration `Id` under the name
  /// `Name`. Fails with ModuleReleased, and adds no link, after the release of
  /// this instance started.
  Expect<void> linkStore(std::shared_ptr<StoreHandle> Handle,
                         std::string_view Name, RegistrationId Id) {
    std::unique_lock Lock(LinkMutex);
    const auto *Node = NodeOwner.getNode();
    if (unlikely(Node != nullptr && Node->Word.load().Closing)) {
      return Unexpect(ErrCode::Value::ModuleReleased);
    }
    const LinkedStoreKey Key{Handle.get(), Id};
    LinkedStore.emplace(Key, StoreLink{std::move(Handle), std::string(Name)});
    return {};
  }

  /// Remove the link of one registration, if it is still there. Allocates
  /// nothing.
  void unlinkStore(const StoreHandle *Handle, RegistrationId Id) noexcept {
    std::unique_lock Lock(LinkMutex);
    LinkedStore.erase(LinkedStoreKey{Handle, Id});
  }

  /// Refuse new links, and remove each link and its entry in the store.
  /// Allocates nothing. Defined in storemgr.h, because it needs the store.
  inline void unlinkAllStores() noexcept;

  /// Make room for `Count` more dependencies. Only the thread that instantiates
  /// this instance calls it. Fails with RuntimeInitFailed if this instance has
  /// no node, or with AllocationFailed. A failure changes nothing.
  Expect<void> reserveDependencies(uint32_t Count) noexcept {
    auto *const Node = NodeOwner.getNode();
    if (unlikely(Node == nullptr)) {
      return Unexpect(ErrCode::Value::RuntimeInitFailed);
    }
    return NodeOwner.getRegistry()->reserveEdges(*Node, Count);
  }

  /// Keep `Provider`, another instance, alive until this one ends. Only the
  /// thread that instantiates this instance calls it. Allocates nothing if
  /// `reserveDependencies` made the room. Fails with RuntimeInitFailed if one
  /// of the two has no node, with AllocationFailed, with ModuleReleased if the
  /// owner terminated `Provider`, or with ModulePinLimit if `Provider` has too
  /// many pins. A failure adds nothing.
  Expect<void> addDependency(ModuleInstance &Provider) noexcept {
    auto *const Node = NodeOwner.getNode();
    auto *const Other = Provider.NodeOwner.getNode();
    if (unlikely(Node == nullptr || Other == nullptr)) {
      return Unexpect(ErrCode::Value::RuntimeInitFailed);
    }
    auto &Registry = *NodeOwner.getRegistry();
    EXPECTED_TRY(Registry.reserveEdges(*Node, 1));
    return Registry.addEdge(*Node, *Other);
  }

  /// Write the index of the node in the slot of `Func`, which this instance
  /// owns from now on. Without a node, the index stays 0. This instance escapes
  /// if a reference to `Func` passed the escape check before.
  void setNodeIndex(const FunctionInstance &Func) noexcept {
    const auto *Node = NodeOwner.getNode();
    if (Node == nullptr) {
      return;
    }
    auto *Header = RefHeap::getGlobal()->getHeader(Func.getHeapOffset());
    assuming(Header != nullptr);
    // The escape check sets the flag, or finds it set, and then loads the index
    // again. So it sees the index, or the load here sees the flag.
    Header->GrayNext.store(Node->Index, std::memory_order_seq_cst);
    if ((Header->State.load(std::memory_order_seq_cst) &
         RefHeap::kHandedOutFlag) != 0) {
      NodeOwner.getRegistry()->markEscaped(Node->Index);
    }
  }

  /// End the module of `Node`, the node of this instance, and delete each
  /// provider that has no pin and no owner left. The instance whose destructor
  /// started the cascade has the list of them. A listed provider hands its own
  /// providers to that instance, which deletes them after it, so a deep chain
  /// does not recurse.
  void endNode(GC::ModuleNode &Node) noexcept {
    auto &First = Node.Cascade != nullptr ? *Node.Cascade : Node;
    NodeOwner.getRegistry()->endModule(Node, First.NextEnded);
    if (Node.Cascade != nullptr) {
      return;
    }
    while (Node.NextEnded != nullptr) {
      auto *const Ended = Node.NextEnded;
      Node.NextEnded = std::exchange(Ended->NextEnded, nullptr);
      Ended->Cascade = &Node;
      delete Ended->Mod;
    }
  }

  /// Mutex.
  mutable std::shared_mutex Mutex;

  /// Module name.
  const std::string ModName;

  /// Defined types.
  std::vector<const AST::SubType *> Types;
  std::vector<std::unique_ptr<const AST::SubType>> OwnedTypes;
  std::vector<uint32_t> CanonTypeIds;

  /// Owned instances in this module.
  std::vector<UniqueHeapPtr<FunctionInstance>> OwnedFuncInsts;
  std::vector<std::unique_ptr<TableInstance>> OwnedTabInsts;
  std::vector<std::unique_ptr<MemoryInstance>> OwnedMemInsts;
  std::vector<std::unique_ptr<TagInstance>> OwnedTagInsts;
  std::vector<std::unique_ptr<GlobalInstance>> OwnedGlobInsts;
  std::vector<std::unique_ptr<ElementInstance>> OwnedElemInsts;
  std::vector<std::unique_ptr<DataInstance>> OwnedDataInsts;
  std::vector<UniqueHeapPtr<ExceptionInstance>> OwnedExceptionInsts;

  /// Imported and added instances in this module.
  std::vector<FunctionInstance *> FuncInsts;
  std::vector<TableInstance *> TabInsts;
  std::vector<MemoryInstance *> MemInsts;
  std::vector<TagInstance *> TagInsts;
  std::vector<GlobalInstance *> GlobInsts;
  std::vector<ElementInstance *> ElemInsts;
  std::vector<DataInstance *> DataInsts;

  /// Imported instance counts.
  uint32_t ImpGlobalNum = 0;

  /// Exported name maps.
  std::map<std::string, FunctionInstance *, std::less<>> ExpFuncs;
  std::map<std::string, TableInstance *, std::less<>> ExpTables;
  std::map<std::string, MemoryInstance *, std::less<>> ExpMems;
  std::map<std::string, TagInstance *, std::less<>> ExpTags;
  std::map<std::string, GlobalInstance *, std::less<>> ExpGlobals;

  /// Start function instance.
  const FunctionInstance *StartFunc = nullptr;

  /// Imported WASI module instance during instantiation.
  const ModuleInstance *WASIModInst = nullptr;

  /// Filesystem provided by this module as a WASI module.
  const Host::FileSystem *FileSys = nullptr;

  /// One registration of this module in a store. The handle outlives the store.
  struct StoreLink {
    std::shared_ptr<StoreHandle> Handle;
    std::string Name;
  };
  using LinkedStoreKey = std::pair<const StoreHandle *, RegistrationId>;
  /// The built-in < gives no order for pointers to different objects.
  struct LinkedStoreLess {
    bool operator()(const LinkedStoreKey &Lhs,
                    const LinkedStoreKey &Rhs) const noexcept {
      if (Lhs.first != Rhs.first) {
        return std::less<const StoreHandle *>()(Lhs.first, Rhs.first);
      }
      return Lhs.second < Rhs.second;
    }
  };
  /// The links of this module. A store can have more than one of them, because
  /// it can list the module under several names.
  std::map<LinkedStoreKey, StoreLink, LinkedStoreLess> LinkedStore;
  /// Guards `LinkedStore` only. A thread can take it under the lock of a store,
  /// and never while it holds `Mutex`.
  mutable std::mutex LinkMutex;

  /// External data and its finalizer function pointer.
  void *HostData;
  std::function<void(void *)> HostDataFinalizer;

  /// Whether this module instance has been finalized (immutable). Once set,
  /// the indexed instances will not be mutated anymore.
  mutable std::atomic<bool> InstantiateFinalized{false};
  /// The first error of `addHostFunc`.
  std::optional<ErrCode> HostAddError;
};

} // namespace Instance
} // namespace Runtime
} // namespace WasmEdge

// Defines unlinkAllStores() for each user of this file.
#include "runtime/storemgr.h"
