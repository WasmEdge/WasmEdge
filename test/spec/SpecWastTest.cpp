// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/spec/SpecWastTest.cpp - WAST spec tests -------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains tests of Wasm test suites run directly from the .wast
/// scripts, and tests of the script runners.
/// Test Suites: https://github.com/WebAssembly/spec/tree/master/test/core
///
//===----------------------------------------------------------------------===//

#include "common/configure.h"
#include "common/filesystem.h"
#include "common/span.h"
#include "loader/print.h"
#include "loader/serialize.h"
#include "wast/json.h"
#include "wast/parser.h"
#include "wat/lexical.h"
#include "wat/parser.h"

#include "spectest.h"
#include "vmcontext.h"

#include <gtest/gtest-spi.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

using namespace std::literals;
using namespace WasmEdge;
static SpecTest T(u8path("testSuites"sv));

// This suite runs the same spec tests directly from the .wast files. It uses
// the WAST parser of tree-sitter, and the interpreter of the VM.
static SpecTest TWast(u8path("testSuites"sv), SpecTest::ParserMode::Wast);

// A directory with a unique name in the temporary directory, removed with its
// content by the destructor. If no directory can be made, path() is empty.
class ScratchDir {
public:
  explicit ScratchDir(std::string_view Prefix) {
    std::error_code EC;
    const auto Base = std::filesystem::temp_directory_path(EC);
    if (EC) {
      return;
    }
    std::random_device Device;
    for (int Try = 0; Try < 16; ++Try) {
      auto Candidate =
          Base / (std::string(Prefix) + '-' + std::to_string(Device()) + '-' +
                  std::to_string(Device()));
      if (std::filesystem::create_directory(Candidate, EC)) {
        Path = std::move(Candidate);
        return;
      }
    }
  }
  ~ScratchDir() {
    if (!Path.empty()) {
      std::error_code EC;
      std::filesystem::remove_all(Path, EC);
    }
  }
  ScratchDir(const ScratchDir &) = delete;
  ScratchDir &operator=(const ScratchDir &) = delete;
  const std::filesystem::path &path() const noexcept { return Path; }

private:
  std::filesystem::path Path;
};

class SpecWastTest : public testing::TestWithParam<std::string> {};

TEST_P(SpecWastTest, TestSuites) {
  const auto [Proposal, Config, UnitName] = TWast.resolve(GetParam());
  setVMCallbacks(TWast, Config);
  TWast.run(Proposal, UnitName);
}

// Print the text modules of Commands in the plain form and in the folded form
// with made identifiers. Each text must give the binary of its module.
void printTextModules(const std::vector<WAST::ScriptCommand> &Commands,
                      const Configure &Conf) {
  const Loader::Serializer Ser;
  for (const auto &Cmd : Commands) {
    printTextModules(Cmd.SubCommands, Conf);
    if (Cmd.ModType != WAST::ModuleType::Text || Cmd.ModuleSource.empty()) {
      continue;
    }
    // A module of an assertion can be malformed, and then it has no AST.
    const auto Mod = WAT::Parser(Conf).parseModule(Cmd.ModuleSource);
    if (!Mod) {
      continue;
    }
    // The identifier of a segment needs the proposals that give it one.
    const bool HasSegmentIds =
        Conf.hasProposal(Proposal::BulkMemoryOperations) ||
        Conf.hasProposal(Proposal::ReferenceTypes);
    for (const bool IsFolded : {false, true}) {
      Loader::Printer Printer(Conf);
      Printer.setFoldInstructions(IsFolded);
      Printer.setNameUnnamed(IsFolded && HasSegmentIds);
      const auto Text = Printer.printModule(*Mod);
      ASSERT_TRUE(Text) << "line " << Cmd.Line;
      const auto Printed = WAT::Parser(Conf).parseModule(*Text);
      ASSERT_TRUE(Printed) << "line " << Cmd.Line << '\n' << *Text;
      EXPECT_EQ(*Ser.serializeModule(*Printed), *Ser.serializeModule(*Mod))
          << "line " << Cmd.Line << '\n'
          << *Text;
    }
  }
}

TEST_P(SpecWastTest, PrintModules) {
  const auto [Proposal, Config, UnitName] = TWast.resolve(GetParam());
  const auto Script =
      WAST::Parser().parseScript(u8path("testSuites"sv) / u8path(Proposal) /
                                 u8path(UnitName) / u8path(UnitName + ".wast"));
  ASSERT_TRUE(Script);
  printTextModules(Script->Commands, Config);
}

// The JSON form of a script runs as the script does, through the JSON parser.
TEST_P(SpecWastTest, JsonForm) {
  const auto [Proposal, Config, UnitName] = TWast.resolve(GetParam());
  const auto Script =
      WAST::Parser().parseScript(u8path("testSuites"sv) / u8path(Proposal) /
                                 u8path(UnitName) / u8path(UnitName + ".wast"));
  ASSERT_TRUE(Script);
  ScratchDir Dir("wasmedgeWastJson");
  ASSERT_FALSE(Dir.path().empty());
  WAST::JsonWriter Writer(Config, Dir.path(), UnitName);
  const auto Json = Writer.printScript(*Script, UnitName + ".wast");
  ASSERT_TRUE(Json);
  const auto Path = Dir.path() / u8path(UnitName + ".json");
  {
    std::ofstream Fout(Path, std::ios::out | std::ios::binary);
    ASSERT_TRUE(Fout);
    Fout << *Json;
  }
  setVMCallbacks(T, Config);
  T.runFile(Path, Config);
}

