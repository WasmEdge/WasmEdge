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
#include "loader/serialize.h"
#include "runtime/instance/memory.h"
#include "runtime/instance/module.h"
#include "runtime/instance/table.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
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

/// The index spaces of a coredump file. The runtime shares the entities between
/// the importing and the exporting module instances, therefore the entities are
/// deduplicated by their addresses and referred by the `coreinstances` section.
class IndexSpaces {
public:
  void addModule(const ModuleInstance *Mod) noexcept {
    if (Mod == nullptr || ModuleIdx.find(Mod) != ModuleIdx.end()) {
      return;
    }
    ModuleIdx.emplace(Mod, static_cast<uint32_t>(Modules.size()));
    Modules.push_back(Mod);
    auto &TabIdxVec = InstanceTables.emplace_back();
    for (const auto *Tab : Mod->getTableInstances()) {
      TabIdxVec.push_back(add(Tab, Tables, TableIdx));
      TableModules.emplace(Tab, Mod);
    }
    auto &MemIdxVec = InstanceMemories.emplace_back();
    for (const auto *Mem : Mod->getMemoryInstances()) {
      MemIdxVec.push_back(add(Mem, Memories, MemoryIdx));
    }
    auto &GlobIdxVec = InstanceGlobals.emplace_back();
    for (const auto *Glob : Mod->getGlobalInstances()) {
      GlobIdxVec.push_back(add(Glob, Globals, GlobalIdx));
      GlobalModules.emplace(Glob, Mod);
    }
  }

  uint32_t getModuleIdx(const ModuleInstance *Mod) const noexcept {
    const auto Iter = ModuleIdx.find(Mod);
    return Iter == ModuleIdx.end() ? 0U : Iter->second;
  }

  Span<const ModuleInstance *const> getModules() const noexcept {
    return Modules;
  }
  Span<const MemoryInstance *const> getMemories() const noexcept {
    return Memories;
  }
  Span<const GlobalInstance *const> getGlobals() const noexcept {
    return Globals;
  }
  Span<const TableInstance *const> getTables() const noexcept { return Tables; }
  const ModuleInstance *getTypeModule(const TableInstance *Tab) const noexcept {
    if (const auto *Mod = Tab->getModule()) {
      return Mod;
    }
    const auto It = TableModules.find(Tab);
    return It == TableModules.end() ? nullptr : It->second;
  }
  const ModuleInstance *
  getTypeModule(const GlobalInstance *Glob) const noexcept {
    if (const auto *Mod = Glob->getModule()) {
      return Mod;
    }
    const auto It = GlobalModules.find(Glob);
    return It == GlobalModules.end() ? nullptr : It->second;
  }
  const std::vector<std::vector<uint32_t>> &getInstanceTables() const noexcept {
    return InstanceTables;
  }
  const std::vector<std::vector<uint32_t>> &
  getInstanceMemories() const noexcept {
    return InstanceMemories;
  }
  const std::vector<std::vector<uint32_t>> &
  getInstanceGlobals() const noexcept {
    return InstanceGlobals;
  }

private:
  template <typename T>
  static uint32_t add(const T *Entity, std::vector<const T *> &Vec,
                      std::unordered_map<const T *, uint32_t> &Idx) noexcept {
    const auto Iter = Idx.find(Entity);
    if (Iter != Idx.end()) {
      return Iter->second;
    }
    const auto NewIdx = static_cast<uint32_t>(Vec.size());
    Idx.emplace(Entity, NewIdx);
    Vec.push_back(Entity);
    return NewIdx;
  }

  std::vector<const ModuleInstance *> Modules;
  std::unordered_map<const TableInstance *, const ModuleInstance *>
      TableModules;
  std::unordered_map<const GlobalInstance *, const ModuleInstance *>
      GlobalModules;
  std::vector<const TableInstance *> Tables;
  std::unordered_map<const TableInstance *, uint32_t> TableIdx;
  std::vector<std::vector<uint32_t>> InstanceTables;
  std::vector<const MemoryInstance *> Memories;
  std::vector<const GlobalInstance *> Globals;
  std::unordered_map<const ModuleInstance *, uint32_t> ModuleIdx;
  std::unordered_map<const MemoryInstance *, uint32_t> MemoryIdx;
  std::unordered_map<const GlobalInstance *, uint32_t> GlobalIdx;
  std::vector<std::vector<uint32_t>> InstanceMemories;
  std::vector<std::vector<uint32_t>> InstanceGlobals;
};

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

