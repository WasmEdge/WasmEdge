// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/plugins/unittest/runtimecopy.h - Runtime copies -----===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the operations that the attach tests run in the runtime
/// of the test and in that of a library with its own copy.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "ast/type.h"
#include "common/abi_fingerprint.h"
#include "common/configure.h"
#include "common/errcode.h"
#include "common/executable.h"
#include "common/filesystem.h"
#include "common/symbol.h"
#include "common/types.h"
#include "executor/executor.h"
#include "gc/controller.h"
#include "loader/loader.h"
#include "runtime/callingframe.h"
#include "runtime/hostfunc.h"
#include "runtime/instance/function.h"
#include "runtime/instance/module.h"
#include "runtime/refheap.h"
#include "runtime/refslot.h"
#include "runtime/sharedstate.h"
#include "runtime/storemgr.h"
#include "runtime/typetable.h"
#include "system/fault.h"
#include "validator/validator.h"

#include "../../common/gcaccess.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <thread>
#include <vector>

namespace WasmEdge {
namespace RuntimeCopyTest {

/// An executor of one runtime copy with functions that call the test.
class Guest;
/// An instance of a compiled file in one runtime copy.
class FileGuest;

/// A function of the test and its argument.
struct Callback {
  void (*Func)(void *) = nullptr;
  void *Data = nullptr;
};

/// The operations of one runtime copy. A reference crosses as its word.
struct RuntimeOps {
  uint32_t (*Attach)(const void *Envelope) noexcept;
  const void *(*GetBoundState)() noexcept;
  uint64_t (*GetFingerprint)() noexcept;
  AllocationDomain (*GetDomain)() noexcept;
  /// The global objects that the copy uses. The heap is null if the copy
  /// cannot create it.
  const void *(*GetHeap)() noexcept;
  const void *(*GetTypes)() noexcept;
  const void *(*GetThread)() noexcept;
  uint32_t (*GetLockDepth)() noexcept;
  /// Call `F` while the calling thread has a registered stack.
  void (*RunRegistered)(void (*F)(void *), void *Data);
  /// Canonical id of the type of a node.
  uint32_t (*GetNodeType)();
  /// New node (struct (field (mut i32)) (field (mut anyref))), or 0.
  uint64_t (*NewNode)(uint32_t Value, uint64_t Next);
  uint32_t (*GetValue)(uint64_t Node);
  uint64_t (*GetNext)(uint64_t Node);
  /// Reference to the box of `Host`.
  uint64_t (*MakeExtern)(const void *Host) noexcept;
  /// Store `Rounds` new nodes with the value `Tag` in the reference field of
  /// `Node`, and read the field after each store. Returns the number of reads
  /// that gave no node, or a value other than `Tag` and `Other`.
  uint32_t (*RaceField)(uint64_t Node, uint32_t Tag, uint32_t Other,
                        uint32_t Rounds);
  /// Innermost invocation of the calling thread, or null.
  const Executor::Invocation *(*GetInvocation)() noexcept;
  Guest *(*NewGuest)();
  void (*DeleteGuest)(Guest *G);
  /// Call an interpreted function, which calls `First` and then `Second`.
  /// Returns the error code, or 0.
  uint32_t (*RunGuest)(Guest *G, Callback First, Callback Second);
  /// Call a function with the interface of compiled code, which calls `Body`.
  /// The executor recovers from a fault in it. Returns the error code, or 0.
  uint32_t (*RunCompiled)(Guest *G, Callback Body);
  /// Go back to the innermost call of compiled code of this copy, as the signal
  /// handler does.
  void (*EmitFault)();
  /// Stop the executor of `G`. Gives whether a new call of `G` still runs to
  /// its end.
  bool (*OutlivesStop)(Guest *G);
  /// Start the workers of the collector.
  bool (*StartWorkers)() noexcept;
  /// Whether the collector runs its workers.
  bool (*HasWorkers)() noexcept;
  /// Load the compiled file `Path` in AOT mode and instantiate it. Its import
  /// "host" "call" calls `Call`. Sets `Error` to the error code, or 0.
  FileGuest *(*NewFileGuest)(const char *Path, Callback Call, uint32_t *Error);
  void (*DeleteFileGuest)(FileGuest *F);
  /// The export `Name` of `F`, or null.
  const void *(*FindFunc)(FileGuest *F, const char *Name);
  /// Call `Func`, a function of any copy without parameters, with the executor
  /// of `F`. Returns the error code, or 0.
  uint32_t (*InvokeFunc)(FileGuest *F, const void *Func);
  /// Stop the executor of `F`.
  void (*StopFileGuest)(FileGuest *F);
  /// Call an interpreted function that calls a host function. The host function
  /// calls `First`, makes a node with the value `NodeValue` in the running
  /// state and writes it as its result root, and then calls `Second`. The
  /// function reads the value of the node into `*Value`. Returns the error
  /// code, or 0.
  uint32_t (*RunResult)(Callback First, uint32_t NodeValue, Callback Second,
                        uint32_t *Value);
  /// Start the workers, and let one of them hold a cycle at its sweep until the
  /// process ends. Returns whether a worker holds it.
  bool (*HoldCycle)() noexcept;
};

class Guest {
public:
  Guest() {
    // (module
    //   (import "host" "first" (func $first))
    //   (import "host" "second" (func $second))
    //   (func (export "run") (call $first) (call $second)))
    static constexpr std::array<Byte, 67> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
        0x00, 0x00, 0x02, 0x1c, 0x02, 0x04, 0x68, 0x6f, 0x73, 0x74, 0x05, 0x66,
        0x69, 0x72, 0x73, 0x74, 0x00, 0x00, 0x04, 0x68, 0x6f, 0x73, 0x74, 0x06,
        0x73, 0x65, 0x63, 0x6f, 0x6e, 0x64, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00,
        0x07, 0x07, 0x01, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x02, 0x0a, 0x08, 0x01,
        0x06, 0x00, 0x10, 0x00, 0x10, 0x01, 0x0b};
    const Configure Conf;
    Host.addHostFunc("first", std::make_unique<HostCall>(First));
    Host.addHostFunc("second", std::make_unique<HostCall>(Second));
    auto Mod = Loader::Loader(Conf).parseModule(Wasm);
    if (Mod && Validator::Validator(Conf).validate(**Mod) &&
        Ex.registerModule(Store, Host)) {
      if (auto Inst = Ex.instantiateModule(Store, **Mod)) {
        Module = std::move(*Inst);
      }
    }
    Type.setSymbol(Symbol<Executable::Wrapper>(&callBody));
    if (auto Func = Runtime::Instance::FunctionInstance::create(
            &Host, 0U, Type, Symbol<void>(&Body))) {
      Compiled = std::move(*Func);
    }
  }

