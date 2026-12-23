// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/llvm/LegacyArtifactTest.cpp -------------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Tests for stored artifacts of older compilers. The script
/// fixtures/make-fixtures.sh makes them, and the environment variable
/// WASMEDGE_LEGACY_FIXTURES names their directory.
///
//===----------------------------------------------------------------------===//

#include "legacyloops.h"

#include "common/defines.h"
#include "common/filesystem.h"
#include "executor/executor.h"
#include "loader/loader.h"
#include "runtime/refheap.h"
#include "runtime/storemgr.h"
#include "validator/validator.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

using namespace std::literals;
using namespace WasmEdge;

/// SHA-256 of `Data` in lowercase hexadecimal (FIPS 180-4).
std::string sha256(std::string Data) {
  static constexpr std::array<uint32_t, 64> K{
      0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
      0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
      0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
      0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
      0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
      0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
      0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
      0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
      0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
      0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
      0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
  std::array<uint32_t, 8> H{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                            0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  const uint64_t Bits = static_cast<uint64_t>(Data.size()) * 8;
  Data += '\x80';
  Data.resize((Data.size() + 8 + 63) / 64 * 64 - 8);
  for (int Shift = 56; Shift >= 0; Shift -= 8) {
    Data += static_cast<char>(Bits >> Shift);
  }
  const auto Rotr = [](uint32_t V, uint32_t N) {
    return (V >> N) | (V << (32 - N));
  };
  for (size_t Pos = 0; Pos < Data.size(); Pos += 64) {
    std::array<uint32_t, 64> W{};
    for (size_t I = 0; I < 64; ++I) {
      W[I / 4] = (W[I / 4] << 8) | static_cast<uint8_t>(Data[Pos + I]);
    }
    for (size_t I = 16; I < 64; ++I) {
      const auto S0 =
          Rotr(W[I - 15], 7) ^ Rotr(W[I - 15], 18) ^ (W[I - 15] >> 3);
      const auto S1 =
          Rotr(W[I - 2], 17) ^ Rotr(W[I - 2], 19) ^ (W[I - 2] >> 10);
      W[I] = W[I - 16] + S0 + W[I - 7] + S1;
    }
    auto [A, B, C, D, E, F, G, I] = H;
    for (size_t T = 0; T < 64; ++T) {
      const auto S1 = Rotr(E, 6) ^ Rotr(E, 11) ^ Rotr(E, 25);
      const auto T1 = I + S1 + ((E & F) ^ (~E & G)) + K[T] + W[T];
      const auto S0 = Rotr(A, 2) ^ Rotr(A, 13) ^ Rotr(A, 22);
      const auto T2 = S0 + ((A & B) ^ (A & C) ^ (B & C));
      I = G;
      G = F;
      F = E;
      E = D + T1;
      D = C;
      C = B;
      B = A;
      A = T1 + T2;
    }
    const std::array<uint32_t, 8> Add{A, B, C, D, E, F, G, I};
    for (size_t N = 0; N < 8; ++N) {
      H[N] += Add[N];
    }
  }
  std::string Hex;
  for (const uint32_t V : H) {
    for (int Shift = 28; Shift >= 0; Shift -= 4) {
      Hex += "0123456789abcdef"[(V >> Shift) & 15];
    }
  }
  return Hex;
}

/// What a test knows of an artifact, with the names of the manifest fields.
struct Origin {
  std::string producer, target, heap_mode, format;
};

/// Configuration for `LegacyWasm`.
Configure getConfigure() {
  Configure Conf;
  Conf.addProposal(Proposal::Threads);
  return Conf;
}

/// Directory of stored artifacts. It loads only files that its manifest names.
class FixtureDir {
public:
  using Entry = std::map<std::string, std::string>;

  /// The manifest is a JSON array of objects. All values are strings with no
  /// escape sequence.
  explicit FixtureDir(std::filesystem::path D) : Dir(std::move(D)) {
    const auto Text = readFile("manifest.json");
    for (size_t Pos = Text.find('{'); Pos != std::string::npos;
         Pos = Text.find('{', Pos + 1)) {
      const size_t End = Text.find('}', Pos);
      if (End == std::string::npos) {
        break;
      }
      std::vector<std::string> Strings;
      for (size_t Quote = Text.find('"', Pos); Quote < End;) {
        const size_t Close = Text.find('"', Quote + 1);
        if (Close == std::string::npos) {
          break;
        }
        Strings.push_back(Text.substr(Quote + 1, Close - Quote - 1));
        Quote = Text.find('"', Close + 1);
      }
      Entry Fields;
      for (size_t I = 0; I + 1 < Strings.size(); I += 2) {
        Fields[Strings[I]] = Strings[I + 1];
      }
      Entries[Fields["path"]] = Fields;
    }
  }

  /// Entry of `File`, or null.
  const Entry *find(const std::string &File) const {
    const auto It = Entries.find(File);
    return It == Entries.end() ? nullptr : &It->second;
  }

  /// Name of the first check that `File` fails, or an empty string.
  std::string refuse(const std::string &File, const Origin &Expected) const {
    const auto *const Found = find(File);
    if (Found == nullptr) {
      return "entry";
    }
    const std::array<std::pair<const char *, std::string>, 5> Checks{
        {{"producer", Expected.producer},
         {"target", Expected.target},
         {"heap_mode", Expected.heap_mode},
         {"format", Expected.format},
         {"sha256", sha256(readFile(File))}}};
    for (const auto &[Field, Value] : Checks) {
      const auto It = Found->find(Field);
      if (It == Found->end() || It->second != Value) {
        return Field;
      }
    }
    return {};
  }

  /// Load `File` in the AOT mode, or return null if a check refuses it.
  std::unique_ptr<AST::Module> load(const std::string &File,
                                    const Origin &Expected) const {
    if (const auto Reason = refuse(File, Expected); !Reason.empty()) {
      return nullptr;
    }
    Configure Conf = getConfigure();
    Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
    Loader::Loader LoaderEngine(Conf, &Executor::Executor::Intrinsics);
    auto Mod = LoaderEngine.parseModule(Dir / u8path(File));
    return Mod ? std::move(*Mod) : nullptr;
  }

private:
  std::string readFile(const std::string &File) const {
    std::ifstream In(Dir / u8path(File), std::ios::binary);
    return {std::istreambuf_iterator<char>(In),
            std::istreambuf_iterator<char>()};
  }

  std::filesystem::path Dir;
  std::map<std::string, Entry> Entries;
};

std::string getTarget() {
#if defined(__x86_64__)
  std::string Arch = "x86_64";
#elif defined(__aarch64__)
  std::string Arch = "aarch64";
#else
  std::string Arch = "unknown";
#endif
  return Arch + (WASMEDGE_OS_LINUX ? "-linux" : "-unknown");
}

std::string getHeapMode() {
  return *Runtime::RefHeap::getGlobalMode() == Runtime::HeapMode::Flat
             ? "flat"
             : "chunk";
}

struct Artifact {
  std::string File, Format;
};
/// The universal Wasm file and the native library of a variant.
std::array<Artifact, 2> getArtifacts(const std::string &Variant) {
  return {{{Variant + ".aot.wasm", "wasm"}, {Variant + ".so", "native"}}};
}

/// The producer of `File` in the manifest. The script finds most of the commits
/// by their subject, so this test does not know their hashes.
std::string getProducer(const FixtureDir &Dir, const std::string &File) {
  const auto *const Entry = Dir.find(File);
  if (Entry == nullptr || Entry->count("producer") == 0) {
    return "";
  }
  const std::string Commit = Entry->at("producer");
  EXPECT_EQ(Commit.size(), 40U);
  EXPECT_EQ(Commit.find_first_not_of("0123456789abcdef"), std::string::npos);
  return Commit;
}

/// Set `Dir` to the directory of WASMEDGE_LEGACY_FIXTURES. Skips the test if
/// there is none, or if its compilers had another heap mode.
void openFixtures(std::unique_ptr<FixtureDir> &Dir) {
  const char *const Env = std::getenv("WASMEDGE_LEGACY_FIXTURES");
  if (Env == nullptr) {
    GTEST_SKIP() << "WASMEDGE_LEGACY_FIXTURES is not set";
  }
  auto Opened = std::make_unique<FixtureDir>(u8path(Env));
  const auto *const Entry = Opened->find("baseline.aot.wasm");
  ASSERT_NE(Entry, nullptr) << Env << " has no valid manifest";
  if (Entry->at("heap_mode") != getHeapMode()) {
    GTEST_SKIP() << "the fixtures are for a " << Entry->at("heap_mode")
                 << " heap";
  }
  Dir = std::move(Opened);
}

TEST(LegacyArtifactTest, BaselineArtifactStopEndsOneLoop) {
  // Test that an artifact of the baseline compiler runs, and that one stop ends
  // exactly one of its two loops.
  std::unique_ptr<FixtureDir> Dir;
  openFixtures(Dir);
  if (!Dir) {
    return;
  }
  for (const auto &[File, Format] : getArtifacts("baseline")) {
    SCOPED_TRACE(File);
    const Origin Expected{getProducer(*Dir, File), getTarget(), getHeapMode(),
                          Format};
    EXPECT_EQ(Dir->refuse(File, Expected), "");
    const auto Mod = Dir->load(File, Expected);
    ASSERT_TRUE(Mod);
    const Configure Conf = getConfigure();
    ASSERT_TRUE(Validator::Validator(Conf).validate(*Mod));
    Executor::Executor Ex(Conf);
    Runtime::StoreManager Store;
    const LegacyTest::ModulePtr Inst(
        (*Ex.instantiateModule(Store, *Mod)).release());
    const auto Answer = Ex.invoke(Inst->findFuncExports("answer"), {}, {});
    ASSERT_TRUE(Answer);
    EXPECT_EQ((*Answer)[0].first.get<uint32_t>(), 42U);
    LegacyTest::expectStopEndsOneLoop(Ex, *Inst);
  }
}

TEST(LegacyArtifactTest, OldVariantsParse) {
  // Test that the loader takes the compiled code of older compilers with
  // another ABI. To run the code is undefined.
  std::unique_ptr<FixtureDir> Dir;
  openFixtures(Dir);
  if (!Dir) {
    return;
  }
  // An empty producer is a commit that the script finds by its subject.
  struct Variant {
    std::string Name, Producer, HeapMode;
  };
  const std::array<Variant, 4> Variants{
      {{"wide-reference", "", getHeapMode()},
       {"old-proxy", "", getHeapMode()},
       {"narrow-reference", "", getHeapMode()},
       {"pointer-reference", "07d475955d504f07c5da9549c08684588dfe5e73",
        "none"}}};
  for (const auto &[Name, Producer, HeapMode] : Variants) {
    for (const auto &[File, Format] : getArtifacts(Name)) {
      SCOPED_TRACE(File);
      const Origin Expected{Producer.empty() ? getProducer(*Dir, File)
                                             : Producer,
                            getTarget(), HeapMode, Format};
      EXPECT_EQ(Dir->refuse(File, Expected), "");
      const auto Mod = Dir->load(File, Expected);
      ASSERT_TRUE(Mod);
      const auto &Segments = Mod->getCodeSection().getContent();
      EXPECT_EQ(Segments.size(), 5U);
      for (const auto &Segment : Segments) {
        EXPECT_TRUE(Segment.getSymbol());
      }
    }
  }
}

/// Owns a directory with a unique name, and removes it at the end of the scope.
class ScopedDir {
public:
  ScopedDir()
      : Path(std::filesystem::temp_directory_path() /
             u8path("LegacyArtifactTest-" +
                    std::to_string(std::random_device{}()))) {
    std::filesystem::create_directory(Path);
  }
  ScopedDir(const ScopedDir &) = delete;
  ScopedDir &operator=(const ScopedDir &) = delete;
  ~ScopedDir() noexcept {
    std::error_code EC;
    std::filesystem::remove_all(Path, EC);
  }

  const std::filesystem::path &get() const noexcept { return Path; }
  void write(const char *File, std::string_view Data) const {
    std::ofstream(Path / File, std::ios::binary) << Data;
  }

private:
  std::filesystem::path Path;
};

TEST(LegacyArtifactTest, HarnessRefusesUnknownFile) {
  // Test the checks before a load. The loader itself accepts each file here.
  //
  //   1.  A file with a correct entry loads.
  //   2.  Another expectation for each field.
  //   3.  No entry for the file, or no complete manifest.
  //   4.  One changed byte.
  const ScopedDir Dir;
  const std::string Wasm(LegacyTest::LegacyWasm.begin(),
                         LegacyTest::LegacyWasm.end());
  const std::string Manifest =
      R"([
  {"producer": "p", "target": "t", "heap_mode": "flat", "format": "wasm",
   "sha256": "f34803c8452c4e741487172408fda2656a9295b3abe403ab4b72f5891f8e380c",
   "path": "known.wasm"}
])";
  Dir.write("known.wasm", Wasm);
  Dir.write("unknown.wasm", Wasm);
  Dir.write("manifest.json", Manifest);
  const auto ExpectRefused = [&](const char *File, const Origin &Expected,
                                 std::string_view Reason) {
    const FixtureDir Harness(Dir.get());
    EXPECT_EQ(Harness.refuse(File, Expected), Reason);
    EXPECT_EQ(Harness.load(File, Expected), nullptr);
  };
  const Origin Known{"p", "t", "flat", "wasm"};

  // 1.
  EXPECT_EQ(FixtureDir(Dir.get()).refuse("known.wasm", Known), "");
  EXPECT_NE(FixtureDir(Dir.get()).load("known.wasm", Known), nullptr);

  // 2.
  ExpectRefused("known.wasm", {"q", "t", "flat", "wasm"}, "producer");
  ExpectRefused("known.wasm", {"p", "u", "flat", "wasm"}, "target");
  ExpectRefused("known.wasm", {"p", "t", "chunk", "wasm"}, "heap_mode");
  ExpectRefused("known.wasm", {"p", "t", "flat", "native"}, "format");

  // 3.
  ExpectRefused("unknown.wasm", Known, "entry");
  Dir.write("manifest.json", Manifest.substr(0, Manifest.size() - 4));
  ExpectRefused("known.wasm", Known, "entry");
  Dir.write("manifest.json", R"([{"path": "known.wasm}])");
  ExpectRefused("known.wasm", Known, "entry");
  Dir.write("manifest.json", "");
  ExpectRefused("known.wasm", Known, "entry");
  Dir.write("manifest.json", Manifest);

  // 4. The constant of the function that "answer" calls.
  auto Changed = Wasm;
  Changed[Changed.size() - 6] ^= 1;
  Dir.write("known.wasm", Changed);
  ExpectRefused("known.wasm", Known, "sha256");
}

} // namespace