class FunctionIndexer {
public:
  explicit FunctionIndexer(const IndexSpaces &Spaces) noexcept {
    const auto Modules = Spaces.getModules();
    for (uint32_t InstanceIdx = 0; InstanceIdx < Modules.size();
         ++InstanceIdx) {
      const auto *Mod = Modules[InstanceIdx];
      const auto Functions = Mod->getFunctionInstances();
      for (uint32_t I = 0; I < Functions.size(); ++I) {
        const auto *Func = Functions[I];
        if (Func == nullptr) {
          continue;
        }
        const auto [It, Inserted] =
            Indices.emplace(Func, std::make_pair(InstanceIdx, I));
        if (!Inserted && Func->getModule() == Mod &&
            Modules[It->second.first] != Mod) {
          It->second = {InstanceIdx, I};
        }
      }
    }
  }

  std::optional<std::pair<uint32_t, uint32_t>>
  lookup(const RefVariant &Ref) const noexcept {
    const auto It = Indices.find(retrieveFuncRef(Ref));
    if (It == Indices.end()) {
      return std::nullopt;
    }
    return It->second;
  }

private:
  std::unordered_map<const FunctionInstance *, std::pair<uint32_t, uint32_t>>
      Indices;
};

void serializeRef(const Loader::Serializer &Ser, const RefVariant &Ref,
                  const FunctionIndexer &Indexer,
                  std::vector<Byte> &Out) noexcept {
  if (Ref.isNull()) {
    Out.push_back(kRefNull);
  } else if (const auto Index = Indexer.lookup(Ref)) {
    Out.push_back(kRefFunction);
    Ser.serializeU32(Index->first, Out);
    Ser.serializeU32(Index->second, Out);
  } else {
    Out.push_back(kRefMissing);
  }
}

/// Resolve an instruction pointer back to the function which contains it.
class FunctionResolver {
public:
  void addModule(const ModuleInstance *Mod) noexcept {
    if (Mod == nullptr || Ranges.find(Mod) != Ranges.end()) {
      return;
    }
    auto &Map = Ranges[Mod];
    const auto FuncInsts = Mod->getFunctionInstances();
    for (uint32_t I = 0; I < FuncInsts.size(); ++I) {
      const auto *Func = FuncInsts[I];
      if (Func == nullptr || !Func->isWasmFunction()) {
        continue;
      }
      const auto &Instrs = Func->getInstrs();
      if (Instrs.begin() == Instrs.end()) {
        continue;
      }
      // A function begin wins over the end mark of the function it abuts.
      Map.insert_or_assign(Instrs.begin(), std::make_pair(I, Func));
      Map.emplace(Instrs.end(), std::make_pair(UINT32_MAX, nullptr));
    }
  }

  /// Return the index and the instance of the function containing `It`.
  std::pair<uint32_t, const FunctionInstance *>
  resolve(const ModuleInstance *Mod, AST::Instruction It) const noexcept {
    const auto ModIter = Ranges.find(Mod);
    if (ModIter == Ranges.end() || !It) {
      return {0U, nullptr};
    }
    const auto &Map = ModIter->second;
    auto Iter = Map.upper_bound(It);
    if (Iter == Map.begin()) {
      return {0U, nullptr};
    }
    --Iter;
    if (Iter->second.second == nullptr) {
      return {0U, nullptr};
    }
    return Iter->second;
  }

private:
  std::unordered_map<
      const ModuleInstance *,
      std::map<AST::Instruction, std::pair<uint32_t, const FunctionInstance *>>>
      Ranges;
};

/// The description of one wasm stack frame in the coredump.
struct FrameInfo {
  uint32_t InstanceIdx = 0;
  uint32_t FuncIdx = 0;
  uint32_t CodeOffset = 0;
  const FunctionInstance *Func = nullptr;
  Span<const StackManager::Value> Locals;
  Span<const StackManager::Value> Stack;
};

