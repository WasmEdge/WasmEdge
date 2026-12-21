// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "experimental/expected.hpp"
#include "experimental/span.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

namespace WasmEdge {
namespace Agent {

struct JournalEnd {
  std::optional<uint64_t> Last; // nullopt: the journal has no entries
  friend bool operator==(const JournalEnd &, const JournalEnd &) noexcept;
};

struct SessionEntry {
  uint64_t Seq;
  std::string Author;
  uint64_t AtMs;
  std::string Kind;
  std::vector<uint8_t> Data;
};

struct NewEntry {
  std::string Kind;
  std::vector<uint8_t> Data;
};

struct SessionState {
  std::vector<uint8_t> Value;
  std::string Version;
  JournalEnd Through;
};

struct Snapshot {
  std::optional<SessionState> State;
  JournalEnd End;
};

struct StateCondition {
  std::optional<std::string> Version; // nullopt: no state exists
};

struct CommitOptions {
  std::optional<StateCondition> RequireState;
  std::optional<JournalEnd> RequireEnd;
  std::optional<std::string> CommitId;
};

struct Committed {
  JournalEnd End;
  std::optional<std::string> Version;
};

using CommitResult = std::variant<Committed, Snapshot>; // Snapshot: stale

enum class LimitScope { Entry, Session };

struct SessionError {
  enum class Kind { TooLarge, InvalidArgument, Unavailable } Code;
  std::string Message;
  LimitScope Scope = LimitScope::Entry; // TooLarge only
  uint64_t Limit = 0;                   // TooLarge only, in bytes
  std::optional<uint32_t> Index;        // TooLarge only, the oversized entry
};

template <typename T> using SessionResult = cxx20::expected<T, SessionError>;

enum class SessionChange { Appended, Cleared };

/// CRC-32 of the session log (IEEE 802.3, reflected, as zlib).
uint32_t logCrc32(cxx20::span<const uint8_t> Data) noexcept;

/// The store of one session, kept in an append-only log. Not thread-safe.
class SessionStore {
  struct Subscribers;

public:
  using Clock = std::function<uint64_t()>; // milliseconds since the epoch

  static cxx20::expected<std::unique_ptr<SessionStore>, std::string>
  open(const std::filesystem::path &SessionDir, std::string_view Name,
       std::string Author, bool Fresh, Clock Now = {});

  ~SessionStore() noexcept;
  SessionStore(const SessionStore &) = delete;
  SessionStore &operator=(const SessionStore &) = delete;

  Snapshot current() const;
  SessionResult<CommitResult> commit(std::vector<NewEntry> Entries,
                                     std::optional<std::vector<uint8_t>> State,
                                     CommitOptions Options);
  std::vector<SessionEntry> read(uint64_t Start, uint32_t Max) const;
  SessionResult<void> clear();

  /// Move-only. Unsubscribes in its destructor; safe to outlive the store.
  class Subscription {
  public:
    Subscription() noexcept = default;
    Subscription(Subscription &&Other) noexcept;
    Subscription &operator=(Subscription &&Other) noexcept;
    Subscription(const Subscription &) = delete;
    Subscription &operator=(const Subscription &) = delete;
    ~Subscription() noexcept;

  private:
    friend class SessionStore;
    Subscription(std::weak_ptr<Subscribers> List, uint64_t Id) noexcept
        : List(std::move(List)), Id(Id) {}
    void reset() noexcept;
    std::weak_ptr<Subscribers> List;
    uint64_t Id = 0;
  };

  Subscription subscribe(std::function<void(SessionChange)> OnChange);

  static constexpr uint64_t MaxEntryBytes = 1 << 20;
  static constexpr uint64_t MaxStateBytes = 16 << 20;
  static constexpr uint64_t MaxCommitBytes = 32 << 20;
  static constexpr size_t MaxCommitIdBytes = 256;
  static constexpr size_t MaxKindBytes = 256;
  static constexpr size_t RetainedCommitIds = 1024;
  static constexpr uint32_t MaxReadPage = 1000;

private:
  struct Subscribers {
    uint64_t NextId = 0;
    std::map<uint64_t, std::function<void(SessionChange)>> Callbacks;
  };

  SessionStore(int LockFd, int Fd, std::filesystem::path LogPath,
               std::string Author, Clock Now) noexcept;

  cxx20::expected<void, std::string> recover(std::vector<uint8_t> Log);
  cxx20::expected<void, std::string>
  replayRecord(cxx20::span<const uint8_t> Payload);
  SessionResult<void> append(const std::vector<uint8_t> &Record);
  void forget() noexcept;
  void retain(const std::string &Id, const Committed &Result);
  JournalEnd end() const noexcept;
  void notify(SessionChange Change);

  int LockFd;
  int Fd;
  bool Broken = false;
  std::filesystem::path LogPath;
  std::string Author;
  Clock Now;
  uint64_t LogSize = 0;
  std::vector<SessionEntry> Entries;
  std::optional<SessionState> State;
  uint64_t SeqCounter = 0;
  uint64_t VersionCounter = 0;
  std::deque<std::string> RetainedOrder;
  std::unordered_map<std::string, Committed> Retained;
  std::shared_ptr<Subscribers> Listeners;
};

} // namespace Agent
} // namespace WasmEdge
