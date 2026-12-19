// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors
// SDK-independent helpers for the SigmaStar IPU WASI-NN backend.
//
// These helpers are intentionally free of SigmaStar SDK headers so they can be
// unit-tested in the standard wasmedgeWasiNNTests target without a board or a
// licensed SDK installation.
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

#include "common/span.h"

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

// ---- UTF-8 stream boundaries ----------------------------------------------
// Longest prefix of S that is well-formed UTF-8 according to Unicode scalar
// value limits. A trailing partial sequence is held back for the next token;
// overlong forms, surrogates and code points above U+10FFFF are rejected.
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
      case 'u':
        if (I + 4 > S.size())
          return false;
        I += 4;
        Out += '?';
        break;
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

// A scalar JSON value is only complete when followed by a delimiter. Used to
// reject prefixes such as `64abc` or `falsehood` without discarding later
// fields in the same object.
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

// Parse top-level "max_new_tokens" (strict positive integer) and
// "use_chat_template" (JSON boolean). Malformed fields keep their defaults.
inline GenerationSettings
parseGenerationSettings(WasmEdge::Span<const uint8_t> Meta) noexcept {
  GenerationSettings Out;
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

    // Each option is independent: a mistyped value keeps that option's
    // default but must not hide a later, valid option in the same object.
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

// Backward-compatible helper retained for existing callers and tests.
inline int parseMaxNewTokens(WasmEdge::Span<const uint8_t> Meta) noexcept {
  return parseGenerationSettings(Meta).MaxNewTokens;
}

// Output metadata at index 1, matching the GGML/BitNet token-count contract
// so generic WASI-NN clients can read generation statistics unchanged.
inline std::string buildOutputMetadata(size_t InputTokens, size_t OutputTokens,
                                       int MaxNewTokens,
                                       bool UseChatTemplate) noexcept {
  return "{\"input_tokens\": " + std::to_string(InputTokens) +
         ", \"output_tokens\": " + std::to_string(OutputTokens) +
         ", \"max_new_tokens\": " + std::to_string(MaxNewTokens) +
         ", \"use_chat_template\": " +
         (UseChatTemplate ? "true" : "false") + "}";
}

// ---- stream state helpers --------------------------------------------------
// Number of staged tokens a getters may expose. Streaming clients must not see
// tokens that a later compute_single has not produced yet.
inline size_t visibleTokenCount(bool ComputeSingleStarted,
                                size_t NextTokenIndex,
                                size_t OutputSize) noexcept {
  return ComputeSingleStarted ? std::min(NextTokenIndex + 1, OutputSize)
                              : OutputSize;
}

// Size-probe semantics shared by text and token-id getters: always report the
// required byte count (so the guest can retry with a larger buffer) and only
// succeed when the supplied buffer is large enough.
inline bool outputBufferFits(size_t OutBufferSize, size_t Required,
                             uint32_t &BytesWritten) noexcept {
  BytesWritten = static_cast<uint32_t>(Required);
  return OutBufferSize >= Required;
}

struct StreamFragment {
  size_t Offset = 0; // safe decoded byte offset before the current token
  std::string Text;  // bytes contributed by the current token
};

// Derive the fragment emitted for the current token from the decoded prefix of
// the preceding tokens and of the current prefix. It does not depend on getter
// call history, so repeated reads are idempotent.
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
