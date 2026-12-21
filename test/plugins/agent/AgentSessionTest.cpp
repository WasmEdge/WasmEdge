// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "core/session.h"

#include <cstdint>
#include <filesystem>
#include <gtest/gtest.h>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace WasmEdge::Agent;
using namespace std::literals;

class TempDir {
public:
  TempDir() {
    std::random_device Device;
    std::uniform_int_distribution<uint64_t> Dist;
    Path = std::filesystem::temp_directory_path() /
           ("wasmedge-agent-session-" + std::to_string(Dist(Device)));
  }
  ~TempDir() {
    std::error_code Error;
    std::filesystem::remove_all(Path, Error);
  }
  std::filesystem::path Path;
};

SessionStore::Clock counterClock() {
  auto Counter = std::make_shared<uint64_t>(1000);
  return [Counter]() { return (*Counter)++; };
}

std::unique_ptr<SessionStore> openStore(const std::filesystem::path &Dir,
                                        SessionStore::Clock Now = {}) {
  auto Store = SessionStore::open(Dir, "main"sv, "tester", false,
                                  Now ? std::move(Now) : counterClock());
  EXPECT_TRUE(Store) << (Store ? std::string() : Store.error());
  return Store ? std::move(*Store) : nullptr;
}

std::vector<uint8_t> bytes(std::string_view Text) {
  return std::vector<uint8_t>(Text.begin(), Text.end());
}

NewEntry entry(std::string_view Kind, std::string_view Data) {
  return NewEntry{std::string(Kind), bytes(Data)};
}

JournalEnd endAt(uint64_t Last) { return JournalEnd{Last}; }

CommitOptions stateOptions(std::optional<std::string> Version, JournalEnd End) {
  CommitOptions Options;
  Options.RequireState = StateCondition{std::move(Version)};
  Options.RequireEnd = End;
  return Options;
}

CommitOptions idOptions(std::string Id) {
  CommitOptions Options;
  Options.CommitId = std::move(Id);
  return Options;
}

const Committed *committedOf(const SessionResult<CommitResult> &Result) {
  if (!Result) {
    return nullptr;
  }
  return std::get_if<Committed>(&*Result);
}

const Snapshot *staleOf(const SessionResult<CommitResult> &Result) {
  if (!Result) {
    return nullptr;
  }
  return std::get_if<Snapshot>(&*Result);
}

// Test SessionStore::open.
// 1. An invalid session name fails.
TEST(AgentSessionTest, Open) {
  TempDir Dir;
  // 1. An invalid session name fails.
  auto Store = SessionStore::open(Dir.Path, "../x"sv, "tester", false);
  ASSERT_FALSE(Store);
  EXPECT_EQ(Store.error(), "invalid session name \"../x\"");
  EXPECT_FALSE(std::filesystem::exists(Dir.Path));
}

