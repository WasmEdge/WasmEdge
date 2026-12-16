// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "DebugInfoTestUtils.h"

namespace {

using namespace WasmEdge;
using namespace WasmEdge::DebugInfoTest;
using namespace std::literals;

uint32_t lineOf(const llvm::DILineInfo &Info) { return Info.Line; }

template <typename T> uint32_t lineOf(const std::optional<T> &Info) {
  return Info ? lineOf(*Info) : 0U;
}

TEST(DebugInfoReaderTest, Create) {
  // Test the creation of a reader.
  //
  //   1.  A module without debug sections gets no reader.
  //   2.  Corrupt debug info is counted.

  // A module without debug sections gets no reader.
  {
    Configure Conf;
    auto Mod = loadFixture(Conf, "dwarf_basic_nodebug.wasm"sv);
    ASSERT_NE(Mod, nullptr);
    EXPECT_EQ(LLVM::DebugInfo::DwarfReader::create(*Mod), nullptr);
  }

  // Corrupt debug info is counted.
  {
    Configure Conf;
    auto Mod = loadFixture(Conf, "dwarf_basic_O0.wasm"sv);
    ASSERT_NE(Mod, nullptr);
    for (auto &Custom : Mod->getCustomSections()) {
      if (Custom.getName() == ".debug_info"sv) {
        auto &Bytes = Custom.getContent();
        Bytes.resize(Bytes.size() / 2);
      }
    }
    auto R = LLVM::DebugInfo::DwarfReader::create(*Mod);
    ASSERT_NE(R, nullptr);
    for (uint32_t I = 0; I < Mod->getCodeSection().getContent().size(); ++I) {
      (void)R->getSubprogram(I);
    }
    EXPECT_GT(R->getErrorCount(), 0U);
  }
}

uint32_t renameSubprogramLowPC(AST::Module &Mod) {
  return renameAbbrevAttribute(
      Mod,
      [](uint64_t, uint64_t Tag) {
        return Tag == llvm::dwarf::DW_TAG_subprogram;
      },
      llvm::dwarf::DW_AT_low_pc, llvm::dwarf::DW_AT_entry_pc);
}

std::vector<std::string> moveSubprogramLowPC(
    AST::Module &Mod,
    const std::function<uint64_t(const AST::CodeSegment &,
                                 const LLVM::DebugInfo::DwarfReader &)> &Pick) {
  std::vector<std::pair<uint64_t, uint32_t>> Patches;
  std::vector<std::string> Names;
  {
    auto R = LLVM::DebugInfo::DwarfReader::create(Mod);
    if (!R) {
      return {};
    }
    const auto Segs = Mod.getCodeSection().getContent();
    Names.resize(Segs.size());
    for (uint32_t I = 0; I < Segs.size(); ++I) {
      auto Die = R->getSubprogram(I);
      if (!Die) {
        continue;
      }
      Names[I] = Die.getName(llvm::DINameKind::ShortName);
      const auto OldLow =
          llvm::dwarf::toAddress(Die.find(llvm::dwarf::DW_AT_low_pc));
      const auto NewLow = static_cast<uint32_t>(Pick(Segs[I], *R));
      for (const auto &A : Die.attributes()) {
        if (A.Attr == llvm::dwarf::DW_AT_low_pc && A.ByteSize == 4) {
          Patches.emplace_back(A.Offset, NewLow);
        } else if (A.Attr == llvm::dwarf::DW_AT_high_pc && A.ByteSize == 4 &&
                   A.Value.getForm() == llvm::dwarf::DW_FORM_data4 && OldLow) {
          const auto Size = A.Value.getAsUnsignedConstant();
          Patches.emplace_back(
              A.Offset,
              static_cast<uint32_t>(*OldLow + (Size ? *Size : 0) - NewLow));
        }
      }
    }
  }
  for (auto &Custom : Mod.getCustomSections()) {
    if (Custom.getName() != ".debug_info"sv) {
      continue;
    }
    auto &Bytes = Custom.getContent();
    for (const auto &[Offset, Value] : Patches) {
      for (uint32_t I = 0; I < 4; ++I) {
        Bytes[Offset + I] = static_cast<uint8_t>(Value >> (I * 8));
      }
    }
  }
  return Patches.empty() ? std::vector<std::string>{} : Names;
}

TEST(DebugInfoReaderTest, GetSubprogram) {
  // Test the subprogram of a wasm function.
  //
  //   1.  Every named function matches.
  //   2.  DW_AT_entry_pc matches without DW_AT_low_pc.
  //   3.  An address at the first instruction matches.
  //   4.  A shared address does not pick the first subprogram.
  //   5.  An ambiguous range falls back to a later address.

  // Every named function matches.
  {
    Configure Conf;
    auto Mod = loadFixture(Conf, "dwarf_basic_O0.wasm"sv);
    ASSERT_NE(Mod, nullptr);
    auto R = LLVM::DebugInfo::DwarfReader::create(*Mod);
    ASSERT_NE(R, nullptr);
    EXPECT_EQ(R->getErrorCount(), 0U);
    std::vector<std::string> Names;
    for (uint32_t I = 0; I < Mod->getCodeSection().getContent().size(); ++I) {
      if (auto Die = R->getSubprogram(I)) {
        Names.emplace_back(Die.getName(llvm::DINameKind::ShortName));
      }
    }
    EXPECT_NE(std::find(Names.begin(), Names.end(), "sumList"), Names.end());
    EXPECT_NE(std::find(Names.begin(), Names.end(), "fact"), Names.end());
    EXPECT_NE(std::find(Names.begin(), Names.end(), "run"), Names.end());
  }

  // DW_AT_entry_pc matches without DW_AT_low_pc.
  {
    Configure Conf;
    auto Mod = loadFixture(Conf, "dwarf_basic_O0.wasm"sv);
    ASSERT_NE(Mod, nullptr);
    ASSERT_GT(renameSubprogramLowPC(*Mod), 0U);
    auto R = LLVM::DebugInfo::DwarfReader::create(*Mod);
    ASSERT_NE(R, nullptr);
    std::vector<std::string> Names;
    for (uint32_t I = 0; I < Mod->getCodeSection().getContent().size(); ++I) {
      if (auto Die = R->getSubprogram(I)) {
        EXPECT_FALSE(Die.find(llvm::dwarf::DW_AT_low_pc));
        Names.emplace_back(Die.getName(llvm::DINameKind::ShortName));
      }
    }
    EXPECT_NE(std::find(Names.begin(), Names.end(), "sumList"), Names.end());
    EXPECT_NE(std::find(Names.begin(), Names.end(), "fact"), Names.end());
    EXPECT_NE(std::find(Names.begin(), Names.end(), "run"), Names.end());
  }

  // An address at the first instruction matches.
  {
    enum class Form { LowPC, EntryPC, Range };
    for (const auto F : {Form::LowPC, Form::EntryPC, Form::Range}) {
      Configure Conf;
      auto Mod = loadFixture(Conf, "dwarf_basic_O0.wasm"sv);
      ASSERT_NE(Mod, nullptr);
      const auto Want =
          moveSubprogramLowPC(*Mod, [F](const AST::CodeSegment &Seg,
                                        const LLVM::DebugInfo::DwarfReader &R) {
            const auto First =
                R.toAddress(Seg.getExpr().getInstrs().front().getOffset());
            return F == Form::Range ? First - 1 : First;
          });
      ASSERT_FALSE(Want.empty());
      if (F == Form::EntryPC) {
        ASSERT_GT(renameSubprogramLowPC(*Mod), 0U);
      }
      auto R = LLVM::DebugInfo::DwarfReader::create(*Mod);
      ASSERT_NE(R, nullptr);
      for (uint32_t I = 0; I < Want.size(); ++I) {
        auto Die = R->getSubprogram(I);
        EXPECT_EQ(Die ? Die.getName(llvm::DINameKind::ShortName) : "", Want[I])
            << "form " << static_cast<int>(F) << " function " << I;
      }
    }
  }

  // A shared address does not pick the first subprogram.
  {
    Configure Conf;
    auto Mod = loadFixture(Conf, "dwarf_basic_O0.wasm"sv);
    ASSERT_NE(Mod, nullptr);
    std::vector<uint32_t> Matched;
    std::vector<uint64_t> Lows;
    {
      auto R = LLVM::DebugInfo::DwarfReader::create(*Mod);
      ASSERT_NE(R, nullptr);
      for (uint32_t I = 0; I < Mod->getCodeSection().getContent().size(); ++I) {
        if (auto Die = R->getSubprogram(I)) {
          Matched.push_back(I);
          Lows.push_back(
              llvm::dwarf::toAddress(Die.find(llvm::dwarf::DW_AT_low_pc), 0));
        }
      }
    }
    ASSERT_GE(Matched.size(), 2U);
    uint32_t Seen = 0;
    const auto Names =
        moveSubprogramLowPC(*Mod, [&](const AST::CodeSegment &,
                                      const LLVM::DebugInfo::DwarfReader &) {
          const auto K = Seen++;
          return K == 0 ? Lows[1] : Lows[K];
        });
    ASSERT_FALSE(Names.empty());
    auto R = LLVM::DebugInfo::DwarfReader::create(*Mod);
    ASSERT_NE(R, nullptr);
    auto Second = R->getSubprogram(Matched[1]);
    EXPECT_NE(Second ? Second.getName(llvm::DINameKind::ShortName) : "",
              Names[Matched[0]]);
  }

  // An ambiguous range falls back to a later address.
  {
    namespace dwarf = llvm::dwarf;
    Configure Conf;
    uint64_t First = 0;
    uint64_t Start = 0;
    {
      auto Mod = moduleWithDwarf(
          Conf, writeDwarfUnit(
                    4, TestDie{dwarf::DW_TAG_compile_unit,
                               {strAttr(dwarf::DW_AT_producer, "clang")}}));
      ASSERT_NE(Mod, nullptr);
      auto R = LLVM::DebugInfo::DwarfReader::create(*Mod);
      ASSERT_NE(R, nullptr);
      const auto &Seg = Mod->getCodeSection().getContent().front();
      First = R->toAddress(Seg.getExpr().getInstrs().front().getOffset());
      Start = R->toAddress(Seg.getSegOffset());
    }
    ASSERT_GT(Start, 0U);
    ASSERT_GT(First, Start + 1);
    auto Function = [](const char *Name, uint64_t Low) {
      return TestDie{dwarf::DW_TAG_subprogram,
                     {strAttr(dwarf::DW_AT_name, Name),
                      {dwarf::DW_AT_low_pc, dwarf::DW_FORM_addr, Low},
                      {dwarf::DW_AT_high_pc, dwarf::DW_FORM_data4, 2}}};
    };
    std::vector<uint8_t> List;
    for (const uint64_t V : {Start, Start + 1, uint64_t(0), uint64_t(0)}) {
      for (unsigned I = 0; I < 4; ++I) {
        List.push_back(static_cast<uint8_t>(V >> (I * 8)));
      }
    }
    TestDie Unit{dwarf::DW_TAG_compile_unit,
                 {strAttr(dwarf::DW_AT_producer, "clang")},
                 {Function("one", First - 1),
                  Function("two", First - 1),
                  {dwarf::DW_TAG_subprogram,
                   {strAttr(dwarf::DW_AT_name, "start"),
                    {dwarf::DW_AT_ranges, dwarf::DW_FORM_sec_offset, 0}}}}};
    auto Mod = moduleWithDwarf(Conf, writeDwarfUnit(4, Unit),
                               {{".debug_ranges", List}});
    ASSERT_NE(Mod, nullptr);
    auto R = LLVM::DebugInfo::DwarfReader::create(*Mod);
    ASSERT_NE(R, nullptr);
    auto Die = R->getSubprogram(0);
    ASSERT_TRUE(Die);
    EXPECT_STREQ(Die.getName(llvm::DINameKind::ShortName), "start");
  }
}

TEST(DebugInfoReaderTest, ToAddress) {
  Configure Conf;
  auto Mod = loadFixture(Conf, "dwarf_basic_O0.wasm"sv);
  ASSERT_NE(Mod, nullptr);
  auto R = LLVM::DebugInfo::DwarfReader::create(*Mod);
  ASSERT_NE(R, nullptr);
  const auto Segs = Mod->getCodeSection().getContent();
  for (uint32_t I = 0; I < Segs.size(); ++I) {
    auto Die = R->getSubprogram(I);
    if (!Die || Die.getName(llvm::DINameKind::ShortName) != "sumList"sv) {
      continue;
    }
    const auto Addr =
        R->toAddress(Segs[I].getExpr().getInstrs().front().getOffset());
    auto Info = R->getContext().getLineInfoForAddress(
        {Addr, llvm::object::SectionedAddress::UndefSection});
    EXPECT_EQ(lineOf(Info), Die.getDeclLine());
    return;
  }
  FAIL() << "sumList not found";
}

TEST(DebugInfoReaderTest, GetFunctionName) {
  // Test the names of functions.
  //
  //   1.  A function without a name gets a fallback name.
  //   2.  The name section follows the wasm integer and name rules.
  //   3.  A broken name section keeps the names that can be read.

  // A function without a name gets a fallback name.
  {
    Configure Conf;
    auto Mod = loadFixture(Conf, "dwarf_basic_O0.wasm"sv);
    ASSERT_NE(Mod, nullptr);
    auto R = LLVM::DebugInfo::DwarfReader::create(*Mod);
    ASSERT_NE(R, nullptr);
    EXPECT_EQ(R->getFunctionName(100000U), "func[100000]"s);
  }

  // The name section follows the wasm integer and name rules.
  {
    Configure Conf;
    auto Mod = loadFixture(Conf, "dwarf_basic_O0.wasm"sv);
    ASSERT_NE(Mod, nullptr);
    const std::vector<Byte> WideIndex = {0x01, 0x0c, 0x02, 0x00, 0x02,
                                         'o',  'k',  0x81, 0x80, 0x80,
                                         0x80, 0x10, 0x01, 'x'};
    const std::vector<Byte> BadUtf8 = {0x01, 0x08, 0x02, 0x00, 0x02,
                                       'o',  'k',  0x01, 0x01, 0xff};
    for (const auto &Bytes : {WideIndex, BadUtf8}) {
      for (auto &Custom : Mod->getCustomSections()) {
        if (Custom.getName() == "name"sv) {
          Custom.getContent() = Bytes;
        }
      }
      auto R = LLVM::DebugInfo::DwarfReader::create(*Mod);
      ASSERT_NE(R, nullptr);
      EXPECT_EQ(R->getFunctionName(0), "ok"s);
      EXPECT_EQ(R->getFunctionName(1), "func[1]"s);
      EXPECT_GT(R->getErrorCount(), 0U);
    }
  }

  // A broken name section keeps the names that can be read.
  {
    Configure Conf;
    auto Mod = loadFixture(Conf, "dwarf_basic_O0.wasm"sv);
    ASSERT_NE(Mod, nullptr);
    const std::vector<Byte> RepeatedIndex = {0x01, 0x08, 0x02, 0x00, 0x02,
                                             'o',  'k',  0x00, 0x01, 'x'};
    const std::vector<Byte> TrailingByte = {0x01, 0x06, 0x01, 0x00,
                                            0x02, 'o',  'k',  0x00};
    for (const auto *Bytes : {&RepeatedIndex, &TrailingByte}) {
      for (auto &Custom : Mod->getCustomSections()) {
        if (Custom.getName() == "name"sv) {
          Custom.getContent() = *Bytes;
        }
      }
      auto R = LLVM::DebugInfo::DwarfReader::create(*Mod);
      ASSERT_NE(R, nullptr);
      EXPECT_EQ(R->getFunctionName(0), "ok"s);
      EXPECT_EQ(R->getErrorCount() > 0, Bytes == &TrailingByte);
    }
  }
}

TEST(DebugInfoReaderTest, DecodeLocation) {
  // Test the location expressions.
  //
  //   1.  DW_OP_stack_value drops a memory location.
  //   2.  DW_OP_WASM_location operands follow the convention.
  //   3.  Malformed expressions give no location.
  //   4.  Constant operations give their value.
  //   5.  An address index reads the address section.

  // DW_OP_stack_value drops a memory location.
  {
    using LLVM::DebugInfo::decodeLocation;
    using Kind = LLVM::DebugInfo::WasmLocation::Kind;
    const uint8_t FrameBase[] = {0x91, 0x0c};
    const uint8_t FrameBaseValue[] = {0x91, 0x0c, 0x9f};
    const uint8_t Addr[] = {0x03, 0x10, 0x00, 0x00, 0x00};
    const uint8_t AddrValue[] = {0x03, 0x10, 0x00, 0x00, 0x00, 0x9f};
    const uint8_t LocalValue[] = {0xed, 0x00, 0x02, 0x9f};
    const auto FB = decodeLocation(FrameBase, nullptr);
    EXPECT_EQ(FB.K, Kind::FrameBaseOffset);
    EXPECT_EQ(FB.Offset, 12);
    EXPECT_EQ(decodeLocation(FrameBaseValue, nullptr).K, Kind::None);
    const auto A = decodeLocation(Addr, nullptr);
    EXPECT_EQ(A.K, Kind::Address);
    EXPECT_EQ(A.Index, 16U);
    EXPECT_EQ(decodeLocation(AddrValue, nullptr).K, Kind::None);
    const auto L = decodeLocation(LocalValue, nullptr);
    EXPECT_EQ(L.K, Kind::Local);
    EXPECT_EQ(L.Index, 2U);
  }

  // DW_OP_WASM_location operands follow the convention.
  {
    using namespace LLVM::DebugInfo;
    using Kind = WasmLocation::Kind;
    const uint8_t GlobalU32[] = {0xed, 0x03, 0x01, 0x00, 0x00, 0x00, 0x9f};
    const uint8_t Local64[] = {0xed, 0x00, 0x40};
    const auto G = decodeLocation(GlobalU32, nullptr);
    EXPECT_EQ(G.K, Kind::Global);
    EXPECT_EQ(G.Index, 1U);
    EXPECT_FALSE(G.Indirect);
    const auto L =
        decodeLocation(Local64, nullptr, WasmLocationConvention::LLVM);
    EXPECT_EQ(L.K, Kind::Local);
    EXPECT_EQ(L.Index, 64U);
    EXPECT_TRUE(L.Indirect);
    const auto S =
        decodeLocation(Local64, nullptr, WasmLocationConvention::Standard);
    EXPECT_EQ(S.K, Kind::Local);
    EXPECT_EQ(S.Index, 64U);
    EXPECT_FALSE(S.Indirect);
    EXPECT_EQ(decodeLocation(Local64, nullptr).K, Kind::None);
  }

  // Malformed expressions give no location.
  {
    using namespace LLVM::DebugInfo;
    using Kind = WasmLocation::Kind;
    auto decode = [](llvm::ArrayRef<uint8_t> Bytes) {
      return decodeLocation(Bytes, nullptr, WasmLocationConvention::LLVM);
    };
    const uint8_t TwoLocations[] = {0x91, 0x08, 0x03, 0x10, 0x00, 0x00, 0x00};
    const uint8_t TruncatedAddr[] = {0x03, 0x10, 0x00};
    const uint8_t TruncatedLEB[] = {0x91, 0x88};
    const uint8_t TruncatedGlobal[] = {0xed, 0x03, 0x01, 0x00};
    const uint8_t OperandStack[] = {0xed, 0x02, 0x00};
    const uint8_t AfterStackValue[] = {0xed, 0x00, 0x01, 0x9f, 0x9f};
    const uint8_t StackValueOnly[] = {0x9f};
    const uint8_t LocalValue[] = {0xed, 0x00, 0x01, 0x9f};
    const uint8_t MultiByteKind[] = {0xed, 0x80, 0x00, 0x01};
    const uint8_t LocalOver32Bits[] = {0xed, 0x00, 0x80, 0x80,
                                       0x80, 0x80, 0x10};
    const uint8_t GlobalOver32Bits[] = {0xed, 0x01, 0x80, 0x80,
                                        0x80, 0x80, 0x10};
    const uint8_t LargestLocal[] = {0xed, 0x00, 0xff, 0xff, 0xff, 0xff, 0x0f};
    EXPECT_EQ(decode(TwoLocations).K, Kind::None);
    EXPECT_EQ(decode(TruncatedAddr).K, Kind::None);
    EXPECT_EQ(decode(TruncatedLEB).K, Kind::None);
    EXPECT_EQ(decode(TruncatedGlobal).K, Kind::None);
    EXPECT_EQ(decode(OperandStack).K, Kind::None);
    EXPECT_EQ(decode(AfterStackValue).K, Kind::None);
    EXPECT_EQ(decode(StackValueOnly).K, Kind::None);
    EXPECT_EQ(decode(LocalValue).K, Kind::Local);
    EXPECT_EQ(decode(MultiByteKind).K, Kind::None);
    EXPECT_EQ(decode(LocalOver32Bits).K, Kind::None);
    EXPECT_EQ(decode(GlobalOver32Bits).K, Kind::None);
    EXPECT_EQ(decode(LargestLocal).Index, UINT32_MAX);
  }

  // Constant operations give their value.
  {
    namespace dwarf = llvm::dwarf;
    using namespace LLVM::DebugInfo;
    using Kind = WasmLocation::Kind;
    const std::pair<std::vector<uint8_t>, int64_t> Cases[] = {
        {{dwarf::DW_OP_const1u, 0xfe}, 0xfe},
        {{dwarf::DW_OP_const1s, 0xfe}, -2},
        {{dwarf::DW_OP_const2u, 0xfe, 0xff}, 0xfffe},
        {{dwarf::DW_OP_const2s, 0xfe, 0xff}, -2},
        {{dwarf::DW_OP_const4u, 0xfe, 0xff, 0xff, 0xff}, 0xfffffffe},
        {{dwarf::DW_OP_const4s, 0xfe, 0xff, 0xff, 0xff}, -2},
        {{dwarf::DW_OP_const8u, 1, 0, 0, 0, 1, 0, 0, 0}, 0x100000001},
        {{dwarf::DW_OP_const8s, 0xfe, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff},
         -2},
        {{dwarf::DW_OP_constu, 0xfe, 0x01}, 0xfe},
        {{dwarf::DW_OP_consts, 0x7e}, -2},
    };
    for (const auto &[Operation, Value] : Cases) {
      auto Bytes = Operation;
      Bytes.push_back(dwarf::DW_OP_stack_value);
      const auto L = decodeLocation(Bytes, nullptr);
      EXPECT_EQ(L.K, Kind::Constant) << unsigned(Operation.front());
      EXPECT_EQ(L.Index, static_cast<uint64_t>(Value))
          << unsigned(Operation.front());
      // The short expression also has no DW_OP_stack_value.
      auto Truncated = Operation;
      Truncated.pop_back();
      EXPECT_EQ(decodeLocation(Truncated, nullptr).K, Kind::None)
          << unsigned(Operation.front());
    }
    EXPECT_EQ(decodeLocation({}, nullptr).K, Kind::None);
  }

  // An address index reads the address section.
  {
    namespace dwarf = llvm::dwarf;
    using namespace LLVM::DebugInfo;
    using Kind = WasmLocation::Kind;
    auto Variable = [](uint8_t Index, uint32_t Id) {
      return TestDie{dwarf::DW_TAG_variable,
                     {{dwarf::DW_AT_location,
                       dwarf::DW_FORM_exprloc,
                       0,
                       {dwarf::DW_OP_addrx, Index}}},
                     {},
                     Id};
    };
    const auto Dwarf = writeDwarfUnit(
        5, TestDie{dwarf::DW_TAG_compile_unit,
                   {strAttr(dwarf::DW_AT_producer, "clang"),
                    {dwarf::DW_AT_addr_base, dwarf::DW_FORM_sec_offset, 8}},
                   {Variable(1, 1), Variable(2, 2)}});
    Configure Conf;
    auto Mod = moduleWithDwarf(
        Conf, Dwarf,
        {{".debug_addr",
          {12, 0, 0, 0, 5, 0, 4, 0, 0x00, 0x04, 0, 0, 0x10, 0x04, 0, 0}}});
    ASSERT_NE(Mod, nullptr);
    auto R = DwarfReader::create(*Mod);
    ASSERT_NE(R, nullptr);
    auto Location = [&](uint32_t Id) {
      auto Die = R->getContext().getDIEForOffset(Dwarf.Offsets.at(Id));
      return decodeLocation(*dwarf::toBlock(Die.find(dwarf::DW_AT_location)),
                            Die.getDwarfUnit());
    };
    EXPECT_EQ(Location(1).K, Kind::Address);
    EXPECT_EQ(Location(1).Index, 0x410U);
    EXPECT_EQ(Location(2).K, Kind::None);
  }
}

TEST(DebugInfoReaderTest, LocationConvention) {
  namespace dwarf = llvm::dwarf;
  using namespace LLVM::DebugInfo;
  using Kind = WasmLocation::Kind;
  const std::tuple<const char *, WasmLocationConvention, Kind, bool> Cases[] = {
      {"clang version 21.1.8", WasmLocationConvention::LLVM, Kind::Local, true},
      {"clang LLVM (rustc version 1.98.1)", WasmLocationConvention::LLVM,
       Kind::Local, true},
      {"Example Wasm Compiler 1.0", WasmLocationConvention::Standard,
       Kind::Local, false},
      {nullptr, WasmLocationConvention::Unknown, Kind::None, false}};
  for (const auto &[Producer, Convention, K, Indirect] : Cases) {
    TestDie Unit{
        dwarf::DW_TAG_compile_unit,
        {{dwarf::DW_AT_language, dwarf::DW_FORM_data2, dwarf::DW_LANG_C11}}};
    if (Producer) {
      Unit.Attributes.push_back(strAttr(dwarf::DW_AT_producer, Producer));
    }
    Unit.Children.push_back({dwarf::DW_TAG_variable,
                             {strAttr(dwarf::DW_AT_name, "v"),
                              {dwarf::DW_AT_location,
                               dwarf::DW_FORM_exprloc,
                               0,
                               {0xed, 0x00, 0x02}}},
                             {},
                             1});
    const auto Dwarf = writeDwarfUnit(4, Unit);
    Configure Conf;
    auto Mod = moduleWithDwarf(Conf, Dwarf);
    ASSERT_NE(Mod, nullptr);
    auto R = DwarfReader::create(*Mod);
    ASSERT_NE(R, nullptr);
    auto Var = R->getContext().getDIEForOffset(Dwarf.Offsets.at(1));
    ASSERT_TRUE(Var);
    auto *U = Var.getDwarfUnit();
    EXPECT_EQ(locationConvention(U), Convention);
    const auto Block = dwarf::toBlock(Var.find(dwarf::DW_AT_location));
    ASSERT_TRUE(Block);
    const auto L = decodeLocation(*Block, U);
    EXPECT_EQ(L.K, K);
    EXPECT_EQ(L.Indirect, Indirect);
    if (K != Kind::None) {
      EXPECT_EQ(L.Index, 2U);
    }
  }
}

TEST(DebugInfoReaderTest, NormalizeLocationEntries) {
  // Test the overlap of location list entries.
  //
  //   1.  A default location fills only the gaps.
  //   2.  A supported entry wins an overlap.
  //   3.  A local value wins an overlap.
  //   4.  A usable constant wins an overlap.

  // A default location fills only the gaps.
  {
    using namespace LLVM::DebugInfo;
    using Kind = WasmLocation::Kind;
    const WasmLocation Default{Kind::Local, 1, 0, false};
    const WasmLocation Explicit{Kind::Local, 2, 0, false};
    const WasmLocation Unavailable{};
    const auto Entries = normalizeLocationEntries(
        {{0x10, 0x20, Explicit}, {0x20, 0x30, Unavailable}, {0x40, 0x40, {}}},
        {Default});
    ASSERT_EQ(Entries.size(), 4U);
    for (size_t I = 1; I < Entries.size(); ++I) {
      EXPECT_EQ(Entries[I - 1].High, Entries[I].Low);
    }
    auto At = [&Entries](uint64_t Address) {
      const auto I = findLocationEntry(Entries, Address);
      return I ? Entries[*I].L : WasmLocation{Kind::Address, 0, 0, false};
    };
    EXPECT_EQ(At(0x18).Index, 2U);
    EXPECT_EQ(At(0x28).K, Kind::None);
    EXPECT_EQ(At(0x08).Index, 1U);
    EXPECT_EQ(At(0x38).Index, 1U);
  }

  // A supported entry wins an overlap.
  {
    using namespace LLVM::DebugInfo;
    using Kind = WasmLocation::Kind;
    const WasmLocation Default{Kind::Local, 1, 0, false};
    const WasmLocation Supported{Kind::Local, 2, 0, false};
    const auto Entries = normalizeLocationEntries(
        {{0x10, 0x30, {}}, {0x20, 0x40, Supported}}, {Default});
    auto At = [&Entries](uint64_t Address) {
      const auto I = findLocationEntry(Entries, Address);
      return I ? Entries[*I].L : WasmLocation{Kind::Address, 0, 0, false};
    };
    EXPECT_EQ(At(0x18).K, Kind::None);
    EXPECT_EQ(At(0x28).Index, 2U);
    EXPECT_EQ(At(0x38).Index, 2U);
    EXPECT_EQ(At(0x48).Index, 1U);
  }

  // A local value wins an overlap.
  {
    using namespace LLVM::DebugInfo;
    using Kind = WasmLocation::Kind;
    const WasmLocation Frame{Kind::FrameBaseOffset, 0, 16, false};
    const WasmLocation Local{Kind::Local, 2, 0, false};
    const WasmLocation Default{Kind::Local, 1, 0, false};
    const auto Entries = normalizeLocationEntries(
        {{0x10, 0x30, Frame}, {0x20, 0x40, Local}, {0x30, 0x50, {}}},
        {Default});
    auto At = [&Entries](uint64_t Address) {
      const auto I = findLocationEntry(Entries, Address);
      return I ? Entries[*I].L : WasmLocation{Kind::Address, 0, 0, false};
    };
    EXPECT_EQ(At(0x18).K, Kind::FrameBaseOffset);
    EXPECT_EQ(At(0x28).K, Kind::Local);
    EXPECT_EQ(At(0x28).Index, 2U);
    EXPECT_EQ(At(0x38).Index, 2U);
    EXPECT_EQ(At(0x48).K, Kind::None);
    EXPECT_EQ(At(0x58).Index, 1U);
  }

  // A usable constant wins an overlap.
  {
    using namespace LLVM::DebugInfo;
    using Kind = WasmLocation::Kind;
    const WasmLocation Frame{Kind::FrameBaseOffset, 0, 16, false};
    const WasmLocation Constant{Kind::Constant, 5, 0, false};
    const WasmLocation Local{Kind::Local, 2, 0, false};
    for (const bool Usable : {false, true}) {
      for (const bool ConstantFirst : {false, true}) {
        std::vector<LocationEntry> Input = {
            {0x10, 0x20, Frame}, {0x10, 0x20, Constant}, {0x20, 0x30, Local}};
        if (ConstantFirst) {
          std::swap(Input[0], Input[1]);
        }
        const auto Entries =
            normalizeLocationEntries(std::move(Input), {}, Usable);
        ASSERT_EQ(Entries.size(), 2U) << Usable << ConstantFirst;
        EXPECT_EQ(Entries[0].L.K,
                  Usable ? Kind::Constant : Kind::FrameBaseOffset)
            << Usable << ConstantFirst;
        EXPECT_EQ(Entries[1].L.K, Kind::Local) << Usable << ConstantFirst;
      }
    }
  }
}

TEST(DebugInfoReaderTest, CoversRange) {
  using namespace LLVM::DebugInfo;
  const WasmLocation FB{WasmLocation::Kind::FrameBaseOffset, 0, 8, false};
  EXPECT_TRUE(coversRange({{0x10, 0x30, FB}, {0x30, 0x40, FB}}, 0x10, 0x40));
  EXPECT_TRUE(coversRange({{0x10, 0x40, FB}}, 0x18, 0x40));
  EXPECT_FALSE(coversRange({{0x10, 0x20, FB}, {0x30, 0x40, FB}}, 0x10, 0x40));
  EXPECT_FALSE(coversRange({{0x18, 0x38, FB}}, 0x10, 0x40));
  EXPECT_FALSE(coversRange({{0x10, 0x38, FB}}, 0x10, 0x40));
  EXPECT_TRUE(coversRange({{0, UINT64_MAX, FB}}, 0x10, 0x40));
}

TEST(DebugInfoReaderTest, StartScopeRanges) {
  // Test DW_AT_start_scope.
  //
  //   1.  The start scope limits the location.
  //   2.  Each constant and range list form gives its ranges.

  // The start scope limits the location.
  {
    using namespace LLVM::DebugInfo;
    using Kind = WasmLocation::Kind;
    namespace dwarf = llvm::dwarf;
    TestDie Unit{
        dwarf::DW_TAG_compile_unit,
        {strAttr(dwarf::DW_AT_producer, "clang"),
         {dwarf::DW_AT_language, dwarf::DW_FORM_data2, dwarf::DW_LANG_C11}},
        {{dwarf::DW_TAG_subprogram,
          {strAttr(dwarf::DW_AT_name, "f"),
           {dwarf::DW_AT_low_pc, dwarf::DW_FORM_addr, 0x10},
           {dwarf::DW_AT_high_pc, dwarf::DW_FORM_data4, 0x30}},
          {{dwarf::DW_TAG_variable,
            {strAttr(dwarf::DW_AT_name, "Late"),
             {dwarf::DW_AT_start_scope, dwarf::DW_FORM_data1, 8}},
            {},
            2},
           {dwarf::DW_TAG_variable,
            {strAttr(dwarf::DW_AT_name, "Always")},
            {},
            3}},
          1}}};
    const auto Dwarf = writeDwarfUnit(4, Unit);
    Configure Conf;
    auto Mod = moduleWithDwarf(Conf, Dwarf);
    ASSERT_NE(Mod, nullptr);
    auto R = DwarfReader::create(*Mod);
    ASSERT_NE(R, nullptr);
    auto &Ctx = R->getContext();
    const auto Fn = Ctx.getDIEForOffset(Dwarf.Offsets.at(1));
    const auto Ranges =
        startScopeRanges(Fn, Ctx.getDIEForOffset(Dwarf.Offsets.at(2)));
    ASSERT_TRUE(Ranges);
    EXPECT_EQ(*Ranges,
              (std::vector<std::pair<uint64_t, uint64_t>>{{0x18, 0x40}}));
    EXPECT_FALSE(
        startScopeRanges(Fn, Ctx.getDIEForOffset(Dwarf.Offsets.at(3))));

    const WasmLocation Local{Kind::Local, 1, 0, false};
    const WasmLocation Frame{Kind::FrameBaseOffset, 0, 8, false};
    VariableLocation Single;
    Single.Single = Local;
    auto Cut = limitToRanges(Single, *Ranges);
    ASSERT_EQ(Cut.size(), 1U);
    EXPECT_EQ(Cut[0].Low, 0x18U);
    EXPECT_EQ(Cut[0].High, 0x40U);
    EXPECT_EQ(Cut[0].L, Local);
    VariableLocation List;
    List.Ranges = {
        {0x10, 0x20, Local}, {0x20, 0x30, Frame}, {0x40, 0x50, Local}};
    Cut = limitToRanges(List, *Ranges);
    ASSERT_EQ(Cut.size(), 2U);
    EXPECT_EQ(Cut[0].Low, 0x18U);
    EXPECT_EQ(Cut[0].High, 0x20U);
    EXPECT_EQ(Cut[0].L, Local);
    EXPECT_EQ(Cut[1].Low, 0x20U);
    EXPECT_EQ(Cut[1].High, 0x30U);
    EXPECT_EQ(Cut[1].L, Frame);
  }

  // Each constant and range list form gives its ranges.
  {
    using namespace LLVM::DebugInfo;
    namespace dwarf = llvm::dwarf;
    using Ranges = std::vector<std::pair<uint64_t, uint64_t>>;
    auto Variable = [](dwarf::Form Form, uint64_t Value = 8) {
      return TestDie{dwarf::DW_TAG_variable,
                     {strAttr(dwarf::DW_AT_name, "Late"),
                      {dwarf::DW_AT_start_scope, Form, Value}},
                     {},
                     2};
    };
    auto Function = [](TestDie Var) {
      return TestDie{dwarf::DW_TAG_compile_unit,
                     {strAttr(dwarf::DW_AT_producer, "clang")},
                     {{dwarf::DW_TAG_subprogram,
                       {strAttr(dwarf::DW_AT_name, "f"),
                        {dwarf::DW_AT_low_pc, dwarf::DW_FORM_addr, 0x10},
                        {dwarf::DW_AT_high_pc, dwarf::DW_FORM_addr, 0x40}},
                       {std::move(Var)},
                       1}}};
    };
    for (const auto Form : {dwarf::DW_FORM_data4, dwarf::DW_FORM_data8,
                            dwarf::DW_FORM_udata, dwarf::DW_FORM_sdata}) {
      const auto Dwarf = writeDwarfUnit(3, Function(Variable(Form)));
      Configure Conf;
      auto Mod = moduleWithDwarf(Conf, Dwarf);
      ASSERT_NE(Mod, nullptr);
      auto R = DwarfReader::create(*Mod);
      ASSERT_NE(R, nullptr);
      auto &Ctx = R->getContext();
      const auto Got =
          startScopeRanges(Ctx.getDIEForOffset(Dwarf.Offsets.at(1)),
                           Ctx.getDIEForOffset(Dwarf.Offsets.at(2)));
      ASSERT_TRUE(Got) << Form;
      EXPECT_EQ(*Got, (Ranges{{0x18, 0x40}})) << Form;
    }

    {
      const auto Dwarf = writeDwarfUnit(
          3,
          Function(Variable(dwarf::DW_FORM_sdata, static_cast<uint64_t>(-8))));
      Configure Conf;
      auto Mod = moduleWithDwarf(Conf, Dwarf);
      ASSERT_NE(Mod, nullptr);
      auto R = DwarfReader::create(*Mod);
      ASSERT_NE(R, nullptr);
      auto &Ctx = R->getContext();
      const auto Got =
          startScopeRanges(Ctx.getDIEForOffset(Dwarf.Offsets.at(1)),
                           Ctx.getDIEForOffset(Dwarf.Offsets.at(2)));
      ASSERT_TRUE(Got);
      EXPECT_TRUE(Got->empty());
    }

    std::vector<uint8_t> List;
    for (const uint32_t V : {0x40U, 0x50U, 0x10U, 0x20U, 0U, 0U, 0x18U, 0x30U,
                             0x10U, 0x20U, 0U, 0U}) {
      for (unsigned I = 0; I < 4; ++I) {
        List.push_back(static_cast<uint8_t>(V >> (I * 8)));
      }
    }
    TestDie Unit{
        dwarf::DW_TAG_compile_unit,
        {strAttr(dwarf::DW_AT_producer, "clang")},
        {{dwarf::DW_TAG_subprogram,
          {strAttr(dwarf::DW_AT_name, "f"),
           {dwarf::DW_AT_ranges, dwarf::DW_FORM_sec_offset, 0}},
          {Variable(dwarf::DW_FORM_data1),
           {dwarf::DW_TAG_variable,
            {{dwarf::DW_AT_start_scope, dwarf::DW_FORM_data1, 0x10}},
            {},
            3},
           {dwarf::DW_TAG_variable,
            {{dwarf::DW_AT_start_scope, dwarf::DW_FORM_sec_offset, 24}},
            {},
            4}},
          1}}};
    const auto Dwarf = writeDwarfUnit(4, Unit);
    Configure Conf;
    auto Mod = moduleWithDwarf(Conf, Dwarf, {{".debug_ranges", List}});
    ASSERT_NE(Mod, nullptr);
    auto R = DwarfReader::create(*Mod);
    ASSERT_NE(R, nullptr);
    auto &Ctx = R->getContext();
    for (const auto &[Id, Want] :
         {std::pair{2U, Ranges{{0x10, 0x20}, {0x48, 0x50}}},
          std::pair{3U, Ranges{{0x10, 0x20}}},
          std::pair{4U, Ranges{{0x10, 0x30}}}}) {
      const auto Got =
          startScopeRanges(Ctx.getDIEForOffset(Dwarf.Offsets.at(1)),
                           Ctx.getDIEForOffset(Dwarf.Offsets.at(Id)));
      ASSERT_TRUE(Got) << Id;
      EXPECT_EQ(*Got, Want) << Id;
    }
  }
}

TEST(DebugInfoReaderTest, DeclFile) {
  Configure Conf;
  auto Mod = loadFixture(Conf, "dwarf_units_O2.wasm"sv);
  ASSERT_NE(Mod, nullptr);
  auto R = LLVM::DebugInfo::DwarfReader::create(*Mod);
  ASSERT_NE(R, nullptr);
  uint32_t Checked = 0;
  for (const auto &CU : R->getContext().compile_units()) {
    for (const auto &Entry : CU->dies()) {
      llvm::DWARFDie D(CU.get(), &Entry);
      auto Origin = D.getAttributeValueAsReferencedDie(
          llvm::dwarf::DW_AT_abstract_origin);
      if (D.getTag() != llvm::dwarf::DW_TAG_variable || !Origin ||
          Origin.getDwarfUnit() == CU.get()) {
        continue;
      }
      const auto Path = LLVM::DebugInfo::declFile(D);
      EXPECT_TRUE(Path.size() >= "dwarf_units_helper.c"sv.size() &&
                  Path.compare(Path.size() - "dwarf_units_helper.c"sv.size(),
                               std::string::npos, "dwarf_units_helper.c") == 0)
          << Path;
      ++Checked;
    }
  }
  EXPECT_GT(Checked, 0U);
}

TEST(DebugInfoReaderTest, WithoutDeadSequences) {
  using Table = llvm::DWARFDebugLine::LineTable;
  auto Add = [](Table &LT, uint64_t Low, uint64_t High, unsigned Line) {
    llvm::DWARFDebugLine::Sequence Seq;
    Seq.LowPC = Low;
    Seq.HighPC = High;
    Seq.FirstRowIndex =
        static_cast<decltype(Seq.FirstRowIndex)>(LT.Rows.size());
    llvm::DWARFDebugLine::Row Row;
    Row.Address.Address = Low;
    Row.Line = Line;
    LT.appendRow(Row);
    Row.Address.Address = High;
    Row.EndSequence = true;
    LT.appendRow(Row);
    Seq.LastRowIndex = static_cast<decltype(Seq.LastRowIndex)>(LT.Rows.size());
    LT.appendSequence(Seq);
  };
  auto LineAt = [](const Table &LT, uint64_t Addr) {
    const auto Row =
        LT.lookupAddress({Addr, llvm::object::SectionedAddress::UndefSection});
    return Row == UINT32_MAX ? 0U : LT.Rows[Row].Line;
  };
  Table Live;
  Add(Live, 4, 12, 20);
  EXPECT_EQ(LLVM::DebugInfo::withoutDeadSequences(Live), nullptr);
  Table Mixed;
  Add(Mixed, 0, 8, 10);
  Add(Mixed, 4, 12, 20);
  ASSERT_EQ(LineAt(Mixed, 5), 10U);
  const auto Filtered = LLVM::DebugInfo::withoutDeadSequences(Mixed);
  ASSERT_NE(Filtered, nullptr);
  EXPECT_EQ(Filtered->Sequences.size(), 1U);
  EXPECT_EQ(LineAt(*Filtered, 5), 20U);
  EXPECT_EQ(LineAt(*Filtered, 2), 0U);
}

TEST(DebugInfoReaderTest, ObjectPointerAndQualifierChains) {
  using namespace LLVM::DebugInfo;
  namespace dwarf = llvm::dwarf;
  auto Param = [](uint32_t Id, std::vector<TestDie::Attribute> Attrs = {}) {
    return TestDie{dwarf::DW_TAG_formal_parameter, std::move(Attrs), {}, Id};
  };
  TestDie Unit{
      dwarf::DW_TAG_compile_unit,
      {strAttr(dwarf::DW_AT_producer, "clang")},
      {{dwarf::DW_TAG_base_type,
        {strAttr(dwarf::DW_AT_name, "int"),
         {dwarf::DW_AT_encoding, dwarf::DW_FORM_data1, dwarf::DW_ATE_signed},
         {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
        {},
        1},
       {dwarf::DW_TAG_atomic_type, {refAttr(dwarf::DW_AT_type, 1)}, {}, 2},
       {dwarf::DW_TAG_subprogram,
        {strAttr(dwarf::DW_AT_name, "f"),
         refAttr(dwarf::DW_AT_object_pointer, 4)},
        {Param(4)},
        3},
       {dwarf::DW_TAG_subprogram,
        {refAttr(dwarf::DW_AT_abstract_origin, 3)},
        {Param(6, {refAttr(dwarf::DW_AT_abstract_origin, 4)})},
        5},
       {dwarf::DW_TAG_subprogram,
        {refAttr(dwarf::DW_AT_abstract_origin, 5)},
        {Param(8, {refAttr(dwarf::DW_AT_abstract_origin, 6)}), Param(9)},
        7},
       {dwarf::DW_TAG_subprogram,
        {strAttr(dwarf::DW_AT_name, "g"),
         refAttr(dwarf::DW_AT_object_pointer, 11)},
        {Param(11)},
        10},
       {dwarf::DW_TAG_subprogram,
        {refAttr(dwarf::DW_AT_specification, 10)},
        {Param(13, {refAttr(dwarf::DW_AT_specification, 11)}), Param(14)},
        12}}};
  const auto Dwarf = writeDwarfUnit(4, Unit);
  Configure Conf;
  auto Mod = moduleWithDwarf(Conf, Dwarf);
  ASSERT_NE(Mod, nullptr);
  auto R = DwarfReader::create(*Mod);
  ASSERT_NE(R, nullptr);
  auto &Ctx = R->getContext();
  auto Die = [&](uint32_t Id) {
    return Ctx.getDIEForOffset(Dwarf.Offsets.at(Id));
  };
  EXPECT_TRUE(isObjectPointer(Die(7), Die(8)));
  EXPECT_FALSE(isObjectPointer(Die(7), Die(9)));
  EXPECT_TRUE(isObjectPointer(Die(12), Die(13)));
  EXPECT_FALSE(isObjectPointer(Die(12), Die(14)));
  EXPECT_EQ(stripAliases(Die(2)), Die(1));
  EXPECT_TRUE(isSignedType(Die(2)));
}

TEST(DebugInfoReaderTest, ArrayBoundForms) {
  using LLVM::DebugInfo::defaultLowerBound;
  using LLVM::DebugInfo::integerConstant;
  namespace dwarf = llvm::dwarf;
  const auto SData =
      llvm::DWARFFormValue::createFromSValue(dwarf::DW_FORM_sdata, -3);
  const auto Data1 =
      llvm::DWARFFormValue::createFromUValue(dwarf::DW_FORM_data1, 0xfd);
  const auto Ref =
      llvm::DWARFFormValue::createFromUValue(dwarf::DW_FORM_ref4, 8);
  const auto Data8 =
      llvm::DWARFFormValue::createFromUValue(dwarf::DW_FORM_data8, UINT64_MAX);
  auto Value = [](const llvm::DWARFFormValue &V, bool Signed) {
    const auto C = integerConstant(V, Signed);
    return C ? C->toInt64() : std::nullopt;
  };
  EXPECT_EQ(Value(SData, false), -3);
  EXPECT_EQ(Value(Data1, true), -3);
  EXPECT_EQ(Value(Data1, false), 0xfd);
  EXPECT_FALSE(integerConstant(Ref, false));
  EXPECT_EQ(Value(Data8, true), -1);
  const auto Big = integerConstant(Data8, false);
  ASSERT_TRUE(Big);
  EXPECT_FALSE(Big->toInt64());
  EXPECT_EQ(Big->bits(), UINT64_MAX);
  EXPECT_EQ(defaultLowerBound(dwarf::DW_LANG_C11), 0);
  EXPECT_EQ(defaultLowerBound(dwarf::DW_LANG_Fortran90), 1);
  EXPECT_EQ(defaultLowerBound(LLVM::DebugInfo::LangFortran23), 1);
}

} // namespace
