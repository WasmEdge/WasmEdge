// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "DebugInfoTestUtils.h"

namespace {

using namespace WasmEdge;
using namespace WasmEdge::DebugInfoTest;
using namespace std::literals;

struct TypeFixture {
  Configure Conf;
  std::unique_ptr<AST::Module> Mod;
  std::shared_ptr<LLVM::DebugInfo::DwarfReader> Reader;
  llvm::LLVMContext Ctx;
  std::unique_ptr<llvm::Module> M;
  std::unique_ptr<LLVM::DebugInfo::ModuleDebugInfo> DI;
  bool load(std::string_view Name, std::string_view Triple = {}) {
    return adopt(loadFixture(Conf, Name), Triple);
  }
  bool adopt(std::unique_ptr<AST::Module> Module,
             std::string_view Triple = {}) {
    Mod = std::move(Module);
    if (!Mod) {
      return false;
    }
    M = std::make_unique<llvm::Module>("t", Ctx);
    if (!Triple.empty()) {
#if LLVM_VERSION_MAJOR < 21
      M->setTargetTriple(llvm::StringRef(Triple.data(), Triple.size()));
#else
      M->setTargetTriple(
          llvm::Triple(llvm::StringRef(Triple.data(), Triple.size())));
#endif
    }
    std::optional<std::shared_ptr<LLVM::DebugInfo::DwarfReader>> Shared;
    DI = LLVM::DebugInfo::ModuleDebugInfo::create(
        *Mod, llvm::wrap(M.get()), LLVM::DebugInfo::ModuleDebugInfo::Part::All,
        Shared);
    Reader = Shared ? *Shared : nullptr;
    return Reader && DI;
  }
};

TEST(DebugInfoTypesTest, WasmPointer) {
  // Test the types of wasm pointers.
  //
  //   1.  A recursive struct uses a wasm pointer.
  //   2.  A function pointer through a typedef is a funcref.
  //   3.  Native pointers use the width of the target.
  //   4.  The name shows the whole pointee type.

  // A recursive struct uses a wasm pointer.
  {
    TypeFixture F;
    ASSERT_TRUE(F.load("dwarf_basic_O0.wasm"sv));
    auto NodeDie = findType(F.Reader->getContext(),
                            llvm::dwarf::DW_TAG_structure_type, "Node"sv);
    ASSERT_TRUE(NodeDie);
    auto *T = llvm::cast<llvm::DICompositeType>(
        llvm::unwrap(F.DI->translateType(NodeDie.getOffset())));
    ASSERT_EQ(T->getElements().size(), 2U);
    auto *Next = llvm::cast<llvm::DIDerivedType>(T->getElements()[1]);
    EXPECT_EQ(Next->getName(), "Next");
    EXPECT_EQ(Next->getOffsetInBits(), 32U);
    auto *Ptr = llvm::cast<llvm::DICompositeType>(Next->getBaseType());
    EXPECT_EQ(Ptr->getName(), "__wasm_ptr<Node>");
    EXPECT_EQ(Ptr->getSizeInBits(), 32U);
    auto *Pointee = llvm::cast<llvm::DIDerivedType>(Ptr->getElements()[1]);
    auto *Arr = llvm::cast<llvm::DICompositeType>(Pointee->getBaseType());
    auto *Elem = llvm::cast<llvm::DIDerivedType>(Arr->getBaseType());
    EXPECT_EQ(Elem->getTag(), llvm::dwarf::DW_TAG_pointer_type);
    EXPECT_EQ(Elem->getBaseType(), T);
    F.DI->finalize();
    EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs()));
  }

  // A function pointer through a typedef is a funcref.
  {
    TypeFixture F;
    ASSERT_TRUE(F.load("dwarf_data_O0.wasm"sv));
    for (auto Name : {"Plain"sv, "Aliased"sv}) {
      llvm::DWARFDie Var;
      for (const auto &CU : F.Reader->getContext().compile_units()) {
        for (const auto &Entry : CU->dies()) {
          llvm::DWARFDie D(CU.get(), &Entry);
          const char *N = D.getName(llvm::DINameKind::ShortName);
          if (D.getTag() == llvm::dwarf::DW_TAG_variable && N && Name == N) {
            Var = D;
          }
        }
      }
      ASSERT_TRUE(Var) << Name;
      auto Type = Var.getAttributeValueAsReferencedDie(llvm::dwarf::DW_AT_type);
      ASSERT_TRUE(Type) << Name;
      auto *T = llvm::dyn_cast_or_null<llvm::DICompositeType>(
          llvm::unwrap(F.DI->translateType(Type.getOffset())));
      ASSERT_NE(T, nullptr) << Name;
      EXPECT_EQ(T->getName(), "__wasm_funcref") << Name;
    }
    F.DI->finalize();
    EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs()));
  }

  // Native pointers use the width of the target.
  {
    for (auto [Triple, Bits] : {std::pair{"i686-unknown-linux-gnu"sv, 32U},
                                std::pair{"x86_64-unknown-linux-gnu"sv, 64U}}) {
      TypeFixture F;
      ASSERT_TRUE(F.load("dwarf_basic_O0.wasm"sv, Triple));
      auto NodeDie = findType(F.Reader->getContext(),
                              llvm::dwarf::DW_TAG_structure_type, "Node"sv);
      ASSERT_TRUE(NodeDie);
      auto *T = llvm::cast<llvm::DICompositeType>(
          llvm::unwrap(F.DI->translateType(NodeDie.getOffset())));
      auto *Next = llvm::cast<llvm::DIDerivedType>(T->getElements()[1]);
      auto *Ptr = llvm::cast<llvm::DICompositeType>(Next->getBaseType());
      auto *Pointee = llvm::cast<llvm::DIDerivedType>(Ptr->getElements()[1]);
      auto *Array = llvm::cast<llvm::DICompositeType>(Pointee->getBaseType());
      EXPECT_EQ(Array->getBaseType()->getSizeInBits(), Bits) << Triple;
      auto *MB = F.M->getGlobalVariable("__wasmedge_debug_membase");
      ASSERT_NE(MB, nullptr);
      llvm::SmallVector<llvm::DIGlobalVariableExpression *, 4> GVEs;
      MB->getDebugInfo(GVEs);
      const auto It = std::find_if(GVEs.begin(), GVEs.end(), [](auto *GVE) {
        return GVE->getVariable()->getName() == "__wasmedge_debug_membase";
      });
      ASSERT_NE(It, GVEs.end());
      EXPECT_EQ((*It)->getVariable()->getType()->getSizeInBits(), Bits)
          << Triple;
    }
  }

  // The name shows the whole pointee type.
  {
    namespace dwarf = llvm::dwarf;
    const std::pair<dwarf::Tag, std::string_view> Cases[] = {
        {dwarf::DW_TAG_const_type, "__wasm_ptr<int const>"sv},
        {dwarf::DW_TAG_volatile_type, "__wasm_ptr<int volatile>"sv},
        {dwarf::DW_TAG_restrict_type, "__wasm_ptr<int restrict>"sv},
        {dwarf::DW_TAG_atomic_type, "__wasm_ptr<_Atomic int>"sv},
        {dwarf::DW_TAG_pointer_type, "__wasm_ptr<int *>"sv},
        {dwarf::DW_TAG_reference_type, "__wasm_ptr<int &>"sv},
        {dwarf::DW_TAG_rvalue_reference_type, "__wasm_ptr<int &&>"sv},
        {dwarf::DW_TAG_array_type, "__wasm_ptr<int[]>"sv},
    };
    constexpr uint32_t Int = 1;
    constexpr uint32_t Nested = 2;
    constexpr uint32_t ToNested = 3;
    constexpr uint32_t ToVoid = 4;
    constexpr uint32_t First = 10;
    constexpr uint32_t Chain = 100;
    constexpr uint32_t ChainLength = 20;
    auto Type = [](dwarf::Tag Tag, uint32_t Target, uint32_t Id) {
      return TestDie{Tag, {refAttr(dwarf::DW_AT_type, Target)}, {}, Id};
    };
    TestDie Unit{
        dwarf::DW_TAG_compile_unit,
        {strAttr(dwarf::DW_AT_producer, "clang"),
         {dwarf::DW_AT_language, dwarf::DW_FORM_data2,
          dwarf::DW_LANG_C_plus_plus_14}},
        {{dwarf::DW_TAG_base_type,
          {strAttr(dwarf::DW_AT_name, "int"),
           {dwarf::DW_AT_encoding, dwarf::DW_FORM_data1, dwarf::DW_ATE_signed},
           {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
          {},
          Int},
         {dwarf::DW_TAG_namespace,
          {},
          {{dwarf::DW_TAG_structure_type,
            {strAttr(dwarf::DW_AT_name, "Outer"),
             {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
            {{dwarf::DW_TAG_structure_type,
              {strAttr(dwarf::DW_AT_name, "Inner"),
               {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
              {},
              Nested}}}}},
         Type(dwarf::DW_TAG_pointer_type, Nested, ToNested),
         {dwarf::DW_TAG_pointer_type, {}, {}, ToVoid}}};
    for (uint32_t I = 0; I < std::size(Cases); ++I) {
      Unit.Children.push_back(Type(Cases[I].first, Int, First + I * 2));
      Unit.Children.push_back(
          Type(dwarf::DW_TAG_pointer_type, First + I * 2, First + I * 2 + 1));
    }
    for (uint32_t I = 0; I < ChainLength; ++I) {
      Unit.Children.push_back(Type(dwarf::DW_TAG_pointer_type,
                                   I == 0 ? Int : Chain + I - 1, Chain + I));
    }
    const auto Dwarf = writeDwarfUnit(5, Unit);
    TypeFixture F;
    ASSERT_TRUE(F.adopt(moduleWithDwarf(F.Conf, Dwarf)));
    auto Name = [&](uint32_t Id) {
      return llvm::cast<llvm::DIType>(
                 llvm::unwrap(F.DI->translateType(Dwarf.Offsets.at(Id))))
          ->getName()
          .str();
    };
    for (uint32_t I = 0; I < std::size(Cases); ++I) {
      EXPECT_EQ(Name(First + I * 2 + 1), Cases[I].second);
    }
    EXPECT_EQ(Name(ToNested), "__wasm_ptr<(anonymous)::Outer::Inner>");
    EXPECT_EQ(Name(ToVoid), "__wasm_ptr<void>");
    EXPECT_EQ(Name(Chain + ChainLength - 1).substr(0, 14), "__wasm_ptr<...");
    F.DI->finalize();
    EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs()));
  }
}

TEST(DebugInfoTypesTest, VariantPart) {
  // Test the variant parts.
  //
  //   1.  A Rust enum has a variant part.
  //   2.  Each variant keeps its fields.
  //   3.  The only bit field of a variant keeps its bits.
  //   4.  A variant with an unreadable field is omitted.

  // A Rust enum has a variant part.
  {
    TypeFixture F;
    ASSERT_TRUE(F.load("dwarf_enum_O0.wasm"sv));
    auto ShapeDie = findType(F.Reader->getContext(),
                             llvm::dwarf::DW_TAG_structure_type, "Shape"sv);
    ASSERT_TRUE(ShapeDie);
    auto *T = llvm::cast<llvm::DICompositeType>(
        llvm::unwrap(F.DI->translateType(ShapeDie.getOffset())));
    bool HasVariantPart = false;
    for (auto *E : T->getElements()) {
      if (auto *C = llvm::dyn_cast<llvm::DICompositeType>(E)) {
        HasVariantPart |= C->getTag() == llvm::dwarf::DW_TAG_variant_part;
      }
    }
    EXPECT_TRUE(HasVariantPart);
    for (auto *E : T->getElements()) {
      if (auto *VP = llvm::dyn_cast<llvm::DICompositeType>(E)) {
        ASSERT_NE(VP->getDiscriminator(), nullptr);
        EXPECT_TRUE(VP->getDiscriminator()->isArtificial());
      }
    }
    auto *NS = llvm::dyn_cast_or_null<llvm::DINamespace>(T->getScope());
    ASSERT_NE(NS, nullptr);
    EXPECT_EQ(NS->getName(), "dwarf_enum");
    F.DI->finalize();
    EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs()));
  }

  // Each variant keeps its fields.
  {
    namespace dwarf = llvm::dwarf;
    auto Field = [](std::string_view Name, uint32_t Type, uint64_t Offset) {
      return TestDie{
          dwarf::DW_TAG_member,
          {strAttr(dwarf::DW_AT_name, Name),
           refAttr(dwarf::DW_AT_type, Type),
           {dwarf::DW_AT_data_member_location, dwarf::DW_FORM_data1, Offset}}};
    };
    auto Variant = [](uint64_t Value, std::vector<TestDie> Fields) {
      return TestDie{dwarf::DW_TAG_variant,
                     {{dwarf::DW_AT_discr_value, dwarf::DW_FORM_data1, Value}},
                     std::move(Fields)};
    };
    auto Base = [](std::string_view Name, uint64_t Size, uint32_t Id) {
      return TestDie{dwarf::DW_TAG_base_type,
                     {strAttr(dwarf::DW_AT_name, Name),
                      {dwarf::DW_AT_encoding, dwarf::DW_FORM_data1,
                       dwarf::DW_ATE_unsigned},
                      {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, Size}},
                     {},
                     Id};
    };
    TestDie Part{dwarf::DW_TAG_variant_part,
                 {refAttr(dwarf::DW_AT_discr, 10)},
                 {Field("tag", 1, 0),
                  Variant(0, {Field("a", 2, 2), Field("b", 2, 4)}),
                  Variant(1, {}), Variant(2, {Field("c", 3, 4)})}};
    Part.Children[0].Id = 10;
    // Both paths keep the member flags.
    const TestDie::Attribute Private{dwarf::DW_AT_accessibility,
                                     dwarf::DW_FORM_data1,
                                     dwarf::DW_ACCESS_private};
    Part.Children[1].Children[0].Attributes.push_back(Private);
    Part.Children[3].Children[0].Attributes.push_back(Private);
    TestDie Unit{
        dwarf::DW_TAG_compile_unit,
        {strAttr(dwarf::DW_AT_producer, "clang LLVM (rustc version 1.98.1)"),
         {dwarf::DW_AT_language, dwarf::DW_FORM_data2, dwarf::DW_LANG_Rust}},
        {Base("u8", 1, 1),
         Base("u16", 2, 2),
         Base("u32", 4, 3),
         {dwarf::DW_TAG_structure_type,
          {strAttr(dwarf::DW_AT_name, "V"),
           {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 8}},
          {Part},
          4}}};
    const auto Dwarf = writeDwarfUnit(4, Unit);
    TypeFixture F;
    ASSERT_TRUE(F.adopt(moduleWithDwarf(F.Conf, Dwarf)));
    auto *T = llvm::cast<llvm::DICompositeType>(
        llvm::unwrap(F.DI->translateType(Dwarf.Offsets.at(4))));
    ASSERT_EQ(T->getElements().size(), 1U);
    auto *VP = llvm::cast<llvm::DICompositeType>(T->getElements()[0]);
    EXPECT_EQ(VP->getTag(), dwarf::DW_TAG_variant_part);
    ASSERT_EQ(VP->getElements().size(), 3U);
    std::vector<size_t> FieldCounts;
    for (unsigned I = 0; I < 3; ++I) {
      auto *M = llvm::cast<llvm::DIDerivedType>(VP->getElements()[I]);
      auto *Value =
          llvm::dyn_cast_or_null<llvm::ConstantInt>(M->getDiscriminantValue());
      ASSERT_NE(Value, nullptr) << I;
      EXPECT_EQ(Value->getZExtValue(), I);
      if (auto *Group = llvm::dyn_cast<llvm::DICompositeType>(M->getBaseType());
          Group && M->getName().empty()) {
        FieldCounts.push_back(Group->getElements().size());
        if (I == 0) {
          EXPECT_TRUE(llvm::cast<llvm::DIDerivedType>(Group->getElements()[0])
                          ->isPrivate());
        }
      } else {
        EXPECT_EQ(M->getName(), "c");
        EXPECT_EQ(M->getOffsetInBits(), 32U);
        EXPECT_TRUE(M->isPrivate());
        FieldCounts.push_back(1);
      }
    }
    EXPECT_EQ(FieldCounts, (std::vector<size_t>{2, 0, 1}));
    F.DI->finalize();
    EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs()));
  }

  // The only bit field of a variant keeps its bits.
  {
    namespace dwarf = llvm::dwarf;
    auto Base = [](std::string_view Name, uint64_t Size, uint32_t Id) {
      return TestDie{dwarf::DW_TAG_base_type,
                     {strAttr(dwarf::DW_AT_name, Name),
                      {dwarf::DW_AT_encoding, dwarf::DW_FORM_data1,
                       dwarf::DW_ATE_unsigned},
                      {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, Size}},
                     {},
                     Id};
    };
    TestDie Tag{dwarf::DW_TAG_member,
                {strAttr(dwarf::DW_AT_name, "tag"),
                 refAttr(dwarf::DW_AT_type, 1),
                 {dwarf::DW_AT_data_member_location, dwarf::DW_FORM_data1, 0}},
                {},
                10};
    TestDie Flag{dwarf::DW_TAG_member,
                 {strAttr(dwarf::DW_AT_name, "flag"),
                  refAttr(dwarf::DW_AT_type, 2),
                  {dwarf::DW_AT_bit_size, dwarf::DW_FORM_data1, 3},
                  {dwarf::DW_AT_data_bit_offset, dwarf::DW_FORM_data1, 17}}};
    TestDie Unit{
        dwarf::DW_TAG_compile_unit,
        {strAttr(dwarf::DW_AT_producer, "clang LLVM (rustc version 1.98.1)"),
         {dwarf::DW_AT_language, dwarf::DW_FORM_data2, dwarf::DW_LANG_Rust}},
        {Base("u8", 1, 1),
         Base("u32", 4, 2),
         {dwarf::DW_TAG_structure_type,
          {strAttr(dwarf::DW_AT_name, "V"),
           {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 8}},
          {{dwarf::DW_TAG_variant_part,
            {refAttr(dwarf::DW_AT_discr, 10)},
            {Tag,
             {dwarf::DW_TAG_variant,
              {{dwarf::DW_AT_discr_value, dwarf::DW_FORM_data1, 0}},
              {Flag}}}}},
          4}}};
    const auto Dwarf = writeDwarfUnit(4, Unit);
    TypeFixture F;
    ASSERT_TRUE(F.adopt(moduleWithDwarf(F.Conf, Dwarf)));
    auto *T = llvm::cast<llvm::DICompositeType>(
        llvm::unwrap(F.DI->translateType(Dwarf.Offsets.at(4))));
    ASSERT_EQ(T->getElements().size(), 1U);
    auto *VP = llvm::cast<llvm::DICompositeType>(T->getElements()[0]);
    ASSERT_EQ(VP->getElements().size(), 1U);
    auto *V = llvm::cast<llvm::DIDerivedType>(VP->getElements()[0]);
    auto *Group = llvm::dyn_cast<llvm::DICompositeType>(V->getBaseType());
    ASSERT_NE(Group, nullptr);
    ASSERT_EQ(Group->getElements().size(), 1U);
    auto *Field = llvm::cast<llvm::DIDerivedType>(Group->getElements()[0]);
    EXPECT_EQ(Field->getName(), "flag");
    EXPECT_TRUE(Field->isBitField());
    EXPECT_EQ(Field->getSizeInBits(), 3U);
    EXPECT_EQ(Field->getOffsetInBits(), 17U);
    F.DI->finalize();
    EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs()));
  }

  // A variant with an unreadable field is omitted.
  {
    namespace dwarf = llvm::dwarf;
    auto Base = [](std::string_view Name, uint64_t Size, uint32_t Id) {
      return TestDie{dwarf::DW_TAG_base_type,
                     {strAttr(dwarf::DW_AT_name, Name),
                      {dwarf::DW_AT_encoding, dwarf::DW_FORM_data1,
                       dwarf::DW_ATE_unsigned},
                      {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, Size}},
                     {},
                     Id};
    };
    TestDie Tag{dwarf::DW_TAG_member,
                {strAttr(dwarf::DW_AT_name, "tag"),
                 refAttr(dwarf::DW_AT_type, 1),
                 {dwarf::DW_AT_data_member_location, dwarf::DW_FORM_data1, 0}},
                {},
                10};
    TestDie Good{
        dwarf::DW_TAG_member,
        {strAttr(dwarf::DW_AT_name, "a"),
         refAttr(dwarf::DW_AT_type, 2),
         {dwarf::DW_AT_data_member_location, dwarf::DW_FORM_data1, 2}}};
    TestDie Unreadable{dwarf::DW_TAG_member,
                       {strAttr(dwarf::DW_AT_name, "b"),
                        refAttr(dwarf::DW_AT_type, 2),
                        {dwarf::DW_AT_data_member_location,
                         dwarf::DW_FORM_exprloc,
                         0,
                         {dwarf::DW_OP_lit4}}}};
    TestDie Unit{
        dwarf::DW_TAG_compile_unit,
        {strAttr(dwarf::DW_AT_producer, "clang LLVM (rustc version 1.98.1)"),
         {dwarf::DW_AT_language, dwarf::DW_FORM_data2, dwarf::DW_LANG_Rust}},
        {Base("u8", 1, 1),
         Base("u16", 2, 2),
         {dwarf::DW_TAG_structure_type,
          {strAttr(dwarf::DW_AT_name, "V"),
           {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 8}},
          {{dwarf::DW_TAG_variant_part,
            {refAttr(dwarf::DW_AT_discr, 10)},
            {Tag,
             {dwarf::DW_TAG_variant,
              {{dwarf::DW_AT_discr_value, dwarf::DW_FORM_data1, 0}},
              {Good, Unreadable}}}}},
          4}}};
    const auto Dwarf = writeDwarfUnit(4, Unit);
    TypeFixture F;
    ASSERT_TRUE(F.adopt(moduleWithDwarf(F.Conf, Dwarf)));
    auto *T = llvm::cast<llvm::DICompositeType>(
        llvm::unwrap(F.DI->translateType(Dwarf.Offsets.at(4))));
    EXPECT_TRUE(T->getElements().empty());
    F.DI->finalize();
    EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs()));
  }
}

