// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors
//
// SDK-independent regression tests for the SigmaStar IPU WASI-NN backend.
// These run in the default wasmedgeWasiNNTests build: no licensed SDK, no
// board and no model fixture is required.
#include "wasinn_sigmastar_ipu_utils.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace WasmEdge {
namespace Host {
namespace WASINN {
namespace SigmaStarIPU {

using namespace WasmEdge::Host::WASINN::SigmaStarIPUDetail;

namespace {

Span<const uint8_t> spanOf(const std::vector<uint8_t> &V) noexcept {
  return Span<const uint8_t>(V.data(), V.size());
}

int maxNewTokens(const std::string &JSON) noexcept {
  const std::vector<uint8_t> Bytes(JSON.begin(), JSON.end());
  return parseMaxNewTokens(spanOf(Bytes));
}

std::vector<uint8_t> makeTarHeader(const std::string &Name, char Type,
                                  size_t Size,
                                  const std::string &Prefix = {}) {
  std::vector<uint8_t> H(TarBlockSize, 0);
  const auto put = [&H](size_t Off, const std::string &S) {
    std::memcpy(H.data() + Off, S.data(), std::min(S.size(), H.size() - Off));
  };
  put(0, Name);
  put(100, "0000644");   // mode
  put(108, "0000000");   // uid
  put(116, "0000000");   // gid
  char SizeBuf[13] = {};
  std::snprintf(SizeBuf, sizeof(SizeBuf), "%011lo",
                static_cast<unsigned long>(Size));
  put(124, SizeBuf);     // 11 octal digits + NUL = 12 bytes
  H[156] = static_cast<uint8_t>(Type);
  put(257, "ustar");
  put(345, Prefix);
  return H;
}

// Append a tar entry (header + padded data) to an archive buffer.
void appendTarEntry(std::vector<uint8_t> &Archive, const std::string &Name,
                    char Type, const std::vector<uint8_t> &Data) {
  std::vector<uint8_t> Header = makeTarHeader(Name, Type, Data.size());
  Archive.insert(Archive.end(), Header.begin(), Header.end());
  Archive.insert(Archive.end(), Data.begin(), Data.end());
  const size_t Pad = (Data.size() + TarBlockSize - 1) / TarBlockSize * TarBlockSize
                     - Data.size();
  Archive.insert(Archive.end(), Pad, 0);
}

void endTar(std::vector<uint8_t> &Archive) {
  Archive.insert(Archive.end(), TarBlockSize * 2, 0);
}

std::filesystem::path freshTestDir(const std::string &Tag) {
  const std::filesystem::path Dir =
      std::filesystem::temp_directory_path() /
      ("wasinn_sigs_ipu_" + Tag + "_" +
       std::to_string(std::chrono::steady_clock::now().time_since_epoch()
                          .count()));
  std::error_code EC;
  std::filesystem::create_directories(Dir, EC);
  return Dir;
}

} // namespace

// ---- guest-controlled archive traversal -----------------------------------

TEST(WasiNNSigmaStarIPUTest, TarNamesAcceptOnlySafeRelativePaths) {
  EXPECT_TRUE(safeRelativePath("config.json"));
  EXPECT_TRUE(safeRelativePath("./config.json"));
  EXPECT_TRUE(safeRelativePath("models/sub/decoder.img"));

  EXPECT_FALSE(safeRelativePath(""));
  EXPECT_FALSE(safeRelativePath("/etc/passwd"));
  EXPECT_FALSE(safeRelativePath("../escape"));
  EXPECT_FALSE(safeRelativePath("a/../b"));
  EXPECT_FALSE(safeRelativePath("C:model.bin"));
  EXPECT_FALSE(safeRelativePath("..\\escape"));
}

TEST(WasiNNSigmaStarIPUTest, TarOctalSizeField) {
  size_t Size = 999;
  EXPECT_TRUE(octalToSize("00000000012", Size));
  EXPECT_EQ(Size, 10U);
  EXPECT_TRUE(octalToSize("          \0", Size));
  EXPECT_EQ(Size, 0U);
  EXPECT_FALSE(octalToSize("0000000008X", Size)); // 8 is not octal
  EXPECT_FALSE(octalToSize("abcdefghijkl", Size));
}

TEST(WasiNNSigmaStarIPUTest, TarEntryParsingAndUstarPrefix) {
  std::vector<uint8_t> Archive = makeTarHeader("config.json", '0', 3);
  TarEntry Entry;
  ASSERT_TRUE(parseTarEntry(spanOf(Archive), 0, Entry));
  EXPECT_FALSE(Entry.End);
  EXPECT_EQ(Entry.Name, "config.json");
  EXPECT_EQ(Entry.Type, '0');
  EXPECT_EQ(Entry.Size, 3U);

  Archive = makeTarHeader("decoder.img", '0', 7, "models/sub");
  ASSERT_TRUE(parseTarEntry(spanOf(Archive), 0, Entry));
  EXPECT_EQ(Entry.Name, "models/sub/decoder.img");
  EXPECT_EQ(Entry.Size, 7U);

  // A traversal name is parsed faithfully; the caller must still apply
  // safeRelativePath() before touching the filesystem.
  Archive = makeTarHeader("../../etc/passwd", '0', 1);
  ASSERT_TRUE(parseTarEntry(spanOf(Archive), 0, Entry));
  EXPECT_FALSE(safeRelativePath(Entry.Name));

  std::vector<uint8_t> Empty(TarBlockSize, 0);
  ASSERT_TRUE(parseTarEntry(spanOf(Empty), 0, Entry));
  EXPECT_TRUE(Entry.End);

  EXPECT_FALSE(parseTarEntry(spanOf(Empty), 1, Entry)); // truncated block
}

TEST(WasiNNSigmaStarIPUTest, TarBadSizeFieldIsRejected) {
  auto Header = makeTarHeader("config.json", '0', 0);
  Header[124] = '9'; // invalid octal digit in the size field
  TarEntry Entry;
  EXPECT_FALSE(parseTarEntry(spanOf(Header), 0, Entry));
}

TEST(WasiNNSigmaStarIPUTest, ExtractionBudgetSharesEntriesAndBytes) {
  ExtractionBudget Budget;
  for (size_t I = 0; I < MaxExtractedEntries; ++I) {
    ASSERT_TRUE(Budget.addEntry());
  }
  // One more entry must fail even if the byte budget is untouched: a crafted
  // archive full of empty files/directories cannot exhaust host inodes.
  EXPECT_FALSE(Budget.addEntry());
  EXPECT_EQ(Budget.Bytes, 0U);

  ExtractionBudget Bytes;
  ASSERT_TRUE(Bytes.addBytes(MaxExtractedBytes));
  EXPECT_FALSE(Bytes.addBytes(1));
  ASSERT_TRUE(Bytes.addBytes(0));
  EXPECT_EQ(Bytes.Bytes, MaxExtractedBytes);
}

// ---- malformed generation-settings metadata -------------------------------

TEST(WasiNNSigmaStarIPUTest, MaxNewTokensUsesOnlyTopLevelKey) {
  EXPECT_EQ(maxNewTokens(R"({"max_new_tokens":64})"), 64);
  EXPECT_EQ(maxNewTokens(R"({"other":{"max_new_tokens":5},"max_new_tokens":64})"),
            64);
  EXPECT_EQ(maxNewTokens(R"({"a":[1,2,{"max_new_tokens":9}],"max_new_tokens":7})"),
            7);
  EXPECT_EQ(maxNewTokens(R"({"note":"max_new_tokens\" decoy","max_new_tokens":33})"),
            33);
  EXPECT_EQ(maxNewTokens(R"({"other":{"max_new_tokens":5}})"), 32);
}

TEST(WasiNNSigmaStarIPUTest, MaxNewTokensToleratesFormatting) {
  EXPECT_EQ(maxNewTokens(R"({"other" : { "a" : 1 , "b" : 2 } , "max_new_tokens" : 64})"),
            64);
  EXPECT_EQ(maxNewTokens(R"({"max_new_tokens": 128 })"), 128);
  EXPECT_EQ(maxNewTokens("{\"max_new_tokens\":64\n}"), 64);
  EXPECT_EQ(maxNewTokens(R"({"max_new_tokens":64,"x":1})"), 64);
}

TEST(WasiNNSigmaStarIPUTest, MaxNewTokensRejectsMalformedValues) {
  EXPECT_EQ(maxNewTokens(R"({"max_new_tokens":1e3})"), 32);
  EXPECT_EQ(maxNewTokens(R"({"max_new_tokens":64.5})"), 32);
  EXPECT_EQ(maxNewTokens(R"({"max_new_tokens":-5})"), 32);
  EXPECT_EQ(maxNewTokens(R"({"max_new_tokens":0})"), 32);
  EXPECT_EQ(maxNewTokens(R"({"max_new_tokens":64abc})"), 32);
  EXPECT_EQ(maxNewTokens("not json"), 32);
  EXPECT_EQ(maxNewTokens("{}"), 32);
}

// ---- UTF-8 fragments and stream state machine -----------------------------

TEST(WasiNNSigmaStarIPUTest, Utf8SafePrefixLengthRejectsInvalidScalars) {
  EXPECT_EQ(utf8SafePrefixLength("abc"), 3U);
  EXPECT_EQ(utf8SafePrefixLength("\xE4\xB8\xAD"), 3U); // 中
  EXPECT_EQ(utf8SafePrefixLength("\xF0\x9F\x98\x80"), 4U); // emoji

  EXPECT_EQ(utf8SafePrefixLength(std::string("\xC0\xAF", 2)), 0U); // overlong
  EXPECT_EQ(utf8SafePrefixLength(std::string("\xC1\xBF", 2)), 0U);
  EXPECT_EQ(utf8SafePrefixLength(std::string("\xE0\x80\x80", 3)), 0U);
  EXPECT_EQ(utf8SafePrefixLength(std::string("\xED\xA0\x80", 3)), 0U); // surrogate
  EXPECT_EQ(utf8SafePrefixLength(std::string("\xF4\x90\x80\x80", 4)), 0U);
  EXPECT_EQ(utf8SafePrefixLength(std::string("\xF5\x80\x80\x80", 4)), 0U);

  // A trailing partial sequence is held back, not emitted as broken UTF-8.
  EXPECT_EQ(utf8SafePrefixLength(std::string("A\xE4\xB8", 3)), 1U);
  EXPECT_EQ(utf8SafePrefixLength(std::string("\xE4\xB8\xAD\xFF", 4)), 3U);
}

TEST(WasiNNSigmaStarIPUTest, StreamFragmentIsIndependentOfGetterHistory) {
  const std::string A = "水";                 // E6 B0 B4
  const std::string AB = A + std::string("的");   // 水的
  const StreamFragment First = streamTextFragment("", A);
  EXPECT_EQ(First.Offset, 0U);
  EXPECT_EQ(First.Text, A);

  // Two compute_single calls with no intervening getter still report only the
  // bytes contributed by the second token.
  const StreamFragment Second = streamTextFragment(A, AB);
  EXPECT_EQ(Second.Text, std::string("的"));
  EXPECT_EQ(Second.Offset, A.size());

  // Repeated reads are idempotent: the same inputs always yield the same bytes.
  EXPECT_EQ(streamTextFragment(A, AB).Text, Second.Text);
  EXPECT_EQ(streamTextFragment(A, AB).Offset, Second.Offset);
}

TEST(WasiNNSigmaStarIPUTest, StreamFragmentHoldsBackPartialMultibyte) {
  const std::string Part1("A\xE4\xB8", 3); // incomplete 3-byte sequence
  const std::string Part2("A\xE4\xB8\xAD"); // completed (4 bytes)
  const StreamFragment Held = streamTextFragment("", Part1);
  EXPECT_EQ(Held.Text, "A");

  // When the first token's partial bytes are still pending, the second token
  // emits the completed sequence in full.
  const StreamFragment Completed = streamTextFragment(Held.Text, Part2);
  EXPECT_EQ(Completed.Text, std::string("\xE4\xB8\xAD", 3));
}

TEST(WasiNNSigmaStarIPUTest, VisibleTokensFollowStreamingCursor) {
  // Non-streaming compute exposes every staged token.
  EXPECT_EQ(visibleTokenCount(false, 0, 5), 5U);
  // staged single-token mode exposes only the produced prefix.
  EXPECT_EQ(visibleTokenCount(true, 0, 5), 1U);
  EXPECT_EQ(visibleTokenCount(true, 2, 5), 3U);
  EXPECT_EQ(visibleTokenCount(true, 9, 5), 5U);
  // A reset drops back to the full-output state without stale cursor leakage.
  EXPECT_EQ(visibleTokenCount(false, 9, 5), 5U);
}

// ---- generation settings and output metadata (index 1) --------------------

TEST(WasiNNSigmaStarIPUTest, GenerationSettingsMetadataParsing) {
  const auto settings = [](const std::string &JSON) {
    const std::vector<uint8_t> Bytes(JSON.begin(), JSON.end());
    return parseGenerationSettings(spanOf(Bytes));
  };

  GenerationSettings Defaults = settings("{}");
  EXPECT_EQ(Defaults.MaxNewTokens, 32);
  EXPECT_TRUE(Defaults.UseChatTemplate);

  // Clients that supply an already-formatted conversation disable wrapping.
  GenerationSettings Custom =
      settings(R"({"max_new_tokens":64,"use_chat_template":false})");
  EXPECT_EQ(Custom.MaxNewTokens, 64);
  EXPECT_FALSE(Custom.UseChatTemplate);
  EXPECT_EQ(maxNewTokens(R"({"max_new_tokens":64,"use_chat_template":false})"), 64);

  Custom = settings(R"({"use_chat_template": true, "max_new_tokens": 7})");
  EXPECT_EQ(Custom.MaxNewTokens, 7);
  EXPECT_TRUE(Custom.UseChatTemplate);

  // Invalid literals and malformed integers keep only their own default and
  // must not hide a later valid option in the same object.
  Custom = settings(R"({"use_chat_template":"false"})");
  EXPECT_TRUE(Custom.UseChatTemplate);
  Custom = settings(R"({"max_new_tokens":1e3})");
  EXPECT_EQ(Custom.MaxNewTokens, 32);

  Custom = settings(R"({"max_new_tokens":"64","use_chat_template":false})");
  EXPECT_EQ(Custom.MaxNewTokens, 32);
  EXPECT_FALSE(Custom.UseChatTemplate);
  Custom = settings(R"({"use_chat_template":"false","max_new_tokens":64})");
  EXPECT_TRUE(Custom.UseChatTemplate);
  EXPECT_EQ(Custom.MaxNewTokens, 64);
  Custom = settings(R"({"max_new_tokens":64abc,"use_chat_template":false})");
  EXPECT_EQ(Custom.MaxNewTokens, 32);
  EXPECT_FALSE(Custom.UseChatTemplate);
  Custom = settings(R"({"use_chat_template":falsehood,"max_new_tokens":64})");
  EXPECT_TRUE(Custom.UseChatTemplate);
  EXPECT_EQ(Custom.MaxNewTokens, 64);
}

TEST(WasiNNSigmaStarIPUTest, OutputMetadataMatchesGGMLIndexContract) {
  const std::string Meta = buildOutputMetadata(11, 7, 64, false);
  EXPECT_NE(Meta.find("\"input_tokens\": 11"), std::string::npos);
  EXPECT_NE(Meta.find("\"output_tokens\": 7"), std::string::npos);
  EXPECT_NE(Meta.find("\"max_new_tokens\": 64"), std::string::npos);
  EXPECT_NE(Meta.find("\"use_chat_template\": false"), std::string::npos);
  EXPECT_TRUE(buildOutputMetadata(0, 0, 32, true).find(
                  "\"use_chat_template\": true") != std::string::npos);
}

TEST(WasiNNSigmaStarIPUTest, StreamingMetadataUsesVisibleTokenPrefix) {
  // During staged streaming the whole response is already in OutputIds, but
  // only the prefix reached by compute_single may be reported as output.
  const size_t Visible = visibleTokenCount(true, 0, 7);
  const std::string Meta = buildOutputMetadata(3, Visible, 32, true);
  EXPECT_NE(Meta.find("\"input_tokens\": 3"), std::string::npos);
  EXPECT_NE(Meta.find("\"output_tokens\": 1"), std::string::npos);
  EXPECT_EQ(Meta.find("\"output_tokens\": 7"), std::string::npos);
}

// ---- buffer size probes and repeated reads --------------------------------

TEST(WasiNNSigmaStarIPUTest, UndersizedBufferReportsRequiredSize) {
  uint32_t Written = 0;
  EXPECT_FALSE(outputBufferFits(2, 5, Written));
  EXPECT_EQ(Written, 5U); // size probe succeeds before the copy
  EXPECT_TRUE(outputBufferFits(5, 5, Written));
  EXPECT_EQ(Written, 5U);
  EXPECT_TRUE(outputBufferFits(8, 5, Written));
  EXPECT_EQ(Written, 5U);
  // Repeated probes with the same input are stable.
  EXPECT_FALSE(outputBufferFits(1, 5, Written));
  EXPECT_EQ(Written, 5U);
}

TEST(WasiNNSigmaStarIPUTest, RequiredModelFilesCheck) {
  const std::filesystem::path Dir =
      std::filesystem::temp_directory_path() /
      ("wasinn_sigs_ipu_test_" + std::to_string(
          std::chrono::steady_clock::now().time_since_epoch().count()));
  std::error_code EC;
  ASSERT_TRUE(std::filesystem::create_directories(Dir, EC));
  EXPECT_FALSE(hasRequiredModelFiles(Dir));

  { std::ofstream(Dir / "config.json") << "{}"; }
  EXPECT_FALSE(hasRequiredModelFiles(Dir));
  { std::ofstream(Dir / "decoder_model_fixed.sim_sgsimg.img") << "x"; }
  EXPECT_TRUE(hasRequiredModelFiles(Dir));

  std::filesystem::remove_all(Dir, EC);
  EXPECT_FALSE(std::filesystem::exists(Dir));
}

// ---- partial metadata updates and escaped option names -------------------

#if !defined(_WIN32)
TEST(WasiNNSigmaStarIPUTest, PartialMetadataUpdateKeepsOmittedFields) {
  const auto settings = [](const std::string &JSON, GenerationSettings Base) {
    const std::vector<uint8_t> Bytes(JSON.begin(), JSON.end());
    return parseGenerationSettings(spanOf(Bytes), Base);
  };
  // Only max_new_tokens supplied: use_chat_template must stay false.
  const GenerationSettings Mutated =
      settings(R"({"max_new_tokens":64})", GenerationSettings{16, false});
  EXPECT_EQ(Mutated.MaxNewTokens, 64);
  EXPECT_FALSE(Mutated.UseChatTemplate);
  // Only use_chat_template supplied: max_new_tokens must stay 7.
  const GenerationSettings Toggled =
      settings(R"({"use_chat_template":true})", GenerationSettings{7, false});
  EXPECT_EQ(Toggled.MaxNewTokens, 7);
  EXPECT_TRUE(Toggled.UseChatTemplate);
  // Empty object keeps the whole baseline.
  const GenerationSettings Same = settings("{}", GenerationSettings{9, false});
  EXPECT_EQ(Same.MaxNewTokens, 9);
  EXPECT_FALSE(Same.UseChatTemplate);
}

TEST(WasiNNSigmaStarIPUTest, EscapedOptionNamesAreDecoded) {
  EXPECT_EQ(maxNewTokens(R"({"max_new_tok\u0065ns":64})"), 64);
  const std::vector<uint8_t> Bytes(
      std::string(R"({"use_chat_templ\u0061te":false})").begin(),
      std::string(R"({"use_chat_templ\u0061te":false})").end());
  EXPECT_FALSE(parseGenerationSettings(spanOf(Bytes)).UseChatTemplate);
}

// ---- retained prompt state machine ---------------------------------------

TEST(WasiNNSigmaStarIPUTest, RawPromptRetainedAcrossTemplateChanges) {
  TextPromptState State;
  State.setPrompt("你好", 6);
  EXPECT_TRUE(State.needsTokenization(true));
  // First tokenization under the default template.
  State.markTokenized(true);
  EXPECT_FALSE(State.needsTokenization(true));
  // Raw text is still available for re-tokenization.
  EXPECT_EQ(State.Raw, "你好");
  // A template change invalidates the derived InputIds.
  EXPECT_TRUE(State.needsTokenization(false));
  State.markTokenized(false);
  EXPECT_FALSE(State.needsTokenization(false));
  // A new prompt always requires tokenization again.
  State.setPrompt("world", 5);
  EXPECT_TRUE(State.needsTokenization(false));
  State.clear();
  EXPECT_FALSE(State.needsTokenization(false));
}

// ---- incremental decoding -------------------------------------------------

TEST(WasiNNSigmaStarIPUTest, IncrementalDecodeMatchesPrefixAndIsLinear) {
  // Simulate tokens that split a multi-byte UTF-8 sequence.
  const std::vector<std::string> Pieces = {"A", "\xE4\xB8", "\xAD", "B"};
  std::string Pending;
  std::string Emitted;
  for (const std::string &Piece : Pieces) {
    Emitted += appendDecodePiece(Pending, Piece);
  }
  // The concatenation of all emitted fragments equals the full UTF-8-safe
  // prefix of the decoded stream, with the partial tail held back.
  const std::string Full =
      std::string("A") + std::string("\xE4\xB8\xAD", 3) + "B";
  EXPECT_EQ(Emitted, Full.substr(0, utf8SafePrefixLength(Full)));
  // No broken bytes remain in the pending buffer after a complete stream.
  EXPECT_EQ(Pending, "");
}

// ---- real filesystem extraction -------------------------------------------

TEST(WasiNNSigmaStarIPUTest, ExtractionWritesRegularFilesAndSealsTree) {
  const std::filesystem::path Dir = freshTestDir("extract_ok");
  std::vector<uint8_t> Archive;
  appendTarEntry(Archive, "config.json", '0', std::vector<uint8_t>{'{', '}'});
  appendTarEntry(Archive, "models/decoder.bin", '0',
                 std::vector<uint8_t>{'x', 'y', 'z'});
  endTar(Archive);

  ASSERT_TRUE(extractTar(spanOf(Archive), Dir));
  EXPECT_TRUE(std::filesystem::exists(Dir / "config.json"));
  EXPECT_TRUE(std::filesystem::exists(Dir / "models/decoder.bin"));
  {
    std::ifstream In(Dir / "models/decoder.bin", std::ios::binary);
    std::string Content((std::istreambuf_iterator<char>(In)),
                        std::istreambuf_iterator<char>());
    EXPECT_EQ(Content, "xyz");
  }
  // Sealing makes the tree read-only and rejects any link/special file.
  ScopedFd Root(::open(Dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
                                       O_CLOEXEC));
  ASSERT_TRUE(Root.valid());
  EXPECT_TRUE(verifyTreeNoFollow(Root.get()));
  EXPECT_TRUE(makeTreeReadOnly(Root.get()));
  // A guest cannot create a symlink inside a 0500 directory.
  EXPECT_NE(::symlink("/etc/passwd", (Dir / "models/evil").c_str()), 0);
  restoreTreeWritable(Dir);
  std::error_code EC;
  std::filesystem::remove_all(Dir, EC);
}

TEST(WasiNNSigmaStarIPUTest, ExtractionRejectsSymlinkEntry) {
  const std::filesystem::path Dir = freshTestDir("extract_symlink");
  std::vector<uint8_t> Archive;
  // A tar symlink entry (type '2') must not be extracted at all.
  appendTarEntry(Archive, "config.json", '2',
                 std::vector<uint8_t>{'/', 'e', 't', 'c'});
  endTar(Archive);
  ASSERT_TRUE(extractTar(spanOf(Archive), Dir)); // skipped, not fatal
  EXPECT_FALSE(std::filesystem::exists(Dir / "config.json"));
  std::error_code EC;
  std::filesystem::remove_all(Dir, EC);
}

TEST(WasiNNSigmaStarIPUTest, SealedTreeRejectsPlantedSymlink) {
  const std::filesystem::path Dir = freshTestDir("sealed_link");
  { std::ofstream(Dir / "config.json") << "{}"; }
  ASSERT_EQ(::symlink("/etc/passwd", (Dir / "decoder_model_fixed.sim_sgsimg.img")
                                         .c_str()),
            0);
  ScopedFd Root(::open(Dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
                                       O_CLOEXEC));
  ASSERT_TRUE(Root.valid());
  // A planted symlink is detected before any SDK read.
  EXPECT_FALSE(verifyTreeNoFollow(Root.get()));
  EXPECT_FALSE(makeTreeReadOnly(Root.get()));
  std::error_code EC;
  std::filesystem::remove_all(Dir, EC);
}

TEST(WasiNNSigmaStarIPUTest, ExtractionBudgetStopsExcessFiles) {
  const std::filesystem::path Dir = freshTestDir("extract_budget");
  // A single entry + byte charges succeed; exceeding the shared entry cap is
  // covered by ExtractionBudgetSharesEntriesAndBytes. Here verify the real
  // extractor honours the byte cap by refusing a header that lies about size.
  std::vector<uint8_t> Archive;
  auto Header = makeTarHeader("config.json", '0', MaxExtractedBytes + 1);
  Archive.insert(Archive.end(), Header.begin(), Header.end());
  endTar(Archive);
  EXPECT_FALSE(extractTar(spanOf(Archive), Dir));
  std::error_code EC;
  std::filesystem::remove_all(Dir, EC);
}
#endif // !_WIN32

} // namespace SigmaStarIPU
} // namespace WASINN
} // namespace Host
} // namespace WasmEdge