INSTANTIATE_TEST_SUITE_P(
    TestUnit, SpecWastTest,
    testing::ValuesIn(TWast.enumerate(SpecTest::TestMode::Interpreter, false)));

// Run the WAST script Script through the WAST runner of the interpreter. The
// script goes to the file Name.wast in a new scratch directory. Places, if
// given, gets the line and the column of the error of each text module.
void runWastScript(
    std::string_view Name, std::string_view Script,
    std::vector<std::pair<uint32_t, uint32_t>> *Places = nullptr) {
  ScratchDir Dir("wasmedgeWast");
  ASSERT_FALSE(Dir.path().empty());
  const auto Path = Dir.path() / (std::string(Name) + ".wast");
  {
    std::ofstream Fout(Path, std::ios::out | std::ios::binary);
    ASSERT_TRUE(Fout);
    Fout << Script;
  }
  WasmEdge::Configure Conf;
  Conf.setEnableWAT(true);
  setVMCallbacks(TWast, Conf);
  if (Places != nullptr) {
    TWast.OnParse = [Places, Parse = TWast.OnParse](
                        WAST::Runner::ContextHandle Ctx,
                        std::string_view Source, WAST::ModuleType Type,
                        const Configure &ParseConf,
                        Span<const WAT::TextPlace> TextPlaces) {
      WAT::Parser Parser(ParseConf);
      if (Type == WAST::ModuleType::Text && !Parser.parseModule(Source)) {
        Places->push_back(
            WAT::getLineColumn(Source, Parser.getLastOffset(), TextPlaces));
      }
      return Parse(Ctx, Source, Type, ParseConf, TextPlaces);
    };
  }
  TWast.runFile(Path, Conf);
}

TEST(SpecWastTest, Register) {
  // Test the register command.
  //
  //   1.  A register command adds its name when it runs.
  //   2.  A register name is not a script id.
  //   3.  A registered name can be registered again.

  // A register command adds its name when it runs: a module can take several
  // names, also an anonymous one, and an earlier import does not see the name.
  runWastScript(
      "wasmedgeWastRegisterNames",
      R"wast((module $m (func (export "f") (result i32) (i32.const 7)))
(register "a" $m)
(register "b" $m)
(module
  (import "a" "f" (func $a (result i32)))
  (import "b" "f" (func $b (result i32)))
  (func (export "g") (result i32) (i32.add (call $a) (call $b))))
(assert_return (invoke "g") (i32.const 14))
(module $n (func (export "h")))
(assert_unlinkable (module (import "n" "h" (func))) "unknown import")
(register "n" $n)
(module (import "n" "h" (func)))
(module (func (export "k") (result i32) (i32.const 9)))
(register "c")
(register "d")
(module
  (import "c" "k" (func $c (result i32)))
  (import "d" "k" (func $d (result i32)))
  (func (export "g") (result i32) (i32.add (call $c) (call $d))))
(assert_return (invoke "g") (i32.const 18))
)wast");

  // Two anonymous modules on one line are two modules. A register name that
  // looks like a script id does not reach the module with that id.
  runWastScript(
      "wasmedgeWastRegisterIdentity",
      R"wast((module (func (export "f") (result i32) (i32.const 1))) (register "a") (module (func (export "f") (result i32) (i32.const 2))) (register "b")
(module
  (import "a" "f" (func $a (result i32)))
  (import "b" "f" (func $b (result i32)))
  (func (export "g") (result i32) (i32.sub (call $b) (call $a))))
(assert_return (invoke "g") (i32.const 1))
(module $n (func (export "h")))
(register "$n" $n)
(register "n" $n)
(module (import "$n" "h" (func)) (import "n" "h" (func)))
)wast");

  // Registering a name again replaces the registration, as in the reference
  // interpreter: a new import sees the new instance, and old imports are kept.
  runWastScript(
      "wasmedgeWastRegisterNameRebinding",
      R"wast((module $a (func (export "f") (result i32) (i32.const 1)))
(register "alias" $a)
(module $u
  (import "alias" "f" (func $f (result i32)))
  (func (export "g") (result i32) (call $f)))
(module $b (func (export "f") (result i32) (i32.const 2)))
(register "alias" $b)
(module $v
  (import "alias" "f" (func $f (result i32)))
  (func (export "g") (result i32) (call $f)))
(assert_return (invoke $u "g") (i32.const 1))
(assert_return (invoke $v "g") (i32.const 2))
)wast");
}

