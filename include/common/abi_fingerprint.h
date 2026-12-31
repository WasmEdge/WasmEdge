// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/common/abi_fingerprint.h - ABI fingerprint ---------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains a compile-time fingerprint of everything that two runtime
/// copies must agree on before they share an object. It describes the code that
/// includes this file, not the runtime that this code links.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "ast/instruction.h"
#include "ast/type.h"
#include "common/configure.h"
#include "common/executable.h"
#include "common/statistics.h"
#include "common/symbol.h"
#include "common/types.h"
#include "executor/executor.h"
#include "executor/producer.h"
#include "executor/stopstate.h"
#include "gc/allocator.h"
#include "gc/controller.h"
#include "gc/lifetimeword.h"
#include "gc/moduleregistry.h"
#include "runtime/callingframe.h"
#include "runtime/component/callingframe.h"
#include "runtime/component/hostfunc.h"
#include "runtime/component/task.h"
#include "runtime/component/thread.h"
#include "runtime/containerrecord.h"
#include "runtime/hostfunc.h"
#include "runtime/instance/component/component.h"
#include "runtime/instance/data.h"
#include "runtime/instance/elem.h"
#include "runtime/instance/exception.h"
#include "runtime/instance/function.h"
#include "runtime/instance/global.h"
#include "runtime/instance/memory.h"
#include "runtime/instance/module.h"
#include "runtime/instance/reflifetime.h"
#include "runtime/instance/table.h"
#include "runtime/instance/tag.h"
#include "runtime/refheap.h"
#include "runtime/sharedstate.h"
#include "runtime/stackmgr.h"
#include "runtime/storemgr.h"
#include "runtime/typetable.h"
#include "system/allocator.h"
#include "system/coderange.h"
#include "system/dispatch.h"
#include "system/fault.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <mutex>
#include <shared_mutex>
#include <thread>

#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(push)
#pragma warning(disable : 4749)
#else
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
#endif

namespace WasmEdge {

/// Size, alignment, and member offsets of the classes that cross runtime
/// copies. Each class is a friend, because most of the members are private. A
/// member that is a reference has no entry. The other offsets show it.
struct LayoutDigest {
  static constexpr uint64_t
  mix(uint64_t Hash, std::initializer_list<uint64_t> Values) noexcept {
    for (const uint64_t Value : Values) {
      Hash = (Hash ^ Value) * UINT64_C(0x9e3779b97f4a7c15);
      Hash ^= Hash >> 32;
    }
    return Hash;
  }
  template <typename... Ts>
  static constexpr uint64_t mixTypes(uint64_t Hash) noexcept {
    return mix(Hash, {sizeof(Ts)..., alignof(Ts)...});
  }

#define WASMEDGE_LAYOUT(Type, ...)                                             \
  {                                                                            \
    using T = Type;                                                            \
    H = mix(H, {sizeof(T), alignof(T), __VA_ARGS__});                          \
  }                                                                            \
  static_assert(true)

