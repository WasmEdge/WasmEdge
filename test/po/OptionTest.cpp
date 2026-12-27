// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "po/option.h"
#include "po/argument_parser.h"
#include "po/list.h"
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace WasmEdge::PO;

struct Param {
  bool R;
  bool A;
  int B;
  std::vector<int> C;
  std::vector<const char *> F;
  std::vector<const char *> Args;
  Param(bool R, bool A, int B, std::vector<int> C, std::vector<const char *> F,
        std::vector<const char *> Args)
      : R(R), A(A), B(B), C(std::move(C)), F(std::move(F)),
        Args(std::move(Args)) {}
  Param(bool R, std::vector<const char *> Args) : R(R), Args(std::move(Args)) {}
};

class OptionTest : public ::testing::TestWithParam<Param> {
public:
  OptionTest()
      : A(Description("a option"sv)),
        B(Description("b option"sv), DefaultValue<int>(-1)),
        C(Description("c option"sv), DefaultValue<int>(0), ZeroOrMore()),
        F(Description("f option"sv), ZeroOrMore()) {
    Parser.add_option("a"sv, A)
        .add_option("a-option"sv, A)
        .add_option("b"sv, B)
        .add_option("b_option"sv, B)
        .add_option("c"sv, C)
        .add_option("coption"sv, C)
        .add_option(F);
  }
  Option<Toggle> A;
  Option<int> B;
  List<int> C;
  List<std::string> F;
  ArgumentParser Parser;
};

TEST(OptionTest, RejectInvalidValue) {
  // Test rejecting invalid values.
  //
  //   1.  A negative value.
  //   2.  A missing value.

  // A negative value.
  {
    Option<uint64_t> N(Description("n option"sv), DefaultValue<uint64_t>(0));
    ArgumentParser Parser;
    Parser.add_option("n"sv, N);

    std::vector<const char *> Max = {"test", "--n=18446744073709551615"};
    EXPECT_TRUE(Parser.parse(stdout, static_cast<int>(Max.size()), Max.data()));
    EXPECT_EQ(N.value(), UINT64_MAX);
    std::vector<const char *> Negative = {"test", "--n=-1"};
    EXPECT_FALSE(Parser.parse(stdout, static_cast<int>(Negative.size()),
                              Negative.data()));
  }

  // A missing value.
  {
    Option<std::string> N(Description("n option"sv));
    Option<Toggle> A(Description("a option"sv));
    ArgumentParser Parser;
    Parser.add_option("n"sv, N).add_option("name"sv, N).add_option("a"sv, A);

    std::vector<const char *> AtEnd = {"test", "--name"};
    EXPECT_FALSE(
        Parser.parse(stdout, static_cast<int>(AtEnd.size()), AtEnd.data()));
    std::vector<const char *> BeforeLong = {"test", "--name", "--a"};
    EXPECT_FALSE(Parser.parse(stdout, static_cast<int>(BeforeLong.size()),
                              BeforeLong.data()));
    std::vector<const char *> BeforeShort = {"test", "-n", "-a"};
    EXPECT_FALSE(Parser.parse(stdout, static_cast<int>(BeforeShort.size()),
                              BeforeShort.data()));
    std::vector<const char *> Combined = {"test", "-na"};
    EXPECT_FALSE(Parser.parse(stdout, static_cast<int>(Combined.size()),
                              Combined.data()));
    std::vector<const char *> Given = {"test", "--name", "x", "-a"};
    EXPECT_TRUE(
        Parser.parse(stdout, static_cast<int>(Given.size()), Given.data()));
    EXPECT_EQ(N.value(), "x");
    EXPECT_TRUE(A.value());
  }
}