TEST(SpecWastTest, Module) {
  // Test the module commands.
  //
  //   1.  A module id can be bound again.
  //   2.  A module is parsed in the format that the script declares.
  //   3.  The forms of a module instance.
  //   4.  The place of a text module in the script.

  // A module with an id that is already bound binds the id again. A register
  // name stays on the instance that it named, also after its id binds again.
  runWastScript(
      "wasmedgeWastModuleIdRebinding",
      R"wast((module $m (func (export "run") (result i32) (i32.const 1)))
(assert_return (invoke $m "run") (i32.const 1))
(register "a" $m)
(module $m (func (export "run") (result i32) (i32.const 2)))
(assert_return (invoke $m "run") (i32.const 2))
(module
  (import "a" "run" (func $a (result i32)))
  (func (export "g") (result i32) (call $a)))
(assert_return (invoke "g") (i32.const 1))
(module definition $d (func (export "run") (result i32) (i32.const 3)))
(module instance $m $d)
(assert_return (invoke $m "run") (i32.const 3))
)wast");

  // The runner parses a module in the format that the script declares, also
  // when binary bytes look like text or the text looks like a binary.
  runWastScript(
      "wasmedgeWastDeclaredFormat",
      R"wast((assert_malformed (module binary "(module)") "magic header not detected")
(assert_malformed (module binary " (module)") "magic header not detected")
(assert_malformed (module quote "\00asm\01\00\00\00") "illegal character")
(module binary "\00asm\01\00\00\00")
(module quote "")
)wast");

  // A module instance takes both ids, only the definition id, or no id for the
  // latest definition. A plain module with an id is also a definition.
  runWastScript(
      "wasmedgeWastModuleInstance",
      R"wast((module definition (func (export "f") (result i32) (i32.const 1)))
(module instance)
(assert_return (invoke "f") (i32.const 1))
(module definition $d (func (export "f") (result i32) (i32.const 2)))
(module definition (func (export "f") (result i32) (i32.const 4)))
(module instance $d)
(assert_return (invoke "f") (i32.const 2))
(module instance)
(assert_return (invoke "f") (i32.const 4))
(module $m (func (export "f") (result i32) (i32.const 3)))
(module instance $new $m)
(assert_return (invoke $new "f") (i32.const 3))
(module instance)
(assert_return (invoke "f") (i32.const 3))
)wast");

  // A text module goes to the parser with its places in the script, so an
  // error has the line and the column of the script, also in a quoted module.
  {
    using PlaceList = std::vector<std::pair<uint32_t, uint32_t>>;
    PlaceList Places;
    runWastScript("wasmedgeWastModulePlace",
                  R"wast((assert_malformed
  (module (func (result i32)
    i32.cons))
  "unknown operator")
(assert_malformed (module definition $d (func i32.cons)) "unknown operator")
(assert_malformed (module quote "(func i32.cons)") "unknown operator")
(assert_malformed (module quote "(func" "\n\u{20}i32.cons)") "unknown operator")
(assert_malformed
  (module quote
    "(func (export \"f\")"
    "  i32.cons)")
  "unknown operator")
(assert_malformed (module quote "(func \01)") "illegal character")
)wast",
                  &Places);
    EXPECT_EQ(
        Places,
        (PlaceList{{3, 5}, {5, 47}, {6, 40}, {7, 50}, {11, 8}, {13, 40}}));

    // A script that is one module in the bare form starts at its first field.
    Places.clear();
    EXPECT_NONFATAL_FAILURE(runWastScript("wasmedgeWastBareModulePlace",
                                          "\n  (func i32.cons)\n", &Places),
                            "Module parse failed");
    EXPECT_EQ(Places, (PlaceList{{2, 9}}));
  }
}