  /// The types, and the code of functions.
  static constexpr uint64_t getTypes(uint64_t H) noexcept {
    WASMEDGE_LAYOUT(ValType, offsetof(T, Inner.Data.Code),
                    offsetof(T, Inner.Data.HTCode),
                    offsetof(T, Inner.Data.Idx));
    WASMEDGE_LAYOUT(BlockType, offsetof(T, Inner.Type),
                    offsetof(T, Inner.Data.TypeFlag),
                    offsetof(T, Inner.Data.Idx));
    WASMEDGE_LAYOUT(AST::Limit, offsetof(T, Type), offsetof(T, Min),
                    offsetof(T, Max));
    WASMEDGE_LAYOUT(AST::FunctionType, offsetof(T, ParamTypes),
                    offsetof(T, ReturnTypes), offsetof(T, WrapSymbol));
    WASMEDGE_LAYOUT(AST::FieldType, offsetof(T, Type), offsetof(T, Mut));
    WASMEDGE_LAYOUT(AST::CompositeType, offsetof(T, Type), offsetof(T, FType));
    WASMEDGE_LAYOUT(AST::SubType, offsetof(T, IsFinal),
                    offsetof(T, SuperTypeIndices), offsetof(T, CompType),
                    offsetof(T, RecTypeInfo), offsetof(T, TypeIndex),
                    offsetof(T, CanonicalIndex));
    WASMEDGE_LAYOUT(AST::SubType::RecInfo, offsetof(T, Index),
                    offsetof(T, RecTypeSize));
    WASMEDGE_LAYOUT(AST::MemoryType, offsetof(T, Lim));
    WASMEDGE_LAYOUT(AST::TableType, offsetof(T, Type), offsetof(T, Lim));
    WASMEDGE_LAYOUT(AST::GlobalType, offsetof(T, Type), offsetof(T, Mut));
    WASMEDGE_LAYOUT(AST::TagType, offsetof(T, TypeIdx), offsetof(T, Type));
    WASMEDGE_LAYOUT(Symbol<void>, offsetof(T, Library), offsetof(T, Pointer));
    WASMEDGE_LAYOUT(Symbol<Executable::Wrapper>, offsetof(T, Library),
                    offsetof(T, Pointer));
    WASMEDGE_LAYOUT(AST::Instruction, offsetof(T, Ptr));
    WASMEDGE_LAYOUT(AST::InstrBuf, offsetof(T, Data));
    WASMEDGE_LAYOUT(AST::Instruction::Header, offsetof(T, Code),
                    offsetof(T, Size), offsetof(T, Offset));
    WASMEDGE_LAYOUT(AST::Instruction::BlocksImm, offsetof(T, Else.JumpEnd),
                    offsetof(T, JumpElse), offsetof(T, ResType));
    WASMEDGE_LAYOUT(AST::Instruction::ListImm, offsetof(T, Size));
    WASMEDGE_LAYOUT(AST::Instruction::IndicesImm, offsetof(T, Index.TargetIdx),
                    offsetof(T, SourceIdx));
    WASMEDGE_LAYOUT(AST::Instruction::MemoryLaneImm,
                    offsetof(T, Memory.Index.TargetIdx),
                    offsetof(T, Memory.MemAlign), offsetof(T, Memory.MemOffset),
                    offsetof(T, MemLane));
    H = mixTypes<AST::Instruction::EndImm, AST::Instruction::LaneImm>(H);
    WASMEDGE_LAYOUT(AST::Instruction::JumpDescriptor, offsetof(T, TargetIndex),
                    offsetof(T, StackEraseBegin), offsetof(T, StackEraseEnd),
                    offsetof(T, PCOffset));
    WASMEDGE_LAYOUT(AST::Instruction::BrCastDescriptor, offsetof(T, Jump),
                    offsetof(T, RType1), offsetof(T, RType2));
    WASMEDGE_LAYOUT(AST::Instruction::CatchDescriptor, offsetof(T, TagIndex),
                    offsetof(T, Jump));
    WASMEDGE_LAYOUT(AST::Instruction::TryDescriptor, offsetof(T, ResType),
                    offsetof(T, BlockParamNum), offsetof(T, JumpEnd),
                    offsetof(T, CatchNum));
    return mixTypes<ValVariant, uint128_t, uint64x2_t, Executable>(H);
  }

