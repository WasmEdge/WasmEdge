// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/runtime/matcher.h - Runtime matcher definition -----------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the matching of the runtime values and instances against
/// the types. The type rules themselves are in the AST type matcher.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "ast/type.h"
#include "common/span.h"
#include "common/types.h"
#include "runtime/hostfunc.h"
#include "runtime/instance/composite.h"
#include "runtime/instance/function.h"
#include "runtime/instance/global.h"
#include "runtime/instance/memory.h"
#include "runtime/instance/module.h"
#include "runtime/instance/table.h"
#include "runtime/instance/tag.h"
#include "runtime/refheap.h"
#include "runtime/typetable.h"

#include <cstdint>
#include <optional>

namespace WasmEdge {
namespace Runtime {

/// Runtime match helper class.
class Matcher {
public:
  /// Match a reference to a value type of a module instance, if any. The
  /// expected type tells whether the reference is seen as an extern reference.
  static bool matchRef(const Instance::ModuleInstance *ModInst,
                       const ValType &Exp, const RefVariant &Ref) noexcept {
    // The null reference has the bottom type.
    if (Ref.isNull()) {
      return AST::TypeMatcher::matchBottomRef(Exp, true);
    }
    // A non-null reference matches by the own type of the referenced instance.
    if (const auto *Header = getDataHeader(Ref)) {
      if (Header->TypeId >= CanonicalTypeTable::getGlobal().size()) {
        return false;
      }
      return matchTypeId(ModInst, Exp, Header->TypeId);
    }
    const auto Code = getHeapTypeCode(Ref);
    if (!Code.has_value()) {
      return false;
    }
    if (*Code == TypeCode::FuncRef) {
      const auto *FuncInst = Ref.getFuncInst();
      return FuncInst != nullptr && matchFunc(ModInst, Exp, *FuncInst);
    }
    ValType VT(TypeCode::Ref, *Code);
    // An expected type out of any module is abstract and needs no type list.
    Span<const AST::SubType *const> TypeList;
    if (ModInst) {
      TypeList = ModInst->getTypeList();
    }
    // An extern reference is the outside view of a reference of the any
    // hierarchy.
    if (Exp.isExternRefType() &&
        AST::TypeMatcher::getTopHeapType(TypeList, VT) == TypeCode::AnyRef) {
      VT = ValType(TypeCode::Ref, TypeCode::ExternRef);
    }
    return AST::TypeMatcher::matchType(TypeList, Exp, TypeList, VT);
  }

  /// Match a function instance to a value type of a module instance, if any.
  /// A function of the expected type index in the same module needs no
  /// further matching.
  static bool matchFunc(const Instance::ModuleInstance *ModInst,
                        const ValType &Exp,
                        const Instance::FunctionInstance &Func) noexcept {
    if (!Exp.isAbsHeapType() && ModInst != nullptr &&
        Func.getModule() == ModInst &&
        Func.getTypeIndex() == Exp.getTypeIndex()) {
      return true;
    }
    if (const auto Id = getFuncTypeId(Func); Id.has_value()) {
      return matchTypeId(ModInst, Exp, *Id);
    }
    // A host function type that cannot be registered is a type list of its
    // own.
    Span<const AST::SubType *const> ExpTypeList;
    if (ModInst) {
      ExpTypeList = ModInst->getTypeList();
    }
    const AST::SubType *HostType = &Func.getHostFunc().getDefinedType();
    return AST::TypeMatcher::matchType(
        ExpTypeList, Exp, Span<const AST::SubType *const>(&HostType, 1),
        ValType(TypeCode::Ref, 0U));
  }

  /// Get the canonical type id of a function: the id of its type in its
  /// module, or the id of a host function out of any module, if any.
  static std::optional<uint32_t>
  getFuncTypeId(const Instance::FunctionInstance &Func) noexcept {
    if (Func.getModule()) {
      return Func.getModule()->getCanonicalTypeId(Func.getTypeIndex());
    }
    return Func.getHostCanonicalTypeId();
  }

  /// Get the abstract heap type of a non-null reference, or nothing if it is
  /// not one. An object reference has the type of the partition that its
  /// offset falls in, and a struct or array reference needs a live slot. A
  /// reference to a host object is an any reference.
  static std::optional<TypeCode>
  getHeapTypeCode(const RefVariant &Ref) noexcept {
    if (Ref.getI31().has_value()) {
      return TypeCode::I31Ref;
    }
    if (const auto *Header = getDataHeader(Ref)) {
      return Header->Kind == HeapKind::Struct ? TypeCode::StructRef
                                              : TypeCode::ArrayRef;
    }
    switch (RefHeap::getObjectKind(Ref.getOffset()).value_or(HeapKind::Free)) {
    case HeapKind::Function:
      return TypeCode::FuncRef;
    case HeapKind::Exception:
      return TypeCode::ExnRef;
    case HeapKind::ExternBox:
      return TypeCode::AnyRef;
    default:
      return std::nullopt;
    }
  }