// Test SessionStore::commit.
// 1. A new store has no state and an empty end.
// 2. Two entries with no options commit and read back.
// 3. A state write with both conditions gives v1.
// 4. A state write with only RequireState is invalid.
// 5. A stale RequireEnd returns the current snapshot.
// 6. A stale RequireState returns the current snapshot.
// 7. An empty commit with an id writes nothing and does not keep the id.
// 8. A kind over 256 bytes is invalid.
// 9. The CRC-32 of the log matches the standard check value.
TEST(AgentSessionTest, Commit) {
  TempDir Dir;
  auto Store = openStore(Dir.Path);
  ASSERT_TRUE(Store);

  // 1. A new store has no state and an empty end.
  EXPECT_FALSE(Store->current().State.has_value());
  EXPECT_EQ(Store->current().End, JournalEnd{});

  // 2. Two entries with no options commit and read back.
  {
    auto Result =
        Store->commit({entry("a", "one"), entry("b", "two")}, std::nullopt, {});
    const auto *Done = committedOf(Result);
    ASSERT_NE(Done, nullptr);
    EXPECT_EQ(Done->End, endAt(2));
    EXPECT_FALSE(Done->Version.has_value());
    auto Entries = Store->read(1, 10);
    ASSERT_EQ(Entries.size(), 2u);
    EXPECT_EQ(Entries[0].Seq, 1u);
    EXPECT_EQ(Entries[0].Author, "tester");
    EXPECT_EQ(Entries[0].AtMs, 1000u);
    EXPECT_EQ(Entries[0].Kind, "a");
    EXPECT_EQ(Entries[0].Data, bytes("one"));
    EXPECT_EQ(Entries[1].Seq, 2u);
    EXPECT_EQ(Entries[1].Author, "tester");
    EXPECT_EQ(Entries[1].AtMs, 1000u);
    EXPECT_EQ(Entries[1].Kind, "b");
    EXPECT_EQ(Entries[1].Data, bytes("two"));
  }

  // 3. A state write with both conditions gives v1.
  {
    auto Result =
        Store->commit({}, bytes("s1"), stateOptions(std::nullopt, endAt(2)));
    const auto *Done = committedOf(Result);
    ASSERT_NE(Done, nullptr);
    EXPECT_EQ(Done->End, endAt(2));
    EXPECT_EQ(Done->Version, "v1"s);
    auto Current = Store->current();
    ASSERT_TRUE(Current.State.has_value());
    EXPECT_EQ(Current.State->Value, bytes("s1"));
    EXPECT_EQ(Current.State->Version, "v1");
    EXPECT_EQ(Current.State->Through, endAt(2));
  }

  // 4. A state write with only RequireState is invalid.
  {
    CommitOptions Options;
    Options.RequireState = StateCondition{"v1"s};
    auto Result = Store->commit({}, bytes("s2"), Options);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Code, SessionError::Kind::InvalidArgument);
    EXPECT_EQ(Result.error().Message, "a state write requires both conditions");
  }

  // 5. A stale RequireEnd returns the current snapshot.
  {
    CommitOptions Options;
    Options.RequireEnd = endAt(1);
    auto Result = Store->commit({entry("c", "x")}, std::nullopt, Options);
    const auto *Stale = staleOf(Result);
    ASSERT_NE(Stale, nullptr);
    EXPECT_EQ(Stale->End, endAt(2));
    ASSERT_TRUE(Stale->State.has_value());
    EXPECT_EQ(Stale->State->Version, "v1");
    EXPECT_EQ(Store->current().End, endAt(2));
  }

  // 6. A stale RequireState returns the current snapshot.
  EXPECT_NE(
      staleOf(Store->commit({}, bytes("s"), stateOptions("v9"s, endAt(2)))),
      nullptr);
  EXPECT_NE(staleOf(Store->commit({}, bytes("s"),
                                  stateOptions(std::nullopt, endAt(2)))),
            nullptr);
  EXPECT_EQ(Store->current().State->Version, "v1");

  // 7. An empty commit with an id writes nothing and does not keep the id.
  {
    auto Empty = Store->commit({}, std::nullopt, idOptions("e"));
    const auto *Done = committedOf(Empty);
    ASSERT_NE(Done, nullptr);
    EXPECT_EQ(Done->End, endAt(2));
    EXPECT_FALSE(Done->Version.has_value());
    auto Later = Store->commit({entry("d", "y")}, std::nullopt, idOptions("e"));
    const auto *Written = committedOf(Later);
    ASSERT_NE(Written, nullptr);
    EXPECT_EQ(Written->End, endAt(3));
  }

  // 8. A kind over 256 bytes is invalid.
  {
    auto Result =
        Store->commit({entry(std::string(257, 'k'), "z")}, std::nullopt, {});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Code, SessionError::Kind::InvalidArgument);
    EXPECT_EQ(Store->current().End, endAt(3));
  }

  // 9. The CRC-32 of the log matches the standard check value.
  EXPECT_EQ(logCrc32(bytes("123456789")), 0xCBF43926u);
}