TEST(SpecWastTest, Assertion) {
  // Test the assertions.
  //
  //   1.  A get never satisfies a trap assertion.
  //   2.  A damaged module header fails the script.
  //   3.  A module instance as the operand.
  //   4.  An inline module is also the latest definition.
  //   5.  An instantiation error satisfies the assertion of its phase only.
  //   6.  The operand is a module, an invoke, or a get.
  //   7.  The line of an assertion.
  //   8.  assert_uninstantiable is no command of a script.

  // A get reads a global, so it never satisfies a trap assertion, also when a
  // function with the same name traps.
  EXPECT_NONFATAL_FAILURE(
      runWastScript("wasmedgeWastGetTrap",
                    R"wast((module (func (export "f") unreachable))
(assert_trap (get "f") "unreachable")
)wast"),
      "get failed");

  // A damaged module header in an assertion fails the script before the loader.
  // Only an instantiating assertion takes a module instance, and no definition.
  EXPECT_NONFATAL_FAILURE(
      runWastScript(
          "wasmedgeWastBinaryHeader",
          R"wast((assert_malformed (module binary garbage "\00\00\00\00") "magic header not detected")
)wast"),
      "Failed to parse WAST");
  EXPECT_NONFATAL_FAILURE(runWastScript("wasmedgeWastInstanceHeader",
                                        R"wast((module definition (func))
(assert_invalid (module instance) "type mismatch")
)wast"),
                          "Failed to parse WAST");
  EXPECT_NONFATAL_FAILURE(
      runWastScript(
          "wasmedgeWastDefinitionOperand",
          R"wast((assert_unlinkable (module definition (import "x" "f" (func))) "unknown import")
)wast"),
      "Failed to parse WAST");

  // An assert_unlinkable and the module form of an assert_trap can instantiate
  // a definition by its id, or the latest definition.
  runWastScript("wasmedgeWastInstanceOperand",
                R"wast((module definition $d (import "x" "f" (func)))
(module definition (func unreachable) (start 0))
(assert_unlinkable (module instance $d) "unknown import")
(assert_unlinkable (module instance $i $d) "unknown import")
(assert_trap (module instance) "unreachable")
)wast");

  // The inline module of an instantiation assertion is also the latest
  // definition, and it does not change the latest instance of unnamed actions.
  runWastScript("wasmedgeWastInlineAssertionDefinition",
                R"wast((module (func (export "f") (result i32) (i32.const 7)))
(assert_trap (module (func $start unreachable) (start $start)) "unreachable")
(assert_trap (module instance) "unreachable")
(assert_unlinkable (module (import "x" "f" (func))) "unknown import")
(assert_unlinkable (module instance) "unknown import")
(assert_return (invoke "f") (i32.const 7))
)wast");

  // An assertion that instantiates a module takes the errors of one phase: a
  // link error is no trap, and a trap is not unlinkable, whatever the message.
  EXPECT_NONFATAL_FAILURE(
      runWastScript(
          "wasmedgeWastLinkErrorAsTrap",
          R"wast((assert_trap (module (import "x" "f" (func))) "unknown import")
)wast"),
      "wrong phase");
  EXPECT_NONFATAL_FAILURE(
      runWastScript(
          "wasmedgeWastTrapAsLinkError",
          R"wast((assert_unlinkable (module (func unreachable) (start 0)) "unreachable")
)wast"),
      "wrong phase");

  // The operand of an assertion is a module, an invoke, or a get. Any other
  // sexpr fails the script, while the same text in a quoted module is loaded.
  EXPECT_NONFATAL_FAILURE(
      runWastScript("wasmedgeWastBadOperand",
                    R"wast((assert_malformed (typo) "unexpected token")
)wast"),
      "Failed to parse WAST");
  runWastScript(
      "wasmedgeWastQuotedOperand",
      R"wast((assert_malformed (module quote "(typo)") "unexpected token")
)wast");

  // An assertion has the line of its operand, as in the JSON form, and the
  // other commands have their own line: the one of the keyword.
  {
    const auto Script = WAST::Parser().parseScript(
        std::string("(module\n  (func (export \"f\")))\n"
                    "(assert_return\n  (invoke \"f\"))\n"
                    "(assert_trap\n\n  (invoke \"f\")\n  \"x\")\n"
                    "(assert_invalid\n  (module (func (result i32)))\n"
                    "  \"type mismatch\")\n"
                    "(invoke\n  \"f\")\n(\nmodule)\n"));
    ASSERT_TRUE(Script);
    std::vector<uint32_t> Lines;
    for (const auto &Cmd : Script->Commands) {
      Lines.push_back(Cmd.Line);
    }
    EXPECT_EQ(Lines, (std::vector<uint32_t>{1, 4, 7, 10, 12, 15}));
  }

  // assert_uninstantiable is a command type of the JSON form only: a script
  // writes it as the module form of assert_trap.
  EXPECT_NONFATAL_FAILURE(
      runWastScript(
          "wasmedgeWastUninstantiable",
          R"wast((assert_uninstantiable (module (func unreachable) (start 0)) "unreachable")
)wast"),
      "Failed to parse WAST");
}

TEST(SpecWastTest, Thread) {
  // Test the thread and the wait commands.
  //
  //   1.  A thread and a wait need a name.
  //   2.  The shared clauses.
  //   3.  A thread shares only a module that the script has.
  //   4.  A thread name binds the newest thread.

  // A thread and a wait need a name.
  EXPECT_NONFATAL_FAILURE(
      runWastScript("wasmedgeWastThreadNoName", "(thread (module))\n"),
      "Failed to parse WAST");
  EXPECT_NONFATAL_FAILURE(
      runWastScript("wasmedgeWastWaitNoName", "(thread $t (module))\n(wait)\n"),
      "Failed to parse WAST");

  // The shared clauses come before the commands of the thread, and each one
  // is (shared (module id)).
  {
    const std::pair<const char *, const char *> Bad[] = {
        {"wasmedgeWastSharedBareId", "(thread $t (shared $m))"},
        {"wasmedgeWastSharedNoId", "(thread $t (shared (module)))"},
        {"wasmedgeWastSharedTwoIds", "(thread $t (shared (module $m $m)))"},
        {"wasmedgeWastSharedTwoModules",
         "(thread $t (shared (module $m) (module $m)))"},
        {"wasmedgeWastSharedAfterCommand",
         "(thread $t (module) (shared (module $m)))"},
    };
    for (const auto &[Name, Command] : Bad) {
      EXPECT_NONFATAL_FAILURE(
          runWastScript(Name, std::string("(module $m)\n") + Command + "\n"),
          "Failed to parse WAST");
    }
  }

  // A thread shares a module of the script, or one that it got from the
  // thread that started it. An unknown module fails, and the thread does not
  // run.
  runWastScript("wasmedgeWastSharedAgain",
                R"wast((module $m)
(thread $t (shared (module $m)) (shared (module $m))
  (thread $u (shared (module $m)) (module))
  (wait $u))
(wait $t)
)wast");
  EXPECT_NONFATAL_FAILURE(
      runWastScript("wasmedgeWastSharedUnknown",
                    R"wast((thread $t (shared (module $none)) (invoke "f"))
(wait $t)
)wast"),
      "Thread shares an unknown module");

  // A thread name binds the newest thread, as a module id does, so one wait
  // takes the name.
  runWastScript("wasmedgeWastThreadNameRebinding",
                "(thread $t (module))\n(thread $t (module))\n(wait $t)\n");
  EXPECT_NONFATAL_FAILURE(
      runWastScript("wasmedgeWastThreadWaitTwice",
                    "(thread $t (module))\n(thread $t (module))\n"
                    "(wait $t)\n(wait $t)\n"),
      "Wait for unknown thread");
}