TEST(DebugInfoTypesTest, MemberAttributes) {
  // Test the member attributes and the member pointer sizes.
  //
  //   1.  An inheritance keeps public access.
  //   2.  A member keeps protected access.
  //   3.  An artificial member stays artificial.
  //   4.  A static member keeps its constant value.
  //   5.  Member pointers get the Itanium sizes.

  namespace dwarf = llvm::dwarf;
  auto Member = [](std::string_view Name, uint32_t Type,
                   std::vector<TestDie::Attribute> Extra) {
    std::vector<TestDie::Attribute> Attrs{strAttr(dwarf::DW_AT_name, Name),
                                          refAttr(dwarf::DW_AT_type, Type)};
    Attrs.insert(Attrs.end(), Extra.begin(), Extra.end());
    return TestDie{dwarf::DW_TAG_member, std::move(Attrs)};
  };
  const TestDie::Attribute Flag{dwarf::DW_AT_artificial,
                                dwarf::DW_FORM_flag_present};
  auto At = [](uint64_t Offset) {
    return TestDie::Attribute{dwarf::DW_AT_data_member_location,
                              dwarf::DW_FORM_data1, Offset};
  };
  auto Access = [](uint64_t Value) {
    return TestDie::Attribute{dwarf::DW_AT_accessibility, dwarf::DW_FORM_data1,
                              Value};
  };
  TestDie Unit{
      dwarf::DW_TAG_compile_unit,
      {strAttr(dwarf::DW_AT_producer, "clang"),
       {dwarf::DW_AT_language, dwarf::DW_FORM_data2,
        dwarf::DW_LANG_C_plus_plus}},
      {{dwarf::DW_TAG_base_type,
        {strAttr(dwarf::DW_AT_name, "int"),
         {dwarf::DW_AT_encoding, dwarf::DW_FORM_data1, dwarf::DW_ATE_signed},
         {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
        {},
        1},
       {dwarf::DW_TAG_const_type, {refAttr(dwarf::DW_AT_type, 1)}, {}, 2},
       {dwarf::DW_TAG_structure_type,
        {strAttr(dwarf::DW_AT_name, "Base"),
         {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
        {Member("B", 1, {At(0)})},
        3},
       {dwarf::DW_TAG_class_type,
        {strAttr(dwarf::DW_AT_name, "Derived"),
         {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 12}},
        {{dwarf::DW_TAG_inheritance,
          {refAttr(dwarf::DW_AT_type, 3), At(0),
           Access(dwarf::DW_ACCESS_public)}},
         Member("P", 1, {At(4), Access(dwarf::DW_ACCESS_protected)}),
         Member("Hidden", 1, {At(8), Flag}),
         Member("K", 2,
                {{dwarf::DW_AT_external, dwarf::DW_FORM_flag_present},
                 {dwarf::DW_AT_declaration, dwarf::DW_FORM_flag_present},
                 {dwarf::DW_AT_const_value, dwarf::DW_FORM_data1, 42}})},
        4},
       {dwarf::DW_TAG_subroutine_type, {}, {}, 5},
       {dwarf::DW_TAG_ptr_to_member_type,
        {refAttr(dwarf::DW_AT_type, 1),
         refAttr(dwarf::DW_AT_containing_type, 4)},
        {},
        6},
       {dwarf::DW_TAG_ptr_to_member_type,
        {refAttr(dwarf::DW_AT_type, 5),
         refAttr(dwarf::DW_AT_containing_type, 4)},
        {},
        7}}};
  const auto Dwarf = writeDwarfUnit(4, Unit);
  TypeFixture F;
  ASSERT_TRUE(F.adopt(moduleWithDwarf(F.Conf, Dwarf)));
  auto *T = llvm::cast<llvm::DICompositeType>(
      llvm::unwrap(F.DI->translateType(Dwarf.Offsets.at(4))));
  ASSERT_EQ(T->getElements().size(), 4U);
  auto Element = [&](unsigned I) {
    return llvm::cast<llvm::DIDerivedType>(T->getElements()[I]);
  };
  // An inheritance keeps public access.
  EXPECT_EQ(Element(0)->getTag(), dwarf::DW_TAG_inheritance);
  EXPECT_EQ(Element(0)->getFlags() & llvm::DINode::FlagAccessibility,
            llvm::DINode::FlagPublic);
  // A member keeps protected access.
  EXPECT_EQ(Element(1)->getFlags() & llvm::DINode::FlagAccessibility,
            llvm::DINode::FlagProtected);
  // An artificial member stays artificial.
  EXPECT_TRUE(Element(2)->isArtificial());
  EXPECT_FALSE(Element(1)->isArtificial());
  // A static member keeps its constant value.
  ASSERT_TRUE(Element(3)->isStaticMember());
  auto *K =
      llvm::dyn_cast_or_null<llvm::ConstantInt>(Element(3)->getConstant());
  ASSERT_NE(K, nullptr);
  EXPECT_EQ(K->getSExtValue(), 42);
  // Member pointers get the Itanium sizes.
  auto Bits = [&](uint32_t Id) {
    return llvm::cast<llvm::DIType>(
               llvm::unwrap(F.DI->translateType(Dwarf.Offsets.at(Id))))
        ->getSizeInBits();
  };
  EXPECT_EQ(Bits(6), 32U);
  EXPECT_EQ(Bits(7), 64U);
  F.DI->finalize();
  EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs()));
}

TEST(DebugInfoTypesTest, RustSlice) {
  // Test the data_ptr member of a {data_ptr, length} struct.
  //
  //   1.  A Rust slice gets __data_ptr.
  //   2.  A Rust struct with more members keeps data_ptr.
  //   3.  A Rust struct whose data_ptr is not a pointer keeps data_ptr.
  //   4.  A C++ struct keeps data_ptr.
  //   5.  Any other Rust struct of this layout gets __data_ptr.

  namespace dwarf = llvm::dwarf;
  auto Member = [](std::string_view Name, uint32_t Type, uint64_t Offset) {
    return TestDie{
        dwarf::DW_TAG_member,
        {strAttr(dwarf::DW_AT_name, Name),
         refAttr(dwarf::DW_AT_type, Type),
         {dwarf::DW_AT_data_member_location, dwarf::DW_FORM_data1, Offset}}};
  };
  auto Unit = [&](uint64_t Language, uint32_t Base) {
    auto Struct = [&](std::string_view Name, std::vector<TestDie> Members,
                      uint32_t Id) {
      return TestDie{dwarf::DW_TAG_structure_type,
                     {strAttr(dwarf::DW_AT_name, Name),
                      {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 12}},
                     std::move(Members),
                     Id};
    };
    return TestDie{
        dwarf::DW_TAG_compile_unit,
        {strAttr(dwarf::DW_AT_producer, "test"),
         {dwarf::DW_AT_language, dwarf::DW_FORM_data2, Language}},
        {{dwarf::DW_TAG_base_type,
          {strAttr(dwarf::DW_AT_name, "u8"),
           {dwarf::DW_AT_encoding, dwarf::DW_FORM_data1,
            dwarf::DW_ATE_unsigned},
           {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
          {},
          Base},
         {dwarf::DW_TAG_pointer_type,
          {refAttr(dwarf::DW_AT_type, Base)},
          {},
          Base + 1},
         Struct("&str",
                {Member("data_ptr", Base + 1, 0), Member("length", Base, 4)},
                Base + 2),
         Struct("Wide",
                {Member("data_ptr", Base + 1, 0), Member("length", Base, 4),
                 Member("extra", Base, 8)},
                Base + 3),
         Struct("Record",
                {Member("data_ptr", Base, 0), Member("length", Base, 4)},
                Base + 4),
         Struct("Pair",
                {Member("data_ptr", Base + 1, 0), Member("length", Base, 4)},
                Base + 5)}};
  };
  const auto Dwarf = writeDwarfUnits(
      4, {Unit(dwarf::DW_LANG_Rust, 1), Unit(dwarf::DW_LANG_C_plus_plus, 11)});
  TypeFixture F;
  ASSERT_TRUE(F.adopt(moduleWithDwarf(F.Conf, Dwarf)));
  auto FirstName = [&](uint32_t Id) {
    auto *T = llvm::cast<llvm::DICompositeType>(
        llvm::unwrap(F.DI->translateType(Dwarf.Offsets.at(Id))));
    return llvm::cast<llvm::DIDerivedType>(T->getElements()[0])
        ->getName()
        .str();
  };
  // A Rust slice gets __data_ptr.
  EXPECT_EQ(FirstName(3), "__data_ptr");
  // A Rust struct with more members keeps data_ptr.
  EXPECT_EQ(FirstName(4), "data_ptr");
  // A Rust struct whose data_ptr is not a pointer keeps data_ptr.
  EXPECT_EQ(FirstName(5), "data_ptr");
  // A C++ struct keeps data_ptr.
  EXPECT_EQ(FirstName(13), "data_ptr");
  // Any other Rust struct of this layout gets __data_ptr.
  EXPECT_EQ(FirstName(6), "__data_ptr");
  F.DI->finalize();
  EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs()));
}

TEST(DebugInfoTypesTest, Composite) {
  // Test the members of composite types.
  //
  //   1.  A broken child ends the children.
  //   2.  A nested type translated first keeps the outer members.
  //   3.  A virtual base is omitted.
  //   4.  A static member can be a DW_TAG_variable.

  // A broken child ends the children.
  {
    namespace dwarf = llvm::dwarf;
    auto Member = [](std::string_view Name, uint64_t Offset, uint32_t Id) {
      return TestDie{
          dwarf::DW_TAG_member,
          {strAttr(dwarf::DW_AT_name, Name),
           refAttr(dwarf::DW_AT_type, 1),
           {dwarf::DW_AT_data_member_location, dwarf::DW_FORM_data1, Offset}},
          {},
          Id};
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
         {dwarf::DW_TAG_structure_type,
          {strAttr(dwarf::DW_AT_name, "S"),
           {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
          {Member("A", 0, 3)},
          2},
         {dwarf::DW_TAG_base_type,
          {strAttr(dwarf::DW_AT_name, "B"),
           {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
          {},
          4}}};
    auto Dwarf = writeDwarfUnit(4, Unit);
    Dwarf.Info[Dwarf.Offsets.at(4)] = 0x7f;
    TypeFixture F;
    ASSERT_TRUE(F.adopt(moduleWithDwarf(F.Conf, Dwarf)));
    auto *T = llvm::cast<llvm::DICompositeType>(
        llvm::unwrap(F.DI->translateType(Dwarf.Offsets.at(2))));
    ASSERT_EQ(T->getElements().size(), 1U);
    EXPECT_EQ(llvm::cast<llvm::DIDerivedType>(T->getElements()[0])->getName(),
              "A");
    F.DI->finalize();
    EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs()));
  }

  // A nested type translated first keeps the outer members.
  {
    TypeFixture F;
    ASSERT_TRUE(F.load("dwarf_nested_O0.wasm"sv));
    auto KindDie = findType(F.Reader->getContext(),
                            llvm::dwarf::DW_TAG_enumeration_type, "Kind"sv);
    auto OuterDie = findType(F.Reader->getContext(),
                             llvm::dwarf::DW_TAG_structure_type, "Outer"sv);
    ASSERT_TRUE(KindDie);
    ASSERT_TRUE(OuterDie);
    auto *Kind = llvm::dyn_cast_or_null<llvm::DICompositeType>(
        llvm::unwrap(F.DI->translateType(KindDie.getOffset())));
    ASSERT_NE(Kind, nullptr);
    auto *T = llvm::cast<llvm::DICompositeType>(
        llvm::unwrap(F.DI->translateType(OuterDie.getOffset())));
    EXPECT_EQ(Kind->getScope(), T);
    ASSERT_EQ(T->getElements().size(), 4U);
    auto *K = llvm::cast<llvm::DIDerivedType>(T->getElements()[0]);
    EXPECT_EQ(K->getName(), "K");
    EXPECT_EQ(K->getBaseType(), Kind);
    F.DI->finalize();
    EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs()));
  }

  // A virtual base is omitted.
  {
    TypeFixture F;
    ASSERT_TRUE(F.load("dwarf_nested_O0.wasm"sv));
    auto translate = [&](std::string_view Name) {
      auto Die = findType(F.Reader->getContext(),
                          llvm::dwarf::DW_TAG_structure_type, Name);
      EXPECT_TRUE(Die);
      return llvm::cast<llvm::DICompositeType>(
          llvm::unwrap(F.DI->translateType(Die.getOffset())));
    };
    auto *Plain = translate("Plain"sv);
    ASSERT_EQ(Plain->getElements().size(), 2U);
    auto *Inherit = llvm::cast<llvm::DIDerivedType>(Plain->getElements()[0]);
    EXPECT_EQ(Inherit->getTag(), llvm::dwarf::DW_TAG_inheritance);
    EXPECT_EQ(Inherit->getOffsetInBits(), 0U);
    auto *Shared = translate("Shared"sv);
    for (const auto *E : Shared->getElements()) {
      auto *Member = llvm::cast<llvm::DIDerivedType>(E);
      EXPECT_NE(Member->getTag(), llvm::dwarf::DW_TAG_inheritance);
      if (Member->getName() == "Extra") {
        EXPECT_EQ(Member->getOffsetInBits(), 32U);
      }
    }
    F.DI->finalize();
    EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs()));
  }

  // A static member can be a DW_TAG_variable.
  {
    namespace dwarf = llvm::dwarf;
    TestDie Unit{
        dwarf::DW_TAG_compile_unit,
        {strAttr(dwarf::DW_AT_producer, "clang"),
         {dwarf::DW_AT_language, dwarf::DW_FORM_data2,
          dwarf::DW_LANG_C_plus_plus_14}},
        {{dwarf::DW_TAG_unspecified_type,
          {strAttr(dwarf::DW_AT_name, "decltype(nullptr)")},
          {},
          1},
         {dwarf::DW_TAG_structure_type,
          {strAttr(dwarf::DW_AT_name, "S"),
           {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 1}},
          {{dwarf::DW_TAG_variable,
            {strAttr(dwarf::DW_AT_name, "Null"),
             refAttr(dwarf::DW_AT_type, 1),
             {dwarf::DW_AT_external, dwarf::DW_FORM_flag_present},
             {dwarf::DW_AT_declaration, dwarf::DW_FORM_flag_present}}}},
          2}}};
    const auto Dwarf = writeDwarfUnit(5, Unit);
    TypeFixture F;
    ASSERT_TRUE(F.adopt(moduleWithDwarf(F.Conf, Dwarf)));
    auto *T = llvm::cast<llvm::DICompositeType>(
        llvm::unwrap(F.DI->translateType(Dwarf.Offsets.at(2))));
    ASSERT_EQ(T->getElements().size(), 1U);
    auto *Member = llvm::cast<llvm::DIDerivedType>(T->getElements()[0]);
    EXPECT_EQ(Member->getName(), "Null");
    EXPECT_TRUE(Member->isStaticMember());
    EXPECT_EQ(Member->getBaseType()->getTag(), dwarf::DW_TAG_unspecified_type);
    EXPECT_EQ(Member->getBaseType()->getName(), "decltype(nullptr)");
    F.DI->finalize();
    EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs()));
  }
}

