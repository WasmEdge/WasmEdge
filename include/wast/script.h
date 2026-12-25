// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/wast/script.h - WAST script definitions ------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// The commands, the actions, and the expected results of a WebAssembly
/// script (.wast).
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/types.h"
#include "wat/lexical.h"

#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace WAST {

/// Make the opaque host reference that a spec test names by a number. Each
/// number has one host object for the rest of the process, so no number
/// becomes a pointer and reference 0 is not null. The result is empty if the
/// heap cannot box the object.
inline std::optional<RefVariant> tryMakeHostRef(uint64_t Val) {
  static std::mutex Mutex;
  static std::unordered_map<uint64_t, std::unique_ptr<uint64_t>> Objects;
  std::unique_lock Lock(Mutex);
  auto &Object = Objects[Val];
  if (!Object) {
    Object = std::make_unique<uint64_t>(Val);
  }
  auto Ref = RefVariant::tryMakeExtern(Object.get());
  if (!Ref) {
    return std::nullopt;
  }
  return *Ref;
}

/// Make the host reference of tryMakeHostRef. The process aborts if the heap
/// cannot box the object, so a test never compares a null in place of the
/// reference.
inline RefVariant makeHostRef(uint64_t Val) {
  if (auto Ref = tryMakeHostRef(Val)) {
    return *Ref;
  }
  std::fprintf(stderr, "cannot box the host reference %" PRIu64 "\n", Val);
  std::abort();
}

struct Result {
  ValVariant Value;
  ValType Type;

  enum class NaNPattern { None, Canonical, Arithmetic };
  NaNPattern NaN = NaNPattern::None;

  /// This is an opaque reference, such as ref.func or ref.extern. It matches
  /// every reference of the type that is not null.
  bool OpaqueRef = false;

  /// This is a bare (ref.null) with no heap type. It matches every null
  /// reference.
  bool AnyNullRef = false;

  /// This is a bare (ref). It matches every reference of the any hierarchy
  /// that is not null.
  bool AnyNonNullRef = false;

  /// This is the V128 lane shape, for example "f32x4". It is empty for a value
  /// that is not a V128.
  std::string V128Shape;
  /// This holds the NaN pattern of each lane. It is empty if there is no such
  /// pattern.
  std::vector<NaNPattern> V128LaneNaN;
};

struct ResultOrEither {
  /// A size of 1 gives a normal result. A size of 2 or more gives an either
  /// result.
  std::vector<Result> Alternatives;
};

/// This is a component value of a script. It keeps the names of its fields,
/// cases, and flags, because the type of the function places them.
struct ComponentConst {
  /// This is the kind of the value, such as "u32", "record", or "option".
  std::string Type;
  /// This is the text of a scalar ("true" or "false" for a bool), the case of
  /// a variant or of an enum, or "Ok" or "Err" for a result.
  std::string Text;
  /// These are the names of the fields of a record, in the order of Items, or
  /// the names of the flags that are set.
  std::vector<std::string> Names;
  /// These are the elements, the fields, or the payload of the value.
  std::vector<ComponentConst> Items;
};

enum class ActionType { Invoke, Get };

struct Action {
  ActionType Type;
  std::optional<std::string_view> ModuleName;
  std::string FieldName;
  std::vector<ValVariant> Args;
  std::vector<ValType> ArgTypes;
  /// The V128 lane shape of each argument, and an empty one for the others.
  std::vector<std::string> ArgShapes;
  /// These are the arguments of an action in a component-model script.
  std::vector<ComponentConst> CompArgs;
};

enum class ModuleType {
  TextFile,   // ModuleSource is a file path from the JSON.
  BinaryFile, // ModuleSource is a file path to a .wasm file from the JSON.
  Text,       // ModuleSource is WAT source that is ready.
  Binary,     // ModuleSource is binary bytes that are ready.
};

enum class CommandType {
  Module,
  ModuleDefinition,
  ModuleInstance,
  Register,
  Action,
  AssertReturn,
  AssertTrap,
  AssertExhaustion,
  AssertInvalid,
  AssertMalformed,
  AssertUnlinkable,
  AssertUninstantiable,
  AssertException,
  Thread,
  Wait,
};

struct ScriptCommand {
  CommandType Type;
  uint32_t Line = 0; // The first line is line 1.

  ModuleType ModType = ModuleType::Text;
  std::string_view ModuleSource;
  /// The text of ModuleSource comes from the strings of a quoted module.
  bool IsQuoted = false;
  /// The places of the parts of a text ModuleSource in the script, in the order
  /// of their offsets. A binary module and the source of a file have none.
  std::vector<WAT::TextPlace> ModulePlaces;
  std::optional<std::string_view> ModuleName;
  /// This is the definition name of a ModuleInstance, such as $M.
  std::optional<std::string_view> DefinitionName;
  /// The assertion takes a (module instance ...) in place of a module, and
  /// instantiates the definition DefinitionName, or the latest one if unnamed.
  bool InstanceOperand = false;

  std::string_view RegisterName;

  std::optional<Action> Act;

  std::vector<ResultOrEither> Expected;
  /// These are the expected values in a component-model script.
  std::vector<ComponentConst> CompExpected;

  std::string_view ExpectedMessage;

  /// A Thread command runs these sub-commands in the thread.
  std::vector<ScriptCommand> SubCommands;
  /// A Thread command shares the modules with these names.
  std::vector<std::string> SharedModules;
  /// A Thread command names its thread with this identifier, and a Wait
  /// command waits for the thread with this identifier.
  std::optional<std::string_view> ThreadName;
};

struct Script {
  /// The WAST source, which the commands hold views into. A unique_ptr keeps
  /// its address in a move, and a short std::string would move its bytes.
  std::unique_ptr<std::string> Source;
  std::vector<ScriptCommand> Commands;
  std::deque<std::string> OwnedStrings;

  Script() = default;
  Script(Script &&) = default;
  Script &operator=(Script &&) = default;
  /// A copy is not permitted. The Commands and OwnedStrings string_views of the
  /// copy point into the Source and OwnedStrings buffers of the original.
  Script(const Script &) = delete;
  Script &operator=(const Script &) = delete;
};

} // namespace WAST
} // namespace WasmEdge
