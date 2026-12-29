// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "debuginfo/dwarf_die.h"

#include <llvm/DebugInfo/DWARF/DWARFDie.h>
#include <llvm/IR/DIBuilder.h>
#include <llvm/IR/DebugInfoMetadata.h>
#include <llvm/IR/LLVMContext.h>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace WasmEdge::LLVM::DebugInfo {

struct UnitState {
  std::unique_ptr<llvm::DIBuilder> DB;
  llvm::DICompileUnit *CU = nullptr;
};

llvm::DIFile *fileFor(UnitState &S, llvm::StringRef Path,
                      llvm::StringRef Dir) noexcept;

llvm::DIFile *unitFile(UnitState &S, llvm::DWARFUnit &U) noexcept;

llvm::DIFile *file(UnitState &S, DWARFDie D) noexcept;

class TypeTranslator {
public:
  /// UnitOf gives the unit of a DIE, and SubprogramOf the scope of local types.
  /// Without them, a type uses the unit of its caller.
  TypeTranslator(
      llvm::LLVMContext &Ctx, uint32_t PointerBits,
      std::function<UnitState &(DWARFDie)> UnitOf = {},
      std::function<llvm::DISubprogram *(DWARFDie)> SubprogramOf = {}) noexcept
      : Ctx(Ctx), PointerBits(PointerBits), UnitOf(std::move(UnitOf)),
        SubprogramOf(std::move(SubprogramOf)) {}

  uint32_t pointerBits() const noexcept { return PointerBits; }

  llvm::DIType *variableType(UnitState &S, DWARFDie Var) noexcept;

  llvm::DIScope *namespaceScope(UnitState &S, DWARFDie D) noexcept;

  llvm::DIType *uchar(UnitState &S) noexcept;

  llvm::DIType *type(UnitState &S, DWARFDie D) noexcept;

  llvm::DIScope *typeScope(UnitState &S, DWARFDie D) noexcept;

  llvm::DISubroutineType *subroutine(UnitState &S, DWARFDie D,
                                     bool Declaration = false) noexcept;

  /// Local types need the subprogram first, so completePending fills this in.
  llvm::DISubroutineType *signature(UnitState &S, DWARFDie D) noexcept;

  /// LLVM 21 and older emit the definition of such a subprogram twice.
  bool usesLocalType(DWARFDie D) noexcept;

  /// Types inside D become "auto".
  llvm::DISubroutineType *declarationSignature(UnitState &S,
                                               DWARFDie D) noexcept;

  /// Does nothing during a translation.
  void completePending() noexcept;

  /// Can be null.
  llvm::DIDerivedType *staticMemberDeclaration(UnitState &S,
                                               DWARFDie Decl) noexcept;

private:
  struct PendingPointer {
    UnitState *S;
    llvm::DICompositeType *T;
    DWARFDie Pointee;
  };

  struct PendingSignature {
    UnitState *S;
    DWARFDie D;
    llvm::TempDISubroutineType Placeholder;
    bool Declaration;
  };

  llvm::DIType *uint32(UnitState &S) noexcept;

  /// Whether T refers to a type inside Fn, or the walk is too long.
  bool localTo(DWARFDie Fn, DWARFDie T) noexcept;

  /// S for a DIE of a type unit.
  UnitState &owner(UnitState &S, DWARFDie D) noexcept;

  /// S for a type without a file or a scope.
  UnitState &typeOwner(UnitState &S, DWARFDie D) noexcept;

  llvm::DIType *buildType(UnitState &S, DWARFDie D) noexcept;

  llvm::DIType *opaque(UnitState &S, uint64_t Size) noexcept;

  llvm::DIType *funcRef(UnitState &S) noexcept;

  llvm::DIType *wasmPointer(UnitState &S, DWARFDie D) noexcept;

  std::string pointerName(DWARFDie Pointee);

  void completePointer(UnitState &S, llvm::DICompositeType *T,
                       DWARFDie Pointee) noexcept;

  /// Null if the offset cannot be read.
  llvm::DIDerivedType *member(UnitState &S, llvm::DIScope *Scope,
                              DWARFDie C) noexcept;

  /// Null if one variant cannot be represented, as a default could match it.
  llvm::Metadata *variantPart(UnitState &S, llvm::DIScope *Scope,
                              DWARFDie VP) noexcept;

  llvm::DIDerivedType *staticMember(UnitState &S, llvm::DIScope *Scope,
                                    DWARFDie C) noexcept;

  llvm::DIType *composite(UnitState &S, DWARFDie D) noexcept;

  llvm::DIType *enumeration(UnitState &S, DWARFDie D) noexcept;

  llvm::DIType *array(UnitState &S, DWARFDie D) noexcept;

  llvm::LLVMContext &Ctx;
  uint32_t PointerBits;
  std::function<UnitState &(DWARFDie)> UnitOf;
  std::function<llvm::DISubprogram *(DWARFDie)> SubprogramOf;
  std::unordered_map<uint64_t, llvm::DIType *> Types;
  std::unordered_map<std::string, uint64_t> PointerNames;
  /// Pointer types by unit and pointee key.
  static constexpr uint64_t VoidPointeeKey = UINT64_MAX;
  static constexpr uint64_t FuncRefKey = UINT64_MAX - 1;
  std::map<std::pair<uintptr_t, uint64_t>, llvm::DIType *> PointerTypes;
  std::unordered_map<uint64_t, llvm::DIScope *> Namespaces;
  std::unordered_map<uint64_t, llvm::DIDerivedType *> StaticMembers;
  /// Results of localTo.
  std::map<std::pair<uint64_t, uint64_t>, bool> LocalTypes;
  std::vector<PendingPointer> PendingPointers;
  std::vector<PendingSignature> PendingSignatures;
  uint32_t TypeDepth = 0;
};

} // namespace WasmEdge::LLVM::DebugInfo