  bool isValid() const noexcept { return Module && Compiled; }

  uint32_t run(Callback NewFirst, Callback NewSecond) {
    First = NewFirst;
    Second = NewSecond;
    return invoke(Module->findFuncExports("run"));
  }
  uint32_t runCompiled(Callback NewBody) {
    Body = NewBody;
    return invoke(Compiled.get());
  }
  bool outlivesStop() {
    Ex.stop();
    return run({}, {}) == 0;
  }

private:
  class HostCall : public Runtime::HostFunction<HostCall> {
  public:
    explicit HostCall(const Callback &C) noexcept : Call(C) {}
    Expect<void> body(const Runtime::CallingFrame &) {
      if (Call.Func != nullptr) {
        Call.Func(Call.Data);
      }
      return {};
    }

  private:
    const Callback &Call;
  };

  static void callBody(void *, void *, void *Function, const ValVariant *,
                       ValVariant *) {
    const auto Call = *static_cast<const Callback *>(Function);
    Call.Func(Call.Data);
  }

  uint32_t invoke(const Runtime::Instance::FunctionInstance *Func) {
    const auto Res = Ex.invoke(Func, {}, {});
    return Res ? 0 : static_cast<uint32_t>(Res.error().getEnum());
  }

  Callback First, Second, Body;
  AST::FunctionType Type;
  Executor::Executor Ex{Configure()};
  Runtime::StoreManager Store;
  Runtime::Instance::ModuleInstance Host{"host"};
  std::unique_ptr<Runtime::Instance::ModuleInstance> Module;
  Runtime::UniqueHeapPtr<Runtime::Instance::FunctionInstance> Compiled;
};

class FileGuest {
public:
  FileGuest(const char *Path, Callback NewCall) : Call(NewCall) {
    Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
    Host.addHostFunc("call", std::make_unique<HostCall>(Call));
    Loader::Loader Load(Conf, &Executor::Executor::Intrinsics);
    auto Mod = Load.parseModule(u8path(Path));
    if (!Mod) {
      Error = static_cast<uint32_t>(Mod.error().getEnum());
      return;
    }
    AST = std::move(*Mod);
    if (auto Res = Validator::Validator(Conf).validate(*AST); !Res) {
      Error = static_cast<uint32_t>(Res.error().getEnum());
      return;
    }
    if (auto Res = Ex.registerModule(Store, Host); !Res) {
      Error = static_cast<uint32_t>(Res.error().getEnum());
      return;
    }
    if (auto Inst = Ex.instantiateModule(Store, *AST)) {
      Module = std::move(*Inst);
    } else {
      Error = static_cast<uint32_t>(Inst.error().getEnum());
    }
  }

