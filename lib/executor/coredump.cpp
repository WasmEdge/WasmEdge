// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "executor/coredump.h"

#include "ast/section.h"
#include "ast/segment.h"
#include "ast/type.h"
#include "common/errcode.h"
#include "common/filesystem.h"
#include "common/spdlog.h"
#include "common/types.h"
#include "gc/controller.h"
#include "loader/serialize.h"
#include "runtime/instance/memory.h"
#include "runtime/instance/module.h"
#include "runtime/instance/table.h"
#include "runtime/refheap.h"
#include "runtime/refslot.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace std::literals;

namespace WasmEdge {
namespace Coredump {

namespace {

using Runtime::StackManager;
using Runtime::Instance::FunctionInstance;
using Runtime::Instance::GlobalInstance;
using Runtime::Instance::MemoryInstance;
using Runtime::Instance::ModuleInstance;
using Runtime::Instance::TableInstance;

/// Type tags of the `value` production of the coredump format.
static inline constexpr const Byte ValueMissing = 0x01;
static inline constexpr const Byte ValueI32 = 0x7F;
static inline constexpr const Byte ValueI64 = 0x7E;
static inline constexpr const Byte ValueF32 = 0x7D;
static inline constexpr const Byte ValueF64 = 0x7C;

/// Serialize a wasm `name`, which is a length prefixed byte vector.
void serializeName(const Loader::Serializer &Ser, std::string_view Name,
                   std::vector<Byte> &OutVec) noexcept {
  Ser.serializeU32(static_cast<uint32_t>(Name.size()), OutVec);
  OutVec.insert(OutVec.end(), Name.begin(), Name.end());
}

/// Serialize a `value`. The canonical encoder of the coredump format encodes
/// the integers as LEB128, but the parser of wasmgdb reads them as fixed width
/// little-endian values.
void serializeValue(const Loader::Serializer &Ser, const ValVariant &Val,
                    const ValType &Type, bool ForWasmgdb,
                    std::vector<Byte> &OutVec) noexcept {
  auto PushRaw = [&OutVec](const auto &Num) {
    const auto Raw = EndianValue(Num).le();
    Byte Bytes[sizeof(Raw)];
    std::memcpy(Bytes, &Raw, sizeof(Raw));
    OutVec.insert(OutVec.end(), std::begin(Bytes), std::end(Bytes));
  };
  switch (Type.getCode()) {
  case TypeCode::I32:
    OutVec.push_back(ValueI32);
    if (ForWasmgdb) {
      PushRaw(Val.get<int32_t>());
    } else {
      Ser.serializeS32(Val.get<int32_t>(), OutVec);
    }
    return;
  case TypeCode::I64:
    OutVec.push_back(ValueI64);
    if (ForWasmgdb) {
      PushRaw(Val.get<int64_t>());
    } else {
      Ser.serializeS64(Val.get<int64_t>(), OutVec);
    }
    return;
  case TypeCode::F32:
    OutVec.push_back(ValueF32);
    Ser.serializeF32(Val.get<float>(), OutVec);
    return;
  case TypeCode::F64:
    OutVec.push_back(ValueF64);
    Ser.serializeF64(Val.get<double>(), OutVec);
    return;
  default:
    // The coredump format has no encoding for V128 and reference values.
    OutVec.push_back(ValueMissing);
    return;
  }
}

ValType toTopRefType(const ValType &Type, const ModuleInstance *Mod) noexcept {
  switch (Type.getHeapTypeCode()) {
  case TypeCode::FuncRef:
  case TypeCode::NullFuncRef:
    return ValType(TypeCode::FuncRef);
  case TypeCode::ExternRef:
  case TypeCode::NullExternRef:
    return ValType(TypeCode::ExternRef);
  case TypeCode::ExnRef:
  case TypeCode::NullExnRef:
    return ValType(TypeCode::ExnRef);
  case TypeCode::TypeIndex:
    if (Mod != nullptr) {
      if (const auto Def = Mod->getType(Type.getTypeIndex());
          Def && (*Def)->getCompositeType().isFunc()) {
        return ValType(TypeCode::FuncRef);
      }
    }
    [[fallthrough]];
  default:
    return ValType(TypeCode::AnyRef);
  }
}

/// \name Windowed capture.
/// @{

/// A reference as the dump names it.
struct CapturedRef {
  Byte Tag;
  uint32_t Instance;
  uint32_t Func;
};

/// Owned copy of the state that a dump needs. Holds no reference and no pointer
/// into the runtime.
struct CapturedState {
  /// Ends of the ranges of one module in the rows below.
  struct Module {
    size_t Name, Tables, Memories, Globals, Data, Elems;
  };
  struct Table {
    AST::TableType Type;
    ValType TopType;
  };
  struct Segment {
    uint32_t Memory;
    uint64_t Offset;
    size_t Size;
  };
  struct Global {
    AST::GlobalType Type;
    ValType TopType;
    /// Zero for a reference.
    ValVariant Value;
    CapturedRef Ref;
  };
  struct Frame {
    uint32_t Instance, Func, CodeOffset;
    size_t Locals, Stack;
  };
  struct Local {
    ValType Type;
    /// Zero for a reference.
    ValVariant Value;
  };