// A failed instantiation that wrote a function into an imported table keeps
// the function callable after a later instantiation fails at an import.
TEST(SpecWastTest, FailedInstanceOutlivesLinkError) {
  runWastScript("wasmedgeWastFailedInstance",
                R"wast((module $Mt
  (type $t (func (result i32)))
  (table (export "tab") 1 funcref)
  (func (export "call") (result i32) (call_indirect (type $t) (i32.const 0))))
(register "Mt" $Mt)
(assert_trap
  (module
    (table (import "Mt" "tab") 1 funcref)
    (func $f (result i32) (i32.const 42))
    (elem (i32.const 0) $f)
    (func $h unreachable)
    (start $h))
  "unreachable")
(assert_unlinkable (module (import "Mt" "missing" (func))) "unknown import")
(assert_return (invoke $Mt "call") (i32.const 42))
)wast");
}

TEST(SpecWastTest, SourceText) {
  // Test the text of a script.
  //
  //   1.  The source must be valid UTF-8.
  //   2.  The text between the commands follows the lexical rules of WAT.
  //   3.  The first form is a command or a module field.
  //   4.  A name and a message are UTF-8 strings.

  // The source of a script must be valid UTF-8, also in a comment outside a
  // module. An escape in a binary string can give any byte.
  EXPECT_NONFATAL_FAILURE(
      runWastScript("wasmedgeWastRawByte", ";; \xFF\n(module)\n"),
      "Failed to parse WAST");
  runWastScript("wasmedgeWastEscapedByte",
                R"wast((module binary "\00asm\01\00\00\00" "\00\03\01a\ff")
)wast");

  // The text between the commands follows the lexical rules of WAT (form feed,
  // annotation ids, adjacent strings). The text of a quoted module is a string.
  EXPECT_NONFATAL_FAILURE(
      runWastScript("wasmedgeWastFormFeed", "(module (func))\f(module)\n"),
      "Failed to parse WAST");
  EXPECT_NONFATAL_FAILURE(
      runWastScript("wasmedgeWastEmptyAnnotation", "(module)\n(@)\n(module)\n"),
      "Failed to parse WAST");
  EXPECT_NONFATAL_FAILURE(runWastScript("wasmedgeWastEmptyQuotedAnnotation",
                                        "(module)\n(@\"\" x)\n(module)\n"),
                          "Failed to parse WAST");
  EXPECT_NONFATAL_FAILURE(runWastScript("wasmedgeWastAdjacentStrings",
                                        "(module quote \"(mod\"\"ule)\")\n"),
                          "Failed to parse WAST");
  runWastScript("wasmedgeWastSpacedStrings",
                "(module quote \"(mod\" \"ule)\")\n");
  runWastScript(
      "wasmedgeWastLexicalSeparators",
      "(module)\t(@a \"s\" (@b))\r\n(module)\n"
      "(assert_malformed (module quote \"(@)\") \"empty annotation id\")\n");

  // A script that starts with a module field is one module in the bare form.
  // Any other first form is a command, so an unknown one fails the script.
  runWastScript("wasmedgeWastBareModule",
                "(func (export \"f\"))\n(memory 1)\n");
  EXPECT_NONFATAL_FAILURE(
      runWastScript("wasmedgeWastUnknownCommand", "(typo (func))\n"),
      "Failed to parse WAST");

  // The name of a register or of an action and the message of an assertion
  // are UTF-8 strings. The strings of a binary module take any byte.
  {
    const std::pair<const char *, const char *> Bad[] = {
        {"wasmedgeWastRegisterNameUtf8", R"((register "\ff"))"},
        {"wasmedgeWastInvokeNameUtf8", R"((invoke "\ff"))"},
        {"wasmedgeWastGetNameUtf8", R"((get "\c0\80"))"},
        {"wasmedgeWastMessageUtf8",
         R"((assert_trap (invoke "f") "\ed\a0\80"))"},
    };
    for (const auto &[Name, Command] : Bad) {
      EXPECT_NONFATAL_FAILURE(
          runWastScript(Name, std::string("(module (func (export \"f\")))\n") +
                                  Command + "\n"),
          "Failed to parse WAST");
    }
  }
}