TEST(DebugInfoTypesTest, MemberOffset) {
  // Test the offsets of members.
  //
  //   1.  Each supported form gives its offset.
  //   2.  DWARF 2 members keep their layout.
  //   3.  A DWARF 3 location list is not an offset.

  // Each supported form gives its offset.
  {
    namespace dwarf = llvm::dwarf;
    using LLVM::DebugInfo::memberOffset;
    const auto Data4 =
        llvm::DWARFFormValue::createFromUValue(dwarf::DW_FORM_data4, 8);
    const auto Data1 =
        llvm::DWARFFormValue::createFromUValue(dwarf::DW_FORM_data1, 4);
    const auto Negative =
        llvm::DWARFFormValue::createFromSValue(dwarf::DW_FORM_sdata, -4);
    const auto SecOffset =
        llvm::DWARFFormValue::createFromUValue(dwarf::DW_FORM_sec_offset, 8);
    EXPECT_FALSE(memberOffset(Data4, 3));
    EXPECT_EQ(memberOffset(Data4, 4), std::optional<uint64_t>(8));
    EXPECT_EQ(memberOffset(Data1, 2), std::optional<uint64_t>(4));
    EXPECT_FALSE(memberOffset(Negative, 5));
    EXPECT_FALSE(memberOffset(SecOffset, 5));
  }

  // DWARF 2 members keep their layout.
  {
    TypeFixture F;
    ASSERT_TRUE(F.load("dwarf_nested_O0.wasm"sv));
    auto OuterDie = findType(F.Reader->getContext(),
                             llvm::dwarf::DW_TAG_structure_type, "Outer"sv);
    ASSERT_TRUE(OuterDie);
    auto *T = llvm::cast<llvm::DICompositeType>(
        llvm::unwrap(F.DI->translateType(OuterDie.getOffset())));
    ASSERT_EQ(T->getElements().size(), 4U);
    auto *Low = llvm::cast<llvm::DIDerivedType>(T->getElements()[1]);
    auto *High = llvm::cast<llvm::DIDerivedType>(T->getElements()[2]);
    auto *Tail = llvm::cast<llvm::DIDerivedType>(T->getElements()[3]);
    EXPECT_EQ(Low->getName(), "Low");
    EXPECT_EQ(Low->getOffsetInBits(), 32U);
    EXPECT_EQ(Low->getSizeInBits(), 3U);
    EXPECT_EQ(High->getName(), "High");
    EXPECT_EQ(High->getOffsetInBits(), 35U);
    EXPECT_EQ(High->getSizeInBits(), 5U);
    EXPECT_EQ(Tail->getName(), "Tail");
    EXPECT_EQ(Tail->getOffsetInBits(), 64U);
    EXPECT_EQ(Tail->getSizeInBits(), 32U);
    F.DI->finalize();
    EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs()));
  }

  // A DWARF 3 location list is not an offset.
  {
    namespace dwarf = llvm::dwarf;
    for (const uint16_t Version : {uint16_t{3}, uint16_t{4}}) {
      TestDie Unit{
          dwarf::DW_TAG_compile_unit,
          {strAttr(dwarf::DW_AT_producer, "clang"),
           {dwarf::DW_AT_language, dwarf::DW_FORM_data2, dwarf::DW_LANG_C11}},
          {{dwarf::DW_TAG_base_type,
            {strAttr(dwarf::DW_AT_name, "int"),
             {dwarf::DW_AT_encoding, dwarf::DW_FORM_data1,
              dwarf::DW_ATE_signed},
             {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
            {},
            1},
           {dwarf::DW_TAG_structure_type,
            {strAttr(dwarf::DW_AT_name, "S"),
             {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 8}},
            {{dwarf::DW_TAG_member,
              {strAttr(dwarf::DW_AT_name, "First"),
               refAttr(dwarf::DW_AT_type, 1),
               {dwarf::DW_AT_data_member_location, dwarf::DW_FORM_data1, 0}}},
             {dwarf::DW_TAG_member,
              {strAttr(dwarf::DW_AT_name, "Second"),
               refAttr(dwarf::DW_AT_type, 1),
               {dwarf::DW_AT_data_member_location, dwarf::DW_FORM_data4, 4}}}},
            2},
           {dwarf::DW_TAG_structure_type,
            {strAttr(dwarf::DW_AT_name, "D"),
             {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 8}},
            {{dwarf::DW_TAG_inheritance,
              {refAttr(dwarf::DW_AT_type, 2),
               {dwarf::DW_AT_data_member_location, dwarf::DW_FORM_data4, 0}}}},
            3}}};
      const auto Dwarf = writeDwarfUnit(Version, Unit);
      TypeFixture F;
      ASSERT_TRUE(F.adopt(moduleWithDwarf(F.Conf, Dwarf))) << Version;
      auto *S = llvm::cast<llvm::DICompositeType>(
          llvm::unwrap(F.DI->translateType(Dwarf.Offsets.at(2))));
      auto *D = llvm::cast<llvm::DICompositeType>(
          llvm::unwrap(F.DI->translateType(Dwarf.Offsets.at(3))));
      if (Version < 4) {
        ASSERT_EQ(S->getElements().size(), 1U);
        EXPECT_EQ(
            llvm::cast<llvm::DIDerivedType>(S->getElements()[0])->getName(),
            "First");
        EXPECT_EQ(D->getElements().size(), 0U);
      } else {
        ASSERT_EQ(S->getElements().size(), 2U);
        auto *Second = llvm::cast<llvm::DIDerivedType>(S->getElements()[1]);
        EXPECT_EQ(Second->getName(), "Second");
        EXPECT_EQ(Second->getOffsetInBits(), 32U);
        EXPECT_EQ(D->getElements().size(), 1U);
      }
      F.DI->finalize();
      EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs()));
    }
  }
}