  std::vector<char> Names;
  std::vector<Module> Modules;
  /// Index in the dump of each table, memory, and global of each module.
  std::vector<uint32_t> TableIdx, MemoryIdx, GlobalIdx;
  /// Dropped flags of the data and the element segments of each module.
  std::vector<Byte> Drops;
  std::vector<Table> Tables;
  std::vector<CapturedRef> Refs;
  std::vector<AST::MemoryType> Memories;
  std::vector<uint32_t> OmittedMemories;
  std::vector<Segment> Segments;
  std::vector<Byte> Bytes;
  std::vector<Global> Globals;
  std::vector<Frame> Frames;
  std::vector<Local> Locals;
};

/// Size of the memory range of one data segment at most.
static inline constexpr const uint64_t kChunkSize = UINT64_C(4096);
/// Table entries that a reservation has in addition to its margin.
static inline constexpr const size_t kRefSlack = 64;

/// Call `F` with the offset and the bytes of each data segment of a memory.
/// Has the same segments as createData.
template <typename Fn>
void forEachSegment(const MemoryInstance &Mem, bool ForWasmgdb, Fn &&F) {
  const Byte *const Data = Mem.getDataPtr();
  const uint64_t Size = Mem.getSize();
  if (ForWasmgdb) {
    F(UINT64_C(0), Data, static_cast<size_t>(Size));
    return;
  }
  for (uint64_t Begin = 0; Begin < Size; Begin += kChunkSize) {
    uint64_t Start = Begin;
    uint64_t Stop = std::min(Begin + kChunkSize, Size);
    while (Start < Stop && Data[Start] == 0) {
      ++Start;
    }
    if (Start == Stop) {
      continue;
    }
    while (Data[Stop - 1] == 0) {
      --Stop;
    }
    F(Start, Data + Start, static_cast<size_t>(Stop - Start));
  }
}

/// Copier of the live state. `count` and `copy` run in a window and call no
/// `operator new` or `operator delete`. Everything else runs in no window.
/// The constructor numbers the tables, the memories, and the globals. A host
/// module can get more of them until its first use, and the dump does not have
/// the ones from after the constructor.
class StateCopier {
public:
  StateCopier(const Request &Req, GC::ExclusiveState Window)
      : ForWasmgdb(Req.ForWasmgdb),
        OmitShared(Window == GC::ExclusiveState::Stopping), PC(Req.PC) {
    std::unordered_set<const ModuleInstance *> Seen;
    const auto Add = [&](const ModuleInstance *Mod) {
      if (Mod != nullptr && Seen.insert(Mod).second) {
        Modules.push_back(Mod);
      }
    };
    for (const auto *Mod : Req.Modules) {
      Add(Mod);
    }
    if (Req.Stack != nullptr && !Req.Modules.empty()) {
      Frames = Req.Stack->getFramesSpan();
      Values = Req.Stack->getValueSpan();
      for (const auto &Frame : Frames) {
        Add(Frame.Module);
      }
      Add(Req.Stack->getModule());
    }
    for (uint32_t I = 0; I < Modules.size(); ++I) {
      ModuleIds.emplace_back(Modules[I], I);
    }
    std::sort(ModuleIds.begin(), ModuleIds.end(), ModuleLess());
    Tables.add(Modules, [](const auto &M) { return M.getTableInstances(); });
    Memories.add(Modules, [](const auto &M) { return M.getMemoryInstances(); });
    Globals.add(Modules, [](const auto &M) { return M.getGlobalInstances(); });
  }

  bool hasModules() const noexcept { return !Modules.empty(); }

  /// Count what `copy` will write now. Some counts are too high.
  void count() noexcept {
    Need = Counts();
    for (const auto *Mod : Modules) {
      Need.Names += Mod->getModuleName().size();
      Need.Functions += Mod->getFunctionInstances().size();
      Need.Drops += Mod->getOwnedDataInstances().size();
      Need.Drops += Mod->getElemInstances().size();
    }
    for (const auto &Entry : Tables.Entries) {
      Need.Refs += static_cast<size_t>(Entry.Instance->getSize());
    }
    for (const auto &Entry : Memories.Entries) {
      if (!isOmitted(*Entry.Instance)) {
        forEachSegment(*Entry.Instance, ForWasmgdb,
                       [this](uint64_t, const Byte *, size_t Size) {
                         ++Need.Segments;
                         Need.Bytes += Size;
                       });
      }
    }
    for (const auto &Frame : Frames) {
      Need.Locals += Frame.Locals;
    }
  }