/// Collect the wasm frames from the youngest one to the oldest one.
std::vector<FrameInfo>
collectFrames(const StackManager &StackMgr, AST::Instruction PC,
              const IndexSpaces &Spaces,
              const FunctionResolver &Resolver) noexcept {
  const auto Frames = StackMgr.getFramesSpan();
  const auto ValueStack = StackMgr.getValueSpan();
  const auto FrameNum = Frames.size();
  std::vector<FrameInfo> Result;
  if (FrameNum == 0) {
    return Result;
  }
  Result.reserve(FrameNum);
  for (size_t Idx = FrameNum; Idx > 0; Idx--) {
    const auto &Frame = Frames[Idx - 1];
    const auto *const Native =
        StackMgr.getNativeFrame(static_cast<uint32_t>(Idx - 1));
    // The bottom frame is a dummy frame pushed before entering a function, and
    // the scope of an instantiation is no call of a function.
    if (Frame.Module == nullptr || (Native && !Native->Func)) {
      continue;
    }
    FrameInfo Info;
    Info.InstanceIdx = Spaces.getModuleIdx(Frame.Module);
    if (Native) {
      // A host or a compiled function keeps no state in this stack but its
      // arguments. Its code offset is unknown and written as 0, and its
      // operand stack is left empty. TODO: A compiled function that another
      // one calls directly has no frame and is not reported.
      const auto Funcs = Frame.Module->getFunctionInstances();
      const auto FuncIter = std::find(Funcs.begin(), Funcs.end(), Native->Func);
      if (FuncIter == Funcs.end()) {
        continue;
      }
      Info.FuncIdx = static_cast<uint32_t>(FuncIter - Funcs.begin());
      Info.Func = Native->Func;
      if (Frame.Locals <= Frame.VPos && Frame.VPos <= ValueStack.size()) {
        Info.Locals =
            ValueStack.subspan(Frame.VPos - Frame.Locals, Frame.Locals);
      }
      Result.push_back(Info);
      continue;
    }
    // The callee frame holds the continuation after the call in this frame.
    const auto It = (Idx < FrameNum) ? Frames[Idx].From : PC;
    std::tie(Info.FuncIdx, Info.Func) = Resolver.resolve(Frame.Module, It);
    if (Info.Func != nullptr) {
      const auto &Instrs = Info.Func->getInstrs();
      // Walk the records to the call instruction before the continuation.
      auto Cur = It;
      if (Idx < FrameNum) {
        for (auto Next = Instrs.begin(); Next != It && Next != Instrs.end();
             ++Next) {
          Cur = Next;
        }
      }
      // The code offset is relative to the start of the function body.
      Info.CodeOffset = Cur.getOffset() - Instrs.begin().getOffset();
    }

    // The locals of this frame are the values below its stack base, and its
    // operand stack ends where the locals of the callee frame begin.
    const auto ValueNum = static_cast<uint32_t>(ValueStack.size());
    const uint32_t LocalStart =
        Frame.VPos >= Frame.Locals ? Frame.VPos - Frame.Locals : 0U;
    const uint32_t StackEnd = (Idx < FrameNum)
                                  ? (Frames[Idx].VPos >= Frames[Idx].Locals
                                         ? Frames[Idx].VPos - Frames[Idx].Locals
                                         : 0U)
                                  : ValueNum;
    if (Frame.VPos <= ValueNum && LocalStart <= Frame.VPos) {
      Info.Locals = ValueStack.subspan(LocalStart, Frame.VPos - LocalStart);
    }
    if (StackEnd <= ValueNum && Frame.VPos <= StackEnd) {
      Info.Stack = ValueStack.subspan(Frame.VPos, StackEnd - Frame.VPos);
    }
    Result.push_back(Info);
  }
  return Result;
}

/// Collect the value types of the parameters and the locals of a function.
std::vector<ValType> collectLocalTypes(const FunctionInstance *Func) noexcept {
  std::vector<ValType> Types;
  if (Func == nullptr) {
    return Types;
  }
  const auto &Params = Func->getFuncType().getParamTypes();
  Types.insert(Types.end(), Params.begin(), Params.end());
  if (Func->isWasmFunction()) {
    for (const auto &[Count, Type] : Func->getLocals()) {
      Types.insert(Types.end(), Count, Type);
    }
  }
  return Types;
}

/// `core ::= customsec(process-info)`
/// `process-info ::= 0x0 executable-name:name`
AST::CustomSection createCore(const Loader::Serializer &Ser,
                              std::string_view ExecutableName) noexcept {
  AST::CustomSection Core;
  Core.setName("core");
  auto &Content = Core.getContent();
  Content.push_back(0x00);
  serializeName(Ser, ExecutableName, Content);
  return Core;
}

