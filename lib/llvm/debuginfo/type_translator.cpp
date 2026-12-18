// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "debuginfo/type_translator.h"
#include "debuginfo/dwarf_reader.h"

#include <llvm/ADT/APInt.h>
#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/BinaryFormat/Dwarf.h>
#include <llvm/DebugInfo/DWARF/DWARFDie.h>
#include <llvm/DebugInfo/DWARF/DWARFFormValue.h>
#include <llvm/DebugInfo/DWARF/DWARFUnit.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DIBuilder.h>
#include <llvm/IR/DebugInfoMetadata.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/Support/Path.h>

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace WasmEdge::LLVM::DebugInfo {

using namespace std::literals;

namespace {

/// Without a size, uses the Itanium layout.
uint64_t memberPointerBytes(DWARFDie D) noexcept {
  if (const auto Size = byteSize(D)) {
    return Size;
  }
  const uint64_t Word = D.getDwarfUnit()->getAddressByteSize();
  const auto Target = stripAliases(ref(D));
  return Target && Target.getTag() == dwarf::DW_TAG_subroutine_type ? 2 * Word
                                                                    : Word;
}

/// gdb reads data_ptr of a Rust {data_ptr, length} struct as a native pointer.
llvm::StringRef memberName(DWARFDie C) noexcept {
  const auto Name = name(C);
  if (Name != "data_ptr") {
    return Name;
  }
  const auto Type = stripAliases(ref(C));
  if (!Type || Type.getTag() != dwarf::DW_TAG_pointer_type ||
      dwarf::toUnsigned(
          C.getDwarfUnit()->getUnitDIE().find(dwarf::DW_AT_language), 0) !=
          dwarf::DW_LANG_Rust) {
    return Name;
  }
  const auto Parent = C.getParent();
  if (!Parent) {
    return Name;
  }
  unsigned Members = 0;
  bool Length = false;
  for (auto M : childrenOf(Parent)) {
    if (M.getTag() == dwarf::DW_TAG_member) {
      ++Members;
      Length |= name(M) == "length";
    }
  }
  return Members == 2 && Length ? "__data_ptr" : Name;
}

llvm::DINode::DIFlags memberFlags(DWARFDie C) noexcept {
  auto Flags = llvm::DINode::FlagZero;
  if (dwarf::toUnsigned(C.find(dwarf::DW_AT_artificial), 0)) {
    Flags |= llvm::DINode::FlagArtificial;
  }
  switch (dwarf::toUnsigned(C.find(dwarf::DW_AT_accessibility), 0)) {
  case dwarf::DW_ACCESS_public:
    Flags |= llvm::DINode::FlagPublic;
    break;
  case dwarf::DW_ACCESS_protected:
    Flags |= llvm::DINode::FlagProtected;
    break;
  case dwarf::DW_ACCESS_private:
    Flags |= llvm::DINode::FlagPrivate;
    break;
  default:
    break;
  }
  return Flags;
}

/// -1 if empty, or nothing if it does not fit.
std::optional<int64_t> subrangeCount(int64_t Lower,
                                     const IntegerConstant &Upper) noexcept {
  const llvm::APInt Low(128, static_cast<uint64_t>(Lower), true);
  const llvm::APInt High =
      Upper.Signed
          ? llvm::APInt(128, static_cast<uint64_t>(Upper.SignedValue), true)
          : llvm::APInt(128, Upper.UnsignedValue);
  const auto Count = High - Low + 1;
  if (Count.isNegative()) {
    return -1;
  }
  if (Count.sgt(INT64_MAX)) {
    return std::nullopt;
  }
  return Count.getSExtValue();
}

/// In bits. 0 if absent, or std::nullopt if invalid.
std::optional<uint64_t> strideBits(DWARFDie D) noexcept {
  for (const auto &[Attr, Scale] :
       {std::pair{dwarf::DW_AT_byte_stride, UINT64_C(8)},
        std::pair{dwarf::DW_AT_bit_stride, UINT64_C(1)}}) {
    if (auto V = D.find(Attr)) {
      const auto C = integerConstant(*V, false);
      const auto Value = C ? C->toInt64() : std::nullopt;
      if (!Value || *Value <= 0 ||
          static_cast<uint64_t>(*Value) > UINT64_MAX / Scale) {
        return std::nullopt;
      }
      return static_cast<uint64_t>(*Value) * Scale;
    }
  }
  return 0;
}

/// A packed DWARF 2 bit field can have a negative FromHigh.
std::optional<uint64_t> bitFieldStart(uint64_t StorageStart,
                                      uint64_t StorageBits,
                                      std::optional<int64_t> FromHigh,
                                      uint64_t BitSize) noexcept {
  if (!FromHigh) {
    return std::nullopt;
  }
  const llvm::APInt Start =
      llvm::APInt(128, StorageStart) + llvm::APInt(128, StorageBits) -
      llvm::APInt(128, static_cast<uint64_t>(*FromHigh), true) -
      llvm::APInt(128, BitSize);
  if (Start.isNegative() || Start.ugt(UINT64_MAX)) {
    return std::nullopt;
  }
  return Start.getZExtValue();
}

uint64_t storageBits(const llvm::DIType *T) noexcept {
  while (const auto *DT = llvm::dyn_cast_or_null<llvm::DIDerivedType>(T)) {
    if (!isTransparentQualifier(static_cast<dwarf::Tag>(DT->getTag()))) {
      return DT->getSizeInBits();
    }
    T = DT->getBaseType();
  }
  return T ? T->getSizeInBits() : 0;
}

std::string typeName(DWARFDie D, uint32_t Depth) {
  if (!D) {
    return "void";
  }
  if (Depth >= 16) {
    return "...";
  }
  switch (D.getTag()) {
  case dwarf::DW_TAG_const_type:
    return typeName(ref(D), Depth + 1) + " const";
  case dwarf::DW_TAG_volatile_type:
    return typeName(ref(D), Depth + 1) + " volatile";
  case dwarf::DW_TAG_restrict_type:
    return typeName(ref(D), Depth + 1) + " restrict";
  case dwarf::DW_TAG_atomic_type:
    return "_Atomic " + typeName(ref(D), Depth + 1);
  case dwarf::DW_TAG_pointer_type:
    return typeName(ref(D), Depth + 1) + " *";
  case dwarf::DW_TAG_reference_type:
    return typeName(ref(D), Depth + 1) + " &";
  case dwarf::DW_TAG_rvalue_reference_type:
    return typeName(ref(D), Depth + 1) + " &&";
  case dwarf::DW_TAG_array_type:
    return typeName(ref(D), Depth + 1) + "[]";
  case dwarf::DW_TAG_subroutine_type:
    return "fn";
  default:
    break;
  }
  llvm::SmallVector<llvm::StringRef, 8> Parts{name(D)};
  for (auto P = D.getParent();
       P && Parts.size() < MaxDepth &&
       (P.getTag() == dwarf::DW_TAG_namespace || isAggregate(P.getTag()));
       P = P.getParent()) {
    Parts.push_back(name(P));
  }
  std::string Name;
  for (auto It = Parts.rbegin(); It != Parts.rend(); ++It) {
    if (!Name.empty()) {
      Name += "::";
    }
    const auto Part = It->empty() ? llvm::StringRef("(anonymous)") : *It;
    Name.append(Part.data(), Part.size());
  }
  return Name;
}

bool isStaticMember(DWARFDie C) noexcept {
  return !C.find(dwarf::DW_AT_data_member_location) &&
         (dwarf::toUnsigned(C.find(dwarf::DW_AT_declaration), 0) ||
          dwarf::toUnsigned(C.find(dwarf::DW_AT_external), 0));
}

bool hasScope(dwarf::Tag Tag) noexcept {
  return Tag == dwarf::DW_TAG_typedef ||
         Tag == dwarf::DW_TAG_enumeration_type || isAggregate(Tag);
}

bool isVirtualBase(DWARFDie C) noexcept {
  return dwarf::toUnsigned(C.find(dwarf::DW_AT_virtuality),
                           dwarf::DW_VIRTUALITY_none) !=
         dwarf::DW_VIRTUALITY_none;
}

/// In bits, or nothing if it cannot be read.
std::optional<uint64_t> memberStart(DWARFDie C) noexcept {
  const auto Off = memberBitOffset(C);
  const auto BitSize = dwarf::toUnsigned(C.find(dwarf::DW_AT_bit_size));
  if (!Off || !BitSize) {
    return Off;
  }
  if (auto Data = dwarf::toUnsigned(C.find(dwarf::DW_AT_data_bit_offset))) {
    return *Data;
  }
  const auto Attr = C.find(dwarf::DW_AT_bit_offset);
  if (!Attr) {
    return Off;
  }
  const auto Value = integerConstant(*Attr, false);
  const auto FromHigh = Value ? Value->toInt64() : std::nullopt;
  const auto Bytes = dwarf::toUnsigned(C.find(dwarf::DW_AT_byte_size));
  const uint64_t Storage =
      Bytes ? *Bytes * 8 : DebugInfo::storageBits(stripAliases(ref(C)));
  return bitFieldStart(*Off, Storage, FromHigh, *BitSize);
}

bool isReadableMember(DWARFDie C) noexcept { return ref(C) && memberStart(C); }

struct ArrayLayout {
  struct Dimension {
    int64_t Lower;
    int64_t Count;
    uint64_t Stride;
  };
  llvm::SmallVector<Dimension, 4> Dimensions;
  uint64_t Stride = 0;
  bool ColumnMajor = false;
};

/// Nothing if native debug info cannot show the array.
std::optional<ArrayLayout> arrayLayout(DWARFDie D) noexcept {
  if (D.find(dwarf::DW_AT_data_location) || D.find(dwarf::DW_AT_rank)) {
    return std::nullopt;
  }
  const auto Language = dwarf::toUnsigned(
      D.getDwarfUnit()->getUnitDIE().find(dwarf::DW_AT_language), 0);
  const bool DefaultColumnMajor = isColumnMajorLanguage(Language);
  const auto Ordering = dwarf::toUnsigned(D.find(dwarf::DW_AT_ordering));
  if (Ordering && *Ordering != dwarf::DW_ORD_row_major &&
      *Ordering != dwarf::DW_ORD_col_major) {
    return std::nullopt;
  }
  const auto ArrayStride = strideBits(D);
  if (!ArrayStride) {
    return std::nullopt;
  }
  ArrayLayout Layout;
  Layout.Stride = *ArrayStride;
  Layout.ColumnMajor =
      Ordering ? *Ordering == dwarf::DW_ORD_col_major : DefaultColumnMajor;
  for (auto C : childrenOf(D)) {
    if (C.getTag() == dwarf::DW_TAG_enumeration_type ||
        C.getTag() == dwarf::DW_TAG_generic_subrange) {
      return std::nullopt;
    }
    if (C.getTag() != dwarf::DW_TAG_subrange_type) {
      continue;
    }
    const auto Stride = strideBits(C);
    if (!Stride) {
      return std::nullopt;
    }
    const bool Signed = isSignedType(ref(C));
    int64_t Lower = defaultLowerBound(Language);
    if (auto LowerForm = C.find(dwarf::DW_AT_lower_bound)) {
      const auto L = integerConstant(*LowerForm, Signed);
      const auto Value = L ? L->toInt64() : std::nullopt;
      if (!Value) {
        return std::nullopt;
      }
      Lower = *Value;
    }
    std::optional<int64_t> Count = -1;
    if (auto CountForm = C.find(dwarf::DW_AT_count)) {
      if (auto N = integerConstant(*CountForm, false)) {
        Count = N->toInt64();
        if (Count && *Count < 0) {
          Count.reset();
        }
      }
    } else if (auto UpperForm = C.find(dwarf::DW_AT_upper_bound)) {
      if (auto U = integerConstant(*UpperForm, Signed)) {
        Count = subrangeCount(Lower, *U);
      }
    }
    if (!Count) {
      return std::nullopt;
    }
    Layout.Dimensions.push_back({Lower, *Count, *Stride});
  }
  if (Layout.ColumnMajor != DefaultColumnMajor &&
      Layout.Dimensions.size() > 1) {
    return std::nullopt;
  }
  return Layout;
}

/// The array size, 0 if unknown, or nothing if the strides leave gaps.
std::optional<uint64_t> contiguousBits(const ArrayLayout &Layout,
                                       uint64_t ElemBits) noexcept {
  if (Layout.Stride != 0 && Layout.Stride != ElemBits) {
    return std::nullopt;
  }
  const auto N = Layout.Dimensions.size();
  uint64_t Size = ElemBits;
  bool Known = true;
  for (size_t I = 0; I < N; ++I) {
    const auto &Dim = Layout.Dimensions[Layout.ColumnMajor ? I : N - 1 - I];
    if (Dim.Stride != 0 && (!Known || Dim.Stride != Size)) {
      return std::nullopt;
    }
    if (!Known || Dim.Count < 0 ||
        (Dim.Count > 0 &&
         Size > UINT64_MAX / static_cast<uint64_t>(Dim.Count))) {
      Known = false;
    } else {
      Size *= static_cast<uint64_t>(Dim.Count);
    }
  }
  return Known ? Size : 0;
}

/// Nothing if only the translated type has the size.
std::optional<uint64_t> elementBits(DWARFDie D, uint32_t Depth = 0) noexcept {
  const auto T = stripAliases(ref(D));
  if (!T) {
    return std::nullopt;
  }
  switch (T.getTag()) {
  case dwarf::DW_TAG_base_type:
  case dwarf::DW_TAG_enumeration_type:
    return DebugInfo::storageBits(T);
  case dwarf::DW_TAG_structure_type:
  case dwarf::DW_TAG_class_type:
  case dwarf::DW_TAG_union_type:
    return byteSize(T) * 8;
  case dwarf::DW_TAG_pointer_type:
  case dwarf::DW_TAG_reference_type:
  case dwarf::DW_TAG_rvalue_reference_type:
    return 32;
  case dwarf::DW_TAG_array_type:
    if (const auto Bytes = byteSize(T)) {
      return Bytes * 8;
    }
    if (Depth < MaxDepth) {
      if (const auto Layout = arrayLayout(T)) {
        if (const auto Bits = elementBits(T, Depth + 1)) {
          return contiguousBits(*Layout, *Bits);
        }
      }
    }
    return std::nullopt;
  default:
    return std::nullopt;
  }
}

bool isTranslatedArray(DWARFDie D) noexcept {
  const auto Layout = arrayLayout(D);
  if (!Layout) {
    return false;
  }
  const auto Bits = elementBits(D);
  return !Bits || contiguousBits(*Layout, *Bits);
}

struct VariantLayout {
  struct Variant {
    std::optional<IntegerConstant> Value;
    llvm::SmallVector<DWARFDie, 2> Fields;
  };
  /// Can be null.
  DWARFDie Discr;
  std::vector<Variant> Variants;
};

/// Nothing if one variant cannot be represented.
std::optional<VariantLayout> variantLayout(DWARFDie VP) noexcept {
  VariantLayout Layout;
  bool DiscrSigned = false;
  if (auto D = VP.getAttributeValueAsReferencedDie(dwarf::DW_AT_discr);
      D && isReadableMember(D)) {
    Layout.Discr = D;
    DiscrSigned = isSignedType(ref(D));
  }
  for (auto V : childrenOf(VP)) {
    if (V.getTag() != dwarf::DW_TAG_variant) {
      continue;
    }
    if (V.find(dwarf::DW_AT_discr_list)) {
      return std::nullopt;
    }
    VariantLayout::Variant Variant;
    if (auto DV = V.find(dwarf::DW_AT_discr_value)) {
      Variant.Value = integerConstant(*DV, DiscrSigned);
      if (!Variant.Value || !Layout.Discr) {
        return std::nullopt;
      }
    }
    for (auto C : childrenOf(V)) {
      if (C.getTag() == dwarf::DW_TAG_member) {
        if (!isReadableMember(C)) {
          return std::nullopt;
        }
        Variant.Fields.push_back(C);
      }
    }
    Layout.Variants.push_back(std::move(Variant));
  }
  return Layout;
}

} // namespace

llvm::DIFile *fileFor(UnitState &S, llvm::StringRef Path,
                      llvm::StringRef Dir) noexcept {
  if (llvm::sys::path::is_absolute(Path)) {
    return S.DB->createFile(llvm::sys::path::filename(Path),
                            llvm::sys::path::parent_path(Path));
  }
  return S.DB->createFile(Path, Dir);
}

llvm::DIFile *unitFile(UnitState &S, llvm::DWARFUnit &U) noexcept {
  auto CUDie = U.getUnitDIE();
  const char *Name = CUDie.getName(llvm::DINameKind::ShortName);
  return fileFor(S, Name ? Name : "<wasm>",
                 dwarf::toString(CUDie.find(dwarf::DW_AT_comp_dir), ""));
}

llvm::DIFile *file(UnitState &S, DWARFDie D) noexcept {
  auto Path = declFile(D);
  if (Path.empty()) {
    return unitFile(S, *D.getDwarfUnit());
  }
  return fileFor(S, Path, "");
}

llvm::DIType *TypeTranslator::variableType(UnitState &S,
                                           DWARFDie Var) noexcept {
  auto *T = type(S, ref(Var));
  return T ? T : opaque(S, 0);
}

UnitState &TypeTranslator::owner(UnitState &S, DWARFDie D) noexcept {
  if (!UnitOf || !D || D.getDwarfUnit()->isTypeUnit()) {
    return S;
  }
  return UnitOf(D);
}

UnitState &TypeTranslator::typeOwner(UnitState &S, DWARFDie D) noexcept {
  switch (D.getTag()) {
  case dwarf::DW_TAG_typedef:
  case dwarf::DW_TAG_pointer_type:
  case dwarf::DW_TAG_reference_type:
  case dwarf::DW_TAG_rvalue_reference_type:
  case dwarf::DW_TAG_structure_type:
  case dwarf::DW_TAG_class_type:
  case dwarf::DW_TAG_union_type:
  case dwarf::DW_TAG_enumeration_type:
    return owner(S, D);
  default:
    return S;
  }
}

llvm::DIScope *TypeTranslator::namespaceScope(UnitState &S,
                                              DWARFDie D) noexcept {
  auto &Owner = owner(S, D);
  llvm::SmallVector<DWARFDie, 8> Missing;
  llvm::DIScope *Scope = Owner.CU;
  for (;
       D && D.getTag() == dwarf::DW_TAG_namespace && Missing.size() < MaxDepth;
       D = D.getParent()) {
    if (auto It = Namespaces.find(dieKey(D)); It != Namespaces.end()) {
      Scope = It->second;
      break;
    }
    Missing.push_back(D);
  }
  for (auto It = Missing.rbegin(); It != Missing.rend(); ++It) {
    Scope = Owner.DB->createNameSpace(Scope, name(*It), false);
    Namespaces[dieKey(*It)] = Scope;
  }
  return Scope;
}

llvm::DIType *TypeTranslator::uchar(UnitState &S) noexcept {
  return S.DB->createBasicType("unsigned char", 8, dwarf::DW_ATE_unsigned_char);
}

llvm::DIType *TypeTranslator::uint32(UnitState &S) noexcept {
  return S.DB->createBasicType("uint32_t", 32, dwarf::DW_ATE_unsigned);
}

llvm::DIType *TypeTranslator::type(UnitState &S, DWARFDie D) noexcept {
  if (!D) {
    return nullptr;
  }
  if (auto It = Types.find(dieKey(D)); It != Types.end()) {
    return It->second;
  }
  if (TypeDepth >= MaxDepth) {
    return nullptr;
  }
  ++TypeDepth;
  auto &Owner = typeOwner(S, D);
  if (auto P = D.getParent(); P && isAggregate(P.getTag())) {
    type(Owner, P);
  }
  llvm::DIType *T = nullptr;
  if (auto It = Types.find(dieKey(D)); It != Types.end()) {
    T = It->second;
  } else {
    Types[dieKey(D)] = nullptr;
    T = buildType(Owner, D);
    Types[dieKey(D)] = T;
  }
  --TypeDepth;
  completePending();
  return T;
}

llvm::DIType *TypeTranslator::buildType(UnitState &S, DWARFDie D) noexcept {
  auto &DB = *S.DB;
  llvm::DIType *T = nullptr;
  switch (D.getTag()) {
  case dwarf::DW_TAG_base_type:
    T = DB.createBasicType(
        name(D), storageBits(D),
        static_cast<unsigned>(dwarf::toUnsigned(D.find(dwarf::DW_AT_encoding),
                                                dwarf::DW_ATE_unsigned)));
    break;
  case dwarf::DW_TAG_unspecified_type:
    T = DB.createUnspecifiedType(name(D));
    break;
  case dwarf::DW_TAG_typedef:
    T = DB.createTypedef(type(S, ref(D)), name(D), file(S, D), line(D),
                         typeScope(S, D));
    break;
  case dwarf::DW_TAG_const_type:
  case dwarf::DW_TAG_volatile_type:
  case dwarf::DW_TAG_restrict_type:
  case dwarf::DW_TAG_atomic_type:
    T = DB.createQualifiedType(D.getTag(), type(S, ref(D)));
    break;
  case dwarf::DW_TAG_pointer_type:
  case dwarf::DW_TAG_reference_type:
  case dwarf::DW_TAG_rvalue_reference_type:
    T = wasmPointer(S, D);
    break;
  case dwarf::DW_TAG_structure_type:
  case dwarf::DW_TAG_class_type:
  case dwarf::DW_TAG_union_type:
    T = composite(S, D);
    break;
  case dwarf::DW_TAG_enumeration_type:
    T = enumeration(S, D);
    break;
  case dwarf::DW_TAG_array_type:
    T = array(S, D);
    break;
  case dwarf::DW_TAG_subroutine_type:
    T = subroutine(S, D);
    break;
  case dwarf::DW_TAG_ptr_to_member_type:
    T = opaque(S, memberPointerBytes(D));
    break;
  default:
    T = opaque(S, byteSize(D));
    break;
  }
  return T;
}

llvm::DIType *TypeTranslator::opaque(UnitState &S, uint64_t Size) noexcept {
  auto &DB = *S.DB;
  return DB.createArrayType(Size * 8, 8, uchar(S),
                            DB.getOrCreateArray({DB.getOrCreateSubrange(
                                0, static_cast<int64_t>(Size))}));
}

llvm::DIType *TypeTranslator::funcRef(UnitState &S) noexcept {
  auto &Cached = PointerTypes[{reinterpret_cast<uintptr_t>(S.CU), FuncRefKey}];
  if (Cached) {
    return Cached;
  }
  auto &DB = *S.DB;
  auto *T = DB.createReplaceableCompositeType(
      dwarf::DW_TAG_structure_type, "__wasm_funcref", S.CU, nullptr, 0, 0, 32,
      32, llvm::DINode::FlagZero);
  auto *Index = DB.createMemberType(T, "__index", nullptr, 0, 32, 32, 0,
                                    llvm::DINode::FlagZero, uint32(S));
  DB.replaceArrays(T, DB.getOrCreateArray({Index}));
  Cached = llvm::MDNode::replaceWithDistinct(llvm::TempDICompositeType(T));
  return Cached;
}

llvm::DIType *TypeTranslator::wasmPointer(UnitState &S, DWARFDie D) noexcept {
  auto Pointee = ref(D);
  if (auto Target = stripAliases(Pointee);
      Target && Target.getTag() == dwarf::DW_TAG_subroutine_type) {
    return funcRef(S);
  }
  auto &Cached = PointerTypes[{reinterpret_cast<uintptr_t>(S.CU),
                               Pointee ? dieKey(Pointee) : VoidPointeeKey}];
  if (Cached) {
    return Cached;
  }
  auto *T = S.DB->createReplaceableCompositeType(
      dwarf::DW_TAG_structure_type, pointerName(Pointee), S.CU, nullptr, 0, 0,
      32, 32, llvm::DINode::FlagZero);
  PendingPointers.push_back({&S, T, Pointee});
  Cached = T;
  return T;
}

std::string TypeTranslator::pointerName(DWARFDie Pointee) {
  std::string Name = "__wasm_ptr<" + typeName(Pointee, 0) + ">";
  const uint64_t Key = Pointee ? dieKey(Pointee) : UINT64_MAX;
  auto [It, Inserted] = PointerNames.emplace(Name, Key);
  if (Inserted || It->second == Key) {
    return Name;
  }
  Name += "#" + std::to_string(Key);
  PointerNames.emplace(Name, Key);
  return Name;
}

llvm::DIScope *TypeTranslator::typeScope(UnitState &S, DWARFDie D) noexcept {
  auto P = D.getParent();
  if (!P) {
    return S.CU;
  }
  switch (P.getTag()) {
  case dwarf::DW_TAG_namespace:
    return namespaceScope(S, P);
  case dwarf::DW_TAG_structure_type:
  case dwarf::DW_TAG_class_type:
  case dwarf::DW_TAG_union_type:
    if (auto *T = llvm::dyn_cast_or_null<llvm::DICompositeType>(type(S, P))) {
      return T;
    }
    return S.CU;
  case dwarf::DW_TAG_lexical_block:
  case dwarf::DW_TAG_try_block:
  case dwarf::DW_TAG_catch_block:
  case dwarf::DW_TAG_subprogram:
    for (uint32_t Depth = 0;
         P && isLexicalScope(P.getTag()) && Depth < MaxDepth; ++Depth) {
      P = P.getParent();
    }
    if (SubprogramOf && P && P.getTag() == dwarf::DW_TAG_subprogram &&
        !dwarf::toUnsigned(P.find(dwarf::DW_AT_declaration), 0)) {
      if (auto *SP = SubprogramOf(P)) {
        return SP;
      }
    }
    return S.CU;
  default:
    return S.CU;
  }
}

void TypeTranslator::completePending() noexcept {
  if (TypeDepth != 0) {
    return;
  }
  ++TypeDepth;
  while (!PendingPointers.empty() || !PendingSignatures.empty()) {
    if (!PendingPointers.empty()) {
      const auto Pending = PendingPointers.back();
      PendingPointers.pop_back();
      completePointer(*Pending.S, Pending.T, Pending.Pointee);
      continue;
    }
    auto Pending = std::move(PendingSignatures.back());
    PendingSignatures.pop_back();
    Pending.Placeholder->replaceAllUsesWith(
        subroutine(*Pending.S, Pending.D, Pending.Declaration));
  }
  --TypeDepth;
}

void TypeTranslator::completePointer(UnitState &S, llvm::DICompositeType *T,
                                     DWARFDie Pointee) noexcept {
  auto &DB = *S.DB;
  llvm::DIType *Elem = Pointee ? type(S, Pointee) : nullptr;
  if (!Elem) {
    Elem = uchar(S);
  }
  auto *Addr = DB.createMemberType(T, "__addr", nullptr, 0, 32, 32, 0,
                                   llvm::DINode::FlagZero, uint32(S));
  auto *Arr = DB.createArrayType(
      0, 0, DB.createPointerType(Elem, PointerBits),
      DB.getOrCreateArray({DB.getOrCreateSubrange(int64_t(0), int64_t(0))}));
  auto *Pt = DB.createMemberType(T, "__pointee", nullptr, 0, uint64_t(0), 0,
                                 uint64_t(0), llvm::DINode::FlagZero, Arr);
  llvm::Metadata *Fields[] = {Addr, Pt};
  DB.replaceArrays(T, DB.getOrCreateArray(Fields));
  llvm::MDNode::replaceWithDistinct(llvm::TempDICompositeType(T));
}

llvm::DIDerivedType *TypeTranslator::member(UnitState &S, llvm::DIScope *Scope,
                                            DWARFDie C) noexcept {
  auto &DB = *S.DB;
  auto *MT = type(S, ref(C));
  const auto Start = memberStart(C);
  if (!MT || !Start) {
    return nullptr;
  }
  if (auto BitSize = dwarf::toUnsigned(C.find(dwarf::DW_AT_bit_size))) {
    return DB.createBitFieldMemberType(Scope, memberName(C), file(S, C),
                                       line(C), *BitSize, *Start, 0,
                                       memberFlags(C), MT);
  }
  return DB.createMemberType(Scope, memberName(C), file(S, C), line(C),
                             storageBits(MT), 0, *Start, memberFlags(C), MT);
}

llvm::Metadata *TypeTranslator::variantPart(UnitState &S, llvm::DIScope *Scope,
                                            DWARFDie VP) noexcept {
  auto &DB = *S.DB;
  const auto Layout = variantLayout(VP);
  if (!Layout) {
    return nullptr;
  }
  llvm::DIDerivedType *Discr =
      Layout->Discr ? member(S, Scope, Layout->Discr) : nullptr;
  llvm::SmallVector<llvm::Metadata *, 8> Variants;
  for (const auto &V : Layout->Variants) {
    llvm::Constant *Value = nullptr;
    if (V.Value) {
      if (!Discr) {
        return nullptr;
      }
      Value = llvm::ConstantInt::get(llvm::Type::getInt64Ty(Ctx),
                                     V.Value->bits(), V.Value->Signed);
    }
    const auto &Fields = V.Fields;
    if (Fields.size() == 1 && !Fields.front().find(dwarf::DW_AT_bit_size)) {
      auto C = Fields.front();
      auto *MT = type(S, ref(C));
      const auto Off = memberBitOffset(C);
      if (!MT || !Off) {
        return nullptr;
      }
      Variants.push_back(DB.createVariantMemberType(
          Scope, name(C), file(S, C), line(C), storageBits(MT), 0, *Off, Value,
          memberFlags(C), MT));
      continue;
    }
    const uint64_t Size = byteSize(VP.getParent()) * 8;
    llvm::TempDICompositeType Group(DB.createReplaceableCompositeType(
        dwarf::DW_TAG_structure_type, "", Scope, nullptr, 0, 0, Size, 0,
        llvm::DINode::FlagArtificial));
    llvm::SmallVector<llvm::Metadata *, 4> Members;
    for (auto C : Fields) {
      auto *E = member(S, Group.get(), C);
      if (!E) {
        return nullptr;
      }
      Members.push_back(E);
    }
    auto *Fill = Group.get();
    DB.replaceArrays(Fill, DB.getOrCreateArray(Members));
    auto *Final = llvm::MDNode::replaceWithDistinct(std::move(Group));
    Variants.push_back(
        DB.createVariantMemberType(Scope, "", nullptr, 0, Size, 0, 0, Value,
                                   llvm::DINode::FlagArtificial, Final));
  }
  return DB.createVariantPart(Scope, "", nullptr, 0, 0, 0,
                              llvm::DINode::FlagZero, Discr,
                              DB.getOrCreateArray(Variants));
}

llvm::DIDerivedType *TypeTranslator::staticMember(UnitState &S,
                                                  llvm::DIScope *Scope,
                                                  DWARFDie C) noexcept {
  auto *M = S.DB->createStaticMemberType(Scope, name(C), file(S, C), line(C),
                                         variableType(S, C), memberFlags(C),
                                         integerConstantOf(Ctx, C),
#if LLVM_VERSION_MAJOR < 18
#else
                                         dwarf::DW_TAG_member,
#endif
                                         0);
  StaticMembers[dieKey(C)] = M;
  return M;
}

llvm::DIDerivedType *
TypeTranslator::staticMemberDeclaration(UnitState &S, DWARFDie Decl) noexcept {
  if (!type(S, Decl.getParent())) {
    return nullptr;
  }
  const auto It = StaticMembers.find(dieKey(Decl));
  return It == StaticMembers.end() ? nullptr : It->second;
}

llvm::DIType *TypeTranslator::composite(UnitState &S, DWARFDie D) noexcept {
  auto &DB = *S.DB;
  const bool Decl = dwarf::toUnsigned(D.find(dwarf::DW_AT_declaration), 0);
  auto *T = DB.createReplaceableCompositeType(
      D.getTag(), name(D), typeScope(S, D), file(S, D), line(D), 0,
      byteSize(D) * 8, 0,
      Decl ? llvm::DINode::FlagFwdDecl : llvm::DINode::FlagZero);
  Types[dieKey(D)] = T;
  llvm::SmallVector<llvm::Metadata *, 16> Members;
  for (auto C : childrenOf(D)) {
    llvm::Metadata *E = nullptr;
    switch (C.getTag()) {
    case dwarf::DW_TAG_member:
      E = isStaticMember(C) ? staticMember(S, T, C) : member(S, T, C);
      break;
    case dwarf::DW_TAG_variable:
      E = staticMember(S, T, C);
      break;
    case dwarf::DW_TAG_inheritance:
      if (isVirtualBase(C)) {
        break;
      }
      if (const auto Off = memberOffset(C)) {
        if (auto *Base = type(S, ref(C))) {
          E = DB.createInheritance(T, Base, *Off * 8, 0, memberFlags(C));
        }
      }
      break;
    case dwarf::DW_TAG_variant_part:
      E = variantPart(S, T, C);
      break;
    default:
      break;
    }
    if (E) {
      Members.push_back(E);
    }
  }
  DB.replaceArrays(T, DB.getOrCreateArray(Members));
  auto *Final = llvm::MDNode::replaceWithDistinct(llvm::TempDICompositeType(T));
  Types[dieKey(D)] = Final;
  return Final;
}

llvm::DIType *TypeTranslator::enumeration(UnitState &S, DWARFDie D) noexcept {
  auto &DB = *S.DB;
  const bool Signed = isSignedType(ref(D));
  llvm::SmallVector<llvm::Metadata *, 16> Items;
  for (auto C : childrenOf(D)) {
    if (C.getTag() != dwarf::DW_TAG_enumerator) {
      continue;
    }
    auto V = C.find(dwarf::DW_AT_const_value);
    if (!V) {
      continue;
    }
    if (auto Value = integerConstant(*V, Signed)) {
      Items.push_back(
          DB.createEnumerator(name(C), Value->bits(), !Value->Signed));
    }
  }
  const bool Scoped = dwarf::toUnsigned(D.find(dwarf::DW_AT_enum_class), 0);
  return DB.createEnumerationType(typeScope(S, D), name(D), file(S, D), line(D),
                                  storageBits(D), 0, DB.getOrCreateArray(Items),
                                  type(S, ref(D)),
#if LLVM_VERSION_MAJOR < 18
#else
                                  0,
#endif
                                  "", Scoped);
}

llvm::DIType *TypeTranslator::array(UnitState &S, DWARFDie D) noexcept {
  const auto Layout = arrayLayout(D);
  if (!Layout) {
    return opaque(S, byteSize(D));
  }
  auto &DB = *S.DB;
  auto *Elem = type(S, ref(D));
  if (!Elem) {
    Elem = uchar(S);
  }
  const auto Contiguous = contiguousBits(*Layout, storageBits(Elem));
  if (!Contiguous) {
    return opaque(S, byteSize(D));
  }
  llvm::SmallVector<llvm::Metadata *, 4> Subs;
  for (const auto &Dim : Layout->Dimensions) {
    Subs.push_back(DB.getOrCreateSubrange(Dim.Lower, Dim.Count));
  }
  uint64_t SizeBits = byteSize(D) * 8;
  if (SizeBits == 0) {
    SizeBits = *Contiguous;
  }
  return DB.createArrayType(SizeBits, 0, Elem, DB.getOrCreateArray(Subs));
}

llvm::DISubroutineType *TypeTranslator::subroutine(UnitState &S, DWARFDie D,
                                                   bool Declaration) noexcept {
  auto Local = [&](DWARFDie T) { return Declaration && localTo(D, T); };
  llvm::SmallVector<llvm::Metadata *, 8> Sig;
  Sig.push_back(Local(ref(D)) ? S.DB->createUnspecifiedType("auto")
                              : type(S, ref(D)));
  bool Variadic = false;
  for (auto C : childrenOf(D)) {
    if (C.getTag() == dwarf::DW_TAG_formal_parameter) {
      if (Local(ref(C))) {
        Sig.push_back(S.DB->createUnspecifiedType("auto"));
        continue;
      }
      auto *T = variableType(S, C);
      if (!isObjectPointer(D, C) &&
          dwarf::toUnsigned(C.findRecursively(dwarf::DW_AT_artificial), 0)) {
        T = S.DB->createArtificialType(T);
      }
      Sig.push_back(T);
    } else if (C.getTag() == dwarf::DW_TAG_unspecified_parameters) {
      Variadic = true;
    }
  }
  if (Variadic) {
    Sig.push_back(nullptr);
  }
  return S.DB->createSubroutineType(S.DB->getOrCreateTypeArray(Sig));
}

llvm::DISubroutineType *TypeTranslator::signature(UnitState &S,
                                                  DWARFDie D) noexcept {
  PendingSignatures.push_back({&S, D,
                               llvm::DISubroutineType::getTemporary(
                                   Ctx, llvm::DINode::FlagZero, 0, nullptr),
                               false});
  return PendingSignatures.back().Placeholder.get();
}

llvm::DISubroutineType *
TypeTranslator::declarationSignature(UnitState &S, DWARFDie D) noexcept {
  auto *T = signature(S, D);
  PendingSignatures.back().Declaration = true;
  return T;
}

bool TypeTranslator::usesLocalType(DWARFDie D) noexcept {
  llvm::SmallVector<std::pair<DWARFDie, uint32_t>, 8> Scopes{{D, 0}};
  bool HasTypes = false;
  while (!Scopes.empty() && !HasTypes) {
    const auto [Scope, Depth] = Scopes.pop_back_val();
    for (auto C : childrenOf(Scope)) {
      if (hasScope(C.getTag())) {
        HasTypes = true;
        break;
      }
      if (isLexicalScope(C.getTag()) && Depth < MaxDepth) {
        Scopes.push_back({C, Depth + 1});
      }
    }
  }
  if (!HasTypes) {
    return false;
  }
  if (localTo(D, ref(D))) {
    return true;
  }
  for (auto C : childrenOf(D)) {
    if (C.getTag() == dwarf::DW_TAG_formal_parameter && localTo(D, ref(C))) {
      return true;
    }
  }
  return false;
}

bool TypeTranslator::localTo(DWARFDie Fn, DWARFDie T) noexcept {
  if (!T) {
    return false;
  }
  const auto Key = std::pair{dieKey(Fn), dieKey(T)};
  if (auto It = LocalTypes.find(Key); It != LocalTypes.end()) {
    return It->second;
  }
  constexpr size_t MaxWalk = 4096;
  llvm::SmallVector<DWARFDie, 16> Work;
  std::unordered_set<uint64_t> Seen;
  bool Local = false;
  auto Add = [&](DWARFDie D) {
    if (!Local && D && Seen.insert(dieKey(D)).second) {
      Work.push_back(D);
      if (Seen.size() > MaxWalk) {
        Local = true;
      }
    }
  };
  Add(T);
  while (!Work.empty() && !Local) {
    const auto D = Work.pop_back_val();
    if (hasScope(D.getTag())) {
      auto P = D.getParent();
      for (uint32_t Depth = 0;
           P && P.getTag() != dwarf::DW_TAG_subprogram && Depth < MaxDepth;
           ++Depth) {
        P = P.getParent();
      }
      if (P && P == Fn) {
        Local = true;
        break;
      }
      if (auto Parent = D.getParent(); Parent && isAggregate(Parent.getTag())) {
        Add(Parent);
      }
    }
    switch (D.getTag()) {
    case dwarf::DW_TAG_pointer_type:
    case dwarf::DW_TAG_reference_type:
    case dwarf::DW_TAG_rvalue_reference_type:
      if (auto Target = stripAliases(ref(D));
          !Target || Target.getTag() != dwarf::DW_TAG_subroutine_type) {
        Add(ref(D));
      }
      break;
    case dwarf::DW_TAG_structure_type:
    case dwarf::DW_TAG_class_type:
    case dwarf::DW_TAG_union_type:
      for (auto C : childrenOf(D)) {
        if (Local) {
          break;
        }
        switch (C.getTag()) {
        case dwarf::DW_TAG_member:
          if (isStaticMember(C) || isReadableMember(C)) {
            Add(ref(C));
          }
          break;
        case dwarf::DW_TAG_variable:
          Add(ref(C));
          break;
        case dwarf::DW_TAG_inheritance:
          if (!isVirtualBase(C) && memberOffset(C)) {
            Add(ref(C));
          }
          break;
        case dwarf::DW_TAG_variant_part:
          if (const auto Layout = variantLayout(C)) {
            if (Layout->Discr) {
              Add(ref(Layout->Discr));
            }
            for (const auto &V : Layout->Variants) {
              for (auto M : V.Fields) {
                Add(ref(M));
              }
            }
          }
          break;
        default:
          break;
        }
      }
      break;
    case dwarf::DW_TAG_subroutine_type:
      Add(ref(D));
      for (auto C : childrenOf(D)) {
        if (Local) {
          break;
        }
        if (C.getTag() == dwarf::DW_TAG_formal_parameter) {
          Add(ref(C));
        }
      }
      break;
    case dwarf::DW_TAG_array_type:
      if (isTranslatedArray(D)) {
        Add(ref(D));
      }
      break;
    case dwarf::DW_TAG_typedef:
    case dwarf::DW_TAG_const_type:
    case dwarf::DW_TAG_volatile_type:
    case dwarf::DW_TAG_restrict_type:
    case dwarf::DW_TAG_atomic_type:
    case dwarf::DW_TAG_enumeration_type:
      Add(ref(D));
      break;
    default:
      break;
    }
  }
  LocalTypes.emplace(Key, Local);
  return Local;
}

} // namespace WasmEdge::LLVM::DebugInfo