  /// Free the earlier storage, and make room for the last counts and a margin.
  /// The margin also has room for a grow of a table by a few entries, or of a
  /// memory by a page, between the windows. A larger grow still needs another
  /// reservation, and after kMaxCaptures of them the capture fails.
  void reserve() {
    Out = CapturedState();
    Tmp = Scratch();
    const auto Reserve = [](auto &Rows, size_t Count, size_t Slack = 0) {
      Rows.reserve(Count + Count / 8 + Slack);
    };
    Reserve(Out.Names, Need.Names);
    Reserve(Out.Modules, Modules.size());
    Reserve(Out.Drops, Need.Drops);
    Reserve(Out.Memories, Memories.Entries.size());
    Reserve(Out.OmittedMemories, Memories.Entries.size());
    Reserve(Out.Segments, Need.Segments,
            static_cast<size_t>(MemoryInstance::kPageSize / kChunkSize));
    Reserve(Out.Bytes, Need.Bytes, MemoryInstance::kPageSize);
    Reserve(Out.Globals, Globals.Entries.size());
    Reserve(Out.Frames, Frames.size());
    Reserve(Out.Locals, Need.Locals);
    if (!ForWasmgdb) {
      Reserve(Out.Tables, Tables.Entries.size());
      Reserve(Out.Refs, Need.Refs, kRefSlack);
      Reserve(Tmp.Functions, Need.Functions);
    }
    if (!Frames.empty()) {
      Reserve(Tmp.Bodies, Need.Functions);
    }
  }

  /// Copy the state to the reserved storage, which is empty. Returns false if
  /// the state needs more room.
  bool copy() noexcept {
    Overflow = false;
    copyModules();
    indexFunctions();
    if (Overflow) {
      return false;
    }
    if (!ForWasmgdb) {
      copyTables();
    }
    copyMemories();
    copyGlobals();
    copyFrames();
    return !Overflow;
  }

  CapturedState take() noexcept {
    Out.TableIdx = std::move(Tables.Indices);
    Out.MemoryIdx = std::move(Memories.Indices);
    Out.GlobalIdx = std::move(Globals.Indices);
    return std::move(Out);
  }

private:
  struct Counts {
    size_t Names = 0, Functions = 0, Drops = 0, Refs = 0;
    size_t Segments = 0, Bytes = 0, Locals = 0;
  };
  /// The instances of one kind.
  template <typename T> struct IndexSpace {
    struct Entry {
      const T *Instance;
      /// The first module that has the instance.
      const ModuleInstance *Module;
    };
    /// Each instance one time, in the order of the dump.
    std::vector<Entry> Entries;
    /// Index in `Entries` of each instance of each module.
    std::vector<uint32_t> Indices;
    /// End in `Indices` of the range of each module.
    std::vector<size_t> Ends;

    template <typename GetT>
    void add(Span<const ModuleInstance *const> Mods, GetT &&Get) {
      std::unordered_map<const T *, uint32_t> Seen;
      for (const auto *Mod : Mods) {
        for (const auto *Instance : Get(*Mod)) {
          const auto [It, Inserted] =
              Seen.emplace(Instance, static_cast<uint32_t>(Entries.size()));
          if (Inserted) {
            Entries.push_back({Instance, Mod});
          }
          Indices.push_back(It->second);
        }
        Ends.push_back(Indices.size());
      }
    }
  };
  struct FunctionRow {
    uint64_t Offset;
    /// Whether the module only imports the function.
    bool IsImport;
    uint32_t Instance;
    uint32_t Func;
  };
  struct BodyRow {
    uint32_t Instance;
    AST::Instruction Begin;
    uint32_t Func;
    const FunctionInstance *Function;
  };
  /// Index arrays, which `copy` sorts in place.
  struct Scratch {
    /// Sorted by the offset. The first row of a function names it.
    std::vector<FunctionRow> Functions;
    /// Sorted by the module and the address. The last row of a body names it.
    std::vector<BodyRow> Bodies;
  };
  using ModuleId = std::pair<const ModuleInstance *, uint32_t>;
  struct ModuleLess {
    bool operator()(const ModuleId &A, const ModuleId &B) const noexcept {
      return std::less<>()(A.first, B.first);
    }
  };

  template <typename T> void put(std::vector<T> &Rows, const T &Row) noexcept {
    if (Rows.size() < Rows.capacity()) {
      Rows.push_back(Row);
    } else {
      Overflow = true;
    }
  }
  template <typename T>
  void put(std::vector<T> &Rows, const T *Data, size_t Count) noexcept {
    if (Count <= Rows.capacity() - Rows.size()) {
      Rows.insert(Rows.end(), Data, Data + Count);
    } else {
      Overflow = true;
    }
  }

  bool isOmitted(const MemoryInstance &Mem) const noexcept {
    return OmitShared && Mem.isShared();
  }

  void copyModules() noexcept {
    for (size_t I = 0; I < Modules.size(); ++I) {
      const auto *Mod = Modules[I];
      CapturedState::Module Ends{};
      const auto Name = Mod->getModuleName();
      put(Out.Names, Name.data(), Name.size());
      Ends.Name = Out.Names.size();
      Ends.Tables = Tables.Ends[I];
      Ends.Memories = Memories.Ends[I];
      Ends.Globals = Globals.Ends[I];
      for (const auto *Data : Mod->getOwnedDataInstances()) {
        put(Out.Drops, static_cast<Byte>(Data->isDropped()));
      }
      Ends.Data = Out.Drops.size();
      for (const auto *Elem : Mod->getElemInstances()) {
        put(Out.Drops, static_cast<Byte>(Elem->isDropped()));
      }
      Ends.Elems = Out.Drops.size();
      put(Out.Modules, Ends);
    }
  }