TEST(SpecWastTest, Result) {
  // Test the results of assert_return.
  //
  //   1.  The NaN patterns.
  //   2.  A bare (ref) result.
  //   3.  The reference kind of a result.
  //   4.  ref.null operands and extra operands.
  //   5.  A pattern of a result is no argument.
  //   6.  The number of a host reference.
  //   7.  A null global that another module exports again.

  // nan:canonical takes the canonical bits with either sign, and nan:arithmetic
  // any quiet NaN but no signaling one. Vector lanes follow the same rules.
  {
    const std::string Module = R"wast((module
  (func (export "f32") (param i32) (result f32) (f32.reinterpret_i32 (local.get 0)))
  (func (export "f64") (param i64) (result f64) (f64.reinterpret_i64 (local.get 0)))
  (func (export "v32") (param i32) (result v128)
    (i32x4.splat (local.get 0)))
  (func (export "v64") (param i64) (result v128)
    (i64x2.splat (local.get 0))))
)wast";
    runWastScript("wasmedgeWastNaNPatterns", Module + R"wast(
(assert_return (invoke "f32" (i32.const 0x7fc00000)) (f32.const nan:canonical))
(assert_return (invoke "f32" (i32.const 0xffc00000)) (f32.const nan:canonical))
(assert_return (invoke "f32" (i32.const 0x7fc00000)) (f32.const nan:arithmetic))
(assert_return (invoke "f32" (i32.const 0xffc00001)) (f32.const nan:arithmetic))
(assert_return (invoke "f64" (i64.const 0x7ff8000000000000)) (f64.const nan:canonical))
(assert_return (invoke "f64" (i64.const 0x7ff8000000000001)) (f64.const nan:arithmetic))
(assert_return (invoke "v32" (i32.const 0x7fc00001))
  (v128.const f32x4 nan:arithmetic nan:arithmetic nan:arithmetic nan:arithmetic))
(assert_return (invoke "v64" (i64.const 0x7ff8000000000000))
  (v128.const f64x2 nan:canonical nan:canonical))
)wast");
    const std::pair<const char *, const char *> Bad[] = {
        {"wasmedgeWastNaNSignalingF32",
         R"((assert_return (invoke "f32" (i32.const 0x7f800001)) (f32.const nan:arithmetic)))"},
        {"wasmedgeWastNaNPayloadF32",
         R"((assert_return (invoke "f32" (i32.const 0x7fc00001)) (f32.const nan:canonical)))"},
        {"wasmedgeWastNaNSignalingF64",
         R"((assert_return (invoke "f64" (i64.const 0x7ff0000000000001)) (f64.const nan:arithmetic)))"},
        {"wasmedgeWastNaNPayloadF64",
         R"((assert_return (invoke "f64" (i64.const 0x7ff8000000000001)) (f64.const nan:canonical)))"},
        {"wasmedgeWastNaNSignalingF32x4",
         R"((assert_return (invoke "v32" (i32.const 0x7f800001)) (v128.const f32x4 nan:arithmetic nan:arithmetic nan:arithmetic nan:arithmetic)))"},
        {"wasmedgeWastNaNPayloadF64x2",
         R"((assert_return (invoke "v64" (i64.const 0x7ff8000000000001)) (v128.const f64x2 nan:canonical nan:canonical)))"},
    };
    for (const auto &[Name, Command] : Bad) {
      EXPECT_NONFATAL_FAILURE(runWastScript(Name, Module + Command + "\n"),
                              "assert_return mismatch");
    }
  }

  // A bare (ref) matches a reference of the any hierarchy that is not null. A
  // function or an external reference does not match it.
  runWastScript("wasmedgeWastBareRef",
                R"wast((module
  (type $s (struct))
  (func $f)
  (elem declare func $f)
  (func (export "i31") (result anyref) (ref.i31 (i32.const 1)))
  (func (export "struct") (result (ref $s)) (struct.new $s))
  (func (export "func") (result funcref) (ref.func $f))
  (func (export "extern") (param externref) (result externref) (local.get 0)))