/// `coremodules ::= customsec(vec(coremodule))`
/// `coremodule ::= 0x0 module-name:name`
AST::CustomSection createCoreModules(const Loader::Serializer &Ser,
                                     const IndexSpaces &Spaces) noexcept {
  AST::CustomSection CoreModules;
  CoreModules.setName("coremodules");
  auto &Content = CoreModules.getContent();
  const auto Modules = Spaces.getModules();
  Ser.serializeU32(static_cast<uint32_t>(Modules.size()), Content);
  for (const auto *Mod : Modules) {
    Content.push_back(0x00);
    serializeName(Ser, Mod->getModuleName(), Content);
  }
  return CoreModules;
}

/// `coreinstances ::= customsec(vec(coreinstance))`
/// `coreinstance ::= 0x0 moduleidx:u32 memories:vec(u32) globals:vec(u32)`
AST::CustomSection createCoreInstances(const Loader::Serializer &Ser,
                                       const IndexSpaces &Spaces) noexcept {
  AST::CustomSection CoreInstances;
  CoreInstances.setName("coreinstances");
  auto &Content = CoreInstances.getContent();
  const auto &Memories = Spaces.getInstanceMemories();
  const auto &Globals = Spaces.getInstanceGlobals();
  Ser.serializeU32(static_cast<uint32_t>(Memories.size()), Content);
  for (uint32_t I = 0; I < Memories.size(); ++I) {
    Content.push_back(0x00);
    Ser.serializeU32(I, Content);
    Ser.serializeU32(static_cast<uint32_t>(Memories[I].size()), Content);
    for (const auto Idx : Memories[I]) {
      Ser.serializeU32(Idx, Content);
    }
    Ser.serializeU32(static_cast<uint32_t>(Globals[I].size()), Content);
    for (const auto Idx : Globals[I]) {
      Ser.serializeU32(Idx, Content);
    }
  }
  return CoreInstances;
}

/// `corestack ::= customsec(thread-info vec(frame))`
/// `thread-info ::= 0x0 thread-name:name`
/// `frame ::= 0x0 instanceidx:u32 funcidx:u32 codeoffset:u32 locals:vec(value)
///            stack:vec(value)`
///
/// The parser of wasmgdb reads the sizes of both vectors before the values and
/// never reads the content of the operand stack vector, therefore the wasmgdb
/// mode deliberately deviates from the grammar above and emits an empty
/// operand stack. Such a coredump is only readable by wasmgdb, which is why
/// this layout is selected by a dedicated option.
AST::CustomSection createCoreStack(const Loader::Serializer &Ser,
                                   Span<const FrameInfo> Frames,
                                   bool ForWasmgdb) noexcept {
  AST::CustomSection CoreStack;
  CoreStack.setName("corestack");
  auto &Content = CoreStack.getContent();
  Content.push_back(0x00);
  serializeName(Ser, "main"sv, Content);
  Ser.serializeU32(static_cast<uint32_t>(Frames.size()), Content);
  for (const auto &Frame : Frames) {
    Content.push_back(0x00);
    Ser.serializeU32(Frame.InstanceIdx, Content);
    Ser.serializeU32(Frame.FuncIdx, Content);
    Ser.serializeU32(Frame.CodeOffset, Content);

    const auto LocalTypes = collectLocalTypes(Frame.Func);
    const auto LocalNum = std::min(Frame.Locals.size(), LocalTypes.size());
    const auto StackNum = ForWasmgdb ? 0U : Frame.Stack.size();
    Ser.serializeU32(static_cast<uint32_t>(LocalNum), Content);
    if (ForWasmgdb) {
      Ser.serializeU32(static_cast<uint32_t>(StackNum), Content);
    }
    for (size_t I = 0; I < LocalNum; ++I) {
      serializeValue(Ser, Frame.Locals[I], LocalTypes[I], ForWasmgdb, Content);
    }
    if (!ForWasmgdb) {
      // The operand stack of the interpreter holds untyped values, the type of
      // an entry cannot be recovered without replaying the validation of the
      // function body. The depth is preserved and the entries are reported as
      // missing values, which the format reserves for this purpose.
      Ser.serializeU32(static_cast<uint32_t>(StackNum), Content);
      for (size_t I = 0; I < StackNum; ++I) {
        Content.push_back(ValueMissing);
      }
    }
  }
  return CoreStack;
}

