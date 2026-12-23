// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "runtime/component/thread.h"

#include "gc/controller.h"

#include <mutex>
#include <optional>

namespace WasmEdge {
namespace Runtime {
namespace Component {

void Thread::waitHolder(StackHolder Mine) noexcept {
  std::optional<GC::NativeScope> Native;
  GC::enterNative(Native);
  std::unique_lock<std::mutex> Lock(Mutex);
  CondVar.wait(Lock, [this, Mine]() { return Holder == Mine; });
}

void Thread::join() noexcept {
  std::optional<GC::NativeScope> Native;
  GC::enterNative(Native);
  OSThread.join();
}

} // namespace Component
} // namespace Runtime
} // namespace WasmEdge