TEST(OptionTest, RepeatedRequiredOptions) {
  // Test repeated required options.
  //
  //   1.  A required value is missing from a later occurrence.
  //   2.  A repeated list retains its values and requires an argument.

  // A required value is missing from a later occurrence.
  for (auto &Args : std::vector<std::vector<const char *>>{
           {"test", "--name", "first", "--name"},
           {"test", "--name=first", "--name", "--a"},
           {"test", "-n", "first", "-na"},
           {"test", "--name=first", "-n", "--"}}) {
    SCOPED_TRACE(::testing::PrintToString(Args));
    Option<std::string> N(Description("n option"sv));
    Option<Toggle> A(Description("a option"sv));
    ArgumentParser Parser;
    Parser.add_option("n"sv, N).add_option("name"sv, N).add_option("a"sv, A);

    EXPECT_FALSE(
        Parser.parse(stdout, static_cast<int>(Args.size()), Args.data()));
  }

  // A repeated list retains its values and requires an argument.
  {
    List<std::string> N(Description("n option"sv), OneOrMore());
    ArgumentParser Parser;
    Parser.add_option("n"sv, N).add_option("name"sv, N);
    std::vector<const char *> Given = {"test", "--name=first", "-n", "second"};
    ASSERT_TRUE(
        Parser.parse(stdout, static_cast<int>(Given.size()), Given.data()));
    EXPECT_EQ(N.value(), (std::vector<std::string>{"first", "second"}));
  }
  {
    List<std::string> N(Description("n option"sv), OneOrMore());
    ArgumentParser Parser;
    Parser.add_option("n"sv, N).add_option("name"sv, N);
    std::vector<const char *> Missing = {"test", "--name=first", "-n"};
    EXPECT_FALSE(
        Parser.parse(stdout, static_cast<int>(Missing.size()), Missing.data()));
  }
}

TEST(OptionTest, RepeatedDefaultOptions) {
  // Test repeated options with a default value.
  //
  //   1.  A bare occurrence uses the default after an explicit value.
  //   2.  The last explicit value is retained.

  // A bare occurrence uses the default after an explicit value.
  for (auto &Args : std::vector<std::vector<const char *>>{
           {"test", "--b=42", "--b"},
           {"test", "--b=42", "--b_option", "-a"},
           {"test", "-b", "42", "-ba"}}) {
    SCOPED_TRACE(::testing::PrintToString(Args));
    Option<int> B(Description("b option"sv), DefaultValue<int>(-1));
    Option<Toggle> A(Description("a option"sv));
    ArgumentParser Parser;
    Parser.add_option("b"sv, B)
        .add_option("b_option"sv, B)
        .add_option("a"sv, A);

    ASSERT_TRUE(
        Parser.parse(stdout, static_cast<int>(Args.size()), Args.data()));
    EXPECT_EQ(B.value(), -1);
  }

  // The last explicit value is retained.
  {
    Option<int> B(Description("b option"sv), DefaultValue<int>(-1));
    ArgumentParser Parser;
    Parser.add_option("b"sv, B).add_option("b_option"sv, B);
    std::vector<const char *> Given = {"test", "--b=1", "--b_option=2"};
    ASSERT_TRUE(
        Parser.parse(stdout, static_cast<int>(Given.size()), Given.data()));
    EXPECT_EQ(B.value(), 2);
  }
}

