// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "common/types.h"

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
namespace Wast {

/// Make the opaque host reference that a spec test names by a number. Each
/// number has one host object for the rest of the process, so no number
/// becomes a pointer and reference 0 is not null. The result is empty if the
/// heap cannot box the object.
inline std::optional<RefVariant> tryMakeHostRef(TypeCode Code, uint64_t Val) {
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
  return RefVariant(Code, *Ref);
}

/// Make the host reference of tryMakeHostRef. The process aborts if the heap
/// cannot box the object, so a test never compares a null in place of the
/// reference.
inline RefVariant makeHostRef(TypeCode Code, uint64_t Val) {
  if (auto Ref = tryMakeHostRef(Code, Val)) {
    return *Ref;
  }
  std::fprintf(stderr, "cannot box the host reference %" PRIu64 "\n", Val);
  std::abort();
}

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

enum class ActionType { Invoke, Get };

// This is a component value of a script. It keeps the names of its fields,
// cases, and flags, because the type of the function places them.
struct ComponentConst {
  // This is the kind of the value, such as "u32", "record", or "option".
  std::string Type;
  // This is the text of a scalar ("true" or "false" for a bool), the case of
  // a variant or of an enum, or "Ok" or "Err" for a result.
  std::string Text;
  // These are the names of the fields of a record, in the order of Items, or
  // the names of the flags that are set.
  std::vector<std::string> Names;
  // These are the elements, the fields, or the payload of the value.
  std::vector<ComponentConst> Items;
};

struct Action {
  ActionType Type;
  std::optional<std::string_view> ModuleName;
  std::string FieldName;
  std::vector<ValVariant> Args;
  std::vector<ValType> ArgTypes;
  // These are the arguments of an action in a component-model script.
  std::vector<ComponentConst> CompArgs;
};

struct Result {
  ValVariant Value;
  ValType Type;

  enum class NaNPattern { None, Canonical, Arithmetic };
  NaNPattern NaN = NaNPattern::None;

  // This is an opaque reference, such as ref.func or ref.extern. It matches
  // every reference of the type that is not null.
  bool OpaqueRef = false;

  // This is a bare (ref.null) with no heap type. It matches every null
  // reference.
  bool AnyNullRef = false;

  // This is a bare (ref). It matches every reference of the any hierarchy
  // that is not null.
  bool AnyNonNullRef = false;

  // This is the V128 lane shape, for example "f32x4". It is empty for a value
  // that is not a V128.
  std::string V128Shape;
  // This holds the NaN pattern of each lane. It is empty if there is no such
  // pattern.
  std::vector<NaNPattern> V128LaneNaN;
};

struct ResultOrEither {
  // A size of 1 gives a normal result. A size of 2 or more gives an either
  // result.
  std::vector<Result> Alternatives;
};

enum class ModuleType {
  TextFile,   // ModuleSource is a file path from the JSON.
  BinaryFile, // ModuleSource is a file path to a .wasm file from the JSON.
  Text,       // ModuleSource is WAT source that is ready.
  Binary,     // ModuleSource is binary bytes that are ready.
  Quote,      // ModuleSource is raw (module quote "...") text. The parser
              // changes it into Text.
};

struct ScriptCommand {
  CommandType Type;
  uint32_t Line = 0; // The first line is line 1.

  std::optional<std::string_view> ModuleName;
  // This is the definition name of a ModuleInstance, such as $M.
  std::optional<std::string_view> DefinitionName;
  // An assert_unlinkable, an assert_uninstantiable, or the module form of an
  // assert_trap can take a (module instance ...) in place of a module. The
  // assertion then instantiates the definition DefinitionName, or the latest
  // definition if it has no name.
  bool InstanceOperand = false;

  std::string_view RegisterName;

  std::optional<Action> Act;

  std::vector<ResultOrEither> Expected;
  // These are the expected values in a component-model script.
  std::vector<ComponentConst> CompExpected;

  std::string_view ExpectedMessage;

  ModuleType ModType = ModuleType::Text;
  std::string_view ModuleSource;

  // A Thread command runs these sub-commands in the thread.
  std::vector<ScriptCommand> SubCommands;
  // A Thread command shares the modules with these names.
  std::vector<std::string> SharedModules;
  // A Thread command names its thread with this identifier, and a Wait
  // command waits for the thread with this identifier.
  std::optional<std::string_view> ThreadName;
};

struct WastScript {
  // This member owns the WAST source. The ScriptCommands and the converter
  // hold string_views into it, so a unique_ptr holds it. The address of the
  // buffer then stays stable when the code moves the WastScript. A plain
  // std::string member does not give this property. A move of a short SSO
  // string moves its bytes, and every view then dangles.
  std::unique_ptr<std::string> Source;
  std::vector<ScriptCommand> Commands;
  std::deque<std::string> OwnedStrings;

  WastScript() = default;
  WastScript(WastScript &&) noexcept = default;
  WastScript &operator=(WastScript &&) noexcept = default;
  // A copy is not permitted. The Commands and OwnedStrings string_views of the
  // copy point into the Source and OwnedStrings buffers of the original.
  WastScript(const WastScript &) = delete;
  WastScript &operator=(const WastScript &) = delete;
};

} // namespace Wast
} // namespace WasmEdge
