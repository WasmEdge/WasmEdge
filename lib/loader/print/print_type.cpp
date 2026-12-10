// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "loader/print.h"

#include "common/spdlog.h"

#include <iterator>

using namespace std::literals;

namespace WasmEdge {
namespace Loader {

// Print heap type. See "include/loader/print.h".
void Printer::printHeapType(const ValType &Type) {
  // Heap type: an abstract heap type keyword, or a type index.
  if (Type.getHeapTypeCode() == TypeCode::TypeIndex) {
    printIndex(IndexSpace::Type, Type.getTypeIndex());
  } else {
    Out += TypeCodeStr[Type.getHeapTypeCode()];
  }
}

// Print reference type. See "include/loader/print.h".
void Printer::printRefType(const ValType &Type) {
  // Reference type: (ref null? heaptype). A nullable reference to an abstract
  // heap type has a short form, such as funcref.
  if (Type.getCode() == TypeCode::RefNull && Type.isAbsHeapType()) {
    switch (Type.getHeapTypeCode()) {
    case TypeCode::NullRef:
      Out += "nullref"sv;
      return;
    case TypeCode::NullFuncRef:
      Out += "nullfuncref"sv;
      return;
    case TypeCode::NullExternRef:
      Out += "nullexternref"sv;
      return;
    case TypeCode::NullExnRef:
      Out += "nullexnref"sv;
      return;
    default:
      Out += TypeCodeStr[Type.getHeapTypeCode()];
      Out += "ref"sv;
      return;
    }
  }
  Out += Type.getCode() == TypeCode::RefNull ? "(ref null "sv : "(ref "sv;
  printHeapType(Type);
  Out += ')';
}

// Print value type. See "include/loader/print.h".
void Printer::printValType(const ValType &Type) {
  // Value type: a number type, a vector type, a packed type, or a reftype.
  if (Type.isRefType()) {
    printRefType(Type);
  } else {
    Out += TypeCodeStr[Type.getCode()];
  }
}

// Print limit. See "include/loader/print.h".
void Printer::printLimit(const AST::Limit &Lim) {
  // Limit: i64? min max? shared?
  if (Lim.is64()) {
    Out += "i64 "sv;
  }
  fmt::format_to(std::back_inserter(Out), "{}"sv, Lim.getMin());
  if (Lim.hasMax()) {
    fmt::format_to(std::back_inserter(Out), " {}"sv, Lim.getMax());
  }
  if (Lim.isShared()) {
    Out += " shared"sv;
  }
}

// Print sub type. See "include/loader/print.h".
void Printer::printType(const AST::SubType &SType, uint32_t Idx) {
  // Sub type: (type id (sub final? typeidx* comptype)). A final sub type with
  // no super types is a bare composite type.
  startLine();
  Out += "(type"sv;
  printId(IndexSpace::Type, Idx);
  Out += ' ';
  const bool IsSub = SType.getSuperTypeIndices().size() > 0 || !SType.isFinal();
  if (IsSub) {
    Out += "(sub "sv;
    if (SType.isFinal()) {
      Out += "final "sv;
    }
    for (const auto &SuperIdx : SType.getSuperTypeIndices()) {
      printIndex(IndexSpace::Type, SuperIdx);
      Out += ' ';
    }
  }

  // Composite type: (func functype) | (struct field*) | (array fieldtype)
  const auto &CType = SType.getCompositeType();
  switch (CType.getContentTypeCode()) {
  case TypeCode::Func:
    Out += "(func"sv;
    printType(CType.getFuncType());
    Out += ')';
    break;
  case TypeCode::Struct: {
    // Struct type: (field id? fieldtype)*
    const NameMap *FieldMap = nullptr;
    if (auto It = FieldNames.find(Idx); It != FieldNames.end()) {
      FieldMap = &It->second;
    }
    Out += "(struct"sv;
    uint32_t FieldIdx = 0;
    for (const auto &FType : CType.getFieldTypes()) {
      Out += " (field "sv;
      if (IsNameUnnamed || getName(FieldMap, FieldIdx) != nullptr) {
        printIndex(FieldMap, "field"sv, CType.getFieldTypes().size(), FieldIdx);
        Out += ' ';
      }
      FieldIdx++;
      printType(FType);
      Out += ')';
    }
    Out += ')';
    break;
  }
  case TypeCode::Array:
    Out += "(array"sv;
    for (const auto &FType : CType.getFieldTypes()) {
      Out += ' ';
      printType(FType);
    }
    Out += ')';
    break;
  default:
    assumingUnreachable();
  }
  Out += IsSub ? "))"sv : ")"sv;
}

// Print function type. See "include/loader/print.h".
void Printer::printType(const AST::FunctionType &Type, bool WithIds) {
  // Function type: (param id? valtype)* (result valtype*)?
  bool IsOpen = false;
  uint32_t Idx = 0;
  for (const auto &VType : Type.getParamTypes()) {
    printParam("param"sv, VType, WithIds, Idx++, IsOpen);
  }
  if (IsOpen) {
    Out += ')';
  }
  if (!Type.getReturnTypes().empty()) {
    Out += " (result"sv;
    for (const auto &VType : Type.getReturnTypes()) {
      Out += ' ';
      printValType(VType);
    }
    Out += ')';
  }
}

// Print table type. See "include/loader/print.h".
void Printer::printType(const AST::TableType &Type) {
  // Table type: limit reftype.
  printLimit(Type.getLimit());
  Out += ' ';
  printRefType(Type.getRefType());
}

// Print memory type. See "include/loader/print.h".
void Printer::printType(const AST::MemoryType &Type) {
  // Memory type: limit.
  printLimit(Type.getLimit());
}

// Print global type. See "include/loader/print.h".
void Printer::printType(const AST::GlobalType &Type) {
  // Global type: valtype | (mut valtype).
  if (Type.getValMut() == ValMut::Var) {
    Out += "(mut "sv;
    printValType(Type.getValType());
    Out += ')';
  } else {
    printValType(Type.getValType());
  }
}

// Print field type. See "include/loader/print.h".
void Printer::printType(const AST::FieldType &Type) {
  // Field type: storagetype | (mut storagetype).
  if (Type.getValMut() == ValMut::Var) {
    Out += "(mut "sv;
    printValType(Type.getStorageType());
    Out += ')';
  } else {
    printValType(Type.getStorageType());
  }
}

// Print tag type. See "include/loader/print.h".
void Printer::printType(const AST::TagType &Type) {
  // Tag type: typeuse.
  printTypeUse(Type.getTypeIdx(), true);
}

// Print one parameter or local. See "include/loader/print.h".
void Printer::printParam(std::string_view Keyword, const ValType &Type,
                         bool WithId, uint32_t Idx, bool &IsOpen) {
  if (WithId && (IsNameUnnamed || getName(CurLocalNames, Idx) != nullptr)) {
    if (IsOpen) {
      Out += ')';
      IsOpen = false;
    }
    fmt::format_to(std::back_inserter(Out), " ({} "sv, Keyword);
    printIndex(CurLocalNames, "local"sv, CurLocalCount, Idx);
    Out += ' ';
    printValType(Type);
    Out += ')';
    return;
  }
  if (!IsOpen) {
    fmt::format_to(std::back_inserter(Out), " ({}"sv, Keyword);
    IsOpen = true;
  }
  Out += ' ';
  printValType(Type);
}

// Print type use. See "include/loader/print.h".
void Printer::printTypeUse(uint32_t TypeIdx, bool WithClauses, bool WithIds) {
  // Type use: (type typeidx) (param id? valtype)* (result valtype*)?
  Out += " (type "sv;
  printIndex(IndexSpace::Type, TypeIdx);
  Out += ')';
  if (WithClauses) {
    if (const auto *FuncType = getFuncType(TypeIdx)) {
      printType(*FuncType, WithIds);
    }
  }
}

// Print block type. See "include/loader/print.h".
void Printer::printBlockType(const BlockType &Type) {
  // Block type: nothing | (result valtype) | typeuse.
  if (Type.isEmpty()) {
    return;
  }
  if (Type.isValType()) {
    Out += " (result "sv;
    printValType(Type.getValType());
    Out += ')';
  } else {
    printTypeUse(Type.getTypeIndex(), true);
  }
}

} // namespace Loader
} // namespace WasmEdge