  void indexFunctions() noexcept {
    for (uint32_t Instance = 0; Instance < Modules.size(); ++Instance) {
      const auto Functions = Modules[Instance]->getFunctionInstances();
      for (uint32_t I = 0; I < Functions.size(); ++I) {
        const auto *Func = Functions[I];
        if (Func == nullptr) {
          continue;
        }
        if (!ForWasmgdb) {
          put(Tmp.Functions,
              {Func->getHeapOffset(), Func->getModule() != Modules[Instance],
               Instance, I});
        }
        if (!Frames.empty() && Func->isWasmFunction() &&
            !Func->getInstrs().empty()) {
          put(Tmp.Bodies, {Instance, Func->getInstrs().begin(), I, Func});
        }
      }
    }
    std::sort(Tmp.Functions.begin(), Tmp.Functions.end(),
              [](const FunctionRow &A, const FunctionRow &B) noexcept {
                return std::tie(A.Offset, A.IsImport, A.Instance, A.Func) <
                       std::tie(B.Offset, B.IsImport, B.Instance, B.Func);
              });
    std::sort(Tmp.Bodies.begin(), Tmp.Bodies.end(),
              [](const BodyRow &A, const BodyRow &B) noexcept {
                if (A.Instance != B.Instance) {
                  return A.Instance < B.Instance;
                }
                return A.Begin != B.Begin ? std::less<>()(A.Begin, B.Begin)
                                          : A.Func > B.Func;
              });
  }

  CapturedRef nameRef(const RefVariant &Ref) const noexcept {
    const uint64_t Offset =
        Runtime::RefSlot::loadAcquire(Runtime::RefSlot::word(Ref));
    if (Offset == 0) {
      return {kRefNull, 0, 0};
    }
    const auto It =
        std::lower_bound(Tmp.Functions.begin(), Tmp.Functions.end(), Offset,
                         [](const FunctionRow &Row, uint64_t Off) noexcept {
                           return Row.Offset < Off;
                         });
    if (It == Tmp.Functions.end() || It->Offset != Offset) {
      return {kRefMissing, 0, 0};
    }
    return {kRefFunction, It->Instance, It->Func};
  }

  void copyTables() noexcept {
    for (const auto &Entry : Tables.Entries) {
      const auto &Tab = *Entry.Instance;
      const auto &Type = Tab.getTableType();
      const auto *Owner = Tab.getModule();
      put(Out.Tables, {Type, toTopRefType(Type.getRefType(),
                                          Owner ? Owner : Entry.Module)});
      const RefVariant *const Refs = Tab.getDataPtr();
      for (uint64_t I = 0; I < Tab.getSize() && !Overflow; ++I) {
        put(Out.Refs, nameRef(Refs[I]));
      }
    }
  }

  void copyMemories() noexcept {
    for (uint32_t Idx = 0; Idx < Memories.Entries.size(); ++Idx) {
      const auto &Mem = *Memories.Entries[Idx].Instance;
      put(Out.Memories, Mem.getMemoryType());
      if (isOmitted(Mem)) {
        put(Out.OmittedMemories, Idx);
        continue;
      }
      forEachSegment(Mem, ForWasmgdb,
                     [&](uint64_t Offset, const Byte *Data, size_t Size) {
                       put(Out.Segments, {Idx, Offset, Size});
                       put(Out.Bytes, Data, Size);
                     });
    }
  }

  void copyGlobals() noexcept {
    for (const auto &Entry : Globals.Entries) {
      const auto &Glob = *Entry.Instance;
      const auto &Type = Glob.getGlobalType();
      const auto *Owner = Glob.getModule();
      CapturedState::Global Row{Type,
                                Type.getValType(),
                                ValVariant(static_cast<uint128_t>(0U)),
                                {kRefNull, 0, 0}};
      if (!Type.getValType().isRefType()) {
        Row.Value = Glob.getValue();
      } else if (!ForWasmgdb) {
        Row.TopType =
            toTopRefType(Type.getValType(), Owner ? Owner : Entry.Module);
        Row.Ref = nameRef(Glob.getValue().get<RefVariant>());
      }
      put(Out.Globals, Row);
    }
  }

  /// Find the body that has the instruction, or give null.
  const BodyRow *findBody(uint32_t Instance,
                          AST::Instruction It) const noexcept {
    if (!It) {
      return nullptr;
    }
    auto Row = std::upper_bound(
        Tmp.Bodies.begin(), Tmp.Bodies.end(), It,
        [Instance](AST::Instruction Pos, const BodyRow &R) noexcept {
          return R.Instance != Instance ? Instance < R.Instance
                                        : std::less<>()(Pos, R.Begin);
        });
    if (Row == Tmp.Bodies.begin()) {
      return nullptr;
    }
    --Row;
    if (Row->Instance != Instance ||
        !std::less<>()(It, Row->Function->getInstrs().end())) {
      return nullptr;
    }
    return &*Row;
  }