AST::CustomSection
createWasmEdgeTables(const Loader::Serializer &Ser, const IndexSpaces &Spaces,
                     const std::optional<FunctionIndexer> &Indexer) noexcept {
  AST::CustomSection Section;
  Section.setName("wasmedge.tables");
  auto &Out = Section.getContent();
  Ser.serializeU32(kTablesVersion, Out);
  Ser.serializeU32(static_cast<uint32_t>(Spaces.getTables().size()), Out);
  for (const auto *Tab : Spaces.getTables()) {
    const auto Size = Tab->getSize();
    const auto Refs = Tab->getRefs(0, Size);
    assuming(Refs);
    Ser.serializeType(Tab->getTableType(), Out);
    Ser.serializeU64(Size, Out);
    Ser.serializeU32(static_cast<uint32_t>(Refs->size()), Out);
    for (const auto &Ref : *Refs) {
      assuming(Indexer);
      serializeRef(Ser, Ref, *Indexer, Out);
    }
  }
  return Section;
}

AST::CustomSection createWasmEdgeInstances(const Loader::Serializer &Ser,
                                           const IndexSpaces &Spaces) noexcept {
  AST::CustomSection Section;
  Section.setName("wasmedge.instances");
  auto &Out = Section.getContent();
  Ser.serializeU32(kInstancesVersion, Out);
  const auto Modules = Spaces.getModules();
  const auto &Tables = Spaces.getInstanceTables();
  assuming(Tables.size() == Modules.size());
  Ser.serializeU32(static_cast<uint32_t>(Modules.size()), Out);
  for (uint32_t I = 0; I < Modules.size(); ++I) {
    Ser.serializeU32(static_cast<uint32_t>(Tables[I].size()), Out);
    for (const auto Idx : Tables[I]) {
      Ser.serializeU32(Idx, Out);
    }
    const auto Data = Modules[I]->getOwnedDataInstances();
    Ser.serializeU32(static_cast<uint32_t>(Data.size()), Out);
    for (const auto *Seg : Data) {
      Out.push_back(Seg->isDropped());
    }
    const auto Elems = Modules[I]->getElemInstances();
    Ser.serializeU32(static_cast<uint32_t>(Elems.size()), Out);
    for (const auto *Seg : Elems) {
      Out.push_back(Seg->isDropped());
    }
  }
  return Section;
}

AST::CustomSection
createWasmEdgeGlobals(const Loader::Serializer &Ser, const IndexSpaces &Spaces,
                      const std::optional<FunctionIndexer> &Indexer) noexcept {
  AST::CustomSection Section;
  Section.setName("wasmedge.globals");
  auto &Out = Section.getContent();
  Ser.serializeU32(kGlobalsVersion, Out);
  const auto Globals = Spaces.getGlobals();
  const auto IsRef = [](const auto *Glob) {
    return Glob->getGlobalType().getValType().isRefType();
  };
  Ser.serializeU32(static_cast<uint32_t>(
                       std::count_if(Globals.begin(), Globals.end(), IsRef)),
                   Out);
  for (uint32_t I = 0; I < Globals.size(); ++I) {
    if (IsRef(Globals[I])) {
      assuming(Indexer);
      Ser.serializeU32(I, Out);
      Ser.serializeType(Globals[I]->getGlobalType(), Out);
      serializeRef(Ser, Globals[I]->getValue().get<RefVariant>(), *Indexer,
                   Out);
    }
  }
  return Section;
}

AST::TableSection createTable(const IndexSpaces &Spaces) noexcept {
  AST::TableSection Tables;
  for (const auto *Tab : Spaces.getTables()) {
    auto &Seg = Tables.getContent().emplace_back();
    const auto &Type = Tab->getTableType();
    Seg.getTableType() = AST::TableType(
        toTopRefType(Type.getRefType(), Spaces.getTypeModule(Tab)),
        Type.getLimit());
  }
  return Tables;
}

AST::MemorySection createMemory(const IndexSpaces &Spaces) noexcept {
  AST::MemorySection Memory;
  auto &Content = Memory.getContent();
  for (const auto *Mem : Spaces.getMemories()) {
    Content.push_back(Mem->getMemoryType());
  }
  return Memory;
}