TEST(OptionTest, ValueTypes) {
  // Test the value types of the options.
  //
  //   1.  The integer types other than int.
  //   2.  The floating-point types.
  //   3.  Boolean values.
  //   4.  A toggle that is given a value.

  // The integer types other than int.
  {
    Option<signed char> I8(Description("i8 option"sv),
                           DefaultValue<signed char>(0));
    Option<unsigned char> U8(Description("u8 option"sv),
                             DefaultValue<unsigned char>(0));
    Option<short> I16(Description("i16 option"sv), DefaultValue<short>(0));
    Option<unsigned short> U16(Description("u16 option"sv),
                               DefaultValue<unsigned short>(0));
    Option<unsigned int> U32(Description("u32 option"sv),
                             DefaultValue<unsigned int>(0));
    Option<long> L(Description("long option"sv), DefaultValue<long>(0));
    ArgumentParser Parser;
    Parser.add_option("i8"sv, I8)
        .add_option("u8"sv, U8)
        .add_option("i16"sv, I16)
        .add_option("u16"sv, U16)
        .add_option("u32"sv, U32)
        .add_option("long"sv, L);

    std::vector<const char *> Limits = {
        "test",        "--i8=-128",        "--u8=255", "--i16=-32768",
        "--u16=65535", "--u32=4294967295", "--long=-9"};
    EXPECT_TRUE(
        Parser.parse(stdout, static_cast<int>(Limits.size()), Limits.data()));
    EXPECT_EQ(I8.value(), INT8_MIN);
    EXPECT_EQ(U8.value(), UINT8_MAX);
    EXPECT_EQ(I16.value(), INT16_MIN);
    EXPECT_EQ(U16.value(), UINT16_MAX);
    EXPECT_EQ(U32.value(), UINT32_MAX);
    EXPECT_EQ(L.value(), -9);
    for (const char *Arg : {"--i8=128", "--u8=256", "--u8=-1", "--i16=32768",
                            "--u16=65536", "--u32=4294967296", "--long=1x"}) {
      SCOPED_TRACE(Arg);
      std::vector<const char *> Invalid = {"test", Arg};
      EXPECT_FALSE(Parser.parse(stdout, static_cast<int>(Invalid.size()),
                                Invalid.data()));
    }
  }

  // The floating-point types.
  {
    Option<float> F(Description("f option"sv), DefaultValue<float>(0));
    Option<double> D(Description("d option"sv), DefaultValue<double>(0));
    ArgumentParser Parser;
    Parser.add_option("f"sv, F).add_option("d"sv, D);

    std::vector<const char *> Given = {"test", "--f=1.5", "--d=-2.25"};
    EXPECT_TRUE(
        Parser.parse(stdout, static_cast<int>(Given.size()), Given.data()));
    EXPECT_EQ(F.value(), 1.5f);
    EXPECT_EQ(D.value(), -2.25);
    for (const char *Arg :
         {"--f=1.5x", "--f=", "--f=1e99", "--d=abc", "--d=1e999"}) {
      SCOPED_TRACE(Arg);
      std::vector<const char *> Invalid = {"test", Arg};
      EXPECT_FALSE(Parser.parse(stdout, static_cast<int>(Invalid.size()),
                                Invalid.data()));
    }
  }

  // Boolean values.
  {
    Option<bool> B(Description("b option"sv), DefaultValue<bool>(false));
    ArgumentParser Parser;
    Parser.add_option("b"sv, B);

    for (const char *Arg : {"--b=true", "--b=TRUE", "--b=1"}) {
      SCOPED_TRACE(Arg);
      B.value() = false;
      std::vector<const char *> True = {"test", Arg};
      EXPECT_TRUE(
          Parser.parse(stdout, static_cast<int>(True.size()), True.data()));
      EXPECT_TRUE(B.value());
    }
    for (const char *Arg : {"--b=false", "--b=False", "--b=0"}) {
      SCOPED_TRACE(Arg);
      B.value() = true;
      std::vector<const char *> False = {"test", Arg};
      EXPECT_TRUE(
          Parser.parse(stdout, static_cast<int>(False.size()), False.data()));
      EXPECT_FALSE(B.value());
    }
    for (const char *Arg : {"--b=yes", "--b=tree", "--b=t", "--b=fresh",
                            "--b=f", "--b=10", "--b="}) {
      SCOPED_TRACE(Arg);
      std::vector<const char *> Invalid = {"test", Arg};
      EXPECT_FALSE(Parser.parse(stdout, static_cast<int>(Invalid.size()),
                                Invalid.data()));
    }
  }

  // A toggle that is given a value.
  {
    Option<Toggle> A(Description("a option"sv));
    EXPECT_TRUE(A.argument("true"));
    EXPECT_TRUE(A.value());
    EXPECT_TRUE(A.argument("0"));
    EXPECT_FALSE(A.value());
    EXPECT_FALSE(A.argument("maybe"));
    ArgumentParser Parser;
    Parser.add_option("a"sv, A);

    std::vector<const char *> WithValue = {"test", "--a=true"};
    EXPECT_FALSE(Parser.parse(stdout, static_cast<int>(WithValue.size()),
                              WithValue.data()));
  }
}

TEST(OptionTest, ExternalStorage) {
  // Test options that keep their value in storage of the caller.
  //
  //   1.  A value option.
  //   2.  A toggle.

  // A value option.
  {
    int Value = 0;
    const int Default = 7;
    Option<int *> N(Description("n option"sv), MetaVar("N"sv), &Value,
                    &Default);
    EXPECT_EQ(N.description(), "n option"sv);
    EXPECT_EQ(N.meta(), "N"sv);
    EXPECT_FALSE(N.hidden());

    ArgumentParser GivenParser;
    GivenParser.add_option("n"sv, N);
    std::vector<const char *> Given = {"test", "--n=42"};
    EXPECT_TRUE(GivenParser.parse(stdout, static_cast<int>(Given.size()),
                                  Given.data()));
    EXPECT_EQ(Value, 42);

    ArgumentParser BareParser;
    BareParser.add_option("n"sv, N);
    std::vector<const char *> Bare = {"test", "--n"};
    EXPECT_TRUE(
        BareParser.parse(stdout, static_cast<int>(Bare.size()), Bare.data()));
    EXPECT_EQ(Value, 7);

    ArgumentParser InvalidParser;
    InvalidParser.add_option("n"sv, N);
    std::vector<const char *> Invalid = {"test", "--n=x"};
    EXPECT_FALSE(InvalidParser.parse(stdout, static_cast<int>(Invalid.size()),
                                     Invalid.data()));
  }

  // A toggle.
  {
    bool Value = false;
    Option<Toggle *> A(Description("a option"sv), Hidden(), &Value, nullptr);
    EXPECT_EQ(A.description(), "a option"sv);
    EXPECT_TRUE(A.meta().empty());
    EXPECT_TRUE(A.hidden());
    ArgumentParser Parser;
    Parser.add_option("a"sv, A);

    std::vector<const char *> Given = {"test", "--a"};
    EXPECT_TRUE(
        Parser.parse(stdout, static_cast<int>(Given.size()), Given.data()));
    EXPECT_TRUE(Value);
    EXPECT_TRUE(A.argument("false"));
    EXPECT_FALSE(Value);
    EXPECT_FALSE(A.argument("maybe"));
  }
}