  /// Copy the frames from the youngest one to the oldest one.
  void copyFrames() noexcept {
    const auto GetStart = [](const StackManager::Frame &Frame) noexcept {
      return Frame.VPos >= Frame.Locals ? Frame.VPos - Frame.Locals : 0U;
    };
    for (size_t I = Frames.size(); I > 0; --I) {
      const auto &Frame = Frames[I - 1];
      // The bottom frame is a dummy frame pushed before entering a function.
      if (Frame.Module == nullptr) {
        continue;
      }
      const bool IsTop = I == Frames.size();
      const uint32_t Instance =
          std::lower_bound(ModuleIds.begin(), ModuleIds.end(),
                           ModuleId(Frame.Module, 0), ModuleLess())
              ->second;
      // The callee frame holds the continuation after the call in this frame.
      const auto It = IsTop ? PC : Frames[I].From;
      const auto *Body = findBody(Instance, It);
      const size_t Start = GetStart(Frame);
      const size_t End = IsTop ? Values.size() : GetStart(Frames[I]);
      CapturedState::Frame Row{Instance, 0, 0, 0, 0};
      if (Body != nullptr) {
        const auto &Func = *Body->Function;
        Row.Func = Body->Func;
        const auto &Instrs = Func.getInstrs();
        // Walk the records to the call instruction before the continuation.
        auto Cur = It;
        if (!IsTop) {
          for (auto Next = Instrs.begin(); Next != It && Next != Instrs.end();
               ++Next) {
            Cur = Next;
          }
        }
        // The code offset is relative to the start of the function body.
        Row.CodeOffset = Cur.getOffset() - Instrs.begin().getOffset();
        if (Frame.VPos <= Values.size()) {
          Row.Locals =
              copyLocals(Func, Values.subspan(Start, Frame.VPos - Start));
        }
      }
      if (End <= Values.size() && Frame.VPos <= End) {
        Row.Stack = End - Frame.VPos;
      }
      put(Out.Frames, Row);
    }
  }

  /// Copy the parameters and the locals, and return the number of them.
  size_t copyLocals(const FunctionInstance &Func,
                    Span<const StackManager::Value> Vals) noexcept {
    size_t Count = 0;
    const auto Add = [&](const ValType &Type) noexcept {
      const auto &Val = Vals[Count++];
      put(Out.Locals,
          {Type,
           Type.isRefType() ? ValVariant(static_cast<uint128_t>(0U)) : Val});
    };
    for (const auto &Type : Func.getFuncType().getParamTypes()) {
      if (Count < Vals.size()) {
        Add(Type);
      }
    }
    for (const auto &[Num, Type] : Func.getLocals()) {
      for (uint32_t I = 0; I < Num && Count < Vals.size(); ++I) {
        Add(Type);
      }
    }
    return Count;
  }

  const bool ForWasmgdb;
  const bool OmitShared;
  const AST::Instruction PC;
  std::vector<const ModuleInstance *> Modules;
  /// Index of each module, sorted by the module.
  std::vector<ModuleId> ModuleIds;
  IndexSpace<TableInstance> Tables;
  IndexSpace<MemoryInstance> Memories;
  IndexSpace<GlobalInstance> Globals;
  Span<const StackManager::Frame> Frames;
  Span<const StackManager::Value> Values;
  Counts Need;
  bool Overflow = false;
  CapturedState Out;
  Scratch Tmp;
};

/// Copies that run before the capture gives up on a state that keeps growing.
static inline constexpr const int kMaxCaptures = 3;

Expect<CapturedState> captureState(StateCopier &Copier, GC::Controller &Ctrl,
                                   GC::ExclusiveState State) {
  const GC::DriverScope Scope(Ctrl);
  {
    EXPECTED_TRY(const auto Window, GC::ExclusiveWindow::enter(Ctrl, State));
    Copier.count();
  }
  for (int I = 0; I < kMaxCaptures; ++I) {
    Copier.reserve();
    EXPECTED_TRY(const auto Window, GC::ExclusiveWindow::enter(Ctrl, State));
    if (Copier.copy()) {
      return Copier.take();
    }
    Copier.count();
  }
  return Unexpect(ErrCode::Value::CoredumpAllocationFailed);
}

/// Most bytes of an encoded integer and of an encoded table or global type.
static inline constexpr const size_t kMaxU32 = 5;
static inline constexpr const size_t kMaxU64 = 10;
static inline constexpr const size_t kMaxType = 32;

/// Make a custom section with room for `Size` bytes. The serializer cannot
/// report a failed allocation, so it must not need more.
AST::CustomSection makeSection(std::string_view Name, size_t Size) {
  AST::CustomSection Section;
  Section.setName(Name);
  Section.getContent().reserve(Size);
  return Section;
}

/// The custom sections of a captured state, in the layouts of the functions
/// above.
class SectionBuilder {
public:
  SectionBuilder(const CapturedState &S, bool ForWasmgdb) noexcept
      : State(S), ForWasmgdb(ForWasmgdb) {}

  AST::CustomSection createCore() const {
    const std::string_view Name(State.Names.data(), State.Modules[0].Name);
    auto Section = makeSection("core"sv, 1 + kMaxU32 + Name.size());
    Section.getContent().push_back(0x00);
    serializeName(Ser, Name, Section.getContent());
    return Section;
  }

