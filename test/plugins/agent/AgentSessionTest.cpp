// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/defines.h"
#include "core/session.h"

#include <array>
#include <csignal>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <iterator>
#include <memory>
#include <optional>
#include <random>
#include <regex>
#include <string>
#include <string_view>
#include <sys/resource.h>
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

std::string openError(const std::filesystem::path &Dir, std::string_view Name,
                      bool Fresh) {
  auto Store = SessionStore::open(Dir, Name, "tester", Fresh, counterClock());
  EXPECT_FALSE(Store);
  return Store ? std::string() : Store.error();
}

std::string damaged(const std::filesystem::path &Log, uint64_t Offset) {
  return "session log " + Log.string() + " is damaged at offset " +
         std::to_string(Offset) +
         "; move the session aside or use --new-session";
}

std::vector<uint8_t> readFile(const std::filesystem::path &Path) {
  std::ifstream In(Path, std::ios::binary);
  return std::vector<uint8_t>(std::istreambuf_iterator<char>(In), {});
}

void writeFile(const std::filesystem::path &Path,
               const std::vector<uint8_t> &Data) {
  std::ofstream Out(Path, std::ios::binary | std::ios::trunc);
  Out.write(reinterpret_cast<const char *>(Data.data()),
            static_cast<std::streamsize>(Data.size()));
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
// 5. The kinds and 16 bytes per entry count toward the commit limit.
// 6. A record over 64 MiB is too large for the session.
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

  // 5. The kinds and 16 bytes per entry count toward the commit limit.
  {
    const size_t Fit = SessionStore::MaxCommitBytes / (256 + 16);
    std::vector<NewEntry> Entries(Fit + 1, NewEntry{std::string(256, 'k'), {}});
    auto Result = Store->commit(Entries, std::nullopt, {});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Code, SessionError::Kind::TooLarge);
    EXPECT_EQ(Result.error().Scope, LimitScope::Session);
    EXPECT_EQ(Result.error().Limit, 33554432u);
    Entries.pop_back();
    ASSERT_NE(committedOf(Store->commit(std::move(Entries), std::nullopt, {})),
              nullptr);
    Store.reset();
    Store = openStore(Dir.Path);
    ASSERT_TRUE(Store);
    EXPECT_EQ(Store->current().End, endAt(1 + Fit));
  }

  // 6. A record over 64 MiB is too large for the session.
  {
    TempDir Other;
    auto Big = SessionStore::open(Other.Path, "main"sv,
                                  std::string(64 << 20, 'a'), false);
    ASSERT_TRUE(Big);
    auto Result = (*Big)->commit({entry("a", "b")}, std::nullopt, {});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Code, SessionError::Kind::TooLarge);
    EXPECT_EQ(Result.error().Scope, LimitScope::Session);
    EXPECT_EQ(Result.error().Limit, 67108864u);
    EXPECT_EQ((*Big)->current().End, JournalEnd{});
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
// 5. One commit writes the bytes of the log format.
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

  // 5. One commit writes the bytes of the log format.
  {
    TempDir Golden;
    auto Options = stateOptions(std::nullopt, JournalEnd{});
    Options.CommitId = "id";
    {
      auto One = openStore(Golden.Path);
      ASSERT_TRUE(One);
      ASSERT_NE(
          committedOf(One->commit({entry("k", "d")}, bytes("s"), Options)),
          nullptr);
    }
    const std::vector<uint8_t> Expected = {
        0x57, 0x45, 0x41, 0x47, 0x4c, 0x4f, 0x47, 0x31, 0x3e, 0x00, 0x00, 0x00,
        0x01, 0xe8, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x00,
        0x00, 0x00, 0x69, 0x64, 0x06, 0x00, 0x00, 0x00, 0x74, 0x65, 0x73, 0x74,
        0x65, 0x72, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x6b, 0x01, 0x00, 0x00, 0x00, 0x64,
        0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00,
        0x00, 0x73, 0xf2, 0x6a, 0x16, 0x27};
    EXPECT_EQ(readFile(Golden.Path / "main" / "log"), Expected);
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

// Test SessionStore::clear.
// 1. Clear empties the entries and the state.
// 2. The counters go on, and the empty conditions match again.
// 3. Clear forgets the commit ids.
// 4. A subscriber gets Cleared.
// 5. The counters survive a reopen, and the log holds only the clear and after.
// 6. A reopen right after clear takes the counters from the clear record.
TEST(AgentSessionTest, Clear) {
  TempDir Dir;
  const auto LogPath = Dir.Path / "main" / "log";
  {
    auto Store = openStore(Dir.Path);
    ASSERT_TRUE(Store);
    ASSERT_NE(committedOf(Store->commit(
                  {entry("a", "1"), entry("a", "2"), entry("a", "3")},
                  std::nullopt, idOptions("k"))),
              nullptr);
    ASSERT_NE(committedOf(Store->commit({}, bytes("s1"),
                                        stateOptions(std::nullopt, endAt(3)))),
              nullptr);
    std::vector<SessionChange> Changes;
    auto Sub = Store->subscribe(
        [&Changes](SessionChange Change) { Changes.push_back(Change); });

    // 1. Clear empties the entries and the state.
    ASSERT_TRUE(Store->clear());
    EXPECT_FALSE(Store->current().State.has_value());
    EXPECT_EQ(Store->current().End, JournalEnd{});
    EXPECT_TRUE(Store->read(1, 10).empty());

    // 4. A subscriber gets Cleared.
    ASSERT_EQ(Changes.size(), 1u);
    EXPECT_EQ(Changes[0], SessionChange::Cleared);

    // 2. The counters go on, and the empty conditions match again.
    {
      auto Result = Store->commit({entry("b", "4")}, bytes("s2"),
                                  stateOptions(std::nullopt, JournalEnd{}));
      const auto *Done = committedOf(Result);
      ASSERT_NE(Done, nullptr);
      EXPECT_EQ(Done->End, endAt(4));
      EXPECT_EQ(Done->Version, "v2"s);
      auto Entries = Store->read(1, 10);
      ASSERT_EQ(Entries.size(), 1u);
      EXPECT_EQ(Entries[0].Seq, 4u);
    }

    // 3. Clear forgets the commit ids: the old result had End 3.
    {
      auto Result = Store->commit({}, std::nullopt, idOptions("k"));
      const auto *Done = committedOf(Result);
      ASSERT_NE(Done, nullptr);
      EXPECT_EQ(Done->End, endAt(4));
    }
  }

  // 5. The counters survive a reopen, and the log holds only the clear and
  // after.
  {
    auto Store = openStore(Dir.Path);
    ASSERT_TRUE(Store);
    EXPECT_EQ(Store->current().End, endAt(4));
    EXPECT_EQ(Store->current().State->Version, "v2");
    auto Next = Store->commit({entry("c", "5")}, std::nullopt, {});
    ASSERT_NE(committedOf(Next), nullptr);
    EXPECT_EQ(committedOf(Next)->End, endAt(5));
    auto State = Store->commit({}, bytes("s3"), stateOptions("v2"s, endAt(5)));
    ASSERT_NE(committedOf(State), nullptr);
    EXPECT_EQ(committedOf(State)->Version, "v3"s);
  }
  {
    // The magic and the clear record of seq counter 3 and version counter 1.
    const std::vector<uint8_t> Head = {
        0x57, 0x45, 0x41, 0x47, 0x4c, 0x4f, 0x47, 0x31, 0x11, 0x00, 0x00,
        0x00, 0x02, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x52, 0x70, 0x64, 0xa4};
    const auto Log = readFile(LogPath);
    ASSERT_GE(Log.size(), Head.size());
    EXPECT_TRUE(std::equal(Head.begin(), Head.end(), Log.begin()));
    size_t Offset = Head.size();
    int Commits = 0;
    while (Offset + 4 < Log.size()) {
      const uint32_t Length = Log[Offset] | (Log[Offset + 1] << 8) |
                              (Log[Offset + 2] << 16) |
                              (uint32_t(Log[Offset + 3]) << 24);
      EXPECT_EQ(Log[Offset + 4], 1u);
      Offset += 8 + Length;
      ++Commits;
    }
    EXPECT_EQ(Offset, Log.size());
    EXPECT_EQ(Commits, 3);
  }

  // 6. A reopen right after clear takes the counters from the clear record.
  {
    TempDir Other;
    {
      auto Store = openStore(Other.Path);
      ASSERT_TRUE(Store);
      ASSERT_NE(committedOf(Store->commit(
                    {entry("a", "1"), entry("a", "2"), entry("a", "3")},
                    bytes("s1"), stateOptions(std::nullopt, JournalEnd{}))),
                nullptr);
      ASSERT_TRUE(Store->clear());
    }
    auto Store = openStore(Other.Path);
    ASSERT_TRUE(Store);
    EXPECT_EQ(Store->current().End, JournalEnd{});
    EXPECT_FALSE(Store->current().State.has_value());
    auto Result = Store->commit({entry("b", "4")}, bytes("s2"),
                                stateOptions(std::nullopt, JournalEnd{}));
    const auto *Done = committedOf(Result);
    ASSERT_NE(Done, nullptr);
    EXPECT_EQ(Done->End, endAt(4));
    EXPECT_EQ(Done->Version, "v2"s);
  }
}

// Test the recovery of a damaged log.
// 1. A cut-off last record is dropped and cut from the file.
// 2. A wrong CRC-32 in the last record drops only that record.
// 3. A wrong CRC-32 in the first of two records is damage at offset 8.
// 4. A length of 0x7fffffff in the last record is damage.
// 5. A file with the bytes WEAG gets a fresh magic and opens empty.
// 6. A file that starts with XXXXXXXX is damage.
// 7. A zero-filled tail is cut from the file.
// 8. A zero-filled tail shorter than a record header is cut from the file.
TEST(AgentSessionTest, Recovery) {
  TempDir Dir;
  const auto LogPath = Dir.Path / "main" / "log";
  uint64_t FirstEnd = 0;
  {
    auto Store = openStore(Dir.Path);
    ASSERT_TRUE(Store);
    ASSERT_NE(committedOf(Store->commit({entry("a", "one")}, std::nullopt, {})),
              nullptr);
    FirstEnd = std::filesystem::file_size(LogPath);
    ASSERT_NE(committedOf(Store->commit({entry("b", "two")}, std::nullopt, {})),
              nullptr);
  }
  const auto TwoCommits = readFile(LogPath);
  ASSERT_GT(TwoCommits.size(), FirstEnd);

  // 1. A cut-off last record is dropped and cut from the file.
  {
    auto Log = TwoCommits;
    Log.resize(Log.size() - 3);
    writeFile(LogPath, Log);
    auto Store = openStore(Dir.Path);
    ASSERT_TRUE(Store);
    EXPECT_EQ(Store->current().End, endAt(1));
    EXPECT_EQ(std::filesystem::file_size(LogPath), FirstEnd);
  }

  // 2. A wrong CRC-32 in the last record drops only that record.
  {
    auto Log = TwoCommits;
    Log.back() ^= 0xff;
    writeFile(LogPath, Log);
    auto Store = openStore(Dir.Path);
    ASSERT_TRUE(Store);
    EXPECT_EQ(Store->current().End, endAt(1));
    EXPECT_EQ(std::filesystem::file_size(LogPath), FirstEnd);
  }

  // 3. A wrong CRC-32 in the first of two records is damage at offset 8.
  {
    auto Log = TwoCommits;
    Log[FirstEnd - 1] ^= 0xff;
    writeFile(LogPath, Log);
    EXPECT_EQ(openError(Dir.Path, "main"sv, false), damaged(LogPath, 8));
  }

  // 4. A length of 0x7fffffff in the last record is damage.
  {
    auto Log = TwoCommits;
    Log[FirstEnd] = 0xff;
    Log[FirstEnd + 1] = 0xff;
    Log[FirstEnd + 2] = 0xff;
    Log[FirstEnd + 3] = 0x7f;
    writeFile(LogPath, Log);
    EXPECT_EQ(openError(Dir.Path, "main"sv, false), damaged(LogPath, FirstEnd));
  }

  // 5. A file with the bytes WEAG gets a fresh magic and opens empty.
  {
    writeFile(LogPath, bytes("WEAG"));
    auto Store = openStore(Dir.Path);
    ASSERT_TRUE(Store);
    EXPECT_EQ(Store->current().End, JournalEnd{});
    EXPECT_FALSE(Store->current().State.has_value());
    EXPECT_EQ(readFile(LogPath), bytes("WEAGLOG1"));
  }

  // 6. A file that starts with XXXXXXXX is damage.
  {
    writeFile(LogPath, bytes("XXXXXXXX"));
    EXPECT_EQ(openError(Dir.Path, "main"sv, false), damaged(LogPath, 0));
  }

  // 7. A zero-filled tail is cut from the file.
  {
    auto Log = TwoCommits;
    Log.resize(Log.size() + 40, 0);
    writeFile(LogPath, Log);
    auto Store = openStore(Dir.Path);
    ASSERT_TRUE(Store);
    EXPECT_EQ(Store->current().End, endAt(2));
    EXPECT_EQ(readFile(LogPath), TwoCommits);
  }

  // 8. A zero-filled tail shorter than a record header is cut from the file.
  for (const size_t Zeros : {3u, 6u}) {
    auto Log = TwoCommits;
    Log.resize(Log.size() + Zeros, 0);
    writeFile(LogPath, Log);
    auto Store = openStore(Dir.Path);
    ASSERT_TRUE(Store) << Zeros;
    EXPECT_EQ(Store->current().End, endAt(2)) << Zeros;
    EXPECT_EQ(readFile(LogPath), TwoCommits) << Zeros;
  }
}

// Test the session lock.
// 1. A second open of a session in use fails, and the first store commits.
// 2. After the first store is destroyed, the session opens.
// 3. Another session in the same directory opens at the same time.
TEST(AgentSessionTest, Lock) {
  TempDir Dir;
  auto First = SessionStore::open(Dir.Path, "s"sv, "tester", false);
  ASSERT_TRUE(First) << First.error();

  // 1. A second open of a session in use fails, and the first store commits.
  EXPECT_EQ(openError(Dir.Path, "s"sv, false),
            "session \"s\" is in use by another command");
  EXPECT_NE(committedOf((*First)->commit({entry("a", "x")}, std::nullopt, {})),
            nullptr);

  // 3. Another session in the same directory opens at the same time.
  {
    auto Other = SessionStore::open(Dir.Path, "t"sv, "tester", false);
    EXPECT_TRUE(Other) << (Other ? std::string() : Other.error());
  }

  // 2. After the first store is destroyed, the session opens.
  First->reset();
  auto Again = SessionStore::open(Dir.Path, "s"sv, "tester", false);
  ASSERT_TRUE(Again) << Again.error();
  EXPECT_EQ((*Again)->current().End, endAt(1));
}

// Test fresh sessions.
// 1. Fresh moves the old session to s.old-<ms> and gives an empty session.
// 2. Fresh on a session in use fails and moves nothing.
TEST(AgentSessionTest, FreshSession) {
  TempDir Dir;
  {
    auto Store = SessionStore::open(Dir.Path, "s"sv, "tester", false);
    ASSERT_TRUE(Store) << Store.error();
    ASSERT_NE(
        committedOf((*Store)->commit({entry("a", "x")}, std::nullopt, {})),
        nullptr);
  }
  const auto OldDirs = [&Dir]() {
    std::vector<std::filesystem::path> Found;
    const std::regex Pattern("s\\.old-[0-9]+");
    for (const auto &Item : std::filesystem::directory_iterator(Dir.Path)) {
      if (std::regex_match(Item.path().filename().string(), Pattern)) {
        Found.push_back(Item.path());
      }
    }
    return Found;
  };

  // 1. Fresh moves the old session to s.old-<ms> and gives an empty session.
  auto Store = SessionStore::open(Dir.Path, "s"sv, "tester", true);
  ASSERT_TRUE(Store) << Store.error();
  EXPECT_EQ((*Store)->current().End, JournalEnd{});
  EXPECT_TRUE((*Store)->read(1, 10).empty());
  {
    auto Found = OldDirs();
    ASSERT_EQ(Found.size(), 1u);
    EXPECT_GT(std::filesystem::file_size(Found[0] / "log"), 8u);
  }

  // 2. Fresh on a session in use fails and moves nothing.
  EXPECT_EQ(openError(Dir.Path, "s"sv, true),
            "session \"s\" is in use by another command");
  EXPECT_EQ(OldDirs().size(), 1u);
  EXPECT_TRUE(std::filesystem::exists(Dir.Path / "s" / "log"));
  EXPECT_NE(committedOf((*Store)->commit({entry("a", "y")}, std::nullopt, {})),
            nullptr);
}

#if WASMEDGE_OS_LINUX
// Restores the file size limit and the SIGXFSZ action.
struct FileLimitGuard {
  FileLimitGuard() {
    ::getrlimit(RLIMIT_FSIZE, &Saved);
    OldHandler = std::signal(SIGXFSZ, SIG_IGN);
  }
  ~FileLimitGuard() { restore(); }
  void restore() {
    if (Active) {
      ::setrlimit(RLIMIT_FSIZE, &Saved);
      std::signal(SIGXFSZ, OldHandler);
      Active = false;
    }
  }
  struct rlimit Saved{};
  void (*OldHandler)(int) = SIG_DFL;
  bool Active = true;
};

// Test a failed log write.
// 1. A write over the file size limit is Unavailable and changes nothing.
TEST(AgentSessionTest, FailedWrite) {
  TempDir Dir;
  const auto LogPath = Dir.Path / "main" / "log";
  auto Store = openStore(Dir.Path);
  ASSERT_TRUE(Store);
  ASSERT_NE(committedOf(Store->commit({entry("a", "x")}, std::nullopt, {})),
            nullptr);
  const auto Size = std::filesystem::file_size(LogPath);

  // 1. A write over the file size limit is Unavailable and changes nothing.
  {
    FileLimitGuard Guard;
    struct rlimit Lower = Guard.Saved;
    Lower.rlim_cur = Size + 100;
    ASSERT_EQ(::setrlimit(RLIMIT_FSIZE, &Lower), 0);
    auto Result = Store->commit(
        {NewEntry{"big", std::vector<uint8_t>(1000, 0x5a)}}, std::nullopt, {});
    Guard.restore();
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Code, SessionError::Kind::Unavailable);
    EXPECT_NE(Result.error().Message.find("File too large"), std::string::npos)
        << Result.error().Message;
    EXPECT_EQ(std::filesystem::file_size(LogPath), Size);
    EXPECT_EQ(Store->current().End, endAt(1));
  }
  ASSERT_NE(committedOf(Store->commit({entry("b", "y")}, std::nullopt, {})),
            nullptr);
  Store.reset();
  auto Again = openStore(Dir.Path);
  ASSERT_TRUE(Again);
  EXPECT_EQ(Again->current().End, endAt(2));
  EXPECT_EQ(Again->read(2, 1)[0].Kind, "b");
}
#endif

} // namespace