  /// Instances of modules, host functions, and references.
  static constexpr uint64_t getInstances(uint64_t H) noexcept {
    WASMEDGE_LAYOUT(
        Runtime::Instance::ModuleInstance, offsetof(T, NodeOwner),
        offsetof(T, MemoryPtrs), offsetof(T, MemorySizePtrs),
        offsetof(T, TableSizePtrs), offsetof(T, TableRefPtrs),
        offsetof(T, GlobalPtrs), offsetof(T, ModCtx), offsetof(T, Mutex),
        offsetof(T, ModName), offsetof(T, Types), offsetof(T, OwnedTypes),
        offsetof(T, CanonTypeIds), offsetof(T, OwnedFuncInsts),
        offsetof(T, OwnedTabInsts), offsetof(T, OwnedMemInsts),
        offsetof(T, OwnedTagInsts), offsetof(T, OwnedGlobInsts),
        offsetof(T, OwnedElemInsts), offsetof(T, OwnedDataInsts),
        offsetof(T, OwnedExceptionInsts), offsetof(T, FuncInsts),
        offsetof(T, TabInsts), offsetof(T, MemInsts), offsetof(T, TagInsts),
        offsetof(T, GlobInsts), offsetof(T, ElemInsts), offsetof(T, DataInsts),
        offsetof(T, ImpGlobalNum), offsetof(T, ExpFuncs),
        offsetof(T, ExpTables), offsetof(T, ExpMems), offsetof(T, ExpTags),
        offsetof(T, ExpGlobals), offsetof(T, StartFunc),
        offsetof(T, WASIModInst), offsetof(T, FileSys),
        offsetof(T, LinkedStore), offsetof(T, LinkMutex), offsetof(T, HostData),
        offsetof(T, HostDataFinalizer), offsetof(T, InstantiateFinalized),
        offsetof(T, HostAddError));
    WASMEDGE_LAYOUT(Runtime::Instance::ModuleInstance::ModuleContext,
                    offsetof(T, Memories), offsetof(T, MemorySizes),
                    offsetof(T, TableRefs), offsetof(T, TableSizes),
                    offsetof(T, Globals), offsetof(T, ModuleInst),
                    offsetof(T, Tags));
    WASMEDGE_LAYOUT(Runtime::Instance::CompositeBase, offsetof(T, ModInst),
                    offsetof(T, TypeIdx));
    WASMEDGE_LAYOUT(Runtime::Instance::FunctionInstance,
                    offsetof(T, CompiledCode), offsetof(T, Data),
                    offsetof(T, Published), offsetof(T, HostTypeId),
                    offsetof(T, HeapOffset));
    WASMEDGE_LAYOUT(Runtime::Instance::FunctionInstance::WasmFunction,
                    offsetof(T, Locals), offsetof(T, LocalNum),
                    offsetof(T, Instrs));
    WASMEDGE_LAYOUT(Runtime::Instance::TableInstance, offsetof(T, Record),
                    offsetof(T, TabType), offsetof(T, InitValue),
                    offsetof(T, DataPtr), offsetof(T, Capacity),
                    offsetof(T, SizeLimit), offsetof(T, LiveSize));
    WASMEDGE_LAYOUT(Runtime::Instance::GlobalInstance, offsetof(T, Record),
                    offsetof(T, GlobType), offsetof(T, Value));
    WASMEDGE_LAYOUT(Runtime::Instance::MemoryInstance, offsetof(T, MemType),
                    offsetof(T, DataPtr), offsetof(T, PageLimit),
                    offsetof(T, LivePageCount), offsetof(T, WaiterMapMutex),
                    offsetof(T, WaiterMap));
    WASMEDGE_LAYOUT(Runtime::Instance::MemoryInstance::Waiter,
                    offsetof(T, Mutex), offsetof(T, Cond), offsetof(T, State));
    WASMEDGE_LAYOUT(Runtime::Instance::TagInstance, offsetof(T, ModInst),
                    offsetof(T, TgType));
    WASMEDGE_LAYOUT(Runtime::Instance::ExceptionInstance, offsetof(T, TgInst),
                    offsetof(T, Data), offsetof(T, RefMap), offsetof(T, Prev),
                    offsetof(T, Next));
    WASMEDGE_LAYOUT(Runtime::Instance::DataInstance, offsetof(T, EntryMtx),
                    offsetof(T, Off), offsetof(T, Data), offsetof(T, Dropped));
    WASMEDGE_LAYOUT(Runtime::StoreManager, offsetof(T, Mutex),
                    offsetof(T, NamedMod), offsetof(T, LastId),
                    offsetof(T, Handle), offsetof(T, FailedMod));
    WASMEDGE_LAYOUT(Runtime::StoreManager::Registration, offsetof(T, ModInst),
                    offsetof(T, Id));
    WASMEDGE_LAYOUT(Runtime::StoreHandle, offsetof(T, Mutex),
                    offsetof(T, Store));
    WASMEDGE_LAYOUT(Runtime::Instance::ModuleInstance::StoreLink,
                    offsetof(T, Handle), offsetof(T, Name));
    WASMEDGE_LAYOUT(Runtime::HostFunctionBase, offsetof(T, DefType),
                    offsetof(T, Cost));
    WASMEDGE_LAYOUT(Runtime::CallingFrame, offsetof(T, Exec),
                    offsetof(T, Module), offsetof(T, Results));
    WASMEDGE_LAYOUT(Runtime::Instance::ElementInstance, offsetof(T, Record),
                    offsetof(T, Off), offsetof(T, Type), offsetof(T, Refs),
                    offsetof(T, Dropped));
    WASMEDGE_LAYOUT(RefVariant, offsetof(T, Word));
    WASMEDGE_LAYOUT(Runtime::UniqueHeapPtr<Runtime::Instance::FunctionInstance>,
                    offsetof(T, Heap), offsetof(T, Ptr), offsetof(T, Off));
    WASMEDGE_LAYOUT(
        Runtime::UniqueHeapPtr<Runtime::Instance::ExceptionInstance>,
        offsetof(T, Heap), offsetof(T, Ptr), offsetof(T, Off));
    return mixTypes<Runtime::Instance::RefLifetime>(H);
  }