(assert_return (invoke "i31") (ref))
(assert_return (invoke "struct") (ref))
(assert_return (invoke "func") (either (ref) (ref.func)))
(assert_return (invoke "extern" (ref.extern 1)) (either (ref) (ref.extern)))
)wast");
  EXPECT_NONFATAL_FAILURE(
      runWastScript("wasmedgeWastBareRefFunc",
                    R"wast((module (func $f) (elem declare func $f)
  (func (export "f") (result funcref) (ref.func $f)))
(assert_return (invoke "f") (ref))
)wast"),
      "assert_return mismatch");
  EXPECT_NONFATAL_FAILURE(
      runWastScript("wasmedgeWastBareRefTypedFunc",
                    R"wast((module (type $t (func)) (func $f (type $t))
  (elem declare func $f)
  (func (export "f") (result (ref $t)) (ref.func $f)))
(assert_return (invoke "f") (ref))
)wast"),
      "assert_return mismatch");
  EXPECT_NONFATAL_FAILURE(runWastScript("wasmedgeWastBareRefExtern",
                                        R"wast((module
  (func (export "f") (param externref) (result externref) (local.get 0)))
(assert_return (invoke "f" (ref.extern 1)) (ref))
)wast"),
                          "assert_return mismatch");

  // A reference result matches by the hierarchy and the runtime heap type of
  // the value, not by the declared type. A null matches its own hierarchy only.
  {
    const std::string Module = R"wast((module
  (type $s (struct))
  (type $a (array i8))
  (type $t (func))
  (func $f (type $t))
  (elem declare func $f)
  (global (export "struct") (ref $s) (struct.new $s))
  (global (export "array") (ref $a) (array.new_default $a (i32.const 1)))
  (global (export "func") (ref $t) (ref.func $f))
  (global (export "null-struct") (ref null $s) (ref.null $s))
  (global (export "null-func") (ref null $t) (ref.null $t))
  (func (export "make-struct") (result (ref $s)) (struct.new $s))
  (func (export "make-func") (result (ref $t)) (ref.func $f))
  (func (export "make-i31") (result anyref) (ref.i31 (i32.const 1))))
)wast";
    runWastScript("wasmedgeWastRefKind", Module + R"wast(
(assert_return (get "struct") (ref.struct))
(assert_return (get "struct") (ref.eq))
(assert_return (get "struct") (ref))
(assert_return (get "array") (ref.array))
(assert_return (get "func") (ref.func))
(assert_return (get "null-struct") (ref.null any))
(assert_return (get "null-struct") (ref.null struct))
(assert_return (get "null-func") (ref.null func))
(assert_return (invoke "make-struct") (ref.struct))
(assert_return (invoke "make-func") (ref.func))
(assert_return (invoke "make-i31") (ref.i31))
)wast");
    const std::pair<const char *, const char *> Bad[] = {
        {"wasmedgeWastRefKindStructAsFunc",
         R"((assert_return (get "struct") (ref.func)))"},
        {"wasmedgeWastRefKindStructAsArray",
         R"((assert_return (get "struct") (ref.array)))"},
        {"wasmedgeWastRefKindFuncAsStruct",
         R"((assert_return (get "func") (ref.struct)))"},
        {"wasmedgeWastRefKindInvokeStructAsFunc",
         R"((assert_return (invoke "make-struct") (ref.func)))"},
        {"wasmedgeWastRefKindInvokeFuncAsStruct",
         R"((assert_return (invoke "make-func") (ref.struct)))"},
        {"wasmedgeWastRefKindI31AsStruct",
         R"((assert_return (invoke "make-i31") (ref.struct)))"},
        {"wasmedgeWastRefKindNullFuncAsAny",
         R"((assert_return (get "null-func") (ref.null any)))"},
        {"wasmedgeWastRefKindNullStructAsFunc",
         R"((assert_return (get "null-struct") (ref.null func)))"},
        {"wasmedgeWastRefKindNullStructAsExtern",
         R"((assert_return (get "null-struct") (ref.null extern)))"},
    };
    for (const auto &[Name, Command] : Bad) {
      EXPECT_NONFATAL_FAILURE(runWastScript(Name, Module + Command + "\n"),
                              "assert_return mismatch");
    }
  }

  // A ref.null argument needs an abstract heap type, and a bare ref.null is
  // only a result. An indexed heap type or an extra operand fails the script.
  {
    runWastScript("wasmedgeWastRefNull",
                  R"wast((module
  (func (export "f") (param funcref) (result funcref) (local.get 0)))
(assert_return (invoke "f" (ref.null func)) (ref.null))
(assert_return (invoke "f" (ref.null func)) (ref.null func))
)wast");
    const std::pair<const char *, const char *> Bad[] = {
        {"wasmedgeWastRefNullArg", R"((invoke "f" (ref.null)))"},
        {"wasmedgeWastRefNullIndexArg", R"((invoke "f" (ref.null 0)))"},
        {"wasmedgeWastRefNullIdArg", R"((invoke "f" (ref.null $t)))"},
        {"wasmedgeWastRefNullIndexResult",
         R"((assert_return (invoke "f" (ref.null func)) (ref.null 0)))"},
        {"wasmedgeWastRefNullExtraResult",
         R"((assert_return (invoke "f" (ref.null func)) (ref.null func 0)))"},
        {"wasmedgeWastRefFuncExtraResult",
         R"((assert_return (invoke "f" (ref.null func)) (ref.func ignored)))"},
        {"wasmedgeWastRefStructExtraResult",
         R"((assert_return (invoke "f" (ref.null func)) (ref.struct 0)))"},
        {"wasmedgeWastRefExtraResult",
         R"((assert_return (invoke "f" (ref.null func)) (ref 0)))"},
    };
    for (const auto &[Name, Command] : Bad) {
      EXPECT_NONFATAL_FAILURE(
          runWastScript(
              Name, std::string("(module (func (export \"f\") (param funcref) "
                                "(result funcref) (local.get 0)))\n") +
                        Command + "\n"),
          "Failed to parse WAST");
    }
  }

  // An argument is a value: a NaN pattern, a reference kind, and a host
  // reference with no number are only expected results, and fail the script.
  {
    const std::pair<const char *, const char *> Bad[] = {
        {"wasmedgeWastNaNArg", R"((invoke "f" (f32.const nan:canonical)))"},
        {"wasmedgeWastNaNLaneArg",
         R"((invoke "f" (v128.const f32x4 nan:arithmetic 0 0 0)))"},
        {"wasmedgeWastRefArg", R"((invoke "f" (ref)))"},
        {"wasmedgeWastRefStructArg", R"((invoke "f" (ref.struct)))"},
        {"wasmedgeWastRefFuncArg", R"((invoke "f" (ref.func)))"},
        {"wasmedgeWastRefExternArg", R"((invoke "f" (ref.extern)))"},
    };
    for (const auto &[Name, Command] : Bad) {
      EXPECT_NONFATAL_FAILURE(
          runWastScript(Name, std::string("(module (func (export \"f\")))\n") +
                                  Command + "\n"),
          "Failed to parse WAST");
    }
  }

  // A host reference has a number with no sign. Only ref.extern is also a
  // result with no number.
  {
    const std::pair<const char *, const char *> Bad[] = {
        {"wasmedgeWastRefExternSigned", R"((invoke "f" (ref.extern +1)))"},
        {"wasmedgeWastRefExternNegative", R"((invoke "f" (ref.extern -1)))"},
        {"wasmedgeWastRefHostSigned", R"((invoke "f" (ref.host +1)))"},
        {"wasmedgeWastRefHostNoNumber",
         R"((assert_return (invoke "f") (ref.host)))"},
        {"wasmedgeWastRefExternSignedResult",
         R"((assert_return (invoke "f") (ref.extern +1)))"},
    };
    for (const auto &[Name, Command] : Bad) {
      EXPECT_NONFATAL_FAILURE(
          runWastScript(Name, std::string("(module (func (export \"f\")))\n") +
                                  Command + "\n"),
          "Failed to parse WAST");
    }
  }

  // A null global with a type index has the type of the module that defines
  // it, also when a module with fewer types exports it again.
  runWastScript("wasmedgeWastReexportedNullGlobal",
                R"wast((module $A
  (type (func))
  (type (func (param i32)))
  (type $s (struct))
  (global (export "g") (ref null $s) (ref.null $s)))