TEST(DebugInfoTypesTest, BitField) {
  // Test the bit fields.
  //
  //   1.  A bit field before its parent is dropped.
  //   2.  A packed bit field crosses its storage unit.
  //   3.  DW_AT_data_bit_offset places an ordinary member.

  // A bit field before its parent is dropped.
  {
    Configure Conf;
    auto Mod = loadFixture(Conf, "dwarf_nested_O0.wasm"sv);
    ASSERT_NE(Mod, nullptr);
    uint64_t Code = 0;
    uint64_t ValueAt = 0;
    {
      auto R = LLVM::DebugInfo::DwarfReader::create(*Mod);
      ASSERT_NE(R, nullptr);
      auto Outer = findType(R->getContext(), llvm::dwarf::DW_TAG_structure_type,
                            "Outer"sv);
      ASSERT_TRUE(Outer);
      for (auto C : Outer.children()) {
        const char *Name = C.getName(llvm::DINameKind::ShortName);
        if (!Name || "Low"sv != Name) {
          continue;
        }
        for (const auto &A : C.attributes()) {
          if (A.Attr == llvm::dwarf::DW_AT_bit_offset &&
              A.Value.getForm() == llvm::dwarf::DW_FORM_data1) {
            Code = C.getAbbreviationDeclarationPtr()->getCode();
            ValueAt = A.Offset;
          }
        }
      }
    }
    ASSERT_NE(Code, 0U);
    for (auto &Custom : Mod->getCustomSections()) {
      if (Custom.getName() == ".debug_info"sv) {
        Custom.getContent()[ValueAt] = 96;
      }
    }
    auto R = LLVM::DebugInfo::DwarfReader::create(*Mod);
    ASSERT_NE(R, nullptr);
    llvm::LLVMContext Ctx;
    llvm::Module M("t", Ctx);
    auto DI = LLVM::DebugInfo::ModuleDebugInfo::create(
        *Mod, llvm::wrap(&M), LLVM::DebugInfo::ModuleDebugInfo::Part::All);
    ASSERT_NE(DI, nullptr);
    auto OuterDie = findType(R->getContext(),
                             llvm::dwarf::DW_TAG_structure_type, "Outer"sv);
    ASSERT_TRUE(OuterDie);
    auto *T = llvm::cast<llvm::DICompositeType>(
        llvm::unwrap(DI->translateType(OuterDie.getOffset())));
    bool HasHigh = false;
    for (auto *E : T->getElements()) {
      const auto Name = llvm::cast<llvm::DIDerivedType>(E)->getName();
      EXPECT_NE(Name, "Low");
      HasHigh |= Name == "High";
    }
    EXPECT_TRUE(HasHigh);
    DI->finalize();
    EXPECT_FALSE(llvm::verifyModule(M, &llvm::errs()));
  }

  // A packed bit field crosses its storage unit.
  {
    TypeFixture F;
    ASSERT_TRUE(F.load("dwarf_nested_O0.wasm"sv));
    auto PackedDie = findType(F.Reader->getContext(),
                              llvm::dwarf::DW_TAG_structure_type, "Packed"sv);
    ASSERT_TRUE(PackedDie);
    bool Negative = false;
    for (auto C : PackedDie.children()) {
      if (auto V = C.find(llvm::dwarf::DW_AT_bit_offset)) {
        const auto Signed = V->getAsSignedConstant();
        Negative |= Signed && *Signed < 0;
      }
    }
    ASSERT_TRUE(Negative);
    auto *T = llvm::cast<llvm::DICompositeType>(
        llvm::unwrap(F.DI->translateType(PackedDie.getOffset())));
    const llvm::DIDerivedType *Cross = nullptr;
    for (auto *E : T->getElements()) {
      auto *M = llvm::cast<llvm::DIDerivedType>(E);
      if (M->getName() == "Cross") {
        Cross = M;
      }
    }
    ASSERT_NE(Cross, nullptr);
    EXPECT_EQ(Cross->getOffsetInBits(), 8U);
    EXPECT_EQ(Cross->getSizeInBits(), 30U);
    F.DI->finalize();
    EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs()));
  }

  // DW_AT_data_bit_offset places an ordinary member.
  {
    namespace dwarf = llvm::dwarf;
    TestDie Int{
        dwarf::DW_TAG_base_type,
        {strAttr(dwarf::DW_AT_name, "int"),
         {dwarf::DW_AT_encoding, dwarf::DW_FORM_data1, dwarf::DW_ATE_signed},
         {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
        {},
        1};
    TestDie Struct{
        dwarf::DW_TAG_structure_type,
        {strAttr(dwarf::DW_AT_name, "S"),
         {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 8}},
        {{dwarf::DW_TAG_member,
          {strAttr(dwarf::DW_AT_name, "First"), refAttr(dwarf::DW_AT_type, 1)}},
         {dwarf::DW_TAG_member,
          {strAttr(dwarf::DW_AT_name, "Second"),
           refAttr(dwarf::DW_AT_type, 1),
           {dwarf::DW_AT_data_bit_offset, dwarf::DW_FORM_data1, 32}}}},
        2};
    TestDie Unit{
        dwarf::DW_TAG_compile_unit,
        {strAttr(dwarf::DW_AT_producer, "clang"),
         {dwarf::DW_AT_language, dwarf::DW_FORM_data2, dwarf::DW_LANG_C11}},
        {Int, Struct}};
    const auto Dwarf = writeDwarfUnit(5, Unit);
    TypeFixture F;
    ASSERT_TRUE(F.adopt(moduleWithDwarf(F.Conf, Dwarf)));
    auto *T = llvm::cast<llvm::DICompositeType>(
        llvm::unwrap(F.DI->translateType(Dwarf.Offsets.at(2))));
    ASSERT_EQ(T->getElements().size(), 2U);
    EXPECT_EQ(
        llvm::cast<llvm::DIDerivedType>(T->getElements()[0])->getOffsetInBits(),
        0U);
    EXPECT_EQ(
        llvm::cast<llvm::DIDerivedType>(T->getElements()[1])->getOffsetInBits(),
        32U);
    F.DI->finalize();
    EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs()));
  }
}

TEST(DebugInfoTypesTest, GlobalVariable) {
  // Test the global variables.
  //
  //   1.  A static in a namespace gets a global variable.
  //   2.  A static in a function block is a global.
  //   3.  A discarded global keeps its name.
  //   4.  An out-of-line definition keeps the declared scope.
  //   5.  A module without globals gets no memory base.

  // A static in a namespace gets a global variable.
  {
    TypeFixture F;
    ASSERT_TRUE(F.load("dwarf_enum_O0.wasm"sv));
    auto *MB = F.M->getGlobalVariable("__wasmedge_debug_membase");
    ASSERT_NE(MB, nullptr);
    llvm::SmallVector<llvm::DIGlobalVariableExpression *, 4> GVEs;
    MB->getDebugInfo(GVEs);
    const llvm::DIGlobalVariable *Calls = nullptr;
    for (auto *GVE : GVEs) {
      if (GVE->getVariable()->getName() == "CALLS") {
        Calls = GVE->getVariable();
      }
    }
    ASSERT_NE(Calls, nullptr);
    auto *NS = llvm::dyn_cast_or_null<llvm::DINamespace>(Calls->getScope());
    ASSERT_NE(NS, nullptr);
    EXPECT_EQ(NS->getName(), "dwarf_enum");
    F.DI->finalize();
    EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs()));
  }

  // A static in a function block is a global.
  {
    namespace dwarf = llvm::dwarf;
    TestDie Unit{
        dwarf::DW_TAG_compile_unit,
        {strAttr(dwarf::DW_AT_producer, "clang"),
         {dwarf::DW_AT_language, dwarf::DW_FORM_data2, dwarf::DW_LANG_C11}},
        {{dwarf::DW_TAG_base_type,
          {strAttr(dwarf::DW_AT_name, "int"),
           {dwarf::DW_AT_encoding, dwarf::DW_FORM_data1, dwarf::DW_ATE_signed},
           {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
          {},
          1},
         {dwarf::DW_TAG_subprogram,
          {strAttr(dwarf::DW_AT_name, "count")},
          {{dwarf::DW_TAG_lexical_block,
            {},
            {{dwarf::DW_TAG_variable,
              {strAttr(dwarf::DW_AT_name, "Calls"),
               refAttr(dwarf::DW_AT_type, 1),
               {dwarf::DW_AT_location,
                dwarf::DW_FORM_exprloc,
                0,
                {dwarf::DW_OP_addr, 0x10, 0, 0, 0}}}}}}}}}};
    TypeFixture F;
    ASSERT_TRUE(F.adopt(moduleWithDwarf(F.Conf, writeDwarfUnit(4, Unit))));
    EXPECT_TRUE(F.Reader->hasGlobalVariables());
    EXPECT_NE(F.M->getGlobalVariable("__wasmedge_debug_membase"), nullptr);
    F.DI->finalize();
    EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs()));
  }

  // A discarded global keeps its name.
  {
    namespace dwarf = llvm::dwarf;
    TestDie Unit{
        dwarf::DW_TAG_compile_unit,
        {strAttr(dwarf::DW_AT_producer, "clang"),
         {dwarf::DW_AT_language, dwarf::DW_FORM_data2, dwarf::DW_LANG_C11}},
        {{dwarf::DW_TAG_base_type,
          {strAttr(dwarf::DW_AT_name, "int"),
           {dwarf::DW_AT_encoding, dwarf::DW_FORM_data1, dwarf::DW_ATE_signed},
           {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
          {},
          1},
         {dwarf::DW_TAG_variable,
          {strAttr(dwarf::DW_AT_name, "Dropped"),
           refAttr(dwarf::DW_AT_type, 1),
           {dwarf::DW_AT_location,
            dwarf::DW_FORM_exprloc,
            0,
            {dwarf::DW_OP_addr, 0xFF, 0xFF, 0xFF, 0xFF}}}}}};
    TypeFixture F;
    ASSERT_TRUE(F.adopt(moduleWithDwarf(F.Conf, writeDwarfUnit(4, Unit))));
    EXPECT_FALSE(F.Reader->hasGlobalVariables());
    EXPECT_EQ(F.M->getGlobalVariable("__wasmedge_debug_membase"), nullptr);
    F.DI->finalize();
    EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs()));
    bool Found = false;
    for (const auto *CU : F.M->debug_compile_units()) {
      for (const auto *GVE : CU->getGlobalVariables()) {
        Found |= GVE->getVariable()->getName() == "Dropped";
      }
    }
    EXPECT_TRUE(Found);
  }

  // An out-of-line definition keeps the declared scope.
  {
    namespace dwarf = llvm::dwarf;
    auto Declaration = [](std::string_view Name, uint32_t Id) {
      return TestDie{dwarf::DW_TAG_member,
                     {strAttr(dwarf::DW_AT_name, Name),
                      refAttr(dwarf::DW_AT_type, 1),
                      {dwarf::DW_AT_external, dwarf::DW_FORM_flag_present},
                      {dwarf::DW_AT_declaration, dwarf::DW_FORM_flag_present}},
                     {},
                     Id};
    };
    auto Definition = [](uint32_t Declared, uint8_t Address) {
      return TestDie{dwarf::DW_TAG_variable,
                     {refAttr(dwarf::DW_AT_specification, Declared),
                      {dwarf::DW_AT_location,
                       dwarf::DW_FORM_exprloc,
                       0,
                       {dwarf::DW_OP_addr, Address, 0x04, 0, 0}}}};
    };
    auto InNamespace = Declaration("Y", 3);
    InNamespace.Tag = dwarf::DW_TAG_variable;
    TestDie Unit{
        dwarf::DW_TAG_compile_unit,
        {strAttr(dwarf::DW_AT_producer, "clang"),
         {dwarf::DW_AT_language, dwarf::DW_FORM_data2,
          dwarf::DW_LANG_C_plus_plus_14}},
        {{dwarf::DW_TAG_base_type,
          {strAttr(dwarf::DW_AT_name, "int"),
           {dwarf::DW_AT_encoding, dwarf::DW_FORM_data1, dwarf::DW_ATE_signed},
           {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
          {},
          1},
         {dwarf::DW_TAG_namespace,
          {strAttr(dwarf::DW_AT_name, "N")},
          {InNamespace}},
         {dwarf::DW_TAG_structure_type,
          {strAttr(dwarf::DW_AT_name, "A"),
           {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 1}},
          {Declaration("X", 5)},
          4},
         Definition(3, 0x00),
         Definition(5, 0x04)}};
    TypeFixture F;
    ASSERT_TRUE(F.adopt(moduleWithDwarf(F.Conf, writeDwarfUnit(4, Unit))));
    F.DI->finalize();
    EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs()));
    std::map<std::string, const llvm::DIGlobalVariable *> Globals;
    for (const auto *CU : F.M->debug_compile_units()) {
      for (const auto *GVE : CU->getGlobalVariables()) {
        Globals[GVE->getVariable()->getName().str()] = GVE->getVariable();
      }
    }
    ASSERT_EQ(Globals.count("Y"), 1U);
    const auto *Namespace =
        llvm::dyn_cast_or_null<llvm::DINamespace>(Globals["Y"]->getScope());
    ASSERT_NE(Namespace, nullptr);
    EXPECT_EQ(Namespace->getName(), "N");
    ASSERT_EQ(Globals.count("X"), 1U);
    const auto *Member = Globals["X"]->getStaticDataMemberDeclaration();
    ASSERT_NE(Member, nullptr);
    EXPECT_TRUE(Member->isStaticMember());
    const auto *Class =
        llvm::dyn_cast_or_null<llvm::DICompositeType>(Member->getScope());
    ASSERT_NE(Class, nullptr);
    EXPECT_EQ(Class->getName(), "A");
    ASSERT_EQ(Class->getElements().size(), 1U);
    EXPECT_EQ(Class->getElements()[0], Member);
  }

  // A module without globals gets no memory base.
  {
    TypeFixture F;
    ASSERT_TRUE(F.load("dwarf_scope_Og.wasm"sv));
    EXPECT_FALSE(F.Reader->hasGlobalVariables());
    EXPECT_EQ(F.M->getGlobalVariable("__wasmedge_debug_membase"), nullptr);
    F.DI->finalize();
    EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs()));
  }
}