  /// The shared state, the heap, and the type table.
  static constexpr uint64_t getState(uint64_t H) noexcept {
    WASMEDGE_LAYOUT(Runtime::StatePrefix, offsetof(T, Size),
                    offsetof(T, Version), offsetof(T, Fingerprint));
    WASMEDGE_LAYOUT(Runtime::SharedState, offsetof(T, Prefix),
                    offsetof(T, LayoutDigest), offsetof(T, Domain),
                    offsetof(T, GetThreadRecord), offsetof(T, GetDispatch),
                    offsetof(T, EnterCompiled), offsetof(T, Intrinsics),
                    offsetof(T, Heap), offsetof(T, LastLoadId),
                    offsetof(T, Types), offsetof(T, CodeRanges));
    WASMEDGE_LAYOUT(
        ThreadDispatch, offsetof(T, This), offsetof(T, Stack),
        offsetof(T, Context), offsetof(T, Unwind), offsetof(T, Target),
        offsetof(T, Active), offsetof(T, StackLow), offsetof(T, StackHigh),
        offsetof(T, GuardLow), offsetof(T, GuardHigh), offsetof(T, StackLimit),
        offsetof(T, AltStack), offsetof(T, AltStackSize),
        offsetof(T, NeedsStackReset), offsetof(T, IsStackBroken),
        offsetof(T, Shadow), offsetof(T, AllocationCount),
        offsetof(T, Allocations), offsetof(T, Diagnostics));
    WASMEDGE_LAYOUT(RecordAllocation, offsetof(T, Begin), offsetof(T, End));
    WASMEDGE_LAYOUT(DiagnosticBuffer, offsetof(T, Code), offsetof(T, PC),
                    offsetof(T, Count), offsetof(T, PCOnly),
                    offsetof(T, Records));
    WASMEDGE_LAYOUT(DiagnosticRecord, offsetof(T, Address));
    WASMEDGE_LAYOUT(CodeRangeTable, offsetof(T, Mutex), offsetof(T, Count),
                    offsetof(T, Chunks), offsetof(T, FreeHead),
                    offsetof(T, Live));
    WASMEDGE_LAYOUT(CodeRangeTable::Record, offsetof(T, Start),
                    offsetof(T, End), offsetof(T, Sequence),
                    offsetof(T, NextFree));
    WASMEDGE_LAYOUT(
        Runtime::RefHeap, offsetof(T, Mode), offsetof(T, DataBase),
        offsetof(T, ObjectBase), offsetof(T, NoAccess), offsetof(T, DataTable),
        offsetof(T, ObjectTable), offsetof(T, ExtentMutex),
        offsetof(T, Extents), offsetof(T, DataBlocks), offsetof(T, Blocks),
        offsetof(T, DataMutex), offsetof(T, DataUsage), offsetof(T, DataLimit),
        offsetof(T, DataTop), offsetof(T, DataCommitted), offsetof(T, RunBins),
        offsetof(T, PartialBlocks), offsetof(T, ReservedFullBlocks),
        offsetof(T, FullBlocks), offsetof(T, ReturnedRuns),
        offsetof(T, DecommittedHead), offsetof(T, Pages), offsetof(T, Parts),
        offsetof(T, BoxMutex), offsetof(T, Boxes), offsetof(T, Desc),
        offsetof(T, Ctrl));
    WASMEDGE_LAYOUT(
        Runtime::RefHeap::Block, offsetof(T, Info), offsetof(T, LiveBits),
        offsetof(T, Used), offsetof(T, Generation), offsetof(T, Prev),
        offsetof(T, Next), offsetof(T, Reserved), offsetof(T, State));
    WASMEDGE_LAYOUT(Runtime::RefHeap::Part, offsetof(T, Base),
                    offsetof(T, Stride), offsetof(T, Limit), offsetof(T, Top),
                    offsetof(T, Mutex), offsetof(T, Committed),
                    offsetof(T, FreeHead));
    WASMEDGE_LAYOUT(Runtime::RefHeap::Extent, offsetof(T, RawOff),
                    offsetof(T, Size), offsetof(T, Object));
    WASMEDGE_LAYOUT(Runtime::RefHeap::PageOps, offsetof(T, Reset),
                    offsetof(T, Recommit));
    WASMEDGE_LAYOUT(Runtime::HeapHeader, offsetof(T, Kind), offsetof(T, State),
                    offsetof(T, SelfOffset), offsetof(T, TypeId),
                    offsetof(T, Length), offsetof(T, RefCount),
                    offsetof(T, AllNext), offsetof(T, GrayNext),
                    offsetof(T, Generation));
    WASMEDGE_LAYOUT(Runtime::ExternBox, offsetof(T, Host), offsetof(T, Tag));
    WASMEDGE_LAYOUT(Runtime::RefHeapDescriptor, offsetof(T, ObjectBase),
                    offsetof(T, ObjectTable), offsetof(T, FuncTop));
    WASMEDGE_LAYOUT(Runtime::CanonicalTypeTable, offsetof(T, Cap),
                    offsetof(T, Blocks), offsetof(T, Layouts),
                    offsetof(T, Size), offsetof(T, Mutex), offsetof(T, Groups));
    WASMEDGE_LAYOUT(Runtime::CanonicalTypeTable::KeyHash, offsetof(T, Seed));
    return H;
  }