// Test the commit limits.
// 1. An oversized entry is too large for the entry limit, with its index.
// 2. An oversized state is too large for the state limit, with no index.
// 3. 33 entries of 1 MiB are too large for the commit limit.
// 4. An entry of exactly the entry limit commits.
TEST(AgentSessionTest, Limits) {
  TempDir Dir;
  auto Store = openStore(Dir.Path);
  ASSERT_TRUE(Store);

  // 1. An oversized entry is too large for the entry limit, with its index.
  {
    std::vector<NewEntry> Entries;
    Entries.push_back(entry("a", "small"));
    Entries.push_back(
        NewEntry{"b", std::vector<uint8_t>(SessionStore::MaxEntryBytes + 1)});
    auto Result = Store->commit(std::move(Entries), std::nullopt, {});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Code, SessionError::Kind::TooLarge);
    EXPECT_EQ(Result.error().Scope, LimitScope::Entry);
    EXPECT_EQ(Result.error().Limit, 1048576u);
    EXPECT_EQ(Result.error().Index, 1u);
    EXPECT_NE(Result.error().Message.find("1048576"), std::string::npos);
    EXPECT_EQ(Store->current().End, JournalEnd{});
  }

  // 2. An oversized state is too large for the state limit, with no index.
  {
    auto Result =
        Store->commit({}, std::vector<uint8_t>(SessionStore::MaxStateBytes + 1),
                      stateOptions(std::nullopt, JournalEnd{}));
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Code, SessionError::Kind::TooLarge);
    EXPECT_EQ(Result.error().Scope, LimitScope::Entry);
    EXPECT_EQ(Result.error().Limit, 16777216u);
    EXPECT_FALSE(Result.error().Index.has_value());
    EXPECT_NE(Result.error().Message.find("16777216"), std::string::npos);
  }

  // 3. 33 entries of 1 MiB are too large for the commit limit.
  {
    std::vector<NewEntry> Entries(
        33, NewEntry{"a", std::vector<uint8_t>(SessionStore::MaxEntryBytes)});
    auto Result = Store->commit(std::move(Entries), std::nullopt, {});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Code, SessionError::Kind::TooLarge);
    EXPECT_EQ(Result.error().Scope, LimitScope::Session);
    EXPECT_EQ(Result.error().Limit, 33554432u);
    EXPECT_FALSE(Result.error().Index.has_value());
    EXPECT_NE(Result.error().Message.find("33554432"), std::string::npos);
  }

  // 4. An entry of exactly the entry limit commits.
  {
    std::vector<NewEntry> Entries;
    Entries.push_back(
        NewEntry{"a", std::vector<uint8_t>(SessionStore::MaxEntryBytes)});
    auto Result = Store->commit(std::move(Entries), std::nullopt, {});
    const auto *Done = committedOf(Result);
    ASSERT_NE(Done, nullptr);
    EXPECT_EQ(Done->End, endAt(1));
  }
}

// Test commit ids.
// 1. An empty id and a 257-byte id are invalid.
// 2. A repeated id returns the first result and writes nothing.
// 3. A stale commit does not keep its id.
// 4. Only the 1024 most recent ids are kept.
TEST(AgentSessionTest, CommitId) {
  TempDir Dir;
  auto Store = openStore(Dir.Path);
  ASSERT_TRUE(Store);

  // 1. An empty id and a 257-byte id are invalid.
  for (auto Id : {std::string(), std::string(257, 'i')}) {
    auto Result = Store->commit({entry("a", "x")}, std::nullopt, idOptions(Id));
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Code, SessionError::Kind::InvalidArgument);
  }
  EXPECT_EQ(Store->current().End, JournalEnd{});

  // 2. A repeated id returns the first result and writes nothing.
  {
    auto First = Store->commit({entry("a", "x")}, std::nullopt, idOptions("r"));
    ASSERT_NE(committedOf(First), nullptr);
    EXPECT_EQ(committedOf(First)->End, endAt(1));
    auto Repeat = Store->commit({entry("a", "x"), entry("b", "y")},
                                std::nullopt, idOptions("r"));
    const auto *Done = committedOf(Repeat);
    ASSERT_NE(Done, nullptr);
    EXPECT_EQ(Done->End, endAt(1));
    EXPECT_EQ(Store->current().End, endAt(1));
  }

  // 3. A stale commit does not keep its id.
  {
    auto Options = idOptions("s");
    Options.RequireEnd = endAt(9);
    EXPECT_NE(staleOf(Store->commit({entry("a", "x")}, std::nullopt, Options)),
              nullptr);
    Options.RequireEnd = endAt(1);
    auto Retry = Store->commit({entry("a", "x")}, std::nullopt, Options);
    ASSERT_NE(committedOf(Retry), nullptr);
    EXPECT_EQ(committedOf(Retry)->End, endAt(2));
  }

  // 4. Only the 1024 most recent ids are kept.
  {
    for (int I = 0; I <= 1024; ++I) {
      auto Result = Store->commit({entry("a", "x")}, std::nullopt,
                                  idOptions("c" + std::to_string(I)));
      ASSERT_NE(committedOf(Result), nullptr);
    }
    EXPECT_EQ(Store->current().End, endAt(1027));
    auto Kept = Store->commit({entry("a", "x")}, std::nullopt, idOptions("c1"));
    ASSERT_NE(committedOf(Kept), nullptr);
    EXPECT_EQ(committedOf(Kept)->End, endAt(4));
    auto Again =
        Store->commit({entry("a", "x")}, std::nullopt, idOptions("c0"));
    ASSERT_NE(committedOf(Again), nullptr);
    EXPECT_EQ(committedOf(Again)->End, endAt(1028));
  }
}