TEST(DebugInfoTypesTest, Enumeration) {
  // Test the enumerations.
  //
  //   1.  A Rust enum keeps its signed values.
  //   2.  An enum without a byte size keeps its width.

  // A Rust enum keeps its signed values.
  {
    TypeFixture F;
    ASSERT_TRUE(F.load("dwarf_enum_O0.wasm"sv));
    auto &Ctx = F.Reader->getContext();
    auto SignDie =
        findType(Ctx, llvm::dwarf::DW_TAG_enumeration_type, "Sign"sv);
    ASSERT_TRUE(SignDie);
    auto *Sign = llvm::cast<llvm::DICompositeType>(
        llvm::unwrap(F.DI->translateType(SignDie.getOffset())));
    std::map<std::string, int64_t> Enumerators;
    for (auto *E : Sign->getElements()) {
      auto *En = llvm::cast<llvm::DIEnumerator>(E);
      EXPECT_FALSE(En->isUnsigned());
#if LLVM_VERSION_MAJOR < 11
      Enumerators[En->getName().str()] = En->getValue();
#else
      Enumerators[En->getName().str()] = En->getValue().getSExtValue();
#endif
    }
    EXPECT_EQ(Enumerators["Minus"], -2);
    EXPECT_EQ(Enumerators["Plus"], 1);

    auto TaggedDie =
        findType(Ctx, llvm::dwarf::DW_TAG_structure_type, "Tagged"sv);
    ASSERT_TRUE(TaggedDie);
    auto *Tagged = llvm::cast<llvm::DICompositeType>(
        llvm::unwrap(F.DI->translateType(TaggedDie.getOffset())));
    std::map<std::string, int64_t> Discriminants;
    for (auto *E : Tagged->getElements()) {
      auto *Part = llvm::dyn_cast<llvm::DICompositeType>(E);
      if (!Part || Part->getTag() != llvm::dwarf::DW_TAG_variant_part) {
        continue;
      }
      for (auto *V : Part->getElements()) {
        auto *Member = llvm::cast<llvm::DIDerivedType>(V);
        if (auto *C = llvm::dyn_cast_or_null<llvm::ConstantInt>(
                Member->getDiscriminantValue())) {
          Discriminants[Member->getName().str()] = C->getSExtValue();
        }
      }
    }
    EXPECT_EQ(Discriminants["Low"], -3);
    EXPECT_EQ(Discriminants["High"], 5);
    F.DI->finalize();
    EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs()));
  }

  // An enum without a byte size keeps its width.
  {
    namespace dwarf = llvm::dwarf;
    auto Enum = [](std::string_view Name, std::vector<TestDie::Attribute> Size,
                   uint32_t Id) {
      Size.insert(Size.begin(), strAttr(dwarf::DW_AT_name, Name));
      Size.push_back(refAttr(dwarf::DW_AT_type, 1));
      return TestDie{dwarf::DW_TAG_enumeration_type,
                     std::move(Size),
                     {{dwarf::DW_TAG_enumerator,
                       {strAttr(dwarf::DW_AT_name, "Low"),
                        {dwarf::DW_AT_const_value, dwarf::DW_FORM_sdata,
                         static_cast<uint64_t>(INT64_C(-1))}}}},
                     Id};
    };
    TestDie Unit{
        dwarf::DW_TAG_compile_unit,
        {strAttr(dwarf::DW_AT_producer, "clang"),
         {dwarf::DW_AT_language, dwarf::DW_FORM_data2, dwarf::DW_LANG_C11}},
        {{dwarf::DW_TAG_base_type,
          {strAttr(dwarf::DW_AT_name, "int"),
           {dwarf::DW_AT_encoding, dwarf::DW_FORM_data1, dwarf::DW_ATE_signed},
           {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
          {},
          1},
         Enum("FromType", {}, 2),
         Enum("FromBits", {{dwarf::DW_AT_bit_size, dwarf::DW_FORM_data1, 16}},
              3)}};
    const auto Dwarf = writeDwarfUnit(5, Unit);
    TypeFixture F;
    ASSERT_TRUE(F.adopt(moduleWithDwarf(F.Conf, Dwarf)));
    auto &Ctx = F.Reader->getContext();
    for (const auto &[Id, Bits] : {std::pair{2U, 32U}, std::pair{3U, 16U}}) {
      const auto D = Ctx.getDIEForOffset(Dwarf.Offsets.at(Id));
      EXPECT_EQ(LLVM::DebugInfo::storageBits(D), Bits) << Id;
      const auto Integer = LLVM::DebugInfo::integerType(D);
      ASSERT_TRUE(Integer) << Id;
      EXPECT_EQ(Integer->first, Bits) << Id;
      EXPECT_TRUE(Integer->second) << Id;
      auto *T = llvm::dyn_cast_or_null<llvm::DICompositeType>(
          llvm::unwrap(F.DI->translateType(D.getOffset())));
      ASSERT_NE(T, nullptr) << Id;
      EXPECT_EQ(T->getSizeInBits(), Bits) << Id;
      ASSERT_EQ(T->getElements().size(), 1U) << Id;
    }
    F.DI->finalize();
    EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs()));
  }
}

TEST(DebugInfoTypesTest, TypeUnit) {
  namespace dwarf = llvm::dwarf;
  Configure Conf;
  auto Mod = loadFixture(Conf, "dwarf_types_O0.wasm"sv);
  ASSERT_NE(Mod, nullptr);
  auto R = LLVM::DebugInfo::DwarfReader::create(*Mod);
  ASSERT_NE(R, nullptr);
  llvm::DWARFDie Var;
  for (const auto &CU : R->getContext().compile_units()) {
    for (const auto &Entry : CU->dies()) {
      llvm::DWARFDie D(CU.get(), &Entry);
      const char *N = D.getName(llvm::DINameKind::ShortName);
      if (D.getTag() == dwarf::DW_TAG_variable && N && "P"sv == N) {
        Var = D;
      }
    }
  }
  ASSERT_TRUE(Var);
  const auto Decl = Var.getAttributeValueAsReferencedDie(dwarf::DW_AT_type);
  ASSERT_TRUE(Decl.find(dwarf::DW_AT_signature));
  const auto Pair = LLVM::DebugInfo::ref(Var);
  if (!Pair || Pair == Decl) {
    GTEST_SKIP() << "this LLVM cannot follow DW_AT_signature";
  }
  ASSERT_TRUE(Pair.getDwarfUnit()->isTypeUnit());
  const auto Point = LLVM::DebugInfo::ref(Pair.getFirstChild());
  ASSERT_TRUE(Point);
  const auto Int = LLVM::DebugInfo::ref(Point.getFirstChild());
  ASSERT_TRUE(Int);
  ASSERT_EQ(Int.getTag(), dwarf::DW_TAG_base_type);
  ASSERT_EQ(Int.getOffset(), Decl.getOffset());

  for (const bool TypeUnitFirst : {true, false}) {
    llvm::LLVMContext Ctx;
    llvm::Module M("t", Ctx);
    LLVM::DebugInfo::UnitState S;
    S.DB = std::make_unique<llvm::DIBuilder>(M);
    S.CU = S.DB->createCompileUnit(
#if LLVM_VERSION_MAJOR < 22
        dwarf::DW_LANG_C_plus_plus,
#else
        llvm::DISourceLanguageName(dwarf::DW_LANG_C_plus_plus),
#endif
        S.DB->createFile("t.cpp", ""), "test", false, "", 0);
    LLVM::DebugInfo::TypeTranslator T(Ctx, 64);
    llvm::DIType *FromTypeUnit = nullptr;
    llvm::DIType *FromInfo = nullptr;
    if (TypeUnitFirst) {
      FromTypeUnit = T.type(S, Int);
      FromInfo = T.type(S, Decl);
    } else {
      FromInfo = T.type(S, Decl);
      FromTypeUnit = T.type(S, Int);
    }
    ASSERT_NE(FromTypeUnit, nullptr) << TypeUnitFirst;
    ASSERT_NE(FromInfo, nullptr) << TypeUnitFirst;
    EXPECT_EQ(FromTypeUnit->getName(), "int") << TypeUnitFirst;
    EXPECT_EQ(FromInfo->getName(), "Pair") << TypeUnitFirst;
    auto *Defined = llvm::dyn_cast_or_null<llvm::DICompositeType>(
        T.type(S, LLVM::DebugInfo::ref(Var)));
    ASSERT_NE(Defined, nullptr) << TypeUnitFirst;
    EXPECT_EQ(Defined->getName(), "Pair") << TypeUnitFirst;
    EXPECT_EQ(Defined->getElements().size(), 1U) << TypeUnitFirst;
    S.DB->finalize();
  }
}

TEST(DebugInfoTypesTest, BigEndianTargetGetsOnlyLines) {
  for (const auto &[Triple, Variables] :
       {std::pair{"x86_64-unknown-linux-gnu"sv, true},
        std::pair{"s390x-unknown-linux-gnu"sv, false}}) {
    TypeFixture F;
    ASSERT_TRUE(F.load("dwarf_basic_O0.wasm"sv, Triple));
    EXPECT_EQ(F.DI->getMemoryBaseGlobal() != nullptr, Variables) << Triple;
  }
}

void loadWithLanguage(TypeFixture &F, uint16_t Language) {
  Configure Conf;
  F.Mod = loadFixture(Conf, "dwarf_basic_O0.wasm"sv);
  ASSERT_NE(F.Mod, nullptr);
  uint64_t LanguageOffset = 0;
  {
    auto R = LLVM::DebugInfo::DwarfReader::create(*F.Mod);
    ASSERT_NE(R, nullptr);
    auto CU = R->getContext().compile_units().begin()->get()->getUnitDIE();
    for (const auto &A : CU.attributes()) {
      if (A.Attr == llvm::dwarf::DW_AT_language &&
          A.Value.getForm() == llvm::dwarf::DW_FORM_data2) {
        LanguageOffset = A.Offset;
      }
    }
  }
  ASSERT_NE(LanguageOffset, 0U);
  for (auto &Custom : F.Mod->getCustomSections()) {
    if (Custom.getName() == ".debug_info"sv) {
      Custom.getContent()[LanguageOffset] =
          static_cast<uint8_t>(Language & 0xFF);
      Custom.getContent()[LanguageOffset + 1] =
          static_cast<uint8_t>(Language >> 8);
    }
  }
  ASSERT_TRUE(F.adopt(std::move(F.Mod)));
}

/// The bounds of the only dimension, or nothing if they are not constant.
std::optional<std::pair<int64_t, int64_t>>
lowerBoundAndCount(const llvm::DICompositeType &Array) {
  auto constant = [](const llvm::Metadata *M) {
    return llvm::mdconst::dyn_extract_or_null<llvm::ConstantInt>(M);
  };
  const auto Elements = Array.getElements();
  if (Elements.size() != 1) {
    return std::nullopt;
  }
  const auto *Sub = llvm::dyn_cast_or_null<llvm::DISubrange>(Elements[0]);
  const auto *Count = Sub ? constant(Sub->getRawCountNode()) : nullptr;
  if (!Count) {
    return std::nullopt;
  }
#if LLVM_VERSION_MAJOR < 11
  return std::pair{Sub->getLowerBound(), Count->getSExtValue()};
#else
  const auto *Lower = constant(Sub->getRawLowerBound());
  if (!Lower) {
    return std::nullopt;
  }
  return std::pair{Lower->getSExtValue(), Count->getSExtValue()};
#endif
}