  AST::CustomSection createCoreModules() const {
    auto Section = makeSection("coremodules"sv,
                               kMaxU32 + State.Modules.size() * (1 + kMaxU32) +
                                   State.Names.size());
    auto &Out = Section.getContent();
    putSize(State.Modules.size(), Out);
    size_t Begin = 0;
    for (const auto &Mod : State.Modules) {
      Out.push_back(0x00);
      serializeName(
          Ser, std::string_view(State.Names.data() + Begin, Mod.Name - Begin),
          Out);
      Begin = Mod.Name;
    }
    return Section;
  }

  AST::CustomSection createCoreInstances() const {
    auto Section = makeSection(
        "coreinstances"sv,
        kMaxU32 + State.Modules.size() * (1 + 3 * kMaxU32) +
            (State.MemoryIdx.size() + State.GlobalIdx.size()) * kMaxU32);
    auto &Out = Section.getContent();
    putSize(State.Modules.size(), Out);
    size_t Memory = 0, Global = 0;
    for (size_t I = 0; I < State.Modules.size(); ++I) {
      Out.push_back(0x00);
      putSize(I, Out);
      putIndices(State.MemoryIdx, Memory, State.Modules[I].Memories, Out);
      putIndices(State.GlobalIdx, Global, State.Modules[I].Globals, Out);
    }
    return Section;
  }

  /// `corestack ::= customsec(thread-info vec(frame))`
  /// `thread-info ::= 0x0 thread-name:name`
  /// `frame ::= 0x0 instanceidx:u32 funcidx:u32 codeoffset:u32
  /// locals:vec(value)
  ///            stack:vec(value)`
  ///
  /// The parser of wasmgdb reads the sizes of both vectors before the values
  /// and never reads the content of the operand stack vector, therefore the
  /// wasmgdb mode deliberately deviates from the grammar above and emits an
  /// empty operand stack. Such a coredump is only readable by wasmgdb, which is
  /// why this layout is selected by a dedicated option.
  AST::CustomSection createCoreStack() const {
    size_t Size = 1 + 2 * kMaxU32 + "main"sv.size() +
                  State.Frames.size() * (1 + 5 * kMaxU32) +
                  State.Locals.size() * (1 + kMaxU64);
    if (!ForWasmgdb) {
      for (const auto &Frame : State.Frames) {
        Size += Frame.Stack;
      }
    }
    auto Section = makeSection("corestack"sv, Size);
    auto &Out = Section.getContent();
    Out.push_back(0x00);
    serializeName(Ser, "main"sv, Out);
    putSize(State.Frames.size(), Out);
    auto Local = State.Locals.begin();
    for (const auto &Frame : State.Frames) {
      Out.push_back(0x00);
      Ser.serializeU32(Frame.Instance, Out);
      Ser.serializeU32(Frame.Func, Out);
      Ser.serializeU32(Frame.CodeOffset, Out);
      putSize(Frame.Locals, Out);
      if (ForWasmgdb) {
        putSize(0, Out);
      }
      for (size_t I = 0; I < Frame.Locals; ++I, ++Local) {
        serializeValue(Ser, Local->Value, Local->Type, ForWasmgdb, Out);
      }
      if (!ForWasmgdb) {
        putSize(Frame.Stack, Out);
        Out.insert(Out.end(), Frame.Stack, ValueMissing);
      }
    }
    return Section;
  }

  AST::CustomSection createTables() const {
    auto Section = makeSection(
        "wasmedge.tables"sv,
        2 * kMaxU32 + State.Tables.size() * (kMaxType + kMaxU64 + kMaxU32) +
            State.Refs.size() * (1 + 2 * kMaxU32));
    auto &Out = Section.getContent();
    Ser.serializeU32(kTablesVersion, Out);
    putSize(State.Tables.size(), Out);
    auto Ref = State.Refs.begin();
    for (const auto &Table : State.Tables) {
      const uint64_t Size = Table.Type.getLimit().getMin();
      Ser.serializeType(Table.Type, Out);
      Ser.serializeU64(Size, Out);
      Ser.serializeU32(static_cast<uint32_t>(Size), Out);
      for (uint64_t I = 0; I < Size; ++I, ++Ref) {
        putRef(*Ref, Out);
      }
    }
    return Section;
  }

  AST::CustomSection createInstances() const {
    auto Section =
        makeSection("wasmedge.instances"sv,
                    2 * kMaxU32 + State.Modules.size() * 3 * kMaxU32 +
                        State.TableIdx.size() * kMaxU32 + State.Drops.size());
    auto &Out = Section.getContent();
    Ser.serializeU32(kInstancesVersion, Out);
    putSize(State.Modules.size(), Out);
    size_t Table = 0, Drop = 0;
    for (const auto &Mod : State.Modules) {
      putIndices(State.TableIdx, Table, Mod.Tables, Out);
      for (const size_t End : {Mod.Data, Mod.Elems}) {
        putSize(End - Drop, Out);
        Out.insert(Out.end(), State.Drops.data() + Drop,
                   State.Drops.data() + End);
        Drop = End;
      }
    }
    return Section;
  }