  /// The collector, the records of a thread, and the state of an invocation.
  static constexpr uint64_t getCollector(uint64_t H) noexcept {
    WASMEDGE_LAYOUT(
        GC::Controller, offsetof(T, Heap), offsetof(T, Alloc),
        offsetof(T, RegistryMtx), offsetof(T, ResumeCV), offsetof(T, StoppedCV),
        offsetof(T, PollWord), offsetof(T, Stopper), offsetof(T, RunningCount),
        offsetof(T, Records), offsetof(T, ControllerMtx), offsetof(T, TokenCV),
        offsetof(T, ShutdownCV), offsetof(T, Token), offsetof(T, TokenOwner),
        offsetof(T, ActiveCoordinators), offsetof(T, NextTicket),
        offsetof(T, ServedTicket), offsetof(T, Drivers), offsetof(T, ShutDown),
        offsetof(T, NextAutoCycle), offsetof(T, WorkerStartMtx),
        offsetof(T, Workers), offsetof(T, Pool));
    WASMEDGE_LAYOUT(
        GC::Controller::MutatorRecord, offsetof(T, Tid), offsetof(T, State),
        offsetof(T, Top), offsetof(T, Callbacks), offsetof(T, LastRelease),
        offsetof(T, ShadowHead), offsetof(T, Prev), offsetof(T, Next));
    WASMEDGE_LAYOUT(GC::ShadowFrame, offsetof(T, Prev), offsetof(T, Count),
                    offsetof(T, Slots));
    WASMEDGE_LAYOUT(GC::Controller::WorkerPool, offsetof(T, Signals),
                    offsetof(T, Threads));
    WASMEDGE_LAYOUT(
        GC::Allocator, offsetof(T, TestHooks), offsetof(T, GateMtx),
        offsetof(T, GateOwner), offsetof(T, WorkCV), offsetof(T, QuietCV),
        offsetof(T, Word), offsetof(T, GrayHead), offsetof(T, GrayNodes),
        offsetof(T, DeferredHead), offsetof(T, RetiringHead),
        offsetof(T, ActiveTracers), offsetof(T, PendingEdges),
        offsetof(T, MarkColor), offsetof(T, DriverWanted), offsetof(T, Aborted),
        offsetof(T, Roots), offsetof(T, HostRoots), offsetof(T, ExceptionMtx),
        offsetof(T, Exceptions), offsetof(T, ContainerMtx),
        offsetof(T, ClaimCV), offsetof(T, Containers), offsetof(T, AllMtx),
        offsetof(T, AllHead), offsetof(T, Modules));
    WASMEDGE_LAYOUT(GC::ModuleRegistry, offsetof(T, Graph));
    WASMEDGE_LAYOUT(GC::ModuleRegistry::GraphT, offsetof(T, ReleaseMtx),
                    offsetof(T, ReleaseOwner), offsetof(T, Table),
                    offsetof(T, PendingHead), offsetof(T, NodeCount),
                    offsetof(T, PendingCount), offsetof(T, CohortHead),
                    offsetof(T, DeadHead), offsetof(T, UnseenCount),
                    offsetof(T, Epoch), offsetof(T, CycleActive));
    WASMEDGE_LAYOUT(GC::ModuleNode, offsetof(T, Word), offsetof(T, Generation),
                    offsetof(T, State), offsetof(T, Dead), offsetof(T, Mark),
                    offsetof(T, Index), offsetof(T, Holds),
                    offsetof(T, InCohort), offsetof(T, Unseen),
                    offsetof(T, Mod), offsetof(T, Mtx), offsetof(T, Providers),
                    offsetof(T, Containers), offsetof(T, PendingPrev),
                    offsetof(T, PendingNext), offsetof(T, NextEnded),
                    offsetof(T, Cascade), offsetof(T, NextGray),
                    offsetof(T, NextDead), offsetof(T, NextFree));
    WASMEDGE_LAYOUT(decltype(GC::ModuleNode::Word), T::kMaxPins);
    WASMEDGE_LAYOUT(decltype(GC::ModuleRegistry::GraphT::Table),
                    offsetof(T, Directory), offsetof(T, ChunkCount),
                    offsetof(T, NextUnused), offsetof(T, FreeList),
                    T::kChunkEntries, GC::ModuleId::kIndexCount,
                    GC::ModuleId::kMaxGeneration);
    WASMEDGE_LAYOUT(GC::ModuleNodeOwner, offsetof(T, Registry),
                    offsetof(T, Node));
    WASMEDGE_LAYOUT(GC::Allocator::Hooks, offsetof(T, PreCycle),
                    offsetof(T, TracerPause), offsetof(T, PreTerminationCAS),
                    offsetof(T, SweepPause), offsetof(T, PressureRetry));
    WASMEDGE_LAYOUT(GC::Allocator::HostRoot, offsetof(T, Producer),
                    offsetof(T, Offset), offsetof(T, Depth), offsetof(T, ByRef),
                    offsetof(T, ByProducer));
    WASMEDGE_LAYOUT(GC::Allocator::HostRoot::Links, offsetof(T, Prev),
                    offsetof(T, Next));
    WASMEDGE_LAYOUT(GC::Allocator::HostRootIndex, offsetof(T, ByRef),
                    offsetof(T, ByProducer), offsetof(T, Count),
                    offsetof(T, Released));
    WASMEDGE_LAYOUT(GC::Allocator::RootBlock, offsetof(T, Producer),
                    offsetof(T, Offsets), offsetof(T, Count),
                    offsetof(T, Spare), offsetof(T, Prev), offsetof(T, Next));
    WASMEDGE_LAYOUT(GC::Allocator::RootRegistry, offsetof(T, Mtx),
                    offsetof(T, Head));
    WASMEDGE_LAYOUT(GC::Allocator::WorkerSignals, offsetof(T, Started),
                    offsetof(T, Stop));
    WASMEDGE_LAYOUT(GC::ThreadRecord, offsetof(T, Locks),
                    offsetof(T, Producers), offsetof(T, Invocations),
                    offsetof(T, PendingExn), offsetof(T, LoadId),
                    offsetof(T, LockDepth), offsetof(T, LongLocks),
                    offsetof(T, ReadLocks), offsetof(T, Finalizers));
    WASMEDGE_LAYOUT(GC::LockDepthScope, offsetof(T, Lock), offsetof(T, Outer));
    WASMEDGE_LAYOUT(GC::ProducerScope, offsetof(T, Producer),
                    offsetof(T, Outer), offsetof(T, Locks),
                    offsetof(T, LockDepth), offsetof(T, LongLocks),
                    offsetof(T, Finalizers));
    WASMEDGE_LAYOUT(GC::DriverScope, offsetof(T, Tid), offsetof(T, Prev),
                    offsetof(T, Next));
    WASMEDGE_LAYOUT(GC::FrameSource, offsetof(T, List),
                    offsetof(T, ForEachModule));
    WASMEDGE_LAYOUT(GC::Registration, offsetof(T, Frames),
                    offsetof(T, PendingExn), offsetof(T, AuxRoots),
                    offsetof(T, CurrentExn), offsetof(T, SavedExn),
                    offsetof(T, Own), offsetof(T, Record), offsetof(T, Outer),
                    offsetof(T, Saved), offsetof(T, Callbacks));
    WASMEDGE_LAYOUT(GC::PendingExnRecord, offsetof(T, Tag),
                    offsetof(T, ExnOffset), offsetof(T, Payload),
                    offsetof(T, RefMap));
    WASMEDGE_LAYOUT(Runtime::ContainerRecord, offsetof(T, ThisContainer),
                    offsetof(T, ThisKind), offsetof(T, HoldsRefs),
                    offsetof(T, Scans), offsetof(T, Owner),
                    offsetof(T, EntryMtx), offsetof(T, OwnerNode),
                    offsetof(T, Alloc), offsetof(T, Claims),
                    offsetof(T, VisitSeq), offsetof(T, Prev), offsetof(T, Next),
                    offsetof(T, OwnerPrev), offsetof(T, OwnerNext));
    WASMEDGE_LAYOUT(Executor::StopState, offsetof(T, Flag),
                    offsetof(T, Reserved), offsetof(T, StartGeneration),
                    offsetof(T, Generation), offsetof(T, Owner));
    WASMEDGE_LAYOUT(Executor::Invocation, offsetof(T, Outer), offsetof(T, Own),
                    offsetof(T, Launched), offsetof(T, Task),
                    offsetof(T, State), offsetof(T, Scope), offsetof(T, Slot),
                    offsetof(T, Current));
    WASMEDGE_LAYOUT(Executor::Producer, offsetof(T, State));
    WASMEDGE_LAYOUT(Executor::Producer::SharedState, offsetof(T, LaunchMutex),
                    offsetof(T, LaunchCond), offsetof(T, AsyncCalls),
                    offsetof(T, Closing), offsetof(T, CleanupPending),
                    offsetof(T, Generation), offsetof(T, CleanupMutex),
                    offsetof(T, WaitMutex), offsetof(T, Waits));
    WASMEDGE_LAYOUT(Executor::Executor, offsetof(T, Conf), offsetof(T, Stat),
                    offsetof(T, Prod), offsetof(T, HostFuncHelper),
                    offsetof(T, LazyCompilationHandler));
    H = mixTypes<Configure, Statistics::Statistics, Fault>(H);
    WASMEDGE_LAYOUT(Runtime::StackManager, offsetof(T, ValueStack),
                    offsetof(T, FrameStack), offsetof(T, Reg),
                    offsetof(T, Running), Runtime::StackManager::IsChecked);
    WASMEDGE_LAYOUT(Executor::Executor::ExecutorContext,
                    offsetof(T, InstrCount), offsetof(T, CostTable),
                    offsetof(T, Gas), offsetof(T, GasLimit), offsetof(T, Stop),
                    offsetof(T, PendingExnTagAddr), offsetof(T, StackLimit),
                    offsetof(T, Heap), offsetof(T, ShadowHead),
                    offsetof(T, GCStopFlag));
    return H;
  }