/// The content of every linear memory is dumped into the data section. The
/// parser of wasmgdb only reads the first data segment, therefore the whole
/// memory is dumped as a single segment in the wasmgdb mode. Otherwise the runs
/// of zeros are skipped to keep the coredump small.
AST::DataSection createData(const IndexSpaces &Spaces,
                            bool ForWasmgdb) noexcept {
  static constexpr const uint64_t ChunkSize = UINT64_C(4096);
  AST::DataSection Data;
  auto &Content = Data.getContent();
  const auto Memories = Spaces.getMemories();
  for (uint32_t I = 0; I < Memories.size(); ++I) {
    const auto *Mem = Memories[I];
    const auto Size = Mem->getSize();
    const auto Bytes = Mem->getBytes(0, Size);
    assuming(Bytes);
    const auto &Limit = Mem->getMemoryType().getLimit();
    auto AddSegment = [&](uint64_t Offset, Span<const Byte> Chunk) {
      AST::DataSegment Seg;
      Seg.setMode(AST::DataSegment::DataMode::Active);
      Seg.setIdx(I);
      auto &Instrs = Seg.getExpr().getInstrs();
      Instrs.appendNum(Limit.is64() ? OpCode::I64__const : OpCode::I32__const,
                       emplaceAddr(Offset, Limit.getAddrType()));
      Instrs.append(OpCode::End);
      Seg.getData().assign(Chunk.begin(), Chunk.end());
      Content.push_back(std::move(Seg));
    };
    if (ForWasmgdb) {
      AddSegment(0, *Bytes);
      continue;
    }
    for (uint64_t Begin = 0; Begin < Size; Begin += ChunkSize) {
      const auto End = std::min(Begin + ChunkSize, Size);
      const auto Chunk = Bytes->subspan(Begin, End - Begin);
      auto *const First =
          std::find_if(Chunk.begin(), Chunk.end(), [](Byte B) { return B; });
      if (First == Chunk.end()) {
        continue;
      }
      const auto Last =
          std::find_if(Chunk.rbegin(), Chunk.rend(), [](Byte B) { return B; });
      const auto Start = static_cast<uint64_t>(First - Chunk.begin());
      const auto Stop = static_cast<uint64_t>(Chunk.rend() - Last);
      AddSegment(Begin + Start, Chunk.subspan(Start, Stop - Start));
    }
  }
  return Data;
}

/// The globals are dumped as constant and non-mutable globals holding their
/// current values.
AST::GlobalSection createGlobals(const IndexSpaces &Spaces,
                                 bool ForWasmgdb) noexcept {
  AST::GlobalSection Globals;
  auto &Content = Globals.getContent();
  for (const auto *Glob : Spaces.getGlobals()) {
    const auto &OriginalType = Glob->getGlobalType().getValType();
    const auto Type =
        !ForWasmgdb && OriginalType.isRefType()
            ? toTopRefType(OriginalType, Spaces.getTypeModule(Glob))
            : OriginalType;
    AST::GlobalSegment Seg;
    Seg.getGlobalType() = AST::GlobalType(Type, ValMut::Const);
    auto &Instrs = Seg.getExpr().getInstrs();
    switch (Type.getCode()) {
    case TypeCode::I32:
      Instrs.appendNum(OpCode::I32__const, Glob->getValue());
      break;
    case TypeCode::I64:
      Instrs.appendNum(OpCode::I64__const, Glob->getValue());
      break;
    case TypeCode::F32:
      Instrs.appendNum(OpCode::F32__const, Glob->getValue());
      break;
    case TypeCode::F64:
      Instrs.appendNum(OpCode::F64__const, Glob->getValue());
      break;
    case TypeCode::V128:
      Instrs.appendNum(OpCode::V128__const, Glob->getValue());
      break;
    default:
      Instrs.appendValType(OpCode::Ref__null, Type);
      break;
    }
    Instrs.append(OpCode::End);
    Content.push_back(std::move(Seg));
  }
  return Globals;
}

/// Create an empty file to take its name. Checking and creating are one step,
/// so that no other coredump takes the same name in between. Return false only
/// when the name is taken; any other failure shows when the file is written.
bool takeFileName(const std::filesystem::path &Path) noexcept {
#if WASMEDGE_OS_WINDOWS
  std::FILE *File = _wfopen(Path.c_str(), L"wbx");
#else
  std::FILE *File = std::fopen(Path.c_str(), "wbx");
#endif
  if (File == nullptr) {
    return errno != EEXIST;
  }
  std::fclose(File);
  return true;
}

} // namespace