  /// Get the header of the struct or array that a reference points to, or
  /// null for other references.
  static const HeapHeader *getDataHeader(const RefVariant &Ref) noexcept {
    const uint32_t Off = Ref.getOffset();
    if (!RefHeap::isDataOffset(Off)) {
      return nullptr;
    }
    auto *Heap = RefHeap::getGlobal();
    if (Heap == nullptr) {
      return nullptr;
    }
    const auto *Header = Heap->getHeader(Off);
    if (Header == nullptr ||
        (Header->Kind != HeapKind::Struct && Header->Kind != HeapKind::Array)) {
      return nullptr;
    }
    return Header;
  }

  /// Match a canonical type id to a value type of a module instance, if any.
  static bool matchTypeId(const Instance::ModuleInstance *ModInst,
                          const ValType &Exp, uint32_t GotId) noexcept {
    const auto &Table = CanonicalTypeTable::getGlobal();
    if (!Exp.isAbsHeapType()) {
      return ModInst != nullptr &&
             Exp.getTypeIndex() < ModInst->getTypeList().size() &&
             Table.isSubType(ModInst->getCanonicalTypeId(Exp.getTypeIndex()),
                             GotId);
    }
    // A defined type matches the abstract heap types above its expansion.
    const Span<const AST::SubType *const> NoTypes;
    ValType VT(TypeCode::Ref, Table.getType(GotId).getCompositeType().expand());
    // An extern reference is the outside view of a reference of the any
    // hierarchy.
    if (Exp.isExternRefType() &&
        AST::TypeMatcher::getTopHeapType(NoTypes, VT) == TypeCode::AnyRef) {
      VT = ValType(TypeCode::Ref, TypeCode::ExternRef);
    }
    return AST::TypeMatcher::matchType(NoTypes, Exp, NoTypes, VT);
  }

  /// Match a reference passed with a type to a value type of a module
  /// instance, if any. The passed type tells how the reference is seen.
  static bool matchRef(const Instance::ModuleInstance *ModInst,
                       const ValType &Exp, const RefVariant &Ref,
                       const ValType &Got) noexcept {
    // A reference passed as an extern one fits the extern types only, and no
    // other reference fits them. The null reference has no view.
    return (Ref.isNull() || Got.isExternRefType() == Exp.isExternRefType()) &&
           matchRef(ModInst, Exp, Ref);
  }

  /// Match a function instance of a module instance to a defined type.
  static bool
  matchType(const Instance::ModuleInstance &ExpModInst, uint32_t ExpIdx,
            const Instance::ModuleInstance &GotModInst,
            const Instance::FunctionInstance &Got,
            AST::TypeMatcher::RecTypePairs *Equal = nullptr) noexcept {
    return AST::TypeMatcher::matchType(ExpModInst.getTypeList(), ExpIdx,
                                       getTypeList(GotModInst, Got),
                                       Got.getTypeIndex(), Equal);
  }

  /// Match a table instance of a module instance to a table type.
  static bool
  matchType(const Instance::ModuleInstance &ExpModInst,
            const AST::TableType &Exp,
            const Instance::ModuleInstance &GotModInst,
            const Instance::TableInstance &Got,
            AST::TypeMatcher::RecTypePairs *Equal = nullptr) noexcept {
    return AST::TypeMatcher::matchType(ExpModInst.getTypeList(), Exp,
                                       getTypeList(GotModInst, Got),
                                       Got.getTableType(), Equal);
  }

  /// Match a memory instance to a memory type.
  static bool matchType(const AST::MemoryType &Exp,
                        const Instance::MemoryInstance &Got) noexcept {
    return AST::TypeMatcher::matchLimit(Exp.getLimit(),
                                        Got.getMemoryType().getLimit());
  }

  /// Match a tag instance of a module instance to a tag type.
  static bool
  matchType(const Instance::ModuleInstance &ExpModInst, const AST::TagType &Exp,
            const Instance::ModuleInstance &GotModInst,
            const Instance::TagInstance &Got,
            AST::TypeMatcher::RecTypePairs *Equal = nullptr) noexcept {
    return AST::TypeMatcher::matchType(ExpModInst.getTypeList(), Exp,
                                       getTypeList(GotModInst, Got),
                                       Got.getTagType(), Equal);
  }

  /// Match a global instance of a module instance to a global type.
  static bool
  matchType(const Instance::ModuleInstance &ExpModInst,
            const AST::GlobalType &Exp,
            const Instance::ModuleInstance &GotModInst,
            const Instance::GlobalInstance &Got,
            AST::TypeMatcher::RecTypePairs *Equal = nullptr) noexcept {
    return AST::TypeMatcher::matchType(ExpModInst.getTypeList(), Exp,
                                       getTypeList(GotModInst, Got),
                                       Got.getGlobalType(), Equal);
  }

private:
  /// Helper for the type list of an instance: of its defining module, if any.
  template <typename T>
  static Span<const AST::SubType *const>
  getTypeList(const Instance::ModuleInstance &ModInst, const T &Inst) noexcept {
    return Inst.getModule() ? Inst.getModule()->getTypeList()
                            : ModInst.getTypeList();
  }
};

} // namespace Runtime
} // namespace WasmEdge