// Test reopening a store.
// 1. Entries, state and timestamps survive a reopen.
// 2. A commit id survives a reopen.
// 3. Sequence numbers and versions continue after a reopen.
// 4. The log and the session directory have private modes.
TEST(AgentSessionTest, Reopen) {
  TempDir Dir;
  Snapshot Before;
  std::vector<SessionEntry> EntriesBefore;
  Committed RunResult;
  {
    auto Store = openStore(Dir.Path);
    ASSERT_TRUE(Store);
    ASSERT_NE(committedOf(Store->commit({entry("a", "one"), entry("b", "two")},
                                        std::nullopt, {})),
              nullptr);
    auto Options = stateOptions(std::nullopt, endAt(2));
    Options.CommitId = "run:1";
    auto Result = Store->commit({}, bytes("state"), Options);
    ASSERT_NE(committedOf(Result), nullptr);
    RunResult = *committedOf(Result);
    Before = Store->current();
    EntriesBefore = Store->read(1, 10);
  }

  auto Store = openStore(Dir.Path, []() { return uint64_t{5000}; });
  ASSERT_TRUE(Store);

  // 1. Entries, state and timestamps survive a reopen.
  {
    auto After = Store->current();
    EXPECT_EQ(After.End, Before.End);
    ASSERT_TRUE(After.State.has_value());
    EXPECT_EQ(After.State->Value, Before.State->Value);
    EXPECT_EQ(After.State->Version, "v1");
    EXPECT_EQ(After.State->Through, endAt(2));
    auto Entries = Store->read(1, 10);
    ASSERT_EQ(Entries.size(), EntriesBefore.size());
    for (size_t I = 0; I < Entries.size(); ++I) {
      EXPECT_EQ(Entries[I].Seq, EntriesBefore[I].Seq);
      EXPECT_EQ(Entries[I].Author, EntriesBefore[I].Author);
      EXPECT_EQ(Entries[I].AtMs, EntriesBefore[I].AtMs);
      EXPECT_EQ(Entries[I].Kind, EntriesBefore[I].Kind);
      EXPECT_EQ(Entries[I].Data, EntriesBefore[I].Data);
    }
    EXPECT_EQ(Entries[0].AtMs, 1000u);
  }

  // 2. A commit id survives a reopen.
  {
    auto Options = stateOptions("v1"s, endAt(2));
    Options.CommitId = "run:1";
    auto Repeat = Store->commit({}, bytes("other"), Options);
    const auto *Done = committedOf(Repeat);
    ASSERT_NE(Done, nullptr);
    EXPECT_EQ(Done->End, RunResult.End);
    EXPECT_EQ(Done->Version, RunResult.Version);
    EXPECT_EQ(Store->current().State->Value, bytes("state"));
  }

  // 3. Sequence numbers and versions continue after a reopen.
  {
    auto Next = Store->commit({entry("c", "three")}, std::nullopt, {});
    ASSERT_NE(committedOf(Next), nullptr);
    EXPECT_EQ(committedOf(Next)->End, endAt(3));
    auto State = Store->commit({}, bytes("s2"), stateOptions("v1"s, endAt(3)));
    ASSERT_NE(committedOf(State), nullptr);
    EXPECT_EQ(committedOf(State)->Version, "v2"s);
  }

  // 4. The log and the session directory have private modes.
  {
    struct stat Info;
    ASSERT_EQ(::stat((Dir.Path / "main" / "log").c_str(), &Info), 0);
    EXPECT_EQ(Info.st_mode & 0777, 0600u);
    ASSERT_EQ(::stat((Dir.Path / "main").c_str(), &Info), 0);
    EXPECT_EQ(Info.st_mode & 0777, 0700u);
  }
}