  AST::CustomSection createGlobals() const {
    const auto Count = std::count_if(
        State.Globals.begin(), State.Globals.end(),
        [](const auto &G) { return G.Type.getValType().isRefType(); });
    auto Section = makeSection("wasmedge.globals"sv,
                               2 * kMaxU32 + static_cast<size_t>(Count) *
                                                 (1 + 3 * kMaxU32 + kMaxType));
    auto &Out = Section.getContent();
    Ser.serializeU32(kGlobalsVersion, Out);
    putSize(static_cast<size_t>(Count), Out);
    for (size_t I = 0; I < State.Globals.size(); ++I) {
      const auto &Global = State.Globals[I];
      if (Global.Type.getValType().isRefType()) {
        putSize(I, Out);
        Ser.serializeType(Global.Type, Out);
        putRef(Global.Ref, Out);
      }
    }
    return Section;
  }

  AST::CustomSection createOmittedMemories() const {
    auto Section = makeSection("wasmedge.memories"sv,
                               (2 + State.OmittedMemories.size()) * kMaxU32);
    auto &Out = Section.getContent();
    Ser.serializeU32(kMemoriesVersion, Out);
    size_t Begin = 0;
    putIndices(State.OmittedMemories, Begin, State.OmittedMemories.size(), Out);
    return Section;
  }

private:
  void putSize(size_t Size, std::vector<Byte> &Out) const noexcept {
    Ser.serializeU32(static_cast<uint32_t>(Size), Out);
  }
  /// Write the indices up to `End`, and move `Begin` there.
  void putIndices(const std::vector<uint32_t> &Indices, size_t &Begin,
                  size_t End, std::vector<Byte> &Out) const noexcept {
    putSize(End - Begin, Out);
    for (; Begin < End; ++Begin) {
      Ser.serializeU32(Indices[Begin], Out);
    }
  }
  void putRef(const CapturedRef &Ref, std::vector<Byte> &Out) const noexcept {
    Out.push_back(Ref.Tag);
    if (Ref.Tag == kRefFunction) {
      Ser.serializeU32(Ref.Instance, Out);
      Ser.serializeU32(Ref.Func, Out);
    }
  }

