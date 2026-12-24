// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors
// SDK-independent helpers for the SigmaStar IPU WASI-NN backend.
//
// These helpers are intentionally free of SigmaStar SDK headers so they can be
// unit-tested in the standard wasmedgeWasiNNTests target without a board or a
// licensed SDK installation. POSIX-only filesystem helpers are guarded so the
// header remains usable on Windows.
#pragma once

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "common/span.h"

#if !defined(_WIN32)
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace WasmEdge::Host::WASINN::SigmaStarIPUDetail {

// ---- minimal tar metadata parsing ------------------------------------------
// Parse the 12-byte octal size field of a ustar header.
inline bool octalToSize(const char *Field, size_t &Out) noexcept {
  size_t Value = 0;
  bool Any = false;
  for (int I = 0; I < 12; ++I) {
    char C = Field[I];
    if (C == ' ' || C == '\0')
      continue;
    if (C < '0' || C > '7')
      return false;
    Value = Value * 8 + static_cast<size_t>(C - '0');
    Any = true;
  }
  Out = Value;
  return Any || Value == 0;
}

// Tar names are interpreted by std::filesystem, so both separator styles,
// parent traversal and drive prefixes must be rejected.
inline bool safeRelativePath(const std::string &Name) noexcept {
  if (Name.empty() || Name[0] == '/' || Name[0] == '\\')
    return false;
  if (Name.find("..") != std::string::npos ||
      Name.find('\\') != std::string::npos || Name.find(':') != std::string::npos)
    return false;
  return true;
}

// Hard caps on host-side extraction. Files and newly created directories share
// one entry budget so a crafted archive cannot inflate the directory count
// beyond the file cap (inode exhaustion).
constexpr uint64_t MaxExtractedBytes = 2ULL * 1024 * 1024 * 1024; // 2 GiB
constexpr size_t MaxExtractedEntries = 4096;

struct ExtractionBudget {
  uint64_t Bytes = 0;
  size_t Entries = 0;
  bool addEntry() noexcept {
    if (Entries >= MaxExtractedEntries)
      return false;
    ++Entries;
    return true;
  }
  bool addBytes(uint64_t N) noexcept {
    if (N > MaxExtractedBytes - Bytes)
      return false;
    Bytes += N;
    return true;
  }
};

constexpr size_t TarBlockSize = 512;

struct TarEntry {
  std::string Name;
  size_t Size = 0;
  char Type = 0;
  bool End = false;
};

// Parse one ustar block without touching the filesystem. Splitting this out
// from extractTar() makes guest-controlled archive metadata unit-testable in
// a default build. An all-zero block marks the end of the archive.
inline bool parseTarEntry(WasmEdge::Span<const uint8_t> Tar, size_t Off,
                          TarEntry &Out) noexcept {
  if (Off > Tar.size() || TarBlockSize > Tar.size() - Off)
    return false;
  const uint8_t *Hdr = Tar.data() + Off;
  bool AllZero = true;
  for (size_t I = 0; I < TarBlockSize; ++I) {
    if (Hdr[I] != 0) {
      AllZero = false;
      break;
    }
  }
  if (AllZero) {
    Out = TarEntry{};
    Out.End = true;
    return true;
  }

  char NameBuf[101] = {};
  std::memcpy(NameBuf, Hdr, 100);
  char PrefixBuf[156] = {};
  std::memcpy(PrefixBuf, Hdr + 345, 155);
  auto stripTail = [](std::string &S) {
    while (!S.empty() && (S.back() == '\0' || S.back() == ' '))
      S.pop_back();
  };
  std::string Prefix(PrefixBuf);
  stripTail(Prefix);
  std::string Name(NameBuf);
  stripTail(Name);
  if (!Prefix.empty())
    Name = Prefix + "/" + Name;

  size_t Size = 0;
  if (!octalToSize(reinterpret_cast<const char *>(Hdr + 124), Size))
    return false;

  Out = TarEntry{std::move(Name), Size, static_cast<char>(Hdr[156]), false};
  return true;
}

#if !defined(_WIN32)
// ---- POSIX filesystem extraction (SDK-independent) ------------------------
// These helpers live in the SDK-independent header so the real filesystem
// extraction path -- not only tar metadata parsing -- is unit-testable in a
// default build (review: test extraction for traversal and resource limits).
class ScopedFd {
public:
  explicit ScopedFd(int Fd = -1) noexcept : Fd_(Fd) {}
  ~ScopedFd() noexcept { reset(); }
  ScopedFd(const ScopedFd &) = delete;
  ScopedFd &operator=(const ScopedFd &) = delete;
  ScopedFd(ScopedFd &&Other) noexcept : Fd_(Other.Fd_) { Other.Fd_ = -1; }
  ScopedFd &operator=(ScopedFd &&Other) noexcept {
    if (this != &Other) {
      reset();
      Fd_ = Other.Fd_;
      Other.Fd_ = -1;
    }
    return *this;
  }
  int get() const noexcept { return Fd_; }
  bool valid() const noexcept { return Fd_ >= 0; }
  int release() noexcept {
    int F = Fd_;
    Fd_ = -1;
    return F;
  }
  void reset(int Fd = -1) noexcept {
    if (Fd_ >= 0)
      ::close(Fd_);
    Fd_ = Fd;
  }

private:
  int Fd_;
};

// Open every parent directory component of Rel starting from a pinned root
// descriptor. Each component is opened with O_NOFOLLOW|O_DIRECTORY so no
// symlink is ever followed, and missing directories are created atomically
// with owner-only permissions.
inline ScopedFd openParentDirAt(int RootFd, const std::filesystem::path &Rel,
                                ExtractionBudget &Budget) noexcept {
  const auto Parent = Rel.parent_path();
  if (Parent.is_absolute())
    return ScopedFd();
  int Cur = ::openat(RootFd, ".", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (Cur < 0)
    return ScopedFd();
  ScopedFd Current(Cur);
  for (const auto &Part : Parent) {
    const std::string Name = Part.string();
    if (Name.empty() || Name == ".")
      continue;
    if (Name == ".." || Name == "/")
      return ScopedFd();
    int Next = ::openat(Current.get(), Name.c_str(),
                        O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (Next < 0) {
      if (errno != ENOENT)
        return ScopedFd();
      if (!Budget.addEntry())
        return ScopedFd();
      if (::mkdirat(Current.get(), Name.c_str(), S_IRWXU) != 0)
        return ScopedFd();
      Next = ::openat(Current.get(), Name.c_str(),
                      O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    }
    if (Next < 0)
      return ScopedFd();
    Current.reset(Next);
  }
  return Current;
}

// Create one regular file relative to a pinned parent descriptor. The leaf is
// also opened with O_NOFOLLOW so a planted symlink cannot redirect the write.
inline bool writeFileAt(int ParentFd, const std::string &Leaf,
                        const uint8_t *Data, size_t Size,
                        ExtractionBudget &Budget) noexcept {
  if (Leaf.empty() || Leaf == "." || Leaf == ".." ||
      Leaf.find('/') != std::string::npos || Leaf.find('\\') != std::string::npos)
    return false;
  if (!Budget.addEntry() || !Budget.addBytes(Size))
    return false;
  int Fd = ::openat(ParentFd, Leaf.c_str(),
                    O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC,
                    S_IRUSR | S_IWUSR);
  if (Fd < 0)
    return false;
  ScopedFd Out(Fd);
  size_t Written = 0;
  while (Written < Size) {
    const ssize_t N = ::write(Out.get(), Data + Written, Size - Written);
    if (N < 0) {
      if (errno == EINTR)
        continue;
      return false;
    }
    if (N == 0)
      return false;
    Written += static_cast<size_t>(N);
  }
  return true;
}

// Verify that a directory tree contains only regular files and directories,
// with no symbolic links at any level. Called immediately before every SDK
// read so a guest that can write the staging parent cannot redirect model or
// tokenizer reads to a path outside the preopen (review: no-follow tree).
inline bool verifyTreeNoFollow(int DirFd, size_t Depth,
                               ExtractionBudget &Budget) noexcept {
  if (Depth > 16 || !Budget.addEntry())
    return false;
  DIR *D = ::fdopendir(::dup(DirFd));
  if (D == nullptr)
    return false;
  bool Ok = true;
  while (struct dirent *De = ::readdir(D)) {
    const char *Name = De->d_name;
    if (std::strcmp(Name, ".") == 0 || std::strcmp(Name, "..") == 0)
      continue;
    int Fd = ::openat(DirFd, Name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (Fd < 0) {
      Ok = false;
      break;
    }
    struct stat St {};
    if (::fstat(Fd, &St) != 0) {
      ::close(Fd);
      Ok = false;
      break;
    }
    if (S_ISDIR(St.st_mode)) {
      int Sub = ::openat(DirFd, Name,
                         O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
      ::close(Fd);
      if (Sub < 0) {
        Ok = false;
        break;
      }
      Ok = verifyTreeNoFollow(Sub, Depth + 1, Budget);
      ::close(Sub);
    } else if (S_ISREG(St.st_mode)) {
      ::close(Fd);
    } else {
      ::close(Fd);
      Ok = false;
    }
    if (!Ok)
      break;
  }
  ::closedir(D);
  return Ok;
}

inline bool verifyTreeNoFollow(int DirFd) noexcept {
  ExtractionBudget Budget;
  return verifyTreeNoFollow(DirFd, 0, Budget);
}

// Make an owned staging tree immutable to a guest that runs as the same OS
// user but holds a writable preopen over the staging parent: every directory
// becomes 0500 and every regular file 0400. The guest can no longer rename a
// planted symlink into a model/tokenizer filename, so descriptor-bound SDK
// reads (/proc/self/fd/N/<file>) cannot be redirected outside the preopen.
// Any symlink or special file in the tree is rejected. Depth is bounded.
inline bool makeTreeReadOnly(int DirFd, size_t Depth) noexcept {
  if (Depth > 16)
    return false;
  DIR *D = ::fdopendir(::dup(DirFd));
  if (D == nullptr)
    return false;
  bool Ok = true;
  while (struct dirent *De = ::readdir(D)) {
    const char *Name = De->d_name;
    if (std::strcmp(Name, ".") == 0 || std::strcmp(Name, "..") == 0)
      continue;
    int Fd = ::openat(DirFd, Name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (Fd < 0) {
      Ok = false;
      break;
    }
    struct stat St {};
    if (::fstat(Fd, &St) != 0) {
      ::close(Fd);
      Ok = false;
      break;
    }
    if (S_ISDIR(St.st_mode)) {
      if (::fchmod(Fd, S_IRUSR | S_IXUSR) != 0) { // 0500
        ::close(Fd);
        Ok = false;
        break;
      }
      int Sub = ::openat(DirFd, Name,
                         O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
      ::close(Fd);
      if (Sub < 0) {
        Ok = false;
        break;
      }
      Ok = makeTreeReadOnly(Sub, Depth + 1);
      ::close(Sub);
    } else if (S_ISREG(St.st_mode)) {
      const bool Changed = ::fchmod(Fd, S_IRUSR) == 0; // 0400
      ::close(Fd);
      if (!Changed) {
        Ok = false;
        break;
      }
    } else {
      ::close(Fd);
      Ok = false;
    }
    if (!Ok)
      break;
  }
  ::closedir(D);
  return Ok;
}

inline bool makeTreeReadOnly(int DirFd) noexcept {
  return makeTreeReadOnly(DirFd, 0);
}

// Create a fresh, owner-only directory atomically (mkdtemp applies 0700).
inline std::filesystem::path createPrivateTempDir(
    const std::filesystem::path &Base) noexcept {
  constexpr const char *Prefix = "wasinn_sigs_ipu_";
  std::string Tmpl = (Base / (std::string(Prefix) + "XXXXXX")).string();
  std::vector<char> Buf(Tmpl.begin(), Tmpl.end());
  Buf.push_back('\0');
  if (::mkdtemp(Buf.data()) == nullptr)
    return {};
  return std::filesystem::path(Buf.data());
}

// Extract a ustar archive into Dest using descriptor-relative, no-follow
// operations. Returns false on any malformed entry, traversal, planted link or
// budget overflow. The yaml-free implementation is shared with unit tests.
inline bool extractTar(WasmEdge::Span<const uint8_t> Tar,
                       const std::filesystem::path &Dest) noexcept {
  size_t Off = 0;
  const size_t Total = Tar.size();
  ExtractionBudget Budget;
  ScopedFd Root(
      ::open(Dest.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  if (!Root.valid())
    return false;
  while (Off + TarBlockSize <= Total) {
    TarEntry Entry;
    if (!parseTarEntry(Tar, Off, Entry))
      return false;
    if (Entry.End)
      return true;
    const std::string &Name = Entry.Name;
    const size_t FileSize = Entry.Size;
    const char TypeFlag = Entry.Type;
    Off += TarBlockSize;
    if (Off + FileSize > Total)
      return false;
    const bool IsFile = (TypeFlag == '0' || TypeFlag == '\0');
    if (IsFile && safeRelativePath(Name)) {
      const std::filesystem::path Rel(Name);
      ScopedFd Parent = openParentDirAt(Root.get(), Rel, Budget);
      if (!Parent.valid())
        return false;
      if (!writeFileAt(Parent.get(), Rel.filename().string(), Tar.data() + Off,
                       FileSize, Budget))
        return false;
    }
    Off += (FileSize + TarBlockSize - 1) / TarBlockSize * TarBlockSize;
  }
  return false; // no end-of-archive marker
}
#endif // !_WIN32

// Restore owner write permission on a sealed tree so remove_all() can delete
// it on graph reload/destruction. Sealed directories are 0500 (r-x) so they
// are still traversable; files are 0400. Pure std::filesystem: available on
// all platforms.
inline void restoreTreeWritable(const std::filesystem::path &Root) noexcept {
  std::error_code EC;
  if (!std::filesystem::exists(Root, EC) || EC)
    return;
  for (std::filesystem::recursive_directory_iterator It(
           Root, std::filesystem::directory_options::skip_permission_denied, EC),
       End;
       It != End && !EC; It.increment(EC)) {
    const auto Mode = It->is_directory(EC)
                          ? std::filesystem::perms::owner_read |
                                std::filesystem::perms::owner_write |
                                std::filesystem::perms::owner_exec
                          : std::filesystem::perms::owner_read |
                                std::filesystem::perms::owner_write;
    std::filesystem::permissions(It->path(), Mode,
                                 std::filesystem::perm_options::replace, EC);
  }
  if (!EC)
    std::filesystem::permissions(
        Root,
        std::filesystem::perms::owner_read | std::filesystem::perms::owner_write |
            std::filesystem::perms::owner_exec,
        std::filesystem::perm_options::replace, EC);
}

// ---- UTF-8 stream boundaries ----------------------------------------------
// Longest prefix of S that is well-formed UTF-8 according to Unicode scalar
// value limits. A trailing partial sequence is held back for the next token.
inline size_t utf8SafePrefixLength(const std::string &S) noexcept {
  size_t I = 0;
  while (I < S.size()) {
    const unsigned char C0 = static_cast<unsigned char>(S[I]);
    size_t Need = 0;
    unsigned char Lo2 = 0x80, Hi2 = 0xBF;
    if (C0 < 0x80) {
      ++I;
      continue;
    }
    if (C0 >= 0xC2 && C0 <= 0xDF) {
      Need = 2;
    } else if (C0 >= 0xE0 && C0 <= 0xEF) {
      Need = 3;
      if (C0 == 0xE0)
        Lo2 = 0xA0;
      else if (C0 == 0xED)
        Hi2 = 0x9F;
    } else if (C0 >= 0xF0 && C0 <= 0xF4) {
      Need = 4;
      if (C0 == 0xF0)
        Lo2 = 0x90;
      else if (C0 == 0xF4)
        Hi2 = 0x8F;
    } else {
      return I;
    }
    if (I + Need > S.size())
      return I;
    const unsigned char C1 = static_cast<unsigned char>(S[I + 1]);
    if (C1 < Lo2 || C1 > Hi2)
      return I;
    bool Valid = true;
    for (size_t J = 2; J < Need; ++J) {
      const unsigned char C = static_cast<unsigned char>(S[I + J]);
      if (C < 0x80 || C > 0xBF) {
        Valid = false;
        break;
      }
    }
    if (!Valid)
      return I;
    I += Need;
  }
  return I;
}

// Append one incrementally decoded token and return only the bytes that are
// now safe to emit. Pending holds the not-yet-emitted (possibly partial UTF-8)
// tail. This decodes each token exactly once: O(total bytes) instead of the
// O(N^2) full-prefix decoding of earlier revisions (review: incremental
// decoding).
inline std::string appendDecodePiece(std::string &Pending,
                                     const std::string &Piece) noexcept {
  Pending += Piece;
  const size_t Safe = utf8SafePrefixLength(Pending);
  std::string Out = Pending.substr(0, Safe);
  Pending.erase(0, Safe);
  return Out;
}

// ---- guest-controlled metadata JSON ---------------------------------------
inline size_t skipJsonWhitespace(const std::string &S, size_t I) noexcept {
  while (I < S.size()) {
    const char C = S[I];
    if (C == ' ' || C == '\t' || C == '\n' || C == '\r')
      ++I;
    else
      break;
  }
  return I;
}

inline bool skipJsonString(const std::string &S, size_t &I) noexcept {
  if (I >= S.size() || S[I] != '"')
    return false;
  ++I;
  while (I < S.size()) {
    const char C = S[I++];
    if (C == '\\') {
      if (I >= S.size())
        return false;
      if (S[I] == 'u') {
        if (I + 4 >= S.size())
          return false;
        I += 5;
      } else {
        ++I;
      }
    } else if (C == '"') {
      return true;
    }
  }
  return false;
}

inline int hexDigit(char C) noexcept {
  if (C >= '0' && C <= '9')
    return C - '0';
  if (C >= 'a' && C <= 'f')
    return C - 'a' + 10;
  if (C >= 'A' && C <= 'F')
    return C - 'A' + 10;
  return -1;
}

inline bool readJsonString(const std::string &S, size_t &I,
                           std::string &Out) noexcept {
  if (I >= S.size() || S[I] != '"')
    return false;
  ++I;
  Out.clear();
  while (I < S.size()) {
    const unsigned char C = static_cast<unsigned char>(S[I++]);
    if (C == '"')
      return true;
    if (C == '\\') {
      if (I >= S.size())
        return false;
      const char E = S[I++];
      switch (E) {
      case '"':  Out += '"';  break;
      case '\\': Out += '\\'; break;
      case '/':  Out += '/';  break;
      case 'b':  Out += '\b'; break;
      case 'f':  Out += '\f'; break;
      case 'n':  Out += '\n'; break;
      case 'r':  Out += '\r'; break;
      case 't':  Out += '\t'; break;
      case 'u': {
        if (I + 4 > S.size())
          return false;
        unsigned Value = 0;
        for (size_t J = 0; J < 4; ++J) {
          const int D = hexDigit(S[I + J]);
          if (D < 0)
            return false;
          Value = (Value << 4) | static_cast<unsigned>(D);
        }
        I += 4;
        // Option names are ASCII; decode BMP ASCII escapes so an escaped key
        // such as "max_new_tok\u0065ns" still selects the option. Non-ASCII
        // escapes cannot name an option and are kept as a placeholder.
        Out += (Value <= 0x7F) ? static_cast<char>(Value) : '?';
        break;
      }
      default:
        return false;
      }
    } else {
      Out += static_cast<char>(C);
    }
  }
  return false;
}

// Skip one complete JSON value. Depth is capped to bound recursion on deeply
// nested guest input.
inline bool skipJsonValue(const std::string &S, size_t &I, int Depth) noexcept {
  if (Depth > 32)
    return false;
  I = skipJsonWhitespace(S, I);
  if (I >= S.size())
    return false;
  const char C = S[I];
  if (C == '"')
    return skipJsonString(S, I);
  if (C == '{' || C == '[') {
    const char Close = (C == '{') ? '}' : ']';
    const bool IsObject = (C == '{');
    ++I;
    I = skipJsonWhitespace(S, I);
    if (I < S.size() && S[I] == Close) {
      ++I;
      return true;
    }
    while (I < S.size()) {
      I = skipJsonWhitespace(S, I);
      if (I >= S.size())
        return false;
      if (IsObject) {
        if (!skipJsonString(S, I))
          return false;
        I = skipJsonWhitespace(S, I);
        if (I >= S.size() || S[I] != ':')
          return false;
        ++I;
      }
      if (!skipJsonValue(S, I, Depth + 1))
        return false;
      I = skipJsonWhitespace(S, I);
      if (I < S.size() && S[I] == ',') {
        ++I;
        continue;
      }
      if (I < S.size() && S[I] == Close) {
        ++I;
        return true;
      }
      return false;
    }
    return false;
  }
  const size_t Start = I;
  while (I < S.size()) {
    const char D = S[I];
    if (D == ',' || D == '}' || D == ']' || D == ' ' || D == '\t' ||
        D == '\n' || D == '\r')
      break;
    ++I;
  }
  return I > Start;
}

// A scalar JSON value is only complete when followed by a delimiter.
inline bool isJsonValueDelimiter(const std::string &S, size_t I) noexcept {
  if (I >= S.size())
    return true;
  const char C = S[I];
  return C == ',' || C == '}' || C == ' ' || C == '\t' || C == '\n' ||
         C == '\r';
}

// Generation settings supplied through the GGML/BitNet-compatible metadata
// tensor (set_input index 1). Defaults preserve the original behaviour.
struct GenerationSettings {
  int MaxNewTokens = 32;
  bool UseChatTemplate = true;
};

// Parse top-level "max_new_tokens" and "use_chat_template". Parsing starts
// from Base and only overwrites fields that are actually present and valid,
// so a partial update never resets an omitted setting (review: partial
// metadata updates).
inline GenerationSettings
parseGenerationSettings(WasmEdge::Span<const uint8_t> Meta,
                        GenerationSettings Base = {}) noexcept {
  GenerationSettings Out = Base;
  const std::string S(Meta.begin(), Meta.end());
  size_t I = skipJsonWhitespace(S, 0);
  if (I >= S.size() || S[I] != '{')
    return Out;
  ++I;
  I = skipJsonWhitespace(S, I);
  if (I < S.size() && S[I] == '}')
    return Out;
  while (I < S.size()) {
    I = skipJsonWhitespace(S, I);
    std::string Key;
    if (!readJsonString(S, I, Key))
      return Out;
    I = skipJsonWhitespace(S, I);
    if (I >= S.size() || S[I] != ':')
      return Out;
    ++I;
    I = skipJsonWhitespace(S, I);

    bool Handled = false;
    if (Key == "max_new_tokens") {
      int Value = 0;
      auto [Ptr, Ec] =
          std::from_chars(S.data() + I, S.data() + S.size(), Value);
      if (Ec == std::errc{} && Value > 0) {
        const size_t End = static_cast<size_t>(Ptr - S.data());
        if (isJsonValueDelimiter(S, End)) {
          Out.MaxNewTokens = Value;
          I = End;
          Handled = true;
        }
      }
    } else if (Key == "use_chat_template") {
      const size_t Start = I;
      if (Start + 5 <= S.size() && S.compare(Start, 5, "false") == 0 &&
          isJsonValueDelimiter(S, Start + 5)) {
        Out.UseChatTemplate = false;
        I = Start + 5;
        Handled = true;
      } else if (Start + 4 <= S.size() &&
                 S.compare(Start, 4, "true") == 0 &&
                 isJsonValueDelimiter(S, Start + 4)) {
        Out.UseChatTemplate = true;
        I = Start + 4;
        Handled = true;
      }
    }
    if (!Handled && !skipJsonValue(S, I, 0))
      return Out;
    I = skipJsonWhitespace(S, I);
    if (I < S.size() && S[I] == ',') {
      ++I;
      continue;
    }
    if (I < S.size() && S[I] == '}')
      break;
    return Out;
  }
  return Out;
}

inline int parseMaxNewTokens(WasmEdge::Span<const uint8_t> Meta) noexcept {
  return parseGenerationSettings(Meta).MaxNewTokens;
}

// Output metadata at index 1, matching the GGML/BitNet token-count contract.
inline std::string buildOutputMetadata(size_t InputTokens, size_t OutputTokens,
                                       int MaxNewTokens,
                                       bool UseChatTemplate) noexcept {
  return "{\"input_tokens\": " + std::to_string(InputTokens) +
         ", \"output_tokens\": " + std::to_string(OutputTokens) +
         ", \"max_new_tokens\": " + std::to_string(MaxNewTokens) +
         ", \"use_chat_template\": " +
         (UseChatTemplate ? "true" : "false") + "}";
}

// ---- retained text prompt state -------------------------------------------
// Keep the raw UTF-8 prompt after tokenization. When use_chat_template changes
// the derived InputIds are stale and must be recomputed on the next compute
// (review: retain raw prompt when chat-template settings change).
struct TextPromptState {
  std::string Raw;
  bool Has = false;
  bool Tokenized = false;
  bool TokenizedWithChatTemplate = true;

  void setPrompt(const char *Data, size_t Len) noexcept {
    Raw.assign(Data, Len);
    Has = true;
    Tokenized = false;
  }
  void clear() noexcept {
    Raw.clear();
    Has = false;
    Tokenized = false;
    TokenizedWithChatTemplate = true;
  }
  bool needsTokenization(bool CurrentUseChatTemplate) const noexcept {
    return Has && (!Tokenized || TokenizedWithChatTemplate != CurrentUseChatTemplate);
  }
  void markTokenized(bool CurrentUseChatTemplate) noexcept {
    Tokenized = true;
    TokenizedWithChatTemplate = CurrentUseChatTemplate;
  }
};

// ---- stream state helpers --------------------------------------------------
inline size_t visibleTokenCount(bool ComputeSingleStarted,
                                size_t NextTokenIndex,
                                size_t OutputSize) noexcept {
  return ComputeSingleStarted ? std::min(NextTokenIndex + 1, OutputSize)
                              : OutputSize;
}

inline bool outputBufferFits(size_t OutBufferSize, size_t Required,
                             uint32_t &BytesWritten) noexcept {
  BytesWritten = static_cast<uint32_t>(Required);
  return OutBufferSize >= Required;
}

struct StreamFragment {
  size_t Offset = 0;
  std::string Text;
};

inline StreamFragment streamTextFragment(const std::string &PrevDecoded,
                                         const std::string &FullDecoded) noexcept {
  const size_t FullSafe = utf8SafePrefixLength(FullDecoded);
  const size_t Offset =
      PrevDecoded.empty() ? 0
                          : std::min(utf8SafePrefixLength(PrevDecoded), FullSafe);
  if (Offset >= FullSafe)
    return {Offset, {}};
  return {Offset, FullDecoded.substr(Offset, FullSafe - Offset)};
}

// ---- filesystem sanity check ----------------------------------------------
inline bool hasRequiredModelFiles(const std::filesystem::path &Dir) noexcept {
  std::error_code EC;
  const bool HasConfig = std::filesystem::exists(Dir / "config.json", EC);
  if (EC || !HasConfig)
    return false;
  const bool HasModel = std::filesystem::exists(
      Dir / "decoder_model_fixed.sim_sgsimg.img", EC);
  return !EC && HasModel;
}

} // namespace WasmEdge::Host::WASINN::SigmaStarIPUDetail