// Test SessionStore::read.
// 1. A start of 0 or 1 begins at the first entry.
// 2. Start and Max select a page.
// 3. A page holds at most 1000 entries.
TEST(AgentSessionTest, Read) {
  TempDir Dir;
  auto Store = openStore(Dir.Path);
  ASSERT_TRUE(Store);
  ASSERT_NE(committedOf(Store->commit(
                {entry("a", "1"), entry("a", "2"), entry("a", "3")},
                std::nullopt, {})),
            nullptr);

  // 1. A start of 0 or 1 begins at the first entry.
  for (uint64_t Start : {0u, 1u}) {
    auto Entries = Store->read(Start, 10);
    ASSERT_EQ(Entries.size(), 3u);
    EXPECT_EQ(Entries.front().Seq, 1u);
  }

  // 2. Start and Max select a page.
  {
    auto Entries = Store->read(2, 1);
    ASSERT_EQ(Entries.size(), 1u);
    EXPECT_EQ(Entries[0].Seq, 2u);
    EXPECT_TRUE(Store->read(9, 10).empty());
    EXPECT_TRUE(Store->read(1, 0).empty());
  }

  // 3. A page holds at most 1000 entries.
  {
    std::vector<NewEntry> Entries(998, entry("a", "x"));
    ASSERT_NE(committedOf(Store->commit(std::move(Entries), std::nullopt, {})),
              nullptr);
    EXPECT_EQ(Store->current().End, endAt(1001));
    EXPECT_EQ(Store->read(1, 5000).size(), 1000u);
  }
}

// Test SessionStore::subscribe.
// 1. A commit with entries notifies once with Appended.
// 2. State-only, stale and repeated commits do not notify.
// 3. A destroyed subscription is not notified.
TEST(AgentSessionTest, Subscribe) {
  TempDir Dir;
  auto Store = openStore(Dir.Path);
  ASSERT_TRUE(Store);
  std::vector<SessionChange> Changes;
  std::optional<SessionStore::Subscription> Sub = Store->subscribe(
      [&Changes](SessionChange Change) { Changes.push_back(Change); });

  // 1. A commit with entries notifies once with Appended.
  ASSERT_NE(committedOf(
                Store->commit({entry("a", "x")}, std::nullopt, idOptions("i"))),
            nullptr);
  ASSERT_EQ(Changes.size(), 1u);
  EXPECT_EQ(Changes[0], SessionChange::Appended);

  // 2. State-only, stale and repeated commits do not notify.
  ASSERT_NE(committedOf(Store->commit({}, bytes("s"),
                                      stateOptions(std::nullopt, endAt(1)))),
            nullptr);
  ASSERT_NE(
      staleOf(Store->commit({}, bytes("s"), stateOptions("v9"s, endAt(1)))),
      nullptr);
  ASSERT_NE(committedOf(
                Store->commit({entry("a", "x")}, std::nullopt, idOptions("i"))),
            nullptr);
  EXPECT_EQ(Changes.size(), 1u);

  // 3. A destroyed subscription is not notified.
  Sub.reset();
  ASSERT_NE(committedOf(Store->commit({entry("a", "y")}, std::nullopt, {})),
            nullptr);
  EXPECT_EQ(Changes.size(), 1u);
}

} // namespace