  uint32_t getError() const noexcept { return Error; }

  const Runtime::Instance::FunctionInstance *find(const char *Name) const {
    return Module->findFuncExports(Name);
  }

  uint32_t invoke(const Runtime::Instance::FunctionInstance *Func) {
    const auto Res = Ex.invoke(Func, {}, {});
    return Res ? 0 : static_cast<uint32_t>(Res.error().getEnum());
  }

  void stop() noexcept { Ex.stop(); }

private:
  class HostCall : public Runtime::HostFunction<HostCall> {
  public:
    explicit HostCall(const Callback &C) noexcept : Call(C) {}
    Expect<void> body(const Runtime::CallingFrame &) {
      if (Call.Func != nullptr) {
        Call.Func(Call.Data);
      }
      return {};
    }

  private:
    const Callback &Call;
  };

  Callback Call;
  Configure Conf;
  Executor::Executor Ex{Conf};
  Runtime::StoreManager Store;
  Runtime::Instance::ModuleInstance Host{"host"};
  std::unique_ptr<AST::Module> AST;
  std::unique_ptr<Runtime::Instance::ModuleInstance> Module;
  uint32_t Error = 0;
};

/// An executor with a function that returns the value of the node that a host
/// function makes.
class ResultGuest {
public:
  ResultGuest(Callback NewFirst, uint32_t NewNodeValue, Callback NewSecond)
      : First(NewFirst), Second(NewSecond), NodeValue(NewNodeValue) {
    // (module
    //   (type $Node (struct (field (mut i32)) (field (mut anyref))))
    //   (import "host" "make" (func $make (result anyref)))
    //   (func (export "result") (result i32)
    //     (struct.get $Node 0 (ref.cast (ref $Node) (call $make)))))
    const std::array<Byte, 71> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0f, 0x03, 0x5f,
        0x02, 0x7f, 0x01, 0x6e, 0x01, 0x60, 0x00, 0x01, 0x6e, 0x60, 0x00, 0x01,
        0x7f, 0x02, 0x0d, 0x01, 0x04, 0x68, 0x6f, 0x73, 0x74, 0x04, 0x6d, 0x61,
        0x6b, 0x65, 0x00, 0x01, 0x03, 0x02, 0x01, 0x02, 0x07, 0x0a, 0x01, 0x06,
        0x72, 0x65, 0x73, 0x75, 0x6c, 0x74, 0x00, 0x01, 0x0a, 0x0d, 0x01, 0x0b,
        0x00, 0x10, 0x00, 0xfb, 0x16, 0x00, 0xfb, 0x02, 0x00, 0x00, 0x0b};
    const Configure Conf;
    Host.addHostFunc("make", std::make_unique<Make>(*this));
    auto Mod = Loader::Loader(Conf).parseModule(Wasm);
    if (Mod && Validator::Validator(Conf).validate(**Mod) &&
        Ex.registerModule(Store, Host)) {
      if (auto Inst = Ex.instantiateModule(Store, **Mod)) {
        Module = std::move(*Inst);
      }
    }
  }