  /// The component classes that a plugin passes or uses inline.
  static constexpr uint64_t getComponents(uint64_t H) noexcept {
    WASMEDGE_LAYOUT(
        Runtime::Instance::ComponentInstance, offsetof(T, CompName),
        offsetof(T, Parent), offsetof(T, Root), offsetof(T, Types),
        offsetof(T, CompInsts), offsetof(T, Comps), offsetof(T, FuncInsts),
        offsetof(T, Values), offsetof(T, CoreTypes), offsetof(T, CoreMods),
        offsetof(T, CoreModInsts), offsetof(T, CoreFuncInsts),
        offsetof(T, CoreTabInsts), offsetof(T, CoreMemInsts),
        offsetof(T, CoreGlobInsts), offsetof(T, CoreTagInsts),
        offsetof(T, HostResourceTags), offsetof(T, ExpTypes),
        offsetof(T, ExpCompInsts), offsetof(T, ExpComps),
        offsetof(T, ExpFuncInsts), offsetof(T, ExpValues),
        offsetof(T, ExpCoreMods), offsetof(T, OwnedComp),
        offsetof(T, OwnedTypes), offsetof(T, OwnedResourceTypes),
        offsetof(T, OwnedCompInsts), offsetof(T, OwnedFuncInsts),
        offsetof(T, OwnedCoreModInsts), offsetof(T, OwnedCoreFuncInsts),
        offsetof(T, Handles), offsetof(T, FreeSlots),
        offsetof(T, HostStreamHandles), offsetof(T, FreeHostStreamHandles),
        offsetof(T, MayLeave), offsetof(T, Backpressure),
        offsetof(T, NumWaitingToEnter), offsetof(T, ExclusiveThread),
        offsetof(T, Poisoned), offsetof(T, Threads), offsetof(T, FreeThreads),
        offsetof(T, LinkedStores), offsetof(T, Providers), offsetof(T, Life),
        offsetof(T, NextEnded), offsetof(T, Cascade), offsetof(T, Waiting),
        offsetof(T, EntryRoot), offsetof(T, Current), offsetof(T, EntryStores),
        offsetof(T, Instantiating), offsetof(T, EntryStop),
        offsetof(T, SchedulerStop), offsetof(T, EntryMutex), offsetof(T, Trap),
        offsetof(T, Terminating), offsetof(T, OwnedStreamInsts),
        offsetof(T, OwnedTasks), offsetof(T, OwnedThreads));
    WASMEDGE_LAYOUT(Runtime::Component::CallingFrame, offsetof(T, HostInst),
                    offsetof(T, Cancelled));
    WASMEDGE_LAYOUT(
        Runtime::Component::Task, offsetof(T, FuncType), offsetof(T, TypeInst),
        offsetof(T, FuncTypeAsync), offsetof(T, CoreFunc),
        offsetof(T, HostFunc), offsetof(T, Detached), offsetof(T, Opts),
        offsetof(T, OnStart), offsetof(T, OnResolve), offsetof(T, CallerTask),
        offsetof(T, GuestCaller), offsetof(T, Status),
        offsetof(T, SubtaskStatus), offsetof(T, ImplicitThread),
        offsetof(T, Threads), offsetof(T, NumDependents),
        offsetof(T, DeliveredCode), offsetof(T, CancelRequested),
        offsetof(T, SyncWaiter), offsetof(T, SetIdx), offsetof(T, NumBorrows),
        offsetof(T, Lenders), offsetof(T, Spawns));
    WASMEDGE_LAYOUT(
        Runtime::Component::Thread, offsetof(T, Wake), offsetof(T, Status),
        offsetof(T, Index), offsetof(T, Cancellable), offsetof(T, Storage),
        offsetof(T, ReadyFunc), offsetof(T, Deadline), offsetof(T, Interests),
        offsetof(T, WaitingSet), offsetof(T, StackThreads), offsetof(T, Pinned),
        offsetof(T, Mutex), offsetof(T, CondVar), offsetof(T, Holder),
        offsetof(T, NextThread), offsetof(T, Stop), offsetof(T, StackBody),
        offsetof(T, OSThread));
    WASMEDGE_LAYOUT(Runtime::Component::HostFunctionBase,
                    offsetof(T, DeclType));
    return H;
  }