(register "A" $A)
(module $B
  (type $s (struct))
  (import "A" "g" (global (ref null $s)))
  (export "g" (global 0)))
(assert_return (get $B "g") (ref.null struct))
(assert_return (get $B "g") (ref.null))
)wast");
}

// A text fixture that the harness cannot read is an error of the fixture. A
// fixture of zero bytes that is present is an empty module.
TEST(SpecWastTest, JsonTextFixtureFiles) {
  ScratchDir Scratch("wasmedgeJsonFixtures");
  ASSERT_FALSE(Scratch.path().empty());
  const auto &Dir = Scratch.path();
  const auto Present = Dir / "present.json";
  const auto Missing = Dir / "missing.json";
  const auto Commented = Dir / "commented.json";
  const auto TextBytes = Dir / "text-bytes.json";
  const auto MissingMalformed = Dir / "missing-malformed.json";
  const auto Utf8Name = Dir / "utf8-name.json";
  static WasmEdge::Configure Conf;
  const auto WriteFile = [](const std::filesystem::path &Path,
                            std::string_view Bytes) {
    std::ofstream Fout(Path, std::ios::out | std::ios::binary);
    Fout << Bytes;
    return static_cast<bool>(Fout);
  };
  ASSERT_TRUE(WriteFile(Dir / "empty.wat", ""));
  ASSERT_TRUE(WriteFile(Dir / "commented.wat", ";; text\n(module)\n"));
  ASSERT_TRUE(WriteFile(Dir / "text.wasm", "(module)"));
  ASSERT_TRUE(WriteFile(Dir / u8path("\xC3\xA9t\xC3\xA9.wat"), "(module)"));
  const auto WriteScript = [](const std::filesystem::path &Path,
                              std::string_view Command) {
    std::ofstream Fout(Path, std::ios::out | std::ios::binary);
    Fout << R"({"source_filename": "fixture.wast", "commands": [)" << Command
         << "]}";
  };
  WriteScript(Present, R"({"type": "module", "line": 1, )"
                       R"("filename": "empty.wat", "module_type": "text"})");
  WriteScript(Missing, R"({"type": "module", "line": 1, )"
                       R"("filename": "missing.wat", "module_type": "text"})");
  WriteScript(Commented,
              R"({"type": "module", "line": 1, )"
              R"("filename": "commented.wat", "module_type": "text"})");
  WriteScript(TextBytes, R"({"type": "assert_malformed", "line": 1, )"
                         R"("filename": "text.wasm", "module_type": "binary", )"
                         R"("text": "magic header not detected"})");
  WriteScript(Utf8Name, R"({"type": "module", "line": 1, )"
                        "\"filename\": \"\xC3\xA9t\xC3\xA9.wat\", "
                        R"("module_type": "text"})");
  WriteScript(MissingMalformed,
              R"({"type": "assert_malformed", "line": 1, )"
              R"("filename": "missing.wasm", "module_type": "binary", )"
              R"("text": ""})");
  Conf.setEnableWAT(true);
  setVMCallbacks(T, Conf);
  T.runFile(Present, Conf);
  EXPECT_NONFATAL_FAILURE(T.runFile(Missing, Conf), "invalid path");
  T.runFile(Commented, Conf);
  T.runFile(TextBytes, Conf);
  T.runFile(Utf8Name, Conf);
  EXPECT_NONFATAL_FAILURE(T.runFile(MissingMalformed, Conf),
                          "cannot read its module fixture");
}

} // namespace