  uint32_t run(uint32_t *Value) {
    if (!Module) {
      return static_cast<uint32_t>(ErrCode::Value::ModuleNameConflict);
    }
    const auto Res = Ex.invoke(Module->findFuncExports("result"), {}, {});
    if (!Res) {
      return static_cast<uint32_t>(Res.error().getEnum());
    }
    *Value = (*Res)[0].first.get<uint32_t>();
    return 0;
  }

private:
  class Make : public Runtime::HostFunctionBase {
  public:
    explicit Make(ResultGuest &G) : HostFunctionBase(0), Guest(G) {
      DefType.getCompositeType().getFuncType().getReturnTypes() = {
          ValType(TypeCode::RefNull, TypeCode::AnyRef)};
    }
    Expect<void> run(const Runtime::CallingFrame &Frame, Span<const ValVariant>,
                     Span<ValVariant>) override;

  private:
    ResultGuest &Guest;
  };

  Callback First, Second;
  uint32_t NodeValue;
  Executor::Executor Ex{Configure()};
  Runtime::StoreManager Store;
  Runtime::Instance::ModuleInstance Host{"host"};
  std::unique_ptr<Runtime::Instance::ModuleInstance> Module;
};

namespace Detail {

inline GC::Controller &getController() {
  return *Runtime::RefHeap::getGlobal()->getController();
}

inline uint32_t getNodeType() {
  AST::SubType Type;
  Type.getCompositeType().setStructType(
      {{ValType(TypeCode::I32), ValMut::Var},
       {ValType(TypeCode::RefNull, TypeCode::AnyRef), ValMut::Var}});
  const AST::SubType *const Group[] = {&Type};
  return Runtime::CanonicalTypeTable::getGlobal()
      .registerRecGroup(Group, 0, {})
      .value_or(0);
}

inline uint8_t *getPayload(uint64_t Node) {
  return reinterpret_cast<uint8_t *>(
             Runtime::RefHeap::getGlobal()->getHeader(Node)) +
         sizeof(Runtime::HeapHeader);
}
inline uint64_t *getNextSlot(uint64_t Node) {
  return reinterpret_cast<uint64_t *>(getPayload(Node) + sizeof(uint64_t));
}

inline uint64_t newNode(uint32_t Value, uint64_t Next) {
  auto &Alloc = getController().getAllocator();
  auto Slot = Alloc.reserve(Runtime::HeapKind::Struct, getNodeType(), 0,
                            2 * sizeof(uint64_t));
  if (!Slot) {
    return 0;
  }
  uint8_t *const Payload =
      Slot->getDataView().Slot + sizeof(Runtime::HeapHeader);
  std::memcpy(Payload, &Value, sizeof(Value));
  new (Payload + sizeof(uint64_t)) uint64_t(Next);
  return Alloc.publish(std::move(*Slot)).getOffset();
}

inline uint32_t getValue(uint64_t Node) {
  uint32_t Value;
  std::memcpy(&Value, getPayload(Node), sizeof(Value));
  return Value;
}

inline void runRegistered(void (*F)(void *), void *Data) {
  std::vector<ValVariant> Stack;
  const auto Reg = getController().registerStack(Stack);
  F(Data);
}

inline uint32_t raceField(uint64_t Node, uint32_t Tag, uint32_t Other,
                          uint32_t Rounds) {
  std::vector<ValVariant> Stack;
  auto &Ctrl = getController();
  const auto Reg = Ctrl.registerStack(Stack);
  auto &Heap = *Runtime::RefHeap::getGlobal();
  const uint32_t TypeId = getNodeType();
  uint32_t Wrong = 0;
  for (uint32_t I = 0; I < Rounds; ++I) {
    RefVariant New;
    *Runtime::RefSlot::word(New) = newNode(Tag, 0);
    Ctrl.getAllocator().storeRef(getNextSlot(Node), New);
    const auto Got = Runtime::RefSlot::loadAcquire(getNextSlot(Node));
    const auto *Header = Got != 0 ? Heap.getHeader(Got) : nullptr;
    if (Header == nullptr || Header->Kind != Runtime::HeapKind::Struct ||
        Header->TypeId != TypeId ||
        (getValue(Got) != Tag && getValue(Got) != Other)) {
      ++Wrong;
    }
    Ctrl.gcSafepoint();
  }
  return Wrong;
}

} // namespace Detail