TEST(DebugInfoTypesTest, Array) {
  // Test the array types.
  //
  //   1.  An array of a one-based language starts at one.
  //   2.  A stride keeps the layout, or the layout is omitted.
  //   3.  The bounds set the size.
  //   4.  An enumeration dimension makes the array opaque.
  //   5.  A dynamic rank makes the array opaque.
  //   6.  A nested array keeps an explicit stride.
  //   7.  The storage order matches the strides.

  // An array of a one-based language starts at one.
  {
    for (const uint16_t Language :
         {static_cast<uint16_t>(llvm::dwarf::DW_LANG_Fortran90),
          static_cast<uint16_t>(LLVM::DebugInfo::LangFortran18),
          static_cast<uint16_t>(LLVM::DebugInfo::LangFortran23),
          static_cast<uint16_t>(LLVM::DebugInfo::LangAda2012)}) {
      TypeFixture F;
      ASSERT_NO_FATAL_FAILURE(loadWithLanguage(F, Language));
      llvm::DWARFDie ArrayDie;
      for (const auto &CU : F.Reader->getContext().compile_units()) {
        for (const auto &Entry : CU->dies()) {
          llvm::DWARFDie D(CU.get(), &Entry);
          if (!ArrayDie && D.getTag() == llvm::dwarf::DW_TAG_array_type) {
            ArrayDie = D;
          }
        }
      }
      ASSERT_TRUE(ArrayDie);
      auto *Arr = llvm::cast<llvm::DICompositeType>(
          llvm::unwrap(F.DI->translateType(ArrayDie.getOffset())));
      const auto Bounds = lowerBoundAndCount(*Arr);
      ASSERT_TRUE(Bounds) << Language;
      EXPECT_EQ(Bounds->first, 1) << Language;
      F.DI->finalize();
      EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs())) << Language;
    }
  }

  // A stride keeps the layout, or the layout is omitted.
  {
    namespace dwarf = llvm::dwarf;
    using Attr = TestDie::Attribute;
    const Attr NoStride{dwarf::DW_AT_name, dwarf::DW_FORM_string, 0, {'a'}};
    auto ByteStride = [](uint64_t V) {
      return Attr{dwarf::DW_AT_byte_stride, dwarf::DW_FORM_data1, V};
    };
    auto BitStride = [](uint64_t V) {
      return Attr{dwarf::DW_AT_bit_stride, dwarf::DW_FORM_data1, V};
    };
    auto Count = [](uint64_t V) {
      return Attr{dwarf::DW_AT_count, dwarf::DW_FORM_data1, V};
    };
    struct Case {
      Attr OnArray;
      std::vector<std::vector<Attr>> Subranges;
      bool KeepsLayout;
    };
    const Case Cases[] = {
        {NoStride, {{Count(8)}}, true},
        {ByteStride(4), {{Count(8)}}, true},
        {ByteStride(8), {{Count(4)}}, false},
        {BitStride(32), {{Count(8)}}, true},
        {BitStride(33), {{Count(8)}}, false},
        {NoStride, {{Count(8), ByteStride(8)}}, false},
        {NoStride,
         {{Count(2), ByteStride(16)}, {Count(4), ByteStride(4)}},
         true},
        {NoStride, {{Count(2), ByteStride(20)}, {Count(4)}}, false},
        {NoStride, {{Count(2), ByteStride(16)}, {}}, false},
        {Attr{dwarf::DW_AT_data_location,
              dwarf::DW_FORM_exprloc,
              0,
              {dwarf::DW_OP_push_object_address, dwarf::DW_OP_deref}},
         {{Count(8)}},
         false},
    };
    for (size_t I = 0; I < std::size(Cases); ++I) {
      const auto &C = Cases[I];
      TestDie Array{dwarf::DW_TAG_array_type,
                    {refAttr(dwarf::DW_AT_type, 1),
                     {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 32},
                     C.OnArray},
                    {},
                    2};
      for (const auto &Sub : C.Subranges) {
        Array.Children.push_back({dwarf::DW_TAG_subrange_type, Sub});
      }
      TestDie Unit{
          dwarf::DW_TAG_compile_unit,
          {strAttr(dwarf::DW_AT_producer, "clang"),
           {dwarf::DW_AT_language, dwarf::DW_FORM_data2, dwarf::DW_LANG_C11}},
          {{dwarf::DW_TAG_base_type,
            {strAttr(dwarf::DW_AT_name, "int"),
             {dwarf::DW_AT_encoding, dwarf::DW_FORM_data1,
              dwarf::DW_ATE_signed},
             {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
            {},
            1},
           Array}};
      const auto Dwarf = writeDwarfUnit(4, Unit);
      TypeFixture F;
      ASSERT_TRUE(F.adopt(moduleWithDwarf(F.Conf, Dwarf))) << I;
      auto *T = llvm::cast<llvm::DICompositeType>(
          llvm::unwrap(F.DI->translateType(Dwarf.Offsets.at(2))));
      auto *Base = llvm::cast<llvm::DIBasicType>(T->getBaseType());
      EXPECT_EQ(Base->getName() == "int", C.KeepsLayout) << I;
      if (!C.KeepsLayout) {
        EXPECT_EQ(T->getSizeInBits(), 256U) << I;
      }
      F.DI->finalize();
      EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs())) << I;
    }
  }

  // The bounds set the size.
  {
    namespace dwarf = llvm::dwarf;
    using Attr = TestDie::Attribute;
    auto Lower = [](int64_t V) {
      return Attr{dwarf::DW_AT_lower_bound, dwarf::DW_FORM_sdata,
                  static_cast<uint64_t>(V)};
    };
    auto Upper = [](int64_t V) {
      return Attr{dwarf::DW_AT_upper_bound, dwarf::DW_FORM_sdata,
                  static_cast<uint64_t>(V)};
    };
    using Bounds = std::pair<int64_t, int64_t>;
    const std::pair<std::vector<Attr>, std::optional<Bounds>> Cases[] = {
        {{{dwarf::DW_AT_upper_bound, dwarf::DW_FORM_data1, 7}}, Bounds{0, 8}},
        {{Lower(-2), Upper(1)}, Bounds{-2, 4}},
        {{Lower(1), Upper(0)}, Bounds{1, 0}},
        {{Lower(1), Upper(-5)}, Bounds{1, -1}},
        {{{dwarf::DW_AT_upper_bound, dwarf::DW_FORM_data8, UINT64_MAX}},
         std::nullopt},
        {{{dwarf::DW_AT_lower_bound,
           dwarf::DW_FORM_exprloc,
           0,
           {dwarf::DW_OP_lit0}},
          Upper(1)},
         std::nullopt},
        {{{dwarf::DW_AT_count, dwarf::DW_FORM_sdata,
           static_cast<uint64_t>(INT64_C(-1))}},
         std::nullopt},
        {{{dwarf::DW_AT_count, dwarf::DW_FORM_data1, 2},
          {dwarf::DW_AT_byte_stride, dwarf::DW_FORM_data1, 0}},
         std::nullopt},
    };
    for (size_t I = 0; I < std::size(Cases); ++I) {
      const auto &[Attributes, Expected] = Cases[I];
      TestDie Unit{
          dwarf::DW_TAG_compile_unit,
          {strAttr(dwarf::DW_AT_producer, "clang"),
           {dwarf::DW_AT_language, dwarf::DW_FORM_data2, dwarf::DW_LANG_C11}},
          {{dwarf::DW_TAG_base_type,
            {strAttr(dwarf::DW_AT_name, "int"),
             {dwarf::DW_AT_encoding, dwarf::DW_FORM_data1,
              dwarf::DW_ATE_signed},
             {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
            {},
            1},
           {dwarf::DW_TAG_array_type,
            {refAttr(dwarf::DW_AT_type, 1)},
            {{dwarf::DW_TAG_subrange_type, Attributes}},
            2}}};
      const auto Dwarf = writeDwarfUnit(4, Unit);
      TypeFixture F;
      ASSERT_TRUE(F.adopt(moduleWithDwarf(F.Conf, Dwarf))) << I;
      auto *T = llvm::cast<llvm::DICompositeType>(
          llvm::unwrap(F.DI->translateType(Dwarf.Offsets.at(2))));
      EXPECT_EQ(T->getBaseType()->getName() == "int", Expected.has_value())
          << I;
      EXPECT_EQ(T->getSizeInBits(),
                Expected && Expected->second > 0
                    ? static_cast<uint64_t>(Expected->second) * 32
                    : 0U)
          << I;
      if (Expected) {
        EXPECT_EQ(lowerBoundAndCount(*T), Expected) << I;
      }
      F.DI->finalize();
      EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs())) << I;
    }
  }

  // An enumeration dimension makes the array opaque.
  {
    namespace dwarf = llvm::dwarf;
    TestDie Array{dwarf::DW_TAG_array_type,
                  {refAttr(dwarf::DW_AT_type, 1),
                   {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 32}},
                  {{dwarf::DW_TAG_subrange_type,
                    {{dwarf::DW_AT_count, dwarf::DW_FORM_data1, 4}}},
                   {dwarf::DW_TAG_enumeration_type,
                    {{dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
                    {{dwarf::DW_TAG_enumerator,
                      {strAttr(dwarf::DW_AT_name, "A"),
                       {dwarf::DW_AT_const_value, dwarf::DW_FORM_data1, 0}}},
                     {dwarf::DW_TAG_enumerator,
                      {strAttr(dwarf::DW_AT_name, "B"),
                       {dwarf::DW_AT_const_value, dwarf::DW_FORM_data1, 1}}}}}},
                  2};
    TestDie Unit{
        dwarf::DW_TAG_compile_unit,
        {strAttr(dwarf::DW_AT_producer, "clang"),
         {dwarf::DW_AT_language, dwarf::DW_FORM_data2, dwarf::DW_LANG_C11}},
        {{dwarf::DW_TAG_base_type,
          {strAttr(dwarf::DW_AT_name, "int"),
           {dwarf::DW_AT_encoding, dwarf::DW_FORM_data1, dwarf::DW_ATE_signed},
           {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
          {},
          1},
         Array}};
    const auto Dwarf = writeDwarfUnit(4, Unit);
    TypeFixture F;
    ASSERT_TRUE(F.adopt(moduleWithDwarf(F.Conf, Dwarf)));
    auto *T = llvm::cast<llvm::DICompositeType>(
        llvm::unwrap(F.DI->translateType(Dwarf.Offsets.at(2))));
    EXPECT_NE(llvm::cast<llvm::DIBasicType>(T->getBaseType())->getName(),
              "int");
    EXPECT_EQ(T->getSizeInBits(), 256U);
    F.DI->finalize();
    EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs()));
  }

  // A dynamic rank makes the array opaque.
  {
    namespace dwarf = llvm::dwarf;
    TestDie Ranked{dwarf::DW_TAG_array_type,
                   {refAttr(dwarf::DW_AT_type, 1),
                    {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 32},
                    {dwarf::DW_AT_rank, dwarf::DW_FORM_data1, 1}},
                   {{dwarf::DW_TAG_subrange_type,
                     {{dwarf::DW_AT_count, dwarf::DW_FORM_data1, 8}}}},
                   2};
    TestDie Generic{dwarf::DW_TAG_array_type,
                    {refAttr(dwarf::DW_AT_type, 1),
                     {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 32}},
                    {{dwarf::DW_TAG_generic_subrange,
                      {{dwarf::DW_AT_count, dwarf::DW_FORM_data1, 8}}}},
                    3};
    TestDie Unit{
        dwarf::DW_TAG_compile_unit,
        {strAttr(dwarf::DW_AT_producer, "flang"),
         {dwarf::DW_AT_language, dwarf::DW_FORM_data2,
          dwarf::DW_LANG_Fortran95}},
        {{dwarf::DW_TAG_base_type,
          {strAttr(dwarf::DW_AT_name, "int"),
           {dwarf::DW_AT_encoding, dwarf::DW_FORM_data1, dwarf::DW_ATE_signed},
           {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
          {},
          1},
         Ranked,
         Generic}};
    const auto Dwarf = writeDwarfUnit(5, Unit);
    TypeFixture F;
    ASSERT_TRUE(F.adopt(moduleWithDwarf(F.Conf, Dwarf)));
    for (const uint32_t Id : {2U, 3U}) {
      auto *T = llvm::cast<llvm::DICompositeType>(
          llvm::unwrap(F.DI->translateType(Dwarf.Offsets.at(Id))));
      EXPECT_NE(llvm::cast<llvm::DIBasicType>(T->getBaseType())->getName(),
                "int")
          << Id;
      EXPECT_EQ(T->getSizeInBits(), 256U) << Id;
    }
    F.DI->finalize();
    EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs()));
  }

  // A nested array keeps an explicit stride.
  {
    namespace dwarf = llvm::dwarf;
    TestDie Unit{
        dwarf::DW_TAG_compile_unit,
        {strAttr(dwarf::DW_AT_producer, "clang"),
         {dwarf::DW_AT_language, dwarf::DW_FORM_data2, dwarf::DW_LANG_C11}},
        {{dwarf::DW_TAG_base_type,
          {strAttr(dwarf::DW_AT_name, "int"),
           {dwarf::DW_AT_encoding, dwarf::DW_FORM_data1, dwarf::DW_ATE_signed},
           {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
          {},
          1},
         {dwarf::DW_TAG_array_type,
          {refAttr(dwarf::DW_AT_type, 1)},
          {{dwarf::DW_TAG_subrange_type,
            {{dwarf::DW_AT_count, dwarf::DW_FORM_data1, 4}}}},
          2},
         {dwarf::DW_TAG_array_type,
          {refAttr(dwarf::DW_AT_type, 2),
           {dwarf::DW_AT_byte_stride, dwarf::DW_FORM_data1, 16}},
          {{dwarf::DW_TAG_subrange_type,
            {{dwarf::DW_AT_count, dwarf::DW_FORM_data1, 2}}}},
          3}}};
    const auto Dwarf = writeDwarfUnit(4, Unit);
    TypeFixture F;
    ASSERT_TRUE(F.adopt(moduleWithDwarf(F.Conf, Dwarf)));
    auto *Inner = llvm::cast<llvm::DICompositeType>(
        llvm::unwrap(F.DI->translateType(Dwarf.Offsets.at(2))));
    EXPECT_EQ(Inner->getSizeInBits(), 128U);
    auto *Outer = llvm::cast<llvm::DICompositeType>(
        llvm::unwrap(F.DI->translateType(Dwarf.Offsets.at(3))));
    EXPECT_EQ(Outer->getBaseType(), Inner);
    EXPECT_EQ(Outer->getSizeInBits(), 256U);
    F.DI->finalize();
    EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs()));
  }

  // The storage order matches the strides.
  {
    namespace dwarf = llvm::dwarf;
    auto Subrange = [](uint64_t Count, uint64_t Stride) {
      return TestDie{
          dwarf::DW_TAG_subrange_type,
          {{dwarf::DW_AT_count, dwarf::DW_FORM_data1, Count},
           {dwarf::DW_AT_byte_stride, dwarf::DW_FORM_data1, Stride}}};
    };
    struct Case {
      uint64_t Language;
      std::optional<uint64_t> Ordering;
      std::vector<TestDie> Subranges;
      bool KeepsLayout;
    };
    const Case Cases[] = {
        {dwarf::DW_LANG_C11,
         std::nullopt,
         {Subrange(2, 12), Subrange(3, 4)},
         true},
        {dwarf::DW_LANG_C11,
         std::nullopt,
         {Subrange(2, 4), Subrange(3, 8)},
         false},
        {dwarf::DW_LANG_Fortran90,
         std::nullopt,
         {Subrange(2, 4), Subrange(3, 8)},
         true},
        {dwarf::DW_LANG_Fortran90,
         dwarf::DW_ORD_col_major,
         {Subrange(2, 4), Subrange(3, 8)},
         true},
        {dwarf::DW_LANG_C11,
         dwarf::DW_ORD_col_major,
         {Subrange(2, 4), Subrange(3, 8)},
         false},
        {dwarf::DW_LANG_Fortran90,
         dwarf::DW_ORD_row_major,
         {Subrange(2, 12), Subrange(3, 4)},
         false},
#if LLVM_VERSION_MAJOR < 16
#else
        {dwarf::DW_LANG_Fortran18,
         std::nullopt,
         {Subrange(2, 4), Subrange(3, 8)},
         true},
        {dwarf::DW_LANG_Fortran18,
         dwarf::DW_ORD_col_major,
         {Subrange(2, 4), Subrange(3, 8)},
         true},
        {dwarf::DW_LANG_Fortran18,
         std::nullopt,
         {Subrange(2, 12), Subrange(3, 4)},
         false},
#endif
        {LLVM::DebugInfo::LangFortran23,
         std::nullopt,
         {Subrange(2, 4), Subrange(3, 8)},
         true},
        {LLVM::DebugInfo::LangFortran23,
         std::nullopt,
         {Subrange(2, 12), Subrange(3, 4)},
         false},
    };
    for (size_t I = 0; I < std::size(Cases); ++I) {
      const auto &C = Cases[I];
      TestDie Array{dwarf::DW_TAG_array_type,
                    {refAttr(dwarf::DW_AT_type, 1),
                     {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 24}},
                    C.Subranges,
                    2};
      if (C.Ordering) {
        Array.Attributes.push_back(
            {dwarf::DW_AT_ordering, dwarf::DW_FORM_data1, *C.Ordering});
      }
      TestDie Unit{dwarf::DW_TAG_compile_unit,
                   {strAttr(dwarf::DW_AT_producer, "clang"),
                    {dwarf::DW_AT_language, dwarf::DW_FORM_data2, C.Language}},
                   {{dwarf::DW_TAG_base_type,
                     {strAttr(dwarf::DW_AT_name, "int"),
                      {dwarf::DW_AT_encoding, dwarf::DW_FORM_data1,
                       dwarf::DW_ATE_signed},
                      {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
                     {},
                     1},
                    Array}};
      const auto Dwarf = writeDwarfUnit(4, Unit);
      TypeFixture F;
      ASSERT_TRUE(F.adopt(moduleWithDwarf(F.Conf, Dwarf))) << I;
      auto *T = llvm::cast<llvm::DICompositeType>(
          llvm::unwrap(F.DI->translateType(Dwarf.Offsets.at(2))));
      auto *Base = llvm::cast<llvm::DIBasicType>(T->getBaseType());
      EXPECT_EQ(Base->getName() == "int", C.KeepsLayout) << I;
      F.DI->finalize();
      EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs())) << I;
    }
  }
}

TEST(DebugInfoTypesTest, CompileUnit) {
  // Test the compile units.
  //
  //   1.  A type from another unit belongs to that unit.
  //   2.  An unsupported type does not add its unit.
  //   3.  A newer language fits the linked LLVM.

  // A type from another unit belongs to that unit.
  {
    namespace dwarf = llvm::dwarf;
    auto Unit = [](std::string_view Name, std::vector<TestDie> Children) {
      return TestDie{
          dwarf::DW_TAG_compile_unit,
          {strAttr(dwarf::DW_AT_producer, "clang"),
           {dwarf::DW_AT_language, dwarf::DW_FORM_data2, dwarf::DW_LANG_C11},
           strAttr(dwarf::DW_AT_name, Name)},
          std::move(Children)};
    };
    const auto Dwarf = writeDwarfUnits(
        4,
        {Unit("first.c",
              {{dwarf::DW_TAG_base_type,
                {strAttr(dwarf::DW_AT_name, "int"),
                 {dwarf::DW_AT_encoding, dwarf::DW_FORM_data1,
                  dwarf::DW_ATE_signed},
                 {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
                {},
                1},
               {dwarf::DW_TAG_namespace,
                {strAttr(dwarf::DW_AT_name, "ns")},
                {{dwarf::DW_TAG_enumeration_type,
                  {strAttr(dwarf::DW_AT_name, "Shared"),
                   refAttr(dwarf::DW_AT_type, 1),
                   {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
                  {{dwarf::DW_TAG_enumerator,
                    {strAttr(dwarf::DW_AT_name, "One"),
                     {dwarf::DW_AT_const_value, dwarf::DW_FORM_sdata, 1}}}},
                  2}}}}),
         Unit("second.c", {{dwarf::DW_TAG_typedef,
                            {strAttr(dwarf::DW_AT_name, "Alias"),
                             {dwarf::DW_AT_type, dwarf::DW_FORM_ref_addr, 2}},
                            {},
                            3}})});
    for (const bool SharedFirst : {true, false}) {
      TypeFixture F;
      ASSERT_TRUE(F.adopt(moduleWithDwarf(F.Conf, Dwarf))) << SharedFirst;
      if (!SharedFirst) {
        ASSERT_NE(F.DI->translateType(Dwarf.Offsets.at(3)), nullptr);
      }
      auto *Shared = llvm::cast<llvm::DICompositeType>(
          llvm::unwrap(F.DI->translateType(Dwarf.Offsets.at(2))));
      ASSERT_NE(Shared->getFile(), nullptr) << SharedFirst;
      EXPECT_EQ(Shared->getFile()->getFilename().str(), "first.c")
          << SharedFirst;
      EXPECT_TRUE(llvm::isa_and_nonnull<llvm::DINamespace>(Shared->getScope()))
          << SharedFirst;
      F.DI->finalize();
      EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs())) << SharedFirst;
      std::vector<std::string> Listing;
      for (auto *CU : F.M->debug_compile_units()) {
        for (auto *E : CU->getEnumTypes()) {
          if (E == Shared) {
            Listing.push_back(CU->getFilename().str());
          }
        }
      }
      EXPECT_EQ(Listing, std::vector<std::string>{"first.c"}) << SharedFirst;
    }
  }

  // An unsupported type does not add its unit.
  {
    namespace dwarf = llvm::dwarf;
    auto Unit = [](std::string_view Name, std::vector<TestDie> Children) {
      return TestDie{
          dwarf::DW_TAG_compile_unit,
          {strAttr(dwarf::DW_AT_producer, "clang"),
           {dwarf::DW_AT_language, dwarf::DW_FORM_data2, dwarf::DW_LANG_C11},
           strAttr(dwarf::DW_AT_name, Name)},
          std::move(Children)};
    };
    const auto Dwarf = writeDwarfUnits(
        4,
        {Unit("first.c", {{dwarf::DW_TAG_ptr_to_member_type,
                           {{dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
                           {},
                           1}}),
         Unit("second.c", {{dwarf::DW_TAG_typedef,
                            {strAttr(dwarf::DW_AT_name, "Member"),
                             {dwarf::DW_AT_type, dwarf::DW_FORM_ref_addr, 1}},
                            {},
                            2}})});
    TypeFixture F;
    ASSERT_TRUE(F.adopt(moduleWithDwarf(F.Conf, Dwarf)));
    ASSERT_NE(F.DI->translateType(Dwarf.Offsets.at(2)), nullptr);
    F.DI->finalize();
    EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs()));
    std::vector<std::string> Units;
    for (auto *CU : F.M->debug_compile_units()) {
      Units.push_back(CU->getFilename().str());
    }
    EXPECT_EQ(Units, std::vector<std::string>{"second.c"});
  }

  // A newer language fits the linked LLVM.
  {
    struct Case {
      uint16_t Input;
      uint16_t Expected;
    };
    const Case Cases[] = {
#if LLVM_VERSION_MAJOR < 16
        {0x2b, llvm::dwarf::DW_LANG_C_plus_plus_14},
        {0x2d, llvm::dwarf::DW_LANG_Fortran08},
        {0x3f, llvm::dwarf::DW_LANG_Fortran08},
#else
        {0x2b, 0x2b},
        {0x2d, 0x2d},
#endif
#if LLVM_VERSION_MAJOR < 16
#elif LLVM_VERSION_MAJOR < 22
        {0x3f, 0x2d},
#else
        {0x3f, static_cast<uint16_t>(
                   llvm::dwarf::LanguageString(0x3f).empty() ? 0x2d : 0x3f)},
#endif
#if LLVM_VERSION_MAJOR < 16
        {llvm::dwarf::DW_LANG_RenderScript, llvm::dwarf::DW_LANG_C99},
#else
        {llvm::dwarf::DW_LANG_RenderScript, llvm::dwarf::DW_LANG_RenderScript},
#endif
#if LLVM_VERSION_MAJOR < 20
#elif LLVM_VERSION_MAJOR < 22
        {0x40, llvm::dwarf::DW_LANG_C99},
#else
        {0x40, 0x40},
#endif
        {0x29, llvm::dwarf::DW_LANG_C99},
        {0x50, llvm::dwarf::DW_LANG_C99},
        {0x8001, 0x8001},
    };
    for (const auto &C : Cases) {
      TypeFixture F;
      ASSERT_NO_FATAL_FAILURE(loadWithLanguage(F, C.Input));
      auto NodeDie = findType(F.Reader->getContext(),
                              llvm::dwarf::DW_TAG_structure_type, "Node"sv);
      ASSERT_TRUE(NodeDie);
      ASSERT_NE(F.DI->translateType(NodeDie.getOffset()), nullptr);
      F.DI->finalize();
      EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs())) << C.Input;
      const llvm::DICompileUnit *CU = nullptr;
      for (const auto *Unit : F.M->debug_compile_units()) {
        if (Unit->getProducer() != "WasmEdge") {
          CU = Unit;
        }
      }
      ASSERT_NE(CU, nullptr) << C.Input;
#if LLVM_VERSION_MAJOR < 22
      EXPECT_EQ(CU->getSourceLanguage(), C.Expected) << C.Input;
#else
      EXPECT_EQ(CU->getSourceLanguage().getName(), C.Expected) << C.Input;
#endif
    }
  }
}

TEST(DebugInfoTypesTest, UnknownTagBecomesOpaqueBytes) {
  TypeFixture F;
  ASSERT_TRUE(F.load("dwarf_basic_O0.wasm"sv));
  auto CUDie =
      F.Reader->getContext().compile_units().begin()->get()->getUnitDIE();
  auto *T = llvm::unwrap(F.DI->translateType(CUDie.getOffset()));
  auto *Arr = llvm::dyn_cast_or_null<llvm::DICompositeType>(T);
  ASSERT_NE(Arr, nullptr);
  EXPECT_EQ(Arr->getTag(), llvm::dwarf::DW_TAG_array_type);
}

TEST(DebugInfoTypesTest, GlobalLocationList) {
  // Test the globals with a location list.
  //
  //   1.  Globals without a plain address keep their names.
  //   2.  A local static with a default location needs the memory base.
#if LLVM_VERSION_MAJOR < 12
  GTEST_SKIP() << "the test writes a DWARF 5 location list";
#else
  // Globals without a plain address keep their names.
  {
    namespace dwarf = llvm::dwarf;
    std::vector<uint8_t> LocLists = {0, 0, 0, 0, 5, 0, 4, 0, 0, 0, 0, 0};
    auto AddressEntry = [&LocLists](uint8_t Kind, std::vector<uint8_t> Range,
                                    uint32_t Address) {
      LocLists.push_back(Kind);
      LocLists.insert(LocLists.end(), Range.begin(), Range.end());
      LocLists.insert(LocLists.end(),
                      {5, dwarf::DW_OP_addr, static_cast<uint8_t>(Address),
                       static_cast<uint8_t>(Address >> 8), 0, 0});
    };
    AddressEntry(dwarf::DW_LLE_default_location, {}, 0x400);
    LocLists.push_back(dwarf::DW_LLE_end_of_list);
    const uint64_t GapList = LocLists.size();
    AddressEntry(dwarf::DW_LLE_start_end, {0x10, 0, 0, 0, 0x20, 0, 0, 0},
                 0x500);
    AddressEntry(dwarf::DW_LLE_start_end, {0x30, 0, 0, 0, 0x40, 0, 0, 0},
                 0x500);
    LocLists.push_back(dwarf::DW_LLE_end_of_list);
    LocLists[0] = static_cast<uint8_t>(LocLists.size() - 4);
    TestDie Unit{
        dwarf::DW_TAG_compile_unit,
        {strAttr(dwarf::DW_AT_producer, "clang"),
         {dwarf::DW_AT_language, dwarf::DW_FORM_data2, dwarf::DW_LANG_C11}},
        {{dwarf::DW_TAG_base_type,
          {strAttr(dwarf::DW_AT_name, "int"),
           {dwarf::DW_AT_encoding, dwarf::DW_FORM_data1, dwarf::DW_ATE_signed},
           {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
          {},
          1},
         {dwarf::DW_TAG_variable,
          {strAttr(dwarf::DW_AT_name, "Limit"),
           refAttr(dwarf::DW_AT_type, 1),
           {dwarf::DW_AT_const_value, dwarf::DW_FORM_sdata, 7}}},
         {dwarf::DW_TAG_variable,
          {strAttr(dwarf::DW_AT_name, "Floor"),
           refAttr(dwarf::DW_AT_type, 1),
           {dwarf::DW_AT_const_value, dwarf::DW_FORM_sdata,
            static_cast<uint64_t>(INT64_C(-1))}}},
         {dwarf::DW_TAG_variable,
          {strAttr(dwarf::DW_AT_name, "Base"),
           refAttr(dwarf::DW_AT_type, 1),
           {dwarf::DW_AT_location, dwarf::DW_FORM_sec_offset, 12}}},
         {dwarf::DW_TAG_variable,
          {strAttr(dwarf::DW_AT_name, "Gap"),
           refAttr(dwarf::DW_AT_type, 1),
           {dwarf::DW_AT_location, dwarf::DW_FORM_sec_offset, GapList}}}}};
    const auto Dwarf = writeDwarfUnit(5, Unit);
    TypeFixture F;
    ASSERT_TRUE(F.adopt(
        moduleWithDwarf(F.Conf, Dwarf, {{".debug_loclists", LocLists}})));
    EXPECT_TRUE(F.Reader->hasGlobalVariables());
    F.DI->finalize();
    std::map<std::string, std::vector<uint64_t>> Expressions;
    for (const auto *CU : F.M->debug_compile_units()) {
      for (const auto *GVE : CU->getGlobalVariables()) {
        const auto *E = GVE->getExpression();
        Expressions[GVE->getVariable()->getName().str()] = {E->elements_begin(),
                                                            E->elements_end()};
      }
    }
#if LLVM_VERSION_MAJOR < 13
    EXPECT_EQ(Expressions["Limit"],
              (std::vector<uint64_t>{dwarf::DW_OP_constu, 7,
                                     dwarf::DW_OP_stack_value}));
    EXPECT_EQ(Expressions["Floor"],
              (std::vector<uint64_t>{dwarf::DW_OP_constu, 0xFFFFFFFFU,
                                     dwarf::DW_OP_stack_value}));
#else
    EXPECT_EQ(Expressions["Limit"],
              (std::vector<uint64_t>{dwarf::DW_OP_consts, 7,
                                     dwarf::DW_OP_stack_value}));
    EXPECT_EQ(Expressions["Floor"],
              (std::vector<uint64_t>{dwarf::DW_OP_consts,
                                     static_cast<uint64_t>(INT64_C(-1)),
                                     dwarf::DW_OP_stack_value}));
#endif
    EXPECT_EQ(Expressions["Base"],
              (std::vector<uint64_t>{dwarf::DW_OP_deref,
                                     dwarf::DW_OP_plus_uconst, 0x400}));
    ASSERT_EQ(Expressions.count("Gap"), 1U);
    EXPECT_TRUE(Expressions["Gap"].empty());
    EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs()));
  }

  // A local static with a default location needs the memory base.
  {
    namespace dwarf = llvm::dwarf;
    std::vector<uint8_t> LocLists = {0, 0, 0, 0, 5, 0, 4, 0, 0, 0, 0, 0};
    LocLists.insert(LocLists.end(),
                    {dwarf::DW_LLE_default_location, 5, dwarf::DW_OP_addr, 0x00,
                     0x04, 0, 0, dwarf::DW_LLE_end_of_list});
    LocLists[0] = static_cast<uint8_t>(LocLists.size() - 4);
    TestDie Unit{
        dwarf::DW_TAG_compile_unit,
        {strAttr(dwarf::DW_AT_producer, "clang"),
         {dwarf::DW_AT_language, dwarf::DW_FORM_data2, dwarf::DW_LANG_C11}},
        {{dwarf::DW_TAG_base_type,
          {strAttr(dwarf::DW_AT_name, "int"),
           {dwarf::DW_AT_encoding, dwarf::DW_FORM_data1, dwarf::DW_ATE_signed},
           {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
          {},
          1},
         {dwarf::DW_TAG_subprogram,
          {strAttr(dwarf::DW_AT_name, "count")},
          {{dwarf::DW_TAG_variable,
            {strAttr(dwarf::DW_AT_name, "Calls"),
             refAttr(dwarf::DW_AT_type, 1),
             {dwarf::DW_AT_location, dwarf::DW_FORM_sec_offset, 12}}}}}}};
    TypeFixture F;
    ASSERT_TRUE(F.adopt(moduleWithDwarf(F.Conf, writeDwarfUnit(5, Unit),
                                        {{".debug_loclists", LocLists}})));
    EXPECT_TRUE(F.Reader->hasGlobalVariables());
    EXPECT_NE(F.M->getGlobalVariable("__wasmedge_debug_membase"), nullptr);
  }
#endif
}

TEST(DebugInfoTypesTest, LocalType) {
  // Test the types that a function defines.
  //
  //   1.  A local type belongs to its function.
  //   2.  A local return type stays in the signature.

  // A local type belongs to its function.
  {
    namespace dwarf = llvm::dwarf;
    auto Local = [](uint64_t Size, uint32_t Id) {
      return TestDie{dwarf::DW_TAG_structure_type,
                     {strAttr(dwarf::DW_AT_name, "Local"),
                      {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, Size}},
                     {},
                     Id};
    };
    const auto Dwarf = writeDwarfUnits(
        4, {{dwarf::DW_TAG_compile_unit,
             {strAttr(dwarf::DW_AT_producer, "clang"),
              {dwarf::DW_AT_language, dwarf::DW_FORM_data2, dwarf::DW_LANG_C11},
              strAttr(dwarf::DW_AT_name, "local.c")},
             {{dwarf::DW_TAG_subprogram,
               {strAttr(dwarf::DW_AT_name, "first")},
               {Local(4, 1)}},
              {dwarf::DW_TAG_subprogram,
               {strAttr(dwarf::DW_AT_name, "second")},
               {{dwarf::DW_TAG_lexical_block, {}, {Local(8, 2)}}}},
              {dwarf::DW_TAG_subprogram,
               {strAttr(dwarf::DW_AT_name, "third")},
               {{dwarf::DW_TAG_try_block, {}, {Local(12, 3)}}}}}}});
    TypeFixture F;
    ASSERT_TRUE(F.adopt(moduleWithDwarf(F.Conf, Dwarf)));
    for (const auto &[Id, Function] :
         {std::pair{1U, "first"}, std::pair{2U, "second"},
          std::pair{3U, "third"}}) {
      auto *T = llvm::dyn_cast_or_null<llvm::DICompositeType>(
          llvm::unwrap(F.DI->translateType(Dwarf.Offsets.at(Id))));
      ASSERT_NE(T, nullptr) << Function;
      auto *SP = llvm::dyn_cast_or_null<llvm::DISubprogram>(T->getScope());
      ASSERT_NE(SP, nullptr) << Function;
      EXPECT_EQ(SP->getName().str(), Function);
    }
    F.DI->finalize();
    EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs()));
  }

  // A local return type stays in the signature.
  {
    namespace dwarf = llvm::dwarf;
    auto Struct = [](std::string_view Name, uint32_t Id) {
      return TestDie{dwarf::DW_TAG_structure_type,
                     {strAttr(dwarf::DW_AT_name, Name),
                      {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
                     {},
                     Id};
    };
    const auto Dwarf = writeDwarfUnits(
        4,
        {{dwarf::DW_TAG_compile_unit,
          {strAttr(dwarf::DW_AT_producer, "clang"),
           {dwarf::DW_AT_language, dwarf::DW_FORM_data2,
            dwarf::DW_LANG_C_plus_plus_14},
           strAttr(dwarf::DW_AT_name, "returned.cpp")},
          {{dwarf::DW_TAG_subprogram,
            {strAttr(dwarf::DW_AT_name, "make"), refAttr(dwarf::DW_AT_type, 1)},
            {Struct("Returned", 1), Struct("Other", 2)}}}}});
    for (const bool ReturnedFirst : {true, false}) {
      TypeFixture F;
      ASSERT_TRUE(F.adopt(moduleWithDwarf(F.Conf, Dwarf))) << ReturnedFirst;
      if (!ReturnedFirst) {
        ASSERT_NE(F.DI->translateType(Dwarf.Offsets.at(2)), nullptr);
      }
      auto *T = llvm::dyn_cast_or_null<llvm::DICompositeType>(
          llvm::unwrap(F.DI->translateType(Dwarf.Offsets.at(1))));
      ASSERT_NE(T, nullptr) << ReturnedFirst;
      auto *SP = llvm::dyn_cast_or_null<llvm::DISubprogram>(T->getScope());
      ASSERT_NE(SP, nullptr) << ReturnedFirst;
      EXPECT_EQ(SP->getName().str(), "make") << ReturnedFirst;
      ASSERT_NE(SP->getType(), nullptr) << ReturnedFirst;
      EXPECT_FALSE(SP->getType()->isTemporary()) << ReturnedFirst;
      auto Sig = SP->getType()->getTypeArray();
      ASSERT_GE(Sig.size(), 1u) << ReturnedFirst;
      EXPECT_EQ(Sig[0], T) << ReturnedFirst;
      F.DI->finalize();
      EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs())) << ReturnedFirst;
    }
  }
}

TEST(DebugInfoTypesTest, UsesLocalType) {
  namespace dwarf = llvm::dwarf;
  const TestDie::Attribute Size{dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1,
                                4};
  const TestDie::Attribute Offset{dwarf::DW_AT_data_member_location,
                                  dwarf::DW_FORM_data1, 0};
  constexpr uint32_t Int = 1;
  constexpr uint32_t Local = 2;
  constexpr uint32_t Returned = 3;
  constexpr uint32_t Discr = 4;
  auto Member = [&](uint32_t Type, uint32_t Id = 0) {
    return TestDie{dwarf::DW_TAG_member,
                   {strAttr(dwarf::DW_AT_name, "Field"),
                    refAttr(dwarf::DW_AT_type, Type), Offset},
                   {},
                   Id};
  };
  auto Variant = [&](std::vector<TestDie::Attribute> Attributes) {
    return TestDie{
        dwarf::DW_TAG_variant, std::move(Attributes), {Member(Local)}};
  };
  auto Holder = [&](std::vector<TestDie::Attribute> Attributes,
                    std::vector<TestDie> Children) {
    return TestDie{dwarf::DW_TAG_structure_type,
                   {strAttr(dwarf::DW_AT_name, "Holder"), Size},
                   {{dwarf::DW_TAG_variant_part, std::move(Attributes),
                     std::move(Children)}},
                   Returned};
  };
  const TestDie Subrange{dwarf::DW_TAG_subrange_type,
                         {{dwarf::DW_AT_count, dwarf::DW_FORM_data1, 1}}};
  const TestDie::Attribute One{dwarf::DW_AT_discr_value, dwarf::DW_FORM_data1,
                               1};
  const TestDie::Attribute List{
      dwarf::DW_AT_discr_list, dwarf::DW_FORM_block, 0, {0, 1}};
  constexpr uint32_t Inner = 6;
  const TestDie InnerArray{dwarf::DW_TAG_array_type,
                           {refAttr(dwarf::DW_AT_type, Local)},
                           {{dwarf::DW_TAG_subrange_type,
                             {{dwarf::DW_AT_count, dwarf::DW_FORM_data1, 2}}}},
                           Inner};
  struct Case {
    std::string_view Name;
    bool Inside;
    bool Expected;
    TestDie Type;
  };
  const std::vector<Case> Cases = {
      {"pointer to a local type",
       false,
       true,
       {dwarf::DW_TAG_pointer_type,
        {refAttr(dwarf::DW_AT_type, Local)},
        {},
        Returned}},
      {"reference to a local type",
       false,
       true,
       {dwarf::DW_TAG_reference_type,
        {refAttr(dwarf::DW_AT_type, Local)},
        {},
        Returned}},
      {"qualified local type",
       false,
       true,
       {dwarf::DW_TAG_const_type,
        {refAttr(dwarf::DW_AT_type, Local)},
        {},
        Returned}},
      {"function with a local parameter",
       false,
       true,
       {dwarf::DW_TAG_subroutine_type,
        {refAttr(dwarf::DW_AT_type, Int)},
        {{dwarf::DW_TAG_formal_parameter, {refAttr(dwarf::DW_AT_type, Local)}}},
        Returned}},
      {"local base class",
       false,
       true,
       {dwarf::DW_TAG_structure_type,
        {strAttr(dwarf::DW_AT_name, "Holder"), Size},
        {{dwarf::DW_TAG_inheritance,
          {refAttr(dwarf::DW_AT_type, Local), Offset}}},
        Returned}},
      {"local virtual base class",
       false,
       false,
       {dwarf::DW_TAG_structure_type,
        {strAttr(dwarf::DW_AT_name, "Holder"), Size},
        {{dwarf::DW_TAG_inheritance,
          {refAttr(dwarf::DW_AT_type, Local),
           Offset,
           {dwarf::DW_AT_virtuality, dwarf::DW_FORM_data1,
            dwarf::DW_VIRTUALITY_virtual}}}},
        Returned}},
      {"static member of a local type",
       false,
       true,
       {dwarf::DW_TAG_structure_type,
        {strAttr(dwarf::DW_AT_name, "Holder"), Size},
        {{dwarf::DW_TAG_variable, {refAttr(dwarf::DW_AT_type, Local)}}},
        Returned}},
      {"pointer inside the function",
       true,
       false,
       {dwarf::DW_TAG_pointer_type,
        {refAttr(dwarf::DW_AT_type, Int)},
        {},
        Returned}},
      {"typedef inside the function",
       true,
       true,
       {dwarf::DW_TAG_typedef,
        {strAttr(dwarf::DW_AT_name, "Alias"), refAttr(dwarf::DW_AT_type, Int)},
        {},
        Returned}},
      {"pointer to a member",
       false,
       false,
       {dwarf::DW_TAG_ptr_to_member_type,
        {refAttr(dwarf::DW_AT_type, Local), Size},
        {},
        Returned}},
      {"array",
       false,
       true,
       {dwarf::DW_TAG_array_type,
        {refAttr(dwarf::DW_AT_type, Local)},
        {Subrange},
        Returned}},
      {"array of a global type",
       false,
       false,
       {dwarf::DW_TAG_array_type,
        {refAttr(dwarf::DW_AT_type, Int)},
        {Subrange},
        Returned}},
      {"array of unknown rank",
       false,
       false,
       {dwarf::DW_TAG_array_type,
        {refAttr(dwarf::DW_AT_type, Local),
         {dwarf::DW_AT_rank, dwarf::DW_FORM_data1, 1}},
        {Subrange},
        Returned}},
      {"array with gaps",
       false,
       false,
       {dwarf::DW_TAG_array_type,
        {refAttr(dwarf::DW_AT_type, Local),
         {dwarf::DW_AT_byte_stride, dwarf::DW_FORM_data1, 8}},
        {Subrange},
        Returned}},
      {"array with an explicit stride",
       false,
       true,
       {dwarf::DW_TAG_array_type,
        {refAttr(dwarf::DW_AT_type, Local),
         {dwarf::DW_AT_byte_stride, dwarf::DW_FORM_data1, 4}},
        {Subrange},
        Returned}},
      {"nested array with gaps",
       false,
       false,
       {dwarf::DW_TAG_array_type,
        {refAttr(dwarf::DW_AT_type, Inner),
         {dwarf::DW_AT_byte_stride, dwarf::DW_FORM_data1, 12}},
        {Subrange},
        Returned}},
      {"nested array",
       false,
       true,
       {dwarf::DW_TAG_array_type,
        {refAttr(dwarf::DW_AT_type, Inner),
         {dwarf::DW_AT_byte_stride, dwarf::DW_FORM_data1, 8}},
        {Subrange},
        Returned}},
      {"variant with a bit field before its parent", false, false,
       Holder({refAttr(dwarf::DW_AT_discr, Discr)},
              {Member(Int, Discr),
               {dwarf::DW_TAG_variant,
                {One},
                {Member(Local),
                 {dwarf::DW_TAG_member,
                  {refAttr(dwarf::DW_AT_type, Int),
                   Offset,
                   {dwarf::DW_AT_bit_size, dwarf::DW_FORM_data1, 1},
                   {dwarf::DW_AT_bit_offset, dwarf::DW_FORM_data1, 64}}}}}})},
      {"variant", false, true,
       Holder({refAttr(dwarf::DW_AT_discr, Discr)},
              {Member(Int, Discr), Variant({One})})},
      {"variant with a value list", false, false,
       Holder({refAttr(dwarf::DW_AT_discr, Discr)},
              {Member(Int, Discr), Variant({List})})},
      {"variant without a discriminant", false, false,
       Holder({}, {Variant({One})})},
      {"local discriminant", false, true,
       Holder({refAttr(dwarf::DW_AT_discr, Discr)}, {Member(Local, Discr)})},
      {"variant part member that is not the discriminant", false, false,
       Holder({refAttr(dwarf::DW_AT_discr, Discr)},
              {Member(Int, Discr), Member(Local)})},
  };
  for (const auto &C : Cases) {
    TestDie Function{dwarf::DW_TAG_subprogram,
                     {strAttr(dwarf::DW_AT_name, "make"),
                      refAttr(dwarf::DW_AT_type, Returned)},
                     {{dwarf::DW_TAG_structure_type,
                       {strAttr(dwarf::DW_AT_name, "Local"), Size},
                       {},
                       Local}},
                     5};
    TestDie Unit{
        dwarf::DW_TAG_compile_unit,
        {strAttr(dwarf::DW_AT_producer, "clang"),
         {dwarf::DW_AT_language, dwarf::DW_FORM_data2,
          dwarf::DW_LANG_C_plus_plus_14}},
        {{dwarf::DW_TAG_base_type,
          {strAttr(dwarf::DW_AT_name, "int"),
           {dwarf::DW_AT_encoding, dwarf::DW_FORM_data1, dwarf::DW_ATE_signed},
           Size},
          {},
          Int}}};
    (C.Inside ? Function : Unit).Children.push_back(C.Type);
    Unit.Children.push_back(InnerArray);
    Unit.Children.push_back(Function);
    const auto Dwarf = writeDwarfUnit(5, Unit);
    Configure Conf;
    auto Mod = moduleWithDwarf(Conf, Dwarf);
    ASSERT_NE(Mod, nullptr) << C.Name;
    auto R = LLVM::DebugInfo::DwarfReader::create(*Mod);
    ASSERT_NE(R, nullptr) << C.Name;
    auto D = R->getContext().getDIEForOffset(Dwarf.Offsets.at(5));
    ASSERT_TRUE(D) << C.Name;
    llvm::LLVMContext Ctx;
    LLVM::DebugInfo::TypeTranslator Translator(Ctx, 64);
    EXPECT_EQ(Translator.usesLocalType(D), C.Expected) << C.Name;
  }
}

TEST(DebugInfoTypesTest, VariadicSubroutine) {
  namespace dwarf = llvm::dwarf;
  TestDie Unit{
      dwarf::DW_TAG_compile_unit,
      {strAttr(dwarf::DW_AT_producer, "clang"),
       {dwarf::DW_AT_language, dwarf::DW_FORM_data2, dwarf::DW_LANG_C11}},
      {{dwarf::DW_TAG_base_type,
        {strAttr(dwarf::DW_AT_name, "int"),
         {dwarf::DW_AT_encoding, dwarf::DW_FORM_data1, dwarf::DW_ATE_signed},
         {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
        {},
        1},
       {dwarf::DW_TAG_subroutine_type,
        {refAttr(dwarf::DW_AT_type, 1)},
        {{dwarf::DW_TAG_formal_parameter},
         {dwarf::DW_TAG_formal_parameter, {refAttr(dwarf::DW_AT_type, 1)}},
         {dwarf::DW_TAG_formal_parameter,
          {refAttr(dwarf::DW_AT_type, 1),
           {dwarf::DW_AT_artificial, dwarf::DW_FORM_flag_present}}},
         {dwarf::DW_TAG_unspecified_parameters}},
        2}}};
  const auto Dwarf = writeDwarfUnit(5, Unit);
  TypeFixture F;
  ASSERT_TRUE(F.adopt(moduleWithDwarf(F.Conf, Dwarf)));
  auto *T = llvm::cast<llvm::DISubroutineType>(
      llvm::unwrap(F.DI->translateType(Dwarf.Offsets.at(2))));
  const auto Types = T->getTypeArray();
  ASSERT_EQ(Types.size(), 5U);
  EXPECT_NE(Types[1], nullptr);
  ASSERT_NE(Types[2], nullptr);
  EXPECT_FALSE(Types[2]->isArtificial());
  ASSERT_NE(Types[3], nullptr);
  EXPECT_TRUE(Types[3]->isArtificial());
  EXPECT_EQ(Types[4], nullptr);
  F.DI->finalize();
  EXPECT_FALSE(llvm::verifyModule(*F.M, &llvm::errs()));
}

} // namespace
