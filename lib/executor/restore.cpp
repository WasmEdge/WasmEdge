// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "executor/restore.h"

#include "common/spdlog.h"
#include "gc/controller.h"
#include "loader/filemgr.h"
#include "loader/loader.h"
#include "runtime/matcher.h"

#include <algorithm>
#include <array>
#include <exception>
#include <iterator>
#include <limits>
#include <new>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace std::literals;

namespace WasmEdge {
namespace Coredump {
namespace Detail {
namespace {

using namespace Runtime::Instance;
constexpr auto Malformed = ErrCode::Value::CoredumpMalformed;
constexpr auto Mismatch = ErrCode::Value::CoredumpMismatch;
constexpr auto Unsupported = ErrCode::Value::CoredumpUnsupported;

class Reader {
public:
  explicit Reader(const AST::CustomSection &Section) {
    const auto Result = FM.setCode(Span<const Byte>(Section.getContent()));
    assuming(Result);
  }

  Expect<Byte> byte() { return FM.readByte().map_error(mapError); }
  Expect<uint32_t> u32() { return FM.readU32().map_error(mapError); }
  Expect<uint64_t> u64() { return FM.readU64().map_error(mapError); }
  Expect<void> name() {
    EXPECTED_TRY(FM.readName().map_error(mapError));
    return {};
  }
  Expect<void> end() const {
    if (FM.getRemainSize() != 0) {
      return Unexpect(Malformed);
    }
    return {};
  }
  Expect<void> version(uint32_t Expected) {
    EXPECTED_TRY(auto Actual, u32());
    if (Actual != Expected) {
      return Unexpect(Malformed);
    }
    return {};
  }
  Expect<uint32_t> count() {
    EXPECTED_TRY(auto Count, u32());
    if (Count > FM.getRemainSize()) {
      return Unexpect(Malformed);
    }
    return Count;
  }
  Expect<ValType> refType() {
    EXPECTED_TRY(auto Code, byte());
    auto RefCode = TypeCode::RefNull;
    int64_t Heap;
    if (Code == static_cast<Byte>(TypeCode::Ref) ||
        Code == static_cast<Byte>(TypeCode::RefNull)) {
      RefCode = static_cast<TypeCode>(Code);
      EXPECTED_TRY(Heap, FM.readS33().map_error(mapError));
    } else {
      if (Code < 0x40 || Code >= 0x80) {
        return Unexpect(Malformed);
      }
      Heap = static_cast<int64_t>(Code) - 128;
    }
    if (Heap >= 0) {
      return ValType(RefCode, static_cast<uint32_t>(Heap));
    }
    if (Heap < -64) {
      return Unexpect(Malformed);
    }
    const auto HeapCode = static_cast<TypeCode>(Heap & 0x7F);
    switch (HeapCode) {
    case TypeCode::FuncRef:
    case TypeCode::ExternRef:
    case TypeCode::AnyRef:
    case TypeCode::EqRef:
    case TypeCode::I31Ref:
    case TypeCode::StructRef:
    case TypeCode::ArrayRef:
    case TypeCode::NullRef:
    case TypeCode::NullFuncRef:
    case TypeCode::NullExternRef:
    case TypeCode::ExnRef:
    case TypeCode::NullExnRef:
      return ValType(RefCode, HeapCode);
    default:
      return Unexpect(Malformed);
    }
  }
  Expect<AST::Limit> limit() {
    EXPECTED_TRY(auto Flags, byte());
    if (Flags > 7 || Flags == 2 || Flags == 6) {
      return Unexpect(Malformed);
    }
    EXPECTED_TRY(auto Min, (Flags & 4) ? u64() : u32().map([](uint32_t V) {
      return static_cast<uint64_t>(V);
    }));
    AST::Limit Limit(Min, bool(Flags & 4));
    Limit.setType(static_cast<AST::Limit::LimitType>(Flags));
    if (Flags & 1) {
      EXPECTED_TRY(auto Max, (Flags & 4) ? u64() : u32().map([](uint32_t V) {
        return static_cast<uint64_t>(V);
      }));
      if (Min > Max) {
        return Unexpect(Malformed);
      }
      Limit.setMax(Max);
    }
    return Limit;
  }

private:
  static ErrCode mapError(ErrCode) { return Malformed; }
  FileMgr FM;
};

template <typename T> class Mapping {
public:
  /// With `Alias`, more than one index can name one instance.
  Mapping(size_t Count, bool Alias)
      : Instances(Count), Owners(Count), AllowAlias(Alias) {}

  Expect<void> read(Reader &R, Span<T *const> Live, ModuleInstance *Owner) {
    EXPECTED_TRY(auto Count, R.count());
    if (Count != Live.size()) {
      return Unexpect(Mismatch);
    }
    for (auto *Instance : Live) {
      EXPECTED_TRY(auto Idx, R.u32());
      if (Idx >= Instances.size()) {
        return Unexpect(Malformed);
      }
      if (Instance == nullptr ||
          (Instances[Idx] != nullptr && Instances[Idx] != Instance)) {
        return Unexpect(Mismatch);
      }
      auto [It, Inserted] = Indices.emplace(Instance, Idx);
      if (!Inserted && It->second != Idx && !AllowAlias) {
        return Unexpect(Mismatch);
      }
      if (Instances[Idx] == nullptr) {
        Instances[Idx] = Instance;
        Owners[Idx] = Owner;
      }
    }
    return {};
  }
  Expect<void> complete() const {
    if (std::find(Instances.begin(), Instances.end(), nullptr) !=
        Instances.end()) {
      return Unexpect(Malformed);
    }
    return {};
  }

  std::vector<T *> Instances;
  std::vector<ModuleInstance *> Owners;

private:
  std::unordered_map<T *, uint32_t> Indices;
  bool AllowAlias;
};

Expect<void> checkRefType(const ValType &Type, const ModuleInstance &Owner) {
  if (Type.getHeapTypeCode() == TypeCode::TypeIndex &&
      !Owner.getType(Type.getTypeIndex())) {
    return Unexpect(Mismatch);
  }
  return {};
}

Expect<RefVariant> readRef(Reader &R, const ValType &Type,
                           const ModuleInstance &Owner,
                           Span<ModuleInstance *const> Modules) {
  EXPECTED_TRY(auto Tag, R.byte());
  switch (Tag) {
  case kRefNull: {
    if (!Type.isNullableRefType()) {
      return Unexpect(Mismatch);
    }
    EXPECTED_TRY(checkRefType(Type, Owner));
    return RefVariant();
  }
  case kRefFunction: {
    EXPECTED_TRY(auto Inst, R.u32());
    EXPECTED_TRY(auto FuncIdx, R.u32());
    if (Inst >= Modules.size()) {
      return Unexpect(Malformed);
    }
    const auto Functions = Modules[Inst]->getFunctionInstances();
    if (FuncIdx >= Functions.size() || Functions[FuncIdx] == nullptr) {
      return Unexpect(Malformed);
    }
    const auto Ref = RefVariant::makeFunc(Functions[FuncIdx]->getHeapOffset());
    if (!Runtime::Matcher::matchRef(&Owner, Type, Ref)) {
      return Unexpect(Mismatch);
    }
    return Ref;
  }
  case kRefMissing:
    return Unexpect(Unsupported);
  default:
    return Unexpect(Malformed);
  }
}

template <typename T>
Expect<void> readDrops(Reader &R, Span<T *const> Live,
                       std::vector<T *> &Drops) {
  EXPECTED_TRY(auto Count, R.count());
  if (Count != Live.size()) {
    return Unexpect(Mismatch);
  }
  for (auto *Instance : Live) {
    EXPECTED_TRY(auto Dropped, R.byte());
    if (Dropped > 1) {
      return Unexpect(Malformed);
    }
    if (!Dropped && Instance->isDropped()) {
      return Unexpect(Unsupported);
    }
    if (Dropped && !Instance->isDropped()) {
      Drops.push_back(Instance);
    }
  }
  return {};
}

bool sameLimit(const AST::Limit &A, const AST::Limit &B) {
  return A.is64() == B.is64() && A.isShared() == B.isShared() &&
         A.hasMax() == B.hasMax() && (!A.hasMax() || A.getMax() == B.getMax());
}

template <typename T>
const ModuleInstance *typeOwner(T *Instance, const ModuleInstance *Fallback,
                                Span<ModuleInstance *const> Modules,
                                const ValType &Type) {
  if (Type.getHeapTypeCode() != TypeCode::TypeIndex) {
    return Fallback;
  }
  for (const auto *Module : Modules) {
    if (Module->owns(Instance)) {
      return Module;
    }
  }
  return nullptr;
}

bool validPlaceholder(const ValType &Type) {
  return Type == ValType(TypeCode::FuncRef) ||
         Type == ValType(TypeCode::ExternRef) ||
         Type == ValType(TypeCode::AnyRef) || Type == ValType(TypeCode::ExnRef);
}

/// Refuse a dump that omits the bytes of a memory.
Expect<void> checkOmitted(const AST::CustomSection &Section, size_t Memories) {
  Reader R(Section);
  EXPECTED_TRY(R.version(kMemoriesVersion));
  EXPECTED_TRY(const auto Count, R.count());
  for (uint32_t I = 0; I < Count; ++I) {
    EXPECTED_TRY(const auto Idx, R.u32());
    if (Idx >= Memories) {
      return Unexpect(Malformed);
    }
  }
  EXPECTED_TRY(R.end());
  if (Count != 0) {
    return Unexpect(Unsupported);
  }
  return {};
}

/// A staged restore accepts aliases, which the caller merges, and a shared
/// memory that does not shrink. It also reads the list of omitted memories.
Expect<RestorePlan> buildPlan(const RestoreRequest &Req,
                              const AST::Module &Dump, bool Staged) {
  constexpr size_t kRequired = 5;
  const std::array<std::string_view, kRequired + 1> Names = {
      "coremodules",        "coreinstances",    "wasmedge.tables",
      "wasmedge.instances", "wasmedge.globals", "wasmedge.memories"};
  std::array<const AST::CustomSection *, kRequired + 1> Sections{};
  for (const auto &Section : Dump.getCustomSections()) {
    const auto Idx = static_cast<size_t>(
        std::distance(Names.begin(), std::find(Names.begin(), Names.end(),
                                               Section.getName())));
    if (Idx < (Staged ? Names.size() : kRequired)) {
      auto &Slot = Sections[Idx];
      if (Slot != nullptr) {
        return Unexpect(Malformed);
      }
      Slot = &Section;
    }
  }
  if (std::find(Sections.begin(), Sections.begin() + kRequired, nullptr) !=
      Sections.begin() + kRequired) {
    return Unexpect(Malformed);
  }
  std::unordered_set<ModuleInstance *> Unique;
  for (auto *Module : Req.Modules) {
    if (Module == nullptr || !Unique.insert(Module).second) {
      return Unexpect(Mismatch);
    }
  }
  Reader Mods(*Sections[0]);
  EXPECTED_TRY(auto Count, Mods.count());
  if (Count != Req.Modules.size()) {
    return Unexpect(Mismatch);
  }
  for (uint32_t I = 0; I < Count; ++I) {
    EXPECTED_TRY(auto Tag, Mods.byte());
    if (Tag != 0) {
      return Unexpect(Malformed);
    }
    EXPECTED_TRY(Mods.name());
  }
  EXPECTED_TRY(Mods.end());

  const auto &MemTypes = Dump.getMemorySection().getContent();
  if (!Dump.getImportSection().getContent().empty() ||
      !Dump.getFunctionSection().getContent().empty() ||
      !Dump.getCodeSection().getContent().empty() ||
      !Dump.getElementSection().getContent().empty()) {
    return Unexpect(Malformed);
  }
  const auto &Globals = Dump.getGlobalSection().getContent();
  const auto &Tables = Dump.getTableSection().getContent();
  if (Sections[kRequired] != nullptr) {
    EXPECTED_TRY(checkOmitted(*Sections[kRequired], MemTypes.size()));
  }
  Mapping<MemoryInstance> MemMap(MemTypes.size(), Staged);
  Mapping<GlobalInstance> GlobMap(Globals.size(), Staged);
  Mapping<TableInstance> TabMap(Tables.size(), Staged);
  Reader Core(*Sections[1]);
  EXPECTED_TRY(Count, Core.count());
  if (Count != Req.Modules.size()) {
    return Unexpect(Mismatch);
  }
  for (uint32_t I = 0; I < Count; ++I) {
    EXPECTED_TRY(auto Tag, Core.byte());
    EXPECTED_TRY(auto Idx, Core.u32());
    if (Tag != 0 || Idx != I) {
      return Unexpect(Malformed);
    }
    auto *Mod = Req.Modules[I];
    EXPECTED_TRY(MemMap.read(Core, Mod->getMemoryInstances(), Mod));
    EXPECTED_TRY(GlobMap.read(Core, Mod->getGlobalInstances(), Mod));
  }
  EXPECTED_TRY(Core.end());
  EXPECTED_TRY(MemMap.complete());
  EXPECTED_TRY(GlobMap.complete());

  RestorePlan Plan;
  Reader Instances(*Sections[3]);
  EXPECTED_TRY(Instances.version(kInstancesVersion));
  EXPECTED_TRY(Count, Instances.count());
  if (Count != Req.Modules.size()) {
    return Unexpect(Mismatch);
  }
  for (auto *Mod : Req.Modules) {
    EXPECTED_TRY(TabMap.read(Instances, Mod->getTableInstances(), Mod));
    EXPECTED_TRY(
        readDrops(Instances, Mod->getOwnedDataInstances(), Plan.DataDrops));
    EXPECTED_TRY(readDrops(Instances, Mod->getElemInstances(), Plan.ElemDrops));
  }
  EXPECTED_TRY(Instances.end());
  EXPECTED_TRY(TabMap.complete());

  for (size_t I = 0; I < MemTypes.size(); ++I) {
    auto *Mem = MemMap.Instances[I];
    const auto &Limit = MemTypes[I].getLimit();
    const auto &Live = Mem->getMemoryType().getLimit();
    if (Limit.isShared() ||
        (Live.isShared() && (!Staged || Limit.getMin() < Mem->getPageSize()))) {
      return Unexpect(Unsupported);
    }
    if (Limit.hasMax() && Limit.getMin() > Limit.getMax()) {
      return Unexpect(Malformed);
    }
    const auto Pages = Limit.getMin();
    if (Limit.is64() != Live.is64() ||
        (Live.hasMax() && Pages > Live.getMax()) ||
        Pages > Mem->getPageLimit() ||
        Pages >
            std::numeric_limits<size_t>::max() / MemoryInstance::kPageSize ||
        (Live.is32() && Pages > MemoryInstance::kPageLimit32) ||
        Pages > MemoryInstance::kPageLimit64) {
      return Unexpect(Mismatch);
    }
    Plan.Memories.push_back(
        {Mem, Pages, {}, static_cast<uint32_t>(I), Mem->getPageSize()});
  }
  for (const auto &Segment : Dump.getDataSection().getContent()) {
    if (Segment.getMode() != AST::DataSegment::DataMode::Active ||
        Segment.getIdx() >= Plan.Memories.size()) {
      return Unexpect(Malformed);
    }
    auto &Memory = Plan.Memories[Segment.getIdx()];
    const auto &Expr = Segment.getExpr().getInstrs();
    const bool Is64 = Memory.Instance->getMemoryType().getLimit().is64();
    if (std::distance(Expr.begin(), Expr.end()) != 2 ||
        std::next(Expr.begin()).getOpCode() != OpCode::End ||
        Expr.front().getOpCode() !=
            (Is64 ? OpCode::I64__const : OpCode::I32__const)) {
      return Unexpect(Malformed);
    }
    const uint64_t Offset = Is64 ? Expr.front().getNum().get<uint64_t>()
                                 : Expr.front().getNum().get<uint32_t>();
    const auto Size = Memory.Pages * MemoryInstance::kPageSize;
    if (Offset > Size || Segment.getData().size() > Size - Offset) {
      return Unexpect(Malformed);
    }
    Memory.Segments.emplace_back(
        Offset,
        std::vector<Byte>(Segment.getData().begin(), Segment.getData().end()));
  }
  for (auto &Memory : Plan.Memories) {
    std::stable_sort(
        Memory.Segments.begin(), Memory.Segments.end(),
        [](const auto &A, const auto &B) { return A.first < B.first; });
    uint64_t End = 0;
    for (const auto &[Offset, Bytes] : Memory.Segments) {
      if (Offset < End) {
        return Unexpect(Malformed);
      }
      End = Offset + Bytes.size();
    }
  }

  Reader TabReader(*Sections[2]);
  EXPECTED_TRY(TabReader.version(kTablesVersion));
  EXPECTED_TRY(Count, TabReader.count());
  if (Count != Tables.size()) {
    return Unexpect(Malformed);
  }
  for (uint32_t I = 0; I < Count; ++I) {
    EXPECTED_TRY(auto Type, TabReader.refType());
    EXPECTED_TRY(auto Limit, TabReader.limit());
    EXPECTED_TRY(auto Size, TabReader.u64());
    EXPECTED_TRY(auto RefCount, TabReader.count());
    if (RefCount != Size || Limit.getMin() != Size ||
        !sameLimit(Limit, Tables[I].getTableType().getLimit()) ||
        Tables[I].getTableType().getLimit().getMin() != Size) {
      return Unexpect(Malformed);
    }
    const auto &Live = TabMap.Instances[I]->getTableType();
    if (!validPlaceholder(Tables[I].getTableType().getRefType()) ||
        !Tables[I].getExpr().getInstrs().empty()) {
      return Unexpect(Malformed);
    }
    if (Type != Live.getRefType() || !sameLimit(Limit, Live.getLimit()) ||
        (Live.getLimit().hasMax() && Size > Live.getLimit().getMax()) ||
        Size > TabMap.Instances[I]->getSizeLimit() ||
        Size > getMaxAddress(Live.getLimit().getAddrType())) {
      return Unexpect(Mismatch);
    }
    TablePlan Table;
    Table.Instance = TabMap.Instances[I];
    Table.Index = I;
    Table.Original = Table.Instance->getSize();
    const auto *Owner =
        typeOwner(Table.Instance, TabMap.Owners[I], Req.Modules, Type);
    if (Owner == nullptr) {
      return Unexpect(Unsupported);
    }
    for (uint32_t J = 0; J < RefCount; ++J) {
      EXPECTED_TRY(auto Ref, readRef(TabReader, Type, *Owner, Req.Modules));
      Table.Refs.push_back(Ref);
    }
    Plan.Tables.push_back(std::move(Table));
  }
  EXPECTED_TRY(TabReader.end());

  std::vector<bool> RefSeen(Globals.size(), false);
  Reader GlobReader(*Sections[4]);
  EXPECTED_TRY(GlobReader.version(kGlobalsVersion));
  EXPECTED_TRY(Count, GlobReader.count());
  for (uint32_t I = 0; I < Count; ++I) {
    EXPECTED_TRY(auto Idx, GlobReader.u32());
    EXPECTED_TRY(auto Type, GlobReader.refType());
    EXPECTED_TRY(auto Mut, GlobReader.byte());
    if (Idx >= Globals.size() || RefSeen[Idx] || Mut > 1) {
      return Unexpect(Malformed);
    }
    auto *Global = GlobMap.Instances[Idx];
    const auto &Live = Global->getGlobalType();
    if (Type != Live.getValType() ||
        Mut != static_cast<Byte>(Live.getValMut())) {
      return Unexpect(Mismatch);
    }
    const auto *Owner =
        typeOwner(Global, GlobMap.Owners[Idx], Req.Modules, Type);
    if (Owner == nullptr) {
      return Unexpect(Unsupported);
    }
    EXPECTED_TRY(auto Ref, readRef(GlobReader, Type, *Owner, Req.Modules));
    RefSeen[Idx] = true;
    Plan.Globals.emplace_back(Global, Ref);
  }
  EXPECTED_TRY(GlobReader.end());
  for (size_t I = 0; I < Globals.size(); ++I) {
    const auto &Segment = Globals[I];
    const auto &Expr = Segment.getExpr().getInstrs();
    const auto &Type = GlobMap.Instances[I]->getGlobalType().getValType();
    if (std::distance(Expr.begin(), Expr.end()) != 2 ||
        std::next(Expr.begin()).getOpCode() != OpCode::End) {
      return Unexpect(Malformed);
    }
    if (Type.isRefType()) {
      if (!RefSeen[I] ||
          !validPlaceholder(Segment.getGlobalType().getValType()) ||
          Expr.front().getOpCode() != OpCode::Ref__null ||
          Expr.front().getValType() != Segment.getGlobalType().getValType()) {
        return Unexpect(Malformed);
      }
      continue;
    }
    if (Type != Segment.getGlobalType().getValType()) {
      return Unexpect(Mismatch);
    }
    OpCode Expected;
    switch (Type.getCode()) {
    case TypeCode::I32:
      Expected = OpCode::I32__const;
      break;
    case TypeCode::I64:
      Expected = OpCode::I64__const;
      break;
    case TypeCode::F32:
      Expected = OpCode::F32__const;
      break;
    case TypeCode::F64:
      Expected = OpCode::F64__const;
      break;
    case TypeCode::V128:
      Expected = OpCode::V128__const;
      break;
    default:
      return Unexpect(Malformed);
    }
    if (Expr.front().getOpCode() != Expected) {
      return Unexpect(Malformed);
    }
    Plan.Globals.emplace_back(GlobMap.Instances[I],
                              Expected == OpCode::V128__const
                                  ? Expr.front().getNum128()
                                  : Expr.front().getNum());
  }
  return Plan;
}

using Segments = std::vector<std::pair<uint64_t, std::vector<Byte>>>;

/// Whether each byte in a segment of `A` has the same value in `B`. A byte in
/// no segment is zero.
bool isCoveredBy(const Segments &A, const Segments &B) {
  auto It = B.begin();
  for (const auto &[Offset, Bytes] : A) {
    const uint64_t End = Offset + Bytes.size();
    for (uint64_t Pos = Offset; Pos < End;) {
      while (It != B.end() && It->first + It->second.size() <= Pos) {
        ++It;
      }
      const auto *const First = Bytes.data() + (Pos - Offset);
      uint64_t Stop = End;
      if (It == B.end() || It->first > Pos) {
        Stop = It == B.end() ? End : std::min(End, It->first);
        if (std::any_of(First, First + (Stop - Pos),
                        [](Byte V) { return V != 0; })) {
          return false;
        }
      } else {
        Stop = std::min<uint64_t>(End, It->first + It->second.size());
        if (!std::equal(First, First + (Stop - Pos),
                        It->second.data() + (Pos - It->first))) {
          return false;
        }
      }
      Pos = Stop;
    }
  }
  return true;
}

bool isSameEntry(const MemoryPlan &A, const MemoryPlan &B) {
  return A.Pages == B.Pages && isCoveredBy(A.Segments, B.Segments) &&
         isCoveredBy(B.Segments, A.Segments);
}

bool isSameEntry(const TablePlan &A, const TablePlan &B) {
  return std::equal(
      A.Refs.begin(), A.Refs.end(), B.Refs.begin(), B.Refs.end(),
      [](const auto &X, const auto &Y) { return X.isSameRef(Y); });
}

bool isSameEntry(const std::pair<GlobalInstance *, ValVariant> &A,
                 const std::pair<GlobalInstance *, ValVariant> &B) {
  const auto &Type = A.first->getGlobalType().getValType();
  return makeCleanVal(A.second, Type).get<uint128_t>() ==
         makeCleanVal(B.second, Type).get<uint128_t>();
}

const void *getInstance(const MemoryPlan &P) { return P.Instance; }
const void *getInstance(const TablePlan &P) { return P.Instance; }
const void *getInstance(const std::pair<GlobalInstance *, ValVariant> &P) {
  return P.first;
}

/// Keep the first entry of each instance. Fails if two entries of one instance
/// differ.
template <typename T> Expect<void> mergeAliases(std::vector<T> &Entries) {
  std::unordered_map<const void *, size_t> First;
  size_t Kept = 0;
  for (size_t I = 0; I < Entries.size(); ++I) {
    const auto [It, Inserted] = First.emplace(getInstance(Entries[I]), Kept);
    if (!Inserted) {
      if (!isSameEntry(Entries[It->second], Entries[I])) {
        return Unexpect(Mismatch);
      }
      continue;
    }
    if (Kept != I) {
      Entries[Kept] = std::move(Entries[I]);
    }
    ++Kept;
  }
  Entries.erase(Entries.begin() + static_cast<ptrdiff_t>(Kept), Entries.end());
  return {};
}

/// Root each reference of the plan, and register each container that gets its
/// first heap reference, because a window allows neither.
Expect<void> rootReferences(RestorePlan &Plan, GC::Controller &Ctrl) {
  uint64_t Count = Plan.Globals.size();
  for (const auto &Table : Plan.Tables) {
    Count += Table.Refs.size();
  }
  if (Count > std::numeric_limits<uint32_t>::max()) {
    return Unexpect(ErrCode::Value::CoredumpAllocationFailed);
  }
  EXPECTED_TRY(auto Roots,
               GC::RootReservation::make(Ctrl.getAllocator(),
                                         GC::RootKind::Scoped, nullptr,
                                         static_cast<uint32_t>(Count))
                   .map_error([](auto) {
                     return ErrCode(ErrCode::Value::CoredumpAllocationFailed);
                   }));
  uint32_t Next = 0;
  const auto Add = [&](Runtime::ContainerRecord &Record,
                       Span<const RefVariant> Refs) {
    assuming(Record.getController() == &Ctrl);
    for (const auto &Ref : Refs) {
      Roots.set(Next++, Ref);
    }
    Record.prepareStore(Refs);
  };
  for (const auto &Table : Plan.Tables) {
    Add(Table.Instance->getContainerRecord(), Table.Refs);
  }
  for (const auto &[Global, Value] : Plan.Globals) {
    if (Global->getGlobalType().getValType().isRefType()) {
      Add(Global->getContainerRecord(),
          Span<const RefVariant>(&Value.get<RefVariant>(), 1));
    }
  }
  Roots.commit();
  Plan.Roots.emplace(std::move(Roots));
  return {};
}

Expect<AST::Module> loadDump(const std::filesystem::path &Path) {
  Configure Conf;
  Conf.addProposal(Proposal::Threads);
  Loader::Loader Loader(Conf);
  auto Dump = Loader.parseModule(Path);
  if (!Dump) {
    return Unexpect(Dump.error() == ErrCode::Value::IllegalPath
                        ? Dump.error()
                        : ErrCode(Malformed));
  }
  return std::move(**Dump);
}

constexpr auto GrowFailed = ErrCode::Value::CoredumpAllocationFailed;

Expect<GC::ExclusiveWindow> enterReader(GC::Controller &Ctrl) noexcept {
  return GC::ExclusiveWindow::enter(Ctrl, GC::ExclusiveState::HostReader);
}

/// Fails with `GrowFailed`, or with RuntimeInitFailed after the shutdown.
Expect<void> growAll(RestorePlan &Plan, GC::Controller &Ctrl) noexcept {
  for (auto &Memory : Plan.Memories) {
    if (Memory.Pages > Memory.Original) {
      EXPECTED_TRY(const auto Window, enterReader(Ctrl));
      if (!Memory.Instance->growPage(Memory.Pages - Memory.Original)) {
        return Unexpect(GrowFailed);
      }
      Memory.State = SizeState::Grown;
    }
  }
  for (auto &Table : Plan.Tables) {
    if (Table.Refs.size() > Table.Original) {
      EXPECTED_TRY(Table.Instance
                       ->growTableExclusive(Table.Refs.size() - Table.Original,
                                            Table.Instance->getInitValue())
                       .map_error([](ErrCode E) {
                         return E == ErrCode::Value::RuntimeInitFailed
                                    ? E
                                    : ErrCode(GrowFailed);
                       }));
      Table.State = SizeState::Grown;
    }
  }
  return {};
}

/// Undo the grows from the last one on. A shared memory never shrinks, so it
/// stays grown.
void undoGrows(RestorePlan &Plan, GC::Controller &Ctrl) noexcept {
  for (auto It = Plan.Tables.rbegin(); It != Plan.Tables.rend(); ++It) {
    if (It->State == SizeState::Grown) {
      if (const auto Window =
              GC::ExclusiveWindow::enter(Ctrl, GC::ExclusiveState::Grow)) {
        It->Instance->shrinkTableHeld(*Window, It->Original);
        It->State = SizeState::Unchanged;
      }
    }
  }
  for (auto It = Plan.Memories.rbegin(); It != Plan.Memories.rend(); ++It) {
    if (It->State == SizeState::Grown && !It->Instance->isShared()) {
      if (const auto Window = enterReader(Ctrl)) {
        It->State = It->Instance->shrinkPage(It->Pages - It->Original)
                        ? SizeState::Unchanged
                        : SizeState::Larger;
      }
    }
  }
}

/// Write all contents of the dump in one window, which is the commit point.
Expect<void> commitContents(RestorePlan &Plan, GC::Controller &Ctrl) noexcept {
  EXPECTED_TRY(const auto Window, enterReader(Ctrl));
  for (auto &Memory : Plan.Memories) {
    auto &Instance = *Memory.Instance;
    uint64_t End = 0;
    for (const auto &[Offset, Bytes] : Memory.Segments) {
      const auto Cleared = Instance.fillBytes(0, End, Offset - End);
      assuming(Cleared);
      const auto Written = Instance.setBytes(Bytes, Offset, 0, Bytes.size());
      assuming(Written);
      End = Offset + Bytes.size();
    }
    const auto Cleared = Instance.fillBytes(
        0, End, Memory.Pages * MemoryInstance::kPageSize - End);
    assuming(Cleared);
    Memory.State = Memory.Pages < Memory.Original ? SizeState::Larger
                                                  : SizeState::AtTarget;
  }
  for (auto &Table : Plan.Tables) {
    if (Table.Refs.size() < Table.Original) {
      Table.Instance->shrinkTableHeld(Window, Table.Refs.size());
    }
    Table.Instance->setRefRestore(Window, Table.Refs);
    Table.State = SizeState::AtTarget;
  }
  for (const auto &[Global, Value] : Plan.Globals) {
    Global->setValueRestore(Window, Value);
  }
  for (auto *Data : Plan.DataDrops) {
    Data->clear();
  }
  for (auto *Elem : Plan.ElemDrops) {
    Elem->clear();
  }
  Plan.Committed = true;
  return {};
}

void shrinkMemories(RestorePlan &Plan, GC::Controller &Ctrl) noexcept {
  for (auto &Memory : Plan.Memories) {
    if (Memory.State == SizeState::Larger) {
      if (const auto Window = enterReader(Ctrl);
          Window &&
          Memory.Instance->shrinkPage(Memory.Original - Memory.Pages)) {
        Memory.State = SizeState::AtTarget;
      }
    }
  }
}

bool isTooLarge(SizeState State) noexcept {
  return State == SizeState::Grown || State == SizeState::Larger;
}

void logPartial(const RestorePlan &Plan) noexcept {
  try {
    spdlog::error("Coredump restored in part. Its contents were {}."sv,
                  Plan.Committed ? "written"sv : "not written"sv);
    for (const auto &Memory : Plan.Memories) {
      if (isTooLarge(Memory.State)) {
        spdlog::error("    Memory {} has {} pages, and {} in the dump."sv,
                      Memory.Index, Memory.Instance->getPageSize(),
                      Memory.Pages);
      }
    }
    for (const auto &Table : Plan.Tables) {
      if (isTooLarge(Table.State)) {
        spdlog::error("    Table {} has {} entries, and {} in the dump."sv,
                      Table.Index, Table.Instance->getSize(),
                      Table.Refs.size());
      }
    }
  } catch (const std::exception &) {
    // The log line is best effort.
  }
}

} // namespace

Expect<RestorePlan> preflight(const RestoreRequest &Req) noexcept {
  EXPECTED_TRY(const auto Dump, loadDump(Req.Path));
  return buildPlan(Req, Dump, false);
}

Expect<RestorePlan> preflightStaged(const RestoreRequest &Req,
                                    GC::Controller &Ctrl) {
  try {
    EXPECTED_TRY(const auto Dump, loadDump(Req.Path));
    EXPECTED_TRY(auto Plan, buildPlan(Req, Dump, true));
    EXPECTED_TRY(mergeAliases(Plan.Memories));
    EXPECTED_TRY(mergeAliases(Plan.Tables));
    EXPECTED_TRY(mergeAliases(Plan.Globals));
    EXPECTED_TRY(rootReferences(Plan, Ctrl));
    return Plan;
  } catch (const std::bad_alloc &) {
    return Unexpect(ErrCode::Value::CoredumpAllocationFailed);
  } catch (const std::length_error &) {
    return Unexpect(ErrCode::Value::CoredumpAllocationFailed);
  }
}

Expect<void> applyPlan(RestorePlan &Plan, GC::Controller &Ctrl) noexcept {
  const GC::DriverScope Scope(Ctrl);
  auto Res = growAll(Plan, Ctrl);
  if (Res) {
    Res = commitContents(Plan, Ctrl);
  } else if (Res.error() == GrowFailed) {
    undoGrows(Plan, Ctrl);
  }
  if (Plan.Committed) {
    shrinkMemories(Plan, Ctrl);
  }
  const auto IsTooLarge = [](const auto &Entry) {
    return isTooLarge(Entry.State);
  };
  if (std::any_of(Plan.Memories.begin(), Plan.Memories.end(), IsTooLarge) ||
      std::any_of(Plan.Tables.begin(), Plan.Tables.end(), IsTooLarge)) {
    logPartial(Plan);
    return Unexpect(ErrCode::Value::RestorePartial);
  }
  return Res;
}

} // namespace Detail

Expect<void> restoreStaged(const RestoreRequest &Req) {
  EXPECTED_TRY(auto *Heap, Runtime::RefHeap::tryGetGlobal());
  auto &Ctrl = *Heap->getController();
  if (Ctrl.isShutDown()) {
    return Unexpect(ErrCode::Value::RuntimeInitFailed);
  }
  EXPECTED_TRY(auto Plan, Detail::preflightStaged(Req, Ctrl));
  return Detail::applyPlan(Plan, Ctrl);
}

Expect<void> restore(const RestoreRequest &Req) noexcept {
  EXPECTED_TRY(auto Plan, Detail::preflight(Req));
  std::vector<std::pair<Runtime::Instance::MemoryInstance *, uint64_t>> Grown;
  for (auto &Memory : Plan.Memories) {
    auto &Instance = *Memory.Instance;
    const auto Old = Instance.getPageSize();
    if (Memory.Pages <= Old) {
      continue;
    }
    if (!Instance.growPage(Memory.Pages - Old)) {
      for (auto &[Grew, Pages] : Grown) {
        const auto Shrunk = Grew->shrinkPage(Pages);
        assuming(Shrunk);
      }
      return Unexpect(ErrCode::Value::CoredumpAllocationFailed);
    }
    Grown.emplace_back(&Instance, Memory.Pages - Old);
  }
  std::vector<std::pair<Runtime::Instance::TableInstance *, uint64_t>>
      GrownTables;
  for (auto &Table : Plan.Tables) {
    auto &Instance = *Table.Instance;
    const auto Old = Instance.getSize();
    const auto Size = Table.Refs.size();
    if (Size <= Old) {
      continue;
    }
    if (!Instance.growTable(Size - Old)) {
      for (auto &[Grew, Count] : GrownTables) {
        const auto Shrunk = Grew->shrinkTable(Count);
        assuming(Shrunk);
      }
      for (auto &[Grew, Pages] : Grown) {
        const auto Shrunk = Grew->shrinkPage(Pages);
        assuming(Shrunk);
      }
      return Unexpect(ErrCode::Value::CoredumpAllocationFailed);
    }
    GrownTables.emplace_back(&Instance, Size - Old);
  }
  for (auto &Memory : Plan.Memories) {
    auto &Instance = *Memory.Instance;
    const auto Old = Instance.getPageSize();
    if (Memory.Pages < Old) {
      const auto Shrunk = Instance.shrinkPage(Old - Memory.Pages);
      assuming(Shrunk);
    }
    uint64_t End = 0;
    for (const auto &[Offset, Bytes] : Memory.Segments) {
      const auto Cleared = Instance.fillBytes(0, End, Offset - End);
      assuming(Cleared);
      const auto Written = Instance.setBytes(Bytes, Offset, 0, Bytes.size());
      assuming(Written);
      End = Offset + Bytes.size();
    }
    const auto Cleared = Instance.fillBytes(0, End, Instance.getSize() - End);
    assuming(Cleared);
  }
  for (auto &Table : Plan.Tables) {
    auto &Instance = *Table.Instance;
    const auto Old = Instance.getSize();
    const auto Size = Table.Refs.size();
    if (Size < Old) {
      const auto Shrunk = Instance.shrinkTable(Old - Size);
      assuming(Shrunk);
    }
    const auto Written = Instance.setRefs(Table.Refs, 0, 0, Size);
    assuming(Written);
  }
  for (auto &[Global, Value] : Plan.Globals) {
    Global->setValue(Value);
  }
  for (auto *Data : Plan.DataDrops) {
    Data->clear();
  }
  for (auto *Elem : Plan.ElemDrops) {
    Elem->clear();
  }
  return {};
}

} // namespace Coredump
} // namespace WasmEdge