  const CapturedState &State;
  const bool ForWasmgdb;
  const Loader::Serializer Ser;
};

AST::DataSection createData(const CapturedState &State) {
  AST::DataSection Data;
  auto &Content = Data.getContent();
  Content.reserve(State.Segments.size());
  const Byte *Bytes = State.Bytes.data();
  for (const auto &Segment : State.Segments) {
    const bool Is64 = State.Memories[Segment.Memory].getLimit().is64();
    auto &Seg = Content.emplace_back();
    Seg.setMode(AST::DataSegment::DataMode::Active);
    Seg.setIdx(Segment.Memory);
    auto &Instrs = Seg.getExpr().getInstrs();
    Instrs.appendNum(Is64 ? OpCode::I64__const : OpCode::I32__const,
                     Is64 ? ValVariant(Segment.Offset)
                          : ValVariant(static_cast<uint32_t>(Segment.Offset)));
    Instrs.append(OpCode::End);
    Seg.getData().assign(Bytes, Bytes + Segment.Size);
    Bytes += Segment.Size;
  }
  return Data;
}

AST::GlobalSection createGlobals(const CapturedState &State) {
  const auto GetOpCode = [](const ValType &Type) noexcept {
    switch (Type.getCode()) {
    case TypeCode::I32:
      return OpCode::I32__const;
    case TypeCode::I64:
      return OpCode::I64__const;
    case TypeCode::F32:
      return OpCode::F32__const;
    case TypeCode::F64:
      return OpCode::F64__const;
    case TypeCode::V128:
      return OpCode::V128__const;
    default:
      return OpCode::Ref__null;
    }
  };
  AST::GlobalSection Globals;
  auto &Content = Globals.getContent();
  Content.reserve(State.Globals.size());
  for (const auto &Global : State.Globals) {
    auto &Seg = Content.emplace_back();
    Seg.getGlobalType() = AST::GlobalType(Global.TopType, ValMut::Const);
    auto &Instrs = Seg.getExpr().getInstrs();
    if (Global.TopType.isRefType()) {
      Instrs.appendValType(OpCode::Ref__null, Global.TopType);
    } else {
      Instrs.appendNum(GetOpCode(Global.TopType), Global.Value);
    }
    Instrs.append(OpCode::End);
  }
  return Globals;
}

/// @}

} // namespace

Expect<AST::Module> captureModule(const Request &Req,
                                  GC::ExclusiveState Window) {
  try {
    std::optional<StateCopier> Copier(std::in_place, Req, Window);
    if (!Copier->hasModules()) {
      return Unexpect(ErrCode::Value::IllegalPath);
    }
    EXPECTED_TRY(auto *Heap, Runtime::RefHeap::tryGetGlobal());
    EXPECTED_TRY(const auto State,
                 captureState(*Copier, *Heap->getController(), Window));
    Copier.reset();

    AST::Module Module;
    Module.getMagic().assign({0x00, 0x61, 0x73, 0x6D});
    // The version must be 1 to be supported by wasmgdb.
    Module.getVersion().assign({0x01, 0x00, 0x00, 0x00});
    const SectionBuilder Builder(State, Req.ForWasmgdb);
    auto &CustomSections = Module.getCustomSections();
    CustomSections.push_back(Builder.createCore());
    CustomSections.push_back(Builder.createCoreModules());
    CustomSections.push_back(Builder.createCoreInstances());
    CustomSections.push_back(Builder.createCoreStack());
    if (!Req.ForWasmgdb) {
      CustomSections.push_back(Builder.createTables());
      CustomSections.push_back(Builder.createInstances());
      CustomSections.push_back(Builder.createGlobals());
      for (const auto &Table : State.Tables) {
        Module.getTableSection().getContent().emplace_back().getTableType() =
            AST::TableType(Table.TopType, Table.Type.getLimit());
      }
    }
    if (!State.OmittedMemories.empty()) {
      CustomSections.push_back(Builder.createOmittedMemories());
    }
    Module.getMemorySection().getContent() = State.Memories;
    Module.getGlobalSection() = createGlobals(State);
    Module.getDataSection() = createData(State);
    // The serializer emits the sections ordered by their start offsets, assign
    // the offsets of a well-formed module to keep the section order valid.
    Module.getTableSection().setStartOffset(1);
    Module.getMemorySection().setStartOffset(2);
    Module.getGlobalSection().setStartOffset(3);
    Module.getDataSection().setStartOffset(4);
    for (auto &Section : CustomSections) {
      Section.setStartOffset(5);
    }
    return Module;
  } catch (const std::bad_alloc &) {
    return Unexpect(ErrCode::Value::CoredumpAllocationFailed);
  } catch (const std::length_error &) {
    return Unexpect(ErrCode::Value::CoredumpAllocationFailed);
  }
}

namespace {

/// Log the error of a dump, and return it.
Unexpected<ErrCode> failDump(ErrCode Error) noexcept {
  spdlog::error("Failed to generate coredump: {}"sv, Error);
  return Unexpect(Error);
}

/// Serialize the dump and write it to the file `Out`, or to a file in the
/// working directory if it is empty. Leaves no file if the write fails.
Expect<std::filesystem::path> writeDump(const AST::Module &Module,
                                        const std::filesystem::path &Out) {
  const Loader::Serializer Ser;
  auto Res = Ser.serializeModule(Module);
  if (!Res) {
    spdlog::error("Failed to serialize coredump."sv);
    if (Res.error() == ErrCode::Value::RuntimeError) {
      return Unexpect(ErrCode::Value::CoredumpAllocationFailed);
    }
    return Unexpect(Res);
  }
  const std::filesystem::path Path =
      Out.empty()
          ? u8path("coredump." +
                   std::to_string(static_cast<uint64_t>(std::time(nullptr))))
          : Out;
  const auto Name = u8string(Path);
  std::ofstream File(Path, std::ios::out | std::ios::binary);
  if (!File.is_open()) {
    spdlog::error("Failed to open the coredump file {}."sv, Name);
    return Unexpect(ErrCode::Value::IllegalPath);
  }
  File.write(reinterpret_cast<const char *>(Res->data()),
             static_cast<std::streamsize>(Res->size()));
  File.close();
  if (File.fail()) {
    std::error_code Error;
    std::filesystem::remove(Path, Error);
    spdlog::error("Failed to write the coredump file {}."sv, Name);
    return Unexpect(ErrCode::Value::IllegalPath);
  }
  spdlog::info("Coredump generated at {}."sv, Name);
  return Path;
}

/// Capture the state in a window of the kind `Window`, and then write it with
/// no window, in a NativeScope.
Expect<std::filesystem::path> dump(const Request &Req,
                                   GC::ExclusiveState Window) noexcept {
  try {
    const auto Module = captureModule(Req, Window);
    if (!Module) {
      return failDump(Module.error());
    }
    std::optional<GC::NativeScope> Native;
    GC::enterNative(Native);
    return writeDump(*Module, Req.Path);
  } catch (const std::bad_alloc &) {
    return failDump(ErrCode::Value::CoredumpAllocationFailed);
  } catch (const std::length_error &) {
    return failDump(ErrCode::Value::CoredumpAllocationFailed);
  }
}

} // namespace

Expect<std::filesystem::path>
generateCoredump(const Runtime::StackManager &StackMgr, AST::Instruction PC,
                 bool ForWasmgdb) noexcept {
  spdlog::info("Generating coredump..."sv);
  try {
    std::vector<const ModuleInstance *> Modules;
    for (const auto &Frame : StackMgr.getFramesSpan()) {
      Modules.push_back(Frame.Module);
    }
    Modules.push_back(StackMgr.getModule());
    Request Req;
    Req.Modules = Modules;
    Req.Stack = &StackMgr;
    Req.PC = PC;
    Req.ForWasmgdb = ForWasmgdb;
    return dump(Req, GC::ExclusiveState::Stopping);
  } catch (const std::bad_alloc &) {
    return failDump(ErrCode::Value::CoredumpAllocationFailed);
  } catch (const std::length_error &) {
    return failDump(ErrCode::Value::CoredumpAllocationFailed);
  }
}

Expect<std::filesystem::path> generate(const Request &Req) noexcept {
  spdlog::info("Generating coredump..."sv);
  return dump(Req, GC::ExclusiveState::HostReader);
}

} // namespace Coredump
} // namespace WasmEdge