TEST_P(OptionTest, GeneralOptions) {
  auto P = GetParam();
  EXPECT_EQ(P.R, Parser.parse(stdout, static_cast<int>(P.Args.size()),
                              P.Args.data()));
  if (P.R) {
    EXPECT_EQ(P.A, A.value());
    EXPECT_EQ(P.B, B.value());
    EXPECT_EQ(P.C.size(), C.value().size());
    for (size_t I = 0; I < P.C.size(); ++I) {
      SCOPED_TRACE(I);
      EXPECT_EQ(P.C[I], C.value()[I]);
    }

    EXPECT_EQ(P.F.size(), F.value().size());
    for (size_t I = 0; I < P.F.size(); ++I) {
      SCOPED_TRACE(I);
      EXPECT_EQ(P.F[I], F.value()[I]);
    }
  }
}

INSTANTIATE_TEST_SUITE_P(
    InstantiationName, OptionTest,
    testing::Values(Param(true, false, -1, {}, {}, {"test", "--"}),
                    Param(true, false, -1, {}, {"-a"}, {"test", "--", "-a"}),
                    Param(true, true, -1, {}, {}, {"test", "-a"}),
                    Param(true, false, -1, {}, {}, {"test", "-b"}),
                    Param(false, {"test", "-b", "-2"}),
                    Param(true, false, -2, {}, {}, {"test", "--b=-2"}),
                    Param(true, false, -2, {}, {}, {"test", "--b_option=-2"}),
                    Param(true, false, -1, {}, {}, {"test", "-b", "--"}),
                    Param(true, false, -1, {}, {}, {"test", "--b", "--"}),
                    Param(true, false, -1, {}, {}, {"test", "--b", "--b"}),
                    Param(true, true, -1, {}, {}, {"test", "-ba"}),
                    Param(true, true, -1, {}, {}, {"test", "-b", "-a"}),
                    Param(true, true, -1, {}, {}, {"test", "-b", "--a"}),
                    Param(true, true, -1, {}, {}, {"test", "-b", "--a-option"}),
                    Param(true, true, -1, {}, {}, {"test", "--b", "-a"}),
                    Param(true, true, -1, {}, {}, {"test", "--b_option", "-a"}),
                    Param(true, true, -1, {}, {}, {"test", "--b", "--a"}),
                    Param(true, true, -1, {0}, {}, {"test", "-c", "-a"}),
                    Param(true, true, -1, {0}, {}, {"test", "-c", "-c", "-a"}),
                    Param(true, true, -1, {1}, {}, {"test", "-c", "1", "-a"}),
                    Param(true, false, -1, {2}, {"1", "-a"},
                          {"test", "-c", "2", "1", "-a"}),
                    Param(true, true, -1, {2, 1}, {},
                          {"test", "-c", "2", "-c", "1", "-a"}),
                    Param(false, {"test", "--b=1abc"}),
                    Param(false, {"test", "--b_option=1abc"}),
                    Param(false, {"test", "-b", "1abc"}),
                    Param(false, {"test", "--b=1.5"}),
                    Param(false, {"test", "-c", "42xyz"}),
                    Param(false, {"test", "--b=99999999999999999999"}),
                    Param(false, {"test", "--b="})),
    [](const testing::TestParamInfo<OptionTest::ParamType> &Info) {
      std::string Name;
      for (const auto &Arg : Info.param.Args) {
        Name += Arg;
        Name += ' ';
      }
      Name.pop_back();
      for (auto &C : Name) {
        if (!std::isalnum(C))
          C = '_';
      }
      return Name;
    });