inline Expect<void> ResultGuest::Make::run(const Runtime::CallingFrame &Frame,
                                           Span<const ValVariant>,
                                           Span<ValVariant>) {
  Guest.First.Func(Guest.First.Data);
  Expect<void> Res;
  {
    std::vector<ValVariant> Stack;
    const auto Reg = Detail::getController().registerStack(Stack);
    RefVariant Ref;
    *Runtime::RefSlot::word(Ref) = Detail::newNode(Guest.NodeValue, 0);
    Res = Frame.writeResultRoot(0, Ref);
  }
  Guest.Second.Func(Guest.Second.Data);
  return Res;
}

/// The operations of the runtime that the including code links.
inline const RuntimeOps &getRuntimeOps() noexcept {
  static constexpr RuntimeOps Ops{
      [](const void *Envelope) noexcept {
        return wasmedge_plugin_runtime_attach_v1(Envelope);
      },
      []() noexcept { return Runtime::getBoundState(); },
      []() noexcept { return getABIFingerprint(); },
      []() noexcept { return getAllocationDomain(); },
      []() noexcept -> const void * { return Runtime::RefHeap::getGlobal(); },
      []() noexcept -> const void * {
        return &Runtime::CanonicalTypeTable::getGlobal();
      },
      []() noexcept -> const void * { return &GC::getThreadRecord(); },
      []() noexcept { return GC::Controller::getLockDepth(); },
      Detail::runRegistered,
      Detail::getNodeType,
      Detail::newNode,
      Detail::getValue,
      [](uint64_t Node) {
        return Runtime::RefSlot::loadAcquire(Detail::getNextSlot(Node));
      },
      [](const void *Host) noexcept {
        return RefVariant::makeExtern(Host).getOffset();
      },
      Detail::raceField,
      []() noexcept -> const Executor::Invocation * {
        return GC::getThreadRecord().Invocations;
      },
      []() -> Guest * {
        auto G = std::make_unique<Guest>();
        return G->isValid() ? G.release() : nullptr;
      },
      [](Guest *G) { delete G; },
      [](Guest *G, Callback First, Callback Second) {
        return G->run(First, Second);
      },
      [](Guest *G, Callback Body) { return G->runCompiled(Body); },
      []() { Fault::emitFault(ErrCode::Value::MemoryOutOfBounds); },
      [](Guest *G) { return G->outlivesStop(); },
      []() noexcept {
        return Detail::getController().tryStartWorkers(true).has_value();
      },
      []() noexcept {
        return Detail::getController().getWorkerState() ==
               GC::WorkerState::Running;
      },
      [](const char *Path, Callback Call, uint32_t *Error) -> FileGuest * {
        auto F = std::make_unique<FileGuest>(Path, Call);
        *Error = F->getError();
        return *Error == 0 ? F.release() : nullptr;
      },
      [](FileGuest *F) { delete F; },
      [](FileGuest *F, const char *Name) -> const void * {
        return F->find(Name);
      },
      [](FileGuest *F, const void *Func) {
        return F->invoke(
            static_cast<const Runtime::Instance::FunctionInstance *>(Func));
      },
      [](FileGuest *F) { F->stop(); },
      [](Callback First, uint32_t NodeValue, Callback Second, uint32_t *Value) {
        return ResultGuest(First, NodeValue, Second).run(Value);
      },
      []() noexcept {
        auto &C = Detail::getController();
        if (!C.tryStartWorkers(true)) {
          return false;
        }
        static std::atomic<bool> Held{false};
        GC::Allocator::Hooks H;
        H.SweepPause = [] {
          Held = true;
          while (true) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
          }
        };
        C.getAllocator().setHooks(std::move(H));
        GCAccess::runCycleOnWorker(C);
        while (!Held.load()) {
          std::this_thread::yield();
        }
        return true;
      },
  };
  return Ops;
}

} // namespace RuntimeCopyTest
} // namespace WasmEdge
