// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "core/session.h"
#include "common/spdlog.h"
#include "options/options.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace WasmEdge {
namespace Agent {

namespace {

using namespace std::literals;

constexpr std::string_view LogMagic = "WEAGLOG1"sv;
constexpr uint8_t CommitRecord = 1;
constexpr uint8_t ClearRecord = 2;
constexpr uint64_t MaxRecordBytes = 64 << 20;
constexpr uint64_t EntryOverheadBytes = 16;

constexpr std::array<uint32_t, 256> makeCrcTable() noexcept {
  std::array<uint32_t, 256> Table{};
  for (uint32_t I = 0; I < 256; ++I) {
    uint32_t Value = I;
    for (int Bit = 0; Bit < 8; ++Bit) {
      Value = (Value & 1) ? (Value >> 1) ^ 0xEDB88320u : Value >> 1;
    }
    Table[I] = Value;
  }
  return Table;
}

constexpr std::array<uint32_t, 256> CrcTable = makeCrcTable();

std::string systemError(int Error) {
  return std::error_code(Error, std::system_category()).message();
}

std::string versionName(uint64_t Number) {
  return "v" + std::to_string(Number);
}

class Encoder {
public:
  void u8(uint8_t Value) { Bytes.push_back(Value); }
  void u32(uint32_t Value) {
    for (int I = 0; I < 4; ++I) {
      Bytes.push_back(static_cast<uint8_t>(Value >> (I * 8)));
    }
  }
  void u64(uint64_t Value) {
    for (int I = 0; I < 8; ++I) {
      Bytes.push_back(static_cast<uint8_t>(Value >> (I * 8)));
    }
  }
  void raw(cxx20::span<const uint8_t> Data) {
    Bytes.insert(Bytes.end(), Data.begin(), Data.end());
  }
  void str(std::string_view Text) {
    u32(static_cast<uint32_t>(Text.size()));
    Bytes.insert(Bytes.end(), Text.begin(), Text.end());
  }
  void optStr(const std::optional<std::string> &Text) {
    u8(Text ? 1 : 0);
    if (Text) {
      str(*Text);
    }
  }
  std::vector<uint8_t> Bytes;
};

class Decoder {
public:
  explicit Decoder(cxx20::span<const uint8_t> Data) noexcept : Data(Data) {}
  bool done() const noexcept { return Pos == Data.size(); }
  std::optional<uint8_t> u8() noexcept {
    if (Data.size() - Pos < 1) {
      return std::nullopt;
    }
    return Data[Pos++];
  }
  std::optional<uint32_t> u32() noexcept {
    if (Data.size() - Pos < 4) {
      return std::nullopt;
    }
    uint32_t Value = 0;
    for (int I = 0; I < 4; ++I) {
      Value |= static_cast<uint32_t>(Data[Pos++]) << (I * 8);
    }
    return Value;
  }
  std::optional<uint64_t> u64() noexcept {
    if (Data.size() - Pos < 8) {
      return std::nullopt;
    }
    uint64_t Value = 0;
    for (int I = 0; I < 8; ++I) {
      Value |= static_cast<uint64_t>(Data[Pos++]) << (I * 8);
    }
    return Value;
  }
  std::optional<std::vector<uint8_t>> bytes() {
    auto Size = u32();
    if (!Size || Data.size() - Pos < *Size) {
      return std::nullopt;
    }
    std::vector<uint8_t> Value(Data.begin() + Pos, Data.begin() + Pos + *Size);
    Pos += *Size;
    return Value;
  }
  std::optional<std::string> str() {
    auto Size = u32();
    if (!Size || Data.size() - Pos < *Size) {
      return std::nullopt;
    }
    std::string Value(reinterpret_cast<const char *>(Data.data() + Pos), *Size);
    Pos += *Size;
    return Value;
  }
  // Returns false on a bad flag or a short read.
  bool optStr(std::optional<std::string> &Value) {
    auto Flag = u8();
    if (!Flag || *Flag > 1) {
      return false;
    }
    if (*Flag == 1) {
      auto Text = str();
      if (!Text) {
        return false;
      }
      Value = std::move(*Text);
    }
    return true;
  }

private:
  cxx20::span<const uint8_t> Data;
  size_t Pos = 0;
};

// Frames a payload as length, payload and CRC-32.
std::vector<uint8_t> frameRecord(const std::vector<uint8_t> &Payload) {
  Encoder Record;
  Record.u32(static_cast<uint32_t>(Payload.size()));
  Record.raw(Payload);
  Record.u32(logCrc32(Record.Bytes));
  return std::move(Record.Bytes);
}

uint32_t readU32(cxx20::span<const uint8_t> Data) noexcept {
  uint32_t Value = 0;
  for (int I = 0; I < 4; ++I) {
    Value |= static_cast<uint32_t>(Data[I]) << (I * 8);
  }
  return Value;
}

// One record of the log. Size is the full record size when the length is
// usable, also for a wrong CRC-32.
struct LogRecord {
  enum class Status { Ok, CutOff, TooLong, BadCrc } Code;
  cxx20::span<const uint8_t> Payload;
  uint64_t Size = 0;
};

LogRecord readRecord(cxx20::span<const uint8_t> Log, uint64_t Offset) noexcept {
  const uint64_t Left = Log.size() - Offset;
  if (Left < 4) {
    return {LogRecord::Status::CutOff, {}, 0};
  }
  const uint64_t Length = readU32(Log.subspan(Offset, 4));
  if (Length > MaxRecordBytes) {
    return {LogRecord::Status::TooLong, {}, 0};
  }
  if (Left - 4 < Length || Left - 4 - Length < 4) {
    return {LogRecord::Status::CutOff, {}, 0};
  }
  const auto Covered = Log.subspan(Offset, 4 + Length);
  const auto Stored = readU32(Log.subspan(Offset + 4 + Length, 4));
  if (logCrc32(Covered) != Stored) {
    return {LogRecord::Status::BadCrc, {}, 8 + Length};
  }
  return {LogRecord::Status::Ok, Covered.subspan(4), 8 + Length};
}

bool writeAll(int Fd, cxx20::span<const uint8_t> Data, uint64_t Offset,
              int &Error) noexcept {
  size_t Done = 0;
  while (Done < Data.size()) {
    const auto Written = ::pwrite(Fd, Data.data() + Done, Data.size() - Done,
                                  static_cast<off_t>(Offset + Done));
    if (Written < 0) {
      if (errno == EINTR) {
        continue;
      }
      Error = errno;
      return false;
    }
    if (Written == 0) {
      Error = EIO;
      return false;
    }
    Done += static_cast<size_t>(Written);
  }
  return true;
}

bool syncFd(int Fd, int &Error) noexcept {
  while (::fsync(Fd) != 0) {
    if (errno != EINTR) {
      Error = errno;
      return false;
    }
  }
  return true;
}

bool truncateFd(int Fd, uint64_t Size, int &Error) noexcept {
  while (::ftruncate(Fd, static_cast<off_t>(Size)) != 0) {
    if (errno != EINTR) {
      Error = errno;
      return false;
    }
  }
  return true;
}

std::filesystem::path parentOf(const std::filesystem::path &Path) {
  return Path.has_parent_path() ? Path.parent_path()
                                : std::filesystem::path(".");
}

cxx20::expected<void, std::string> syncDir(const std::filesystem::path &Dir) {
  const int Fd = ::open(Dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (Fd < 0) {
    return cxx20::unexpected("cannot open "s + Dir.string() + ": "s +
                             systemError(errno));
  }
  int Error = 0;
  const bool Ok = syncFd(Fd, Error);
  ::close(Fd);
  if (!Ok) {
    return cxx20::unexpected("cannot sync "s + Dir.string() + ": "s +
                             systemError(Error));
  }
  return {};
}

// Creates each missing directory of Dir with mode 0700.
cxx20::expected<void, std::string> makeDirs(const std::filesystem::path &Dir) {
  std::filesystem::path Prefix;
  for (const auto &Part : Dir) {
    Prefix /= Part;
    if (::mkdir(Prefix.c_str(), 0700) == 0) {
      if (auto Synced = syncDir(parentOf(Prefix)); !Synced) {
        return Synced;
      }
      continue;
    }
    const int Error = errno;
    struct stat Info;
    if (Error == EEXIST && ::stat(Prefix.c_str(), &Info) == 0 &&
        S_ISDIR(Info.st_mode)) {
      continue;
    }
    return cxx20::unexpected("cannot create the directory "s + Prefix.string() +
                             ": "s + systemError(Error));
  }
  return {};
}

cxx20::expected<std::vector<uint8_t>, std::string>
readAll(int Fd, const std::filesystem::path &Path) {
  struct stat Info;
  if (::fstat(Fd, &Info) != 0) {
    return cxx20::unexpected("cannot stat "s + Path.string() + ": "s +
                             systemError(errno));
  }
  std::vector<uint8_t> Data(static_cast<size_t>(Info.st_size));
  size_t Done = 0;
  while (Done < Data.size()) {
    const auto Got = ::pread(Fd, Data.data() + Done, Data.size() - Done,
                             static_cast<off_t>(Done));
    if (Got < 0) {
      if (errno == EINTR) {
        continue;
      }
      return cxx20::unexpected("cannot read "s + Path.string() + ": "s +
                               systemError(errno));
    }
    if (Got == 0) {
      Data.resize(Done);
      break;
    }
    Done += static_cast<size_t>(Got);
  }
  return Data;
}

// Takes the lock of the session in Dir. Returns -1 when the lock file was
// moved or replaced before the lock was taken, so the caller tries again.
cxx20::expected<int, std::string> lockSession(const std::filesystem::path &Dir,
                                              std::string_view Name) {
  const auto LockPath = Dir / "lock";
  const int Fd = ::open(LockPath.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (Fd < 0) {
    if (errno == ENOENT) {
      return -1;
    }
    return cxx20::unexpected("cannot open "s + LockPath.string() + ": "s +
                             systemError(errno));
  }
  while (::flock(Fd, LOCK_EX | LOCK_NB) != 0) {
    const int Error = errno;
    if (Error == EINTR) {
      continue;
    }
    ::close(Fd);
    if (Error == EWOULDBLOCK) {
      return cxx20::unexpected("session \""s + std::string(Name) +
                               "\" is in use by another command"s);
    }
    return cxx20::unexpected("cannot lock "s + LockPath.string() + ": "s +
                             systemError(Error));
  }
  struct stat Held;
  struct stat Named;
  if (::fstat(Fd, &Held) != 0) {
    const int Error = errno;
    ::close(Fd);
    return cxx20::unexpected("cannot stat "s + LockPath.string() + ": "s +
                             systemError(Error));
  }
  if (::stat(LockPath.c_str(), &Named) != 0) {
    const int Error = errno;
    ::close(Fd);
    if (Error == ENOENT) {
      return -1;
    }
    return cxx20::unexpected("cannot stat "s + LockPath.string() + ": "s +
                             systemError(Error));
  }
  if (Held.st_dev != Named.st_dev || Held.st_ino != Named.st_ino) {
    ::close(Fd);
    return -1;
  }
  return Fd;
}

uint64_t epochMs() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}

// Moves the session in Dir aside to <Dir>.old-<ms>, under its lock.
cxx20::expected<void, std::string>
moveSessionAside(const std::filesystem::path &Dir, std::string_view Name) {
  while (true) {
    struct stat Info;
    if (::stat(Dir.c_str(), &Info) != 0) {
      if (errno == ENOENT) {
        return {};
      }
      return cxx20::unexpected("cannot stat "s + Dir.string() + ": "s +
                               systemError(errno));
    }
    auto Lock = lockSession(Dir, Name);
    if (!Lock) {
      return cxx20::unexpected(std::move(Lock.error()));
    }
    if (*Lock < 0) {
      continue;
    }
    auto Old = Dir;
    Old += ".old-"s + std::to_string(epochMs());
    if (::rename(Dir.c_str(), Old.c_str()) != 0) {
      const int Error = errno;
      ::close(*Lock);
      return cxx20::unexpected("cannot move "s + Dir.string() + " to "s +
                               Old.string() + ": "s + systemError(Error));
    }
    auto Synced = syncDir(parentOf(Dir));
    ::close(*Lock);
    return Synced;
  }
}

SessionError unavailable(std::string Message) {
  return SessionError{SessionError::Kind::Unavailable, std::move(Message),
                      LimitScope::Entry, 0, std::nullopt};
}

std::string brokenMessage(const std::filesystem::path &LogPath) {
  return "cannot write "s + LogPath.string() +
         ": an earlier failed write could not be undone"s;
}

SessionError invalid(std::string Message) {
  return SessionError{SessionError::Kind::InvalidArgument, std::move(Message),
                      LimitScope::Entry, 0, std::nullopt};
}

SessionError tooLarge(std::string Message, LimitScope Scope, uint64_t Limit,
                      std::optional<uint32_t> Index) {
  return SessionError{SessionError::Kind::TooLarge, std::move(Message), Scope,
                      Limit, Index};
}

} // namespace

bool operator==(const JournalEnd &Lhs, const JournalEnd &Rhs) noexcept {
  return Lhs.Last == Rhs.Last;
}

uint32_t logCrc32(cxx20::span<const uint8_t> Data) noexcept {
  uint32_t Crc = 0xFFFFFFFFu;
  for (const uint8_t Byte : Data) {
    Crc = CrcTable[(Crc ^ Byte) & 0xFFu] ^ (Crc >> 8);
  }
  return Crc ^ 0xFFFFFFFFu;
}

SessionStore::SessionStore(int LockFd, int Fd, std::filesystem::path LogPath,
                           std::string Author, Clock Now) noexcept
    : LockFd(LockFd), Fd(Fd), LogPath(std::move(LogPath)),
      Author(std::move(Author)), Now(std::move(Now)),
      Listeners(std::make_shared<Subscribers>()) {}

SessionStore::~SessionStore() noexcept {
  if (Fd >= 0) {
    ::close(Fd);
  }
  if (LockFd >= 0) {
    ::close(LockFd);
  }
}

cxx20::expected<std::unique_ptr<SessionStore>, std::string>
SessionStore::open(const std::filesystem::path &SessionDir,
                   std::string_view Name, std::string Author, bool Fresh,
                   Clock Now) {
  if (!isValidSessionName(Name)) {
    return cxx20::unexpected("invalid session name \""s + std::string(Name) +
                             "\""s);
  }
  if (!Now) {
    Now = epochMs;
  }
  const auto Dir = SessionDir / std::filesystem::path(Name);
  if (Fresh) {
    if (auto Moved = moveSessionAside(Dir, Name); !Moved) {
      return cxx20::unexpected(std::move(Moved.error()));
    }
  }
  int LockFd = -1;
  while (LockFd < 0) {
    if (auto Made = makeDirs(Dir); !Made) {
      return cxx20::unexpected(std::move(Made.error()));
    }
    auto Lock = lockSession(Dir, Name);
    if (!Lock) {
      return cxx20::unexpected(std::move(Lock.error()));
    }
    LockFd = *Lock;
  }

  auto LogPath = Dir / "log";
  const int Fd = ::open(LogPath.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (Fd < 0) {
    const int Error = errno;
    ::close(LockFd);
    return cxx20::unexpected("cannot open "s + LogPath.string() + ": "s +
                             systemError(Error));
  }
  std::unique_ptr<SessionStore> Store(
      new SessionStore(LockFd, Fd, LogPath, std::move(Author), std::move(Now)));

  auto Log = readAll(Fd, LogPath);
  if (!Log) {
    return cxx20::unexpected(std::move(Log.error()));
  }
  if (auto Recovered = Store->recover(std::move(*Log)); !Recovered) {
    return cxx20::unexpected(std::move(Recovered.error()));
  }
  return Store;
}

cxx20::expected<void, std::string>
SessionStore::recover(std::vector<uint8_t> Log) {
  const auto Damaged = [this](uint64_t Offset) {
    return cxx20::unexpected("session log "s + LogPath.string() +
                             " is damaged at offset "s +
                             std::to_string(Offset) +
                             "; move the session aside or use --new-session"s);
  };
  const auto Failed = [this](std::string_view What, int Error) {
    return cxx20::unexpected("cannot "s + std::string(What) + " "s +
                             LogPath.string() + ": "s + systemError(Error));
  };
  int Error = 0;
  if (Log.size() < LogMagic.size() &&
      std::equal(Log.begin(), Log.end(), LogMagic.begin())) {
    const auto *Magic = reinterpret_cast<const uint8_t *>(LogMagic.data());
    if (!writeAll(Fd, {Magic, LogMagic.size()}, 0, Error) ||
        !syncFd(Fd, Error)) {
      return Failed("write"sv, Error);
    }
    if (auto Synced = syncDir(parentOf(LogPath)); !Synced) {
      return Synced;
    }
    LogSize = LogMagic.size();
    return {};
  }
  if (Log.size() < LogMagic.size() ||
      !std::equal(LogMagic.begin(), LogMagic.end(), Log.begin())) {
    return Damaged(0);
  }

  const cxx20::span<const uint8_t> Data(Log);
  uint64_t Offset = LogMagic.size();
  while (Offset < Data.size()) {
    const auto Record = readRecord(Data, Offset);
    switch (Record.Code) {
    case LogRecord::Status::Ok:
      if (auto Applied = replayRecord(Record.Payload); !Applied) {
        spdlog::debug("session log {}: bad record at offset {}: {}"sv,
                      LogPath.string(), Offset, Applied.error());
        return Damaged(Offset);
      }
      Offset += Record.Size;
      continue;
    case LogRecord::Status::TooLong:
      return Damaged(Offset);
    case LogRecord::Status::BadCrc:
      if (Offset + Record.Size != Data.size() &&
          !std::all_of(Data.begin() + static_cast<ptrdiff_t>(Offset),
                       Data.end(), [](uint8_t Byte) { return Byte == 0; })) {
        return Damaged(Offset);
      }
      break;
    case LogRecord::Status::CutOff:
      break;
    }
    if (!truncateFd(Fd, Offset, Error) || !syncFd(Fd, Error)) {
      return Failed("truncate"sv, Error);
    }
    spdlog::warn("session log {}: dropped a cut-off record at offset {}"sv,
                 LogPath.string(), Offset);
    break;
  }
  LogSize = Offset;
  return {};
}

cxx20::expected<void, std::string>
SessionStore::replayRecord(cxx20::span<const uint8_t> Payload) {
  Decoder In(Payload);
  const auto Type = In.u8();
  if (!Type) {
    return cxx20::unexpected("empty payload"s);
  }
  if (*Type == ClearRecord) {
    const auto Seq = In.u64();
    const auto Version = In.u64();
    if (!Seq || !Version || !In.done()) {
      return cxx20::unexpected("bad clear record"s);
    }
    forget();
    SeqCounter = std::max(SeqCounter, *Seq);
    VersionCounter = std::max(VersionCounter, *Version);
    return {};
  }
  if (*Type != CommitRecord) {
    return cxx20::unexpected("unknown record type "s + std::to_string(*Type));
  }

  const auto AtMs = In.u64();
  std::optional<std::string> CommitId;
  if (!AtMs || !In.optStr(CommitId)) {
    return cxx20::unexpected("short commit header"s);
  }
  auto RecordAuthor = In.str();
  const auto Count = In.u32();
  if (!RecordAuthor || !Count) {
    return cxx20::unexpected("short commit header"s);
  }
  std::vector<SessionEntry> NewEntries;
  uint64_t Seq = SeqCounter;
  for (uint32_t I = 0; I < *Count; ++I) {
    const auto EntrySeq = In.u64();
    auto Kind = In.str();
    auto Data = In.bytes();
    if (!EntrySeq || !Kind || !Data) {
      return cxx20::unexpected("short entry"s);
    }
    if (*EntrySeq != Seq + 1) {
      return cxx20::unexpected("entry seq "s + std::to_string(*EntrySeq) +
                               " does not follow "s + std::to_string(Seq));
    }
    Seq = *EntrySeq;
    NewEntries.push_back(SessionEntry{Seq, *RecordAuthor, *AtMs,
                                      std::move(*Kind), std::move(*Data)});
  }
  const auto HasState = In.u8();
  if (!HasState || *HasState > 1) {
    return cxx20::unexpected("bad state flag"s);
  }
  std::optional<uint64_t> VersionNumber;
  std::optional<std::vector<uint8_t>> Value;
  if (*HasState == 1) {
    VersionNumber = In.u64();
    Value = In.bytes();
    if (!VersionNumber || !Value) {
      return cxx20::unexpected("short state"s);
    }
    if (*VersionNumber <= VersionCounter) {
      return cxx20::unexpected(
          "state version "s + std::to_string(*VersionNumber) +
          " does not follow "s + std::to_string(VersionCounter));
    }
  }
  if (!In.done()) {
    return cxx20::unexpected("trailing bytes"s);
  }

  SeqCounter = Seq;
  for (auto &Entry : NewEntries) {
    Entries.push_back(std::move(Entry));
  }
  Committed Result{end(), std::nullopt};
  if (VersionNumber) {
    VersionCounter = *VersionNumber;
    Result.Version = versionName(*VersionNumber);
    State = SessionState{std::move(*Value), *Result.Version, Result.End};
  }
  if (CommitId) {
    retain(*CommitId, Result);
  }
  return {};
}

JournalEnd SessionStore::end() const noexcept {
  if (Entries.empty()) {
    return JournalEnd{};
  }
  return JournalEnd{Entries.back().Seq};
}

Snapshot SessionStore::current() const { return Snapshot{State, end()}; }

void SessionStore::retain(const std::string &Id, const Committed &Result) {
  if (auto It = Retained.find(Id); It != Retained.end()) {
    It->second = Result;
    return;
  }
  Retained.emplace(Id, Result);
  RetainedOrder.push_back(Id);
  while (RetainedOrder.size() > RetainedCommitIds) {
    Retained.erase(RetainedOrder.front());
    RetainedOrder.pop_front();
  }
}

void SessionStore::forget() noexcept {
  Entries.clear();
  State.reset();
  Retained.clear();
  RetainedOrder.clear();
}

SessionResult<void> SessionStore::append(const std::vector<uint8_t> &Record) {
  int Error = 0;
  if (writeAll(Fd, Record, LogSize, Error) && syncFd(Fd, Error)) {
    LogSize += Record.size();
    return {};
  }
  int TruncateError = 0;
  if (!truncateFd(Fd, LogSize, TruncateError)) {
    Broken = true;
  }
  return cxx20::unexpected(unavailable("cannot write "s + LogPath.string() +
                                       ": "s + systemError(Error)));
}

SessionResult<CommitResult>
SessionStore::commit(std::vector<NewEntry> NewEntries,
                     std::optional<std::vector<uint8_t>> NewState,
                     CommitOptions Options) {
  if (Broken) {
    return cxx20::unexpected(unavailable(brokenMessage(LogPath)));
  }
  if (Options.CommitId) {
    const auto &Id = *Options.CommitId;
    if (Id.empty()) {
      return cxx20::unexpected(invalid("the commit id is empty"s));
    }
    if (Id.size() > MaxCommitIdBytes) {
      return cxx20::unexpected(invalid("the commit id is over "s +
                                       std::to_string(MaxCommitIdBytes) +
                                       " bytes"s));
    }
    if (auto It = Retained.find(Id); It != Retained.end()) {
      return It->second;
    }
  }

  if (NewState && (!Options.RequireState || !Options.RequireEnd)) {
    return cxx20::unexpected(
        invalid("a state write requires both conditions"s));
  }
  for (size_t I = 0; I < NewEntries.size(); ++I) {
    if (NewEntries[I].Kind.size() > MaxKindBytes) {
      return cxx20::unexpected(
          invalid("the kind of entry "s + std::to_string(I) + " is over "s +
                  std::to_string(MaxKindBytes) + " bytes"s));
    }
  }

  const auto End = end();
  bool Stale = Options.RequireEnd && !(*Options.RequireEnd == End);
  if (Options.RequireState) {
    const auto &Want = Options.RequireState->Version;
    if (Want ? (!State || State->Version != *Want) : State.has_value()) {
      Stale = true;
    }
  }
  if (Stale) {
    return current();
  }

  uint64_t Total = 0;
  for (size_t I = 0; I < NewEntries.size(); ++I) {
    const auto Size = NewEntries[I].Data.size();
    if (Size > MaxEntryBytes) {
      return cxx20::unexpected(tooLarge(
          "entry "s + std::to_string(I) + " is over the entry limit of "s +
              std::to_string(MaxEntryBytes) + " bytes"s,
          LimitScope::Entry, MaxEntryBytes, static_cast<uint32_t>(I)));
    }
    Total += Size + NewEntries[I].Kind.size() + EntryOverheadBytes;
  }
  if (NewState) {
    if (NewState->size() > MaxStateBytes) {
      return cxx20::unexpected(
          tooLarge("the state is over the state limit of "s +
                       std::to_string(MaxStateBytes) + " bytes"s,
                   LimitScope::Entry, MaxStateBytes, std::nullopt));
    }
    Total += NewState->size();
  }
  if (Total > MaxCommitBytes) {
    return cxx20::unexpected(
        tooLarge("the commit is over the commit limit of "s +
                     std::to_string(MaxCommitBytes) + " bytes"s,
                 LimitScope::Session, MaxCommitBytes, std::nullopt));
  }

  if (NewEntries.empty() && !NewState) {
    return Committed{End, std::nullopt};
  }

  const uint64_t AtMs = Now();
  const uint64_t FirstSeq = SeqCounter + 1;
  const uint64_t VersionNumber = VersionCounter + 1;
  Encoder Payload;
  Payload.u8(CommitRecord);
  Payload.u64(AtMs);
  Payload.optStr(Options.CommitId);
  Payload.str(Author);
  Payload.u32(static_cast<uint32_t>(NewEntries.size()));
  for (size_t I = 0; I < NewEntries.size(); ++I) {
    Payload.u64(FirstSeq + I);
    Payload.str(NewEntries[I].Kind);
    Payload.str({reinterpret_cast<const char *>(NewEntries[I].Data.data()),
                 NewEntries[I].Data.size()});
  }
  Payload.u8(NewState ? 1 : 0);
  if (NewState) {
    Payload.u64(VersionNumber);
    Payload.str(
        {reinterpret_cast<const char *>(NewState->data()), NewState->size()});
  }
  if (Payload.Bytes.size() > MaxRecordBytes) {
    return cxx20::unexpected(
        tooLarge("the commit record is over the record limit of "s +
                     std::to_string(MaxRecordBytes) + " bytes"s,
                 LimitScope::Session, MaxRecordBytes, std::nullopt));
  }
  if (auto Written = append(frameRecord(Payload.Bytes)); !Written) {
    return cxx20::unexpected(std::move(Written.error()));
  }

  const bool Appended = !NewEntries.empty();
  for (size_t I = 0; I < NewEntries.size(); ++I) {
    Entries.push_back(SessionEntry{FirstSeq + I, Author, AtMs,
                                   std::move(NewEntries[I].Kind),
                                   std::move(NewEntries[I].Data)});
  }
  SeqCounter += NewEntries.size();
  Committed Result{end(), std::nullopt};
  if (NewState) {
    VersionCounter = VersionNumber;
    Result.Version = versionName(VersionNumber);
    State = SessionState{std::move(*NewState), *Result.Version, Result.End};
  }
  if (Options.CommitId) {
    retain(*Options.CommitId, Result);
  }
  if (Appended) {
    notify(SessionChange::Appended);
  }
  return Result;
}

std::vector<SessionEntry> SessionStore::read(uint64_t Start,
                                             uint32_t Max) const {
  const auto Begin = std::lower_bound(
      Entries.begin(), Entries.end(), Start,
      [](const SessionEntry &Entry, uint64_t Seq) { return Entry.Seq < Seq; });
  const auto Count =
      std::min<uint64_t>({static_cast<uint64_t>(std::min(Max, MaxReadPage)),
                          static_cast<uint64_t>(Entries.end() - Begin)});
  return std::vector<SessionEntry>(Begin,
                                   Begin + static_cast<ptrdiff_t>(Count));
}

SessionResult<void> SessionStore::clear() {
  if (Broken) {
    return cxx20::unexpected(unavailable(brokenMessage(LogPath)));
  }
  Encoder Payload;
  Payload.u8(ClearRecord);
  Payload.u64(SeqCounter);
  Payload.u64(VersionCounter);
  Encoder File;
  File.raw(
      {reinterpret_cast<const uint8_t *>(LogMagic.data()), LogMagic.size()});
  File.raw(frameRecord(Payload.Bytes));

  const auto Dir = parentOf(LogPath);
  const auto TmpPath = Dir / "log.tmp";
  const int TmpFd =
      ::open(TmpPath.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (TmpFd < 0) {
    return cxx20::unexpected(unavailable("cannot open "s + TmpPath.string() +
                                         ": "s + systemError(errno)));
  }
  int Error = 0;
  if (!writeAll(TmpFd, File.Bytes, 0, Error) || !syncFd(TmpFd, Error)) {
    ::close(TmpFd);
    ::unlink(TmpPath.c_str());
    return cxx20::unexpected(unavailable("cannot write "s + TmpPath.string() +
                                         ": "s + systemError(Error)));
  }
  if (::rename(TmpPath.c_str(), LogPath.c_str()) != 0) {
    Error = errno;
    ::close(TmpFd);
    ::unlink(TmpPath.c_str());
    return cxx20::unexpected(unavailable("cannot rename "s + TmpPath.string() +
                                         ": "s + systemError(Error)));
  }
  ::close(Fd);
  Fd = TmpFd;
  LogSize = File.Bytes.size();
  auto Synced = syncDir(Dir);
  forget();
  notify(SessionChange::Cleared);
  if (!Synced) {
    return cxx20::unexpected(unavailable(std::move(Synced.error())));
  }
  return {};
}

SessionStore::Subscription
SessionStore::subscribe(std::function<void(SessionChange)> OnChange) {
  const uint64_t Id = Listeners->NextId++;
  Listeners->Callbacks.emplace(Id, std::move(OnChange));
  return Subscription(Listeners, Id);
}

void SessionStore::notify(SessionChange Change) {
  const auto List = Listeners;
  std::vector<uint64_t> Ids;
  Ids.reserve(List->Callbacks.size());
  for (const auto &Callback : List->Callbacks) {
    Ids.push_back(Callback.first);
  }
  for (const auto Id : Ids) {
    auto It = List->Callbacks.find(Id);
    if (It == List->Callbacks.end()) {
      continue;
    }
    auto Callback = It->second;
    Callback(Change);
  }
}

SessionStore::Subscription::Subscription(Subscription &&Other) noexcept
    : List(std::move(Other.List)), Id(Other.Id) {
  Other.List.reset();
}

SessionStore::Subscription &
SessionStore::Subscription::operator=(Subscription &&Other) noexcept {
  if (this != &Other) {
    reset();
    List = std::move(Other.List);
    Id = Other.Id;
    Other.List.reset();
  }
  return *this;
}

SessionStore::Subscription::~Subscription() noexcept { reset(); }

void SessionStore::Subscription::reset() noexcept {
  if (auto Locked = List.lock()) {
    Locked->Callbacks.erase(Id);
  }
  List.reset();
}

} // namespace Agent
} // namespace WasmEdge
