// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "common/expected.h"
#include "core/inference.h"
#include "core/tooltypes.h"
#include "experimental/expected.hpp"
#include "options/options.h"
#include "system/wake.h"
#include "tools/catalog.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace WasmEdge {
namespace Agent {

class ToolStore;
class ToolRegistry;

/// The state that a worker, the timer and the caller share. Its mutex guards
/// the live store, so a store is stopped only while it exists.
class PendingBase {
public:
  PendingBase(const PendingBase &) = delete;
  PendingBase &operator=(const PendingBase &) = delete;
  virtual ~PendingBase() noexcept = default;

  /// Readable when the result is ready.
  uint64_t readyHandle() const noexcept;
  bool done() const noexcept { return Ready.load(std::memory_order_acquire); }
  /// Stops the store. The result becomes cancelled unless it is ready.
  void cancel() noexcept;

protected:
  enum class Reason : uint8_t { Cancelled, TimedOut };
  explicit PendingBase(std::optional<WakeSource> Wake) noexcept
      : Wake(std::move(Wake)) {}
  /// Sets the result of Why; the mutex is held and no result is set.
  virtual void fail(Reason Why, bool Started) noexcept = 0;
  /// Marks the result set and signals; the mutex is held.
  void markReady() noexcept;
  /// Runs the ready callback once the mutex is released.
  void afterReady() noexcept;

  mutable std::mutex Mutex;

private:
  friend class ToolRegistry;
  void stop(Reason Why) noexcept;
  /// False when a stop came first; then the caller drops Store.
  bool attach(ToolStore &Store) noexcept;
  /// Marks the call started before execute; false when a stop came first.
  bool begin() noexcept;
  void detach() noexcept;
  /// True when a stop came; the worker gives up.
  bool stopping() const noexcept;
  void wait() const noexcept;

  std::optional<WakeSource> Wake;
  mutable std::condition_variable ReadyCv;
  std::atomic<bool> Ready = false;
  ToolStore *Live = nullptr;
  bool Started = false;
  bool Stopping = false;
  std::chrono::steady_clock::time_point Due;
  /// Set before the job starts; runs on the thread that sets the result.
  std::function<void(PendingBase &)> OnReady;
  std::vector<std::weak_ptr<PendingBase>> Children;
};

template <typename T> class Pending final : public PendingBase {
public:
  /// Only after done().
  T take();

private:
  friend class ToolRegistry;
  using Fallback = std::function<T(Reason, bool Started)>;
  Pending(std::optional<WakeSource> Wake, Fallback Fail) noexcept
      : PendingBase(std::move(Wake)), Fail(std::move(Fail)) {}
  void fail(Reason Why, bool Started) noexcept override;
  /// False when a result is set already.
  bool set(T &&Value) noexcept;

  Fallback Fail;
  std::optional<T> Result;
};

using CallResult = Expected<ToolResponse, CallError>;
using ListResult = Expected<std::vector<OfferedTool>, ListError>;

class ToolRegistry {
public:
  static constexpr auto Deadline = std::chrono::seconds(60);
  static constexpr size_t ResponseCap = 64 * 1024;
  /// How long the destructor waits for the workers after it stops them.
  static constexpr auto JoinGrace = std::chrono::seconds(1);
  /// Loads the tools of Specs. The start code of each tool stops once
  /// StopHandle is readable or StartLimit passes, and then build fails.
  static cxx20::expected<std::unique_ptr<ToolRegistry>, std::string>
  build(const std::vector<ToolSpec> &Specs, uint64_t StopHandle = UINT64_MAX,
        std::chrono::milliseconds StartLimit = Deadline);
  /// Tools that loadTool gave and nameTools named.
  static std::unique_ptr<ToolRegistry> build(std::vector<LoadedTool> Tools);

  ToolRegistry(const ToolRegistry &) = delete;
  ToolRegistry &operator=(const ToolRegistry &) = delete;
  /// Stops live stores, then joins the workers. A worker that is still in a
  /// host call after JoinGrace is detached; it owns what it uses.
  ~ToolRegistry();

  /// How many workers the destructors of all registries detached. While one
  /// runs, the process must not run its static destructors.
  static size_t detachedWorkers() noexcept;
  /// How many workers still run although the deadline of their job passed.
  size_t overdueWorkers() const noexcept;

  /// For tests: a shorter deadline.
  void setDeadline(std::chrono::milliseconds Value) noexcept;
  std::shared_ptr<Pending<ListResult>> startList();
  std::shared_ptr<Pending<CallResult>> startCall(ToolCall Call);

private:
  struct State;
  explicit ToolRegistry(std::shared_ptr<State> Shared) noexcept;

  std::shared_ptr<State> Shared;
};

} // namespace Agent
} // namespace WasmEdge
