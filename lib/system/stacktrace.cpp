// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "system/stacktrace.h"
#include "common/spdlog.h"

#include "runtime/instance/module.h"
#include "runtime/sharedstate.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <unordered_map>
#include <vector>

#if WASMEDGE_OS_WINDOWS
#include "system/winapi.h"
#elif WASMEDGE_OS_LINUX
#include <pthread.h>
#include <unwind.h>
#elif WASMEDGE_OS_MACOS
#include <execinfo.h>
#include <limits>
#include <pthread.h>
#include <unwind.h>
#endif

namespace WasmEdge {

namespace {

// Start of the function that holds Address, or 0 if the unwinder knows no
// function there.
uintptr_t getFunctionStart([[maybe_unused]] uintptr_t Address) noexcept {
#if (WASMEDGE_OS_LINUX && !defined(__ARM_EABI__)) || WASMEDGE_OS_MACOS
  return reinterpret_cast<uintptr_t>(
      _Unwind_FindEnclosingFunction(reinterpret_cast<void *>(Address)));
#else
  return 0;
#endif
}

} // namespace

Span<void *const> stackTrace(Span<void *> Buffer) noexcept {
#if WASMEDGE_OS_WINDOWS
  struct DbgHelp {
    DbgHelp() noexcept : Process(winapi::GetCurrentProcess()) {
      winapi::SymSetOptions(winapi::SYMOPT_DEFERRED_LOADS_);
      winapi::SymInitializeW(Process, nullptr, true);
      SelfBase = winapi::SymGetModuleBase64(
          Process, reinterpret_cast<winapi::DWORD64_>(&stackTrace));
      NtDllBase = winapi::SymGetModuleBase64(
          Process, reinterpret_cast<winapi::DWORD64_>(
                       &winapi::RtlCaptureStackBackTrace));
      Kernel32Base = winapi::SymGetModuleBase64(
          Process, reinterpret_cast<winapi::DWORD64_>(&winapi::CloseHandle));
    }
    ~DbgHelp() noexcept { winapi::SymCleanup(Process); }
    void refresh() noexcept { winapi::SymRefreshModuleList(Process); }
    winapi::HANDLE_ Process;
    winapi::DWORD64_ SelfBase, NtDllBase, Kernel32Base;
  };
  static DbgHelp Helper;
  Helper.refresh();
  auto Depth = static_cast<size_t>(winapi::RtlCaptureStackBackTrace(
      1u, static_cast<winapi::ULONG_>(Buffer.size()), Buffer.data(), nullptr));
  size_t NewDepth = 0;
  for (size_t I = 0; I < Depth; ++I) {
    auto Base = winapi::SymGetModuleBase64(
        Helper.Process, reinterpret_cast<winapi::DWORD64_>(Buffer[I]));
    if (Base == 0 || (Base != Helper.SelfBase && Base != Helper.NtDllBase &&
                      Base != Helper.Kernel32Base)) {
      Buffer[NewDepth++] = Buffer[I];
    }
  }
  return Buffer.first(static_cast<size_t>(NewDepth));
#elif WASMEDGE_OS_LINUX
  struct BacktraceState {
    Span<void *> Buffer;
    size_t Index;
  };
  BacktraceState State{Buffer, 0};
  _Unwind_Backtrace(
      [](struct _Unwind_Context *Ctx, void *Arg) noexcept {
        auto &BTState = *static_cast<BacktraceState *>(Arg);
        if (BTState.Index >= BTState.Buffer.size()) {
          return _URC_END_OF_STACK;
        }
        BTState.Buffer[BTState.Index++] =
            reinterpret_cast<void *>(_Unwind_GetIP(Ctx));
        return _URC_NO_REASON;
      },
      &State);
  return Buffer.first(State.Index);
#elif WASMEDGE_OS_MACOS
  const auto Capacity =
      std::min<size_t>(Buffer.size(), std::numeric_limits<int>::max());
  const int Depth = backtrace(Buffer.data(), static_cast<int>(Capacity));
  return Buffer.first(Depth);
#endif
}

std::pair<uintptr_t, uintptr_t> getThreadStackBounds() noexcept {
#if WASMEDGE_OS_WINDOWS
#if NTDDI_VERSION >= NTDDI_WIN8
  winapi::ULONG_PTR_ Low = 0;
  winapi::ULONG_PTR_ High = 0;
  winapi::GetCurrentThreadStackLimits(&Low, &High);
  return {Low, High};
#else
  return {0, 0};
#endif
#elif WASMEDGE_OS_LINUX
  // pthread_getattr_np scans /proc/self/maps for the main thread, so query it
  // once per thread.
  thread_local const std::pair<uintptr_t, uintptr_t> Bounds = []() noexcept {
    pthread_attr_t Attr;
    if (pthread_getattr_np(pthread_self(), &Attr) != 0) {
      return std::pair<uintptr_t, uintptr_t>{0, 0};
    }
    void *Addr = nullptr;
    size_t Size = 0;
    const bool HasStack = pthread_attr_getstack(&Attr, &Addr, &Size) == 0;
    pthread_attr_destroy(&Attr);
    if (!HasStack) {
      return std::pair<uintptr_t, uintptr_t>{0, 0};
    }
    const auto Low = reinterpret_cast<uintptr_t>(Addr);
    return std::pair<uintptr_t, uintptr_t>{Low, Low + Size};
  }();
  return Bounds;
#elif WASMEDGE_OS_MACOS
  const pthread_t Self = pthread_self();
  const auto High = reinterpret_cast<uintptr_t>(pthread_get_stackaddr_np(Self));
  return {High - pthread_get_stacksize_np(Self), High};
#endif
}

Span<const StackTraceEntry>
interpreterStackTrace(const Runtime::StackManager &StackMgr,
                      Span<StackTraceEntry> Buffer) noexcept {
  size_t Index = 0;
  std::unordered_map<const Runtime::Instance::ModuleInstance *,
                     std::map<AST::Instruction, int64_t>>
      Cache;
  const auto Frames = StackMgr.getFramesSpan();
  for (size_t I = 1; I < Frames.size(); ++I) {
    // A native-entry frame carries the null position instead of a return
    // address in the caller, so it resolves against no module.
    if (Frames[I].NativeEntry) {
      continue;
    }
    const auto *Module = Frames[I - 1].Module;
    if (Module == nullptr) {
      continue;
    }
    auto [CacheIter, Inserted] = Cache.try_emplace(Module);
    auto &Funcs = CacheIter->second;
    if (Inserted) {
      const auto FuncInsts = Module->getFunctionInstances();
      for (size_t J = 0; J < FuncInsts.size(); ++J) {
        const auto &Func = FuncInsts[J];
        if (Func && Func->isWasmFunction()) {
          const auto &Instrs = Func->getInstrs();
          // A function begin wins over the end mark of the function it abuts.
          Funcs.emplace(Instrs.end(), INT64_C(-1));
          Funcs.insert_or_assign(Instrs.begin(), static_cast<int64_t>(J));
        }
      }
    }
    auto Entry = Frames[I].From;
    auto Iter = Funcs.lower_bound(Entry);
    if ((Iter == Funcs.end() || Iter->first > Entry) && Iter != Funcs.begin()) {
      --Iter;
    }
    if (Iter != Funcs.end() && Iter->first <= Entry &&
        Iter->second >= INT64_C(0) && Index < Buffer.size()) {
      Buffer[Index++] =
          StackTraceEntry{Module, static_cast<uint32_t>(Iter->second)};
    }
  }
  return Buffer.first(Index);
}

Span<const StackTraceEntry>
compiledStackTrace(const Runtime::StackManager &StackMgr,
                   const DiagnosticBuffer &Diagnostics,
                   Span<StackTraceEntry> Buffer) noexcept {
  size_t Index = 0;
  const uintptr_t PC = Diagnostics.PC;
  if (PC != 0 && Index < Buffer.size()) {
    // Known limitation: two instances of the same compiled module share their
    // code addresses, so the first instance on the stack gets a trap of either.
    const auto Range = Runtime::getSharedState().CodeRanges.find(PC);
    const uintptr_t Low = Range.first;
    const uintptr_t High = Range.second;
    // A helper of the compiled code is no function of a module, so its start
    // matches no symbol. If the start is unknown, the closest symbol below the
    // program counter gives the name.
    const uintptr_t Holder = High != 0 ? getFunctionStart(PC) : 0;
    StackTraceEntry Entry{nullptr, 0};
    uintptr_t Best = 0;
    const auto Consider = [&](uintptr_t Start, StackTraceEntry Found) {
      if (Holder != 0 ? Start == Holder
                      : Low <= Start && Start <= PC && Start >= Best) {
        Best = Start;
        Entry = Found;
      }
    };
    std::vector<const Runtime::Instance::ModuleInstance *> Seen;
    for (const auto &Frame : StackMgr.getFramesSpan()) {
      const auto *Module = Frame.Module;
      if (High == 0 || Module == nullptr ||
          std::find(Seen.begin(), Seen.end(), Module) != Seen.end()) {
        continue;
      }
      Seen.push_back(Module);
      const auto FuncInsts = Module->getFunctionInstances();
      for (size_t I = 0; I < FuncInsts.size(); ++I) {
        const auto *Func = FuncInsts[I];
        const auto *Code = Func ? Func->loadCompiled() : nullptr;
        if (Code == nullptr || Func->getModule() != Module) {
          continue;
        }
        // The wrapper of a function ends the code of the function before it.
        Consider(
            reinterpret_cast<uintptr_t>(Func->getFuncType().getSymbol().get()),
            StackTraceEntry{nullptr, 0});
        Consider(reinterpret_cast<uintptr_t>(Code),
                 StackTraceEntry{Module, static_cast<uint32_t>(I)});
      }
    }
    Buffer[Index++] = Entry;
  }
  const uint32_t Count = std::min(Diagnostics.Count, kMaxDiagnosticRecords);
  for (uint32_t I = 0; I < Count && Index < Buffer.size(); ++I) {
    Buffer[Index++] = StackTraceEntry{nullptr, 0};
  }
  return Buffer.first(Index);
}

} // namespace WasmEdge
