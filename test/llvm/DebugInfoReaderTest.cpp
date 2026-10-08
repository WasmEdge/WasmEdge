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