  /// The synchronization classes of the standard library.
  static constexpr uint64_t getSync(uint64_t H) noexcept {
    return mixTypes<std::mutex, std::shared_mutex, std::condition_variable,
                    std::thread, std::thread::id, std::atomic<bool>,
                    std::atomic<uint8_t>, std::atomic<uint16_t>,
                    std::atomic<uint32_t>, std::atomic<uint64_t>,
                    std::atomic<void *>, std::atomic<std::thread::id>>(H);
  }

#undef WASMEDGE_LAYOUT

  static constexpr uint64_t get() noexcept {
    return getSync(getComponents(getCollector(
        getState(getInstances(getTypes(UINT64_C(0xcbf29ce484222325)))))));
  }
};

/// The layout digest of the including code.
static inline constexpr uint64_t getLayoutDigest() noexcept {
  return LayoutDigest::get();
}

namespace ABIProbe {
/// The offset of the second member shows the packing of structures.
struct Packing {
  char First;
  uint64_t Second;
};
/// The sizes of these pointers show the representation of member pointers.
class Unknown;
struct Single {};
/// The size shows the virtual base layout of the compiler.
struct Base {
  virtual ~Base() noexcept;
  virtual void call() noexcept;
  int First;
};
struct Derived : virtual Base {
  Derived() noexcept;
  ~Derived() noexcept override;
  void call() noexcept override;
  int Second;
};
} // namespace ABIProbe

/// The fingerprint of the including code for a stage and an ABI version of the
/// shared state.
static inline constexpr uint64_t makeABIFingerprint(uint32_t Stage,
                                                    uint32_t Version) noexcept {
  // Each group is a number for the variant and then the values of its macros.
  uint64_t Library[5] = {};
#if defined(_LIBCPP_VERSION)
  Library[0] = 1;
#if defined(_LIBCPP_ABI_VERSION)
  Library[1] = _LIBCPP_ABI_VERSION;
#endif
  // The value 0 adds only assertions.
#if defined(_LIBCPP_DEBUG) && (_LIBCPP_DEBUG + 0) != 0
  Library[2] = 1;
#endif
#elif defined(__GLIBCXX__)
  Library[0] = 2;
#if defined(_GLIBCXX_USE_CXX11_ABI)
  Library[1] = 1 + _GLIBCXX_USE_CXX11_ABI;
#endif
#if defined(_GLIBCXX_DEBUG)
  Library[2] = 1;
#endif
#if defined(_GLIBCXX_INLINE_VERSION)
  Library[3] = 1 + _GLIBCXX_INLINE_VERSION;
#endif
#elif defined(_MSC_VER)
  Library[0] = 3;
  Library[1] = _MSC_VER / 100;
#endif
#if defined(_ITERATOR_DEBUG_LEVEL)
  Library[4] = 1 + _ITERATOR_DEBUG_LEVEL;
#endif

  uint64_t Target[3] = {};
#if defined(__x86_64__) || defined(_M_X64)
  Target[0] = 1;
#elif defined(__i386__) || defined(_M_IX86)
  Target[0] = 2;
#elif defined(__aarch64__) || defined(_M_ARM64)
  Target[0] = 3;
#elif defined(__arm__) || defined(_M_ARM)
  Target[0] = 4;
#elif defined(__riscv)
  Target[0] = 5;
#elif defined(__s390x__)
  Target[0] = 6;
#elif defined(__powerpc64__)
  Target[0] = 7;
#elif defined(__loongarch__)
  Target[0] = 8;
#endif
#if defined(_WIN32)
  Target[1] = 1;
#elif defined(__APPLE__)
  Target[1] = 2;
#endif
#if defined(__ARM_PCS_VFP) || defined(__riscv_float_abi_double) ||             \
    defined(__loongarch_double_float)
  Target[2] = 1;
#endif

  uint64_t Compiler[4] = {};
#if defined(__clang__)
  Compiler[0] = 1;
#elif defined(__GNUC__)
  Compiler[0] = 2;
#elif defined(_MSC_VER)
  Compiler[0] = 3;
#endif
#if defined(__cpp_rtti) || defined(_CPPRTTI)
  Compiler[1] = 1;
#endif
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
  Compiler[2] = 1;
#endif
  // The compiled code and the instances of modules depend on it.
  Compiler[3] = WASMEDGE_ALLOCATOR_IS_STABLE;

  uint64_t Hash = LayoutDigest::mix(getLayoutDigest(), {Stage, Version});
  for (const uint64_t Value : Library) {
    Hash = LayoutDigest::mix(Hash, {Value});
  }
  for (const uint64_t Value : Target) {
    Hash = LayoutDigest::mix(Hash, {Value});
  }
  for (const uint64_t Value : Compiler) {
    Hash = LayoutDigest::mix(Hash, {Value});
  }
  return LayoutDigest::mix(Hash,
                           {sizeof(void *), offsetof(ABIProbe::Packing, Second),
                            sizeof(void (ABIProbe::Unknown::*)()),
                            sizeof(void (ABIProbe::Single::*)()),
                            sizeof(int ABIProbe::Unknown::*),
                            sizeof(ABIProbe::Base), sizeof(ABIProbe::Derived)});
}

/// The fingerprint of the including code. Runtime copies with another value
/// share nothing.
static inline constexpr uint64_t getABIFingerprint() noexcept {
  return makeABIFingerprint(SharedStateStage, SharedABIVersion);
}

} // namespace WasmEdge

#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(pop)
#else
#pragma GCC diagnostic pop
#endif