Expect<std::filesystem::path> generate(const Request &Req) noexcept {
  spdlog::info("Generating coredump..."sv);

  IndexSpaces Spaces;
  for (const auto *Mod : Req.Modules) {
    Spaces.addModule(Mod);
  }
  if (Req.Modules.empty()) {
    spdlog::error("Failed to generate coredump: no module instance found."sv);
    return Unexpect(ErrCode::Value::IllegalPath);
  }
  if (Req.Stack != nullptr) {
    for (const auto &Frame : Req.Stack->getFramesSpan()) {
      Spaces.addModule(Frame.Module);
    }
    Spaces.addModule(Req.Stack->getModule());
  }
  if (Spaces.getModules().empty()) {
    spdlog::error("Failed to generate coredump: no module instance found."sv);
    return Unexpect(ErrCode::Value::IllegalPath);
  }

  std::vector<FrameInfo> Frames;
  if (Req.Stack != nullptr) {
    FunctionResolver Resolver;
    for (const auto *Mod : Spaces.getModules()) {
      Resolver.addModule(Mod);
    }
    Frames = collectFrames(*Req.Stack, Req.PC, Spaces, Resolver);
  }

  const Loader::Serializer Ser;
  AST::Module Module;
  auto &Magic = Module.getMagic();
  Magic.assign({0x00, 0x61, 0x73, 0x6D});
  // The version must be 1 to be supported by wasmgdb.
  auto &Version = Module.getVersion();
  Version.assign({0x01, 0x00, 0x00, 0x00});

  auto &CustomSections = Module.getCustomSections();
  CustomSections.push_back(
      createCore(Ser, Spaces.getModules().front()->getModuleName()));
  CustomSections.push_back(createCoreModules(Ser, Spaces));
  CustomSections.push_back(createCoreInstances(Ser, Spaces));
  CustomSections.push_back(createCoreStack(Ser, Frames, Req.ForWasmgdb));
  if (!Req.ForWasmgdb) {
    std::optional<FunctionIndexer> Indexer;
    if (!Spaces.getTables().empty() ||
        std::any_of(Spaces.getGlobals().begin(), Spaces.getGlobals().end(),
                    [](const auto *Glob) {
                      return Glob->getGlobalType().getValType().isRefType();
                    })) {
      Indexer.emplace(Spaces);
    }
    CustomSections.push_back(createWasmEdgeTables(Ser, Spaces, Indexer));
    CustomSections.push_back(createWasmEdgeInstances(Ser, Spaces));
    CustomSections.push_back(createWasmEdgeGlobals(Ser, Spaces, Indexer));
    Module.getTableSection() = createTable(Spaces);
  }
  Module.getMemorySection() = createMemory(Spaces);
  Module.getGlobalSection() = createGlobals(Spaces, Req.ForWasmgdb);
  Module.getDataSection() = createData(Spaces, Req.ForWasmgdb);
  // The serializer emits the sections ordered by their start offsets, assign
  // the offsets of a well-formed module to keep the section order valid.
  Module.getTableSection().setStartOffset(1);
  Module.getMemorySection().setStartOffset(2);
  Module.getGlobalSection().setStartOffset(3);
  Module.getDataSection().setStartOffset(4);
  for (auto &Sec : CustomSections) {
    Sec.setStartOffset(5);
  }

  auto Res = Ser.serializeModule(Module);
  if (!Res) {
    spdlog::error("Failed to serialize coredump."sv);
    return Unexpect(Res);
  }

  std::filesystem::path Path = Req.Path;
  if (Path.empty()) {
    const auto Time = std::to_string(static_cast<uint64_t>(std::time(nullptr)));
    Path = u8path("coredump." + Time);
    for (uint32_t Index = 1; !takeFileName(Path); ++Index) {
      Path = u8path("coredump." + std::to_string(Index) + "." + Time);
    }
  }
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
    spdlog::error("Failed to write the coredump file {}."sv, Name);
    return Unexpect(ErrCode::Value::IllegalPath);
  }
  spdlog::info("Coredump generated at {}."sv, Name);
  return Path;
}

} // namespace Coredump
} // namespace WasmEdge
