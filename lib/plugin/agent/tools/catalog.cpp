// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "tools/catalog.h"

#include "common/spdlog.h"
#include "core/inference.h"
#include "core/text.h"
#include "core/tooltypes.h"
#include "executor/component/executor.h"
#include "runtime/component/callingframe.h"
#include "runtime/component/hostfunc.h"
#include "tools/docs.h"
#include "tools/store.h"
#include "wit/types.h"
#include "wit/witjson.h"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

using namespace std::literals;

namespace WasmEdge {
namespace Agent {

namespace {

constexpr std::string_view ToolsPrefix = "cosmonic:agent/tools@"sv;

/// The type of `list` of a tool provider. The catalog never calls it.
class ListShape : public Runtime::Component::HostFunction<ListShape> {
public:
  ListShape() noexcept : Runtime::Component::HostFunction<ListShape>(true) {}
  Expect<Expected<std::vector<OfferedTool>, ListError>>
  body(Runtime::Component::CallingFrame &) {
    return Unexpect(ErrCode::Value::HostFuncError);
  }
};

/// The type of `call` of a tool provider. The catalog never calls it.
class CallShape : public Runtime::Component::HostFunction<CallShape> {
public:
  static constexpr const char *ParamNames[] = {"request"};
  CallShape() noexcept : Runtime::Component::HostFunction<CallShape>(true) {}
  Expect<Expected<ToolResponse, CallError>>
  body(Runtime::Component::CallingFrame &, ToolCall) {
    return Unexpect(ErrCode::Value::HostFuncError);
  }
};

/// The functions whose types the exports of a tool provider must have.
class ProviderShapes : public Runtime::Instance::ComponentInstance {
public:
  ProviderShapes() : ComponentInstance("cosmonic:agent tool shapes") {
    addHostFunc("list", std::make_unique<ListShape>());
    addHostFunc("call", std::make_unique<CallShape>());
  }
};

/// True for an export that is not offered as a typed tool: a root function,
/// a function of a wasi: or cosmonic:agent/ interface, or a resource function.
bool hiddenExport(std::string_view Name) noexcept {
  const auto Hash = Name.find('#');
  if (Hash == std::string_view::npos) {
    return true;
  }
  const auto Iface = Name.substr(0, Hash);
  return Iface.substr(0, 5) == "wasi:"sv ||
         Iface.substr(0, 15) == "cosmonic:agent/"sv ||
         Name.substr(Hash + 1, 1) == "["sv;
}

bool reservedName(std::string_view Name) noexcept {
  return Name == "find_tools"sv || Name == "load_tools"sv;
}

/// Leaves out the functions of Tool whose name, as NameOf gives it, is
/// reserved.
template <typename F> void dropReserved(LoadedTool &Tool, F NameOf) {
  auto &Funcs = Tool.Functions;
  Funcs.erase(std::remove_if(Funcs.begin(), Funcs.end(),
                             [&Tool, &NameOf](const TypedFunction &Func) {
                               if (!reservedName(NameOf(Func))) {
                                 return false;
                               }
                               spdlog::debug("{}: {} is not offered: the "
                                             "name is reserved"sv,
                                             sanitize(Tool.Spec.Path),
                                             sanitize(Func.Export));
                               return true;
                             }),
              Funcs.end());
}

std::optional<std::vector<uint8_t>> readFile(const std::string &Path) {
  std::ifstream In(Path, std::ios::binary);
  if (!In) {
    return std::nullopt;
  }
  std::vector<uint8_t> Bytes((std::istreambuf_iterator<char>(In)),
                             std::istreambuf_iterator<char>());
  if (In.bad()) {
    return std::nullopt;
  }
  return Bytes;
}

/// temperature of example:units/temperature@0.1.0.
std::string bareInterface(std::string_view Name) {
  if (const auto Slash = Name.find('/'); Slash != std::string_view::npos) {
    Name.remove_prefix(Slash + 1);
  }
  return std::string(Name.substr(0, Name.find('@')));
}

std::string snakeCase(std::string_view Name) {
  std::string Out(Name);
  std::replace(Out.begin(), Out.end(), '-', '_');
  return Out;
}

/// True when a paragraph of Doc starts with `Freeform:`.
bool hasFreeformParagraph(std::string_view Doc) {
  constexpr std::string_view Marker = "Freeform:"sv;
  for (size_t Start = 0; Start < Doc.size();) {
    const auto Text = Doc.find_first_not_of(" \t"sv, Start);
    if (Text != std::string_view::npos &&
        Doc.compare(Text, Marker.size(), Marker) == 0) {
      return true;
    }
    const auto Break = Doc.find("\n\n"sv, Start);
    if (Break == std::string_view::npos) {
      break;
    }
    Start = Doc.find_first_not_of('\n', Break);
    if (Start == std::string_view::npos) {
      break;
    }
  }
  return false;
}

/// The item docs of every interface of the package by sorted label list. Two
/// docs types with the same labels give neither.
std::map<std::vector<std::string>, std::map<std::string, std::string>>
itemDocs(const PackageDocs &Docs) {
  std::map<std::vector<std::string>, std::map<std::string, std::string>> Items;
  std::set<std::vector<std::string>> Ambiguous;
  for (const auto &Iface : Docs.Interfaces) {
    for (const auto &[Name, Type] : Iface.second.Types) {
      if (Type.Items.empty()) {
        continue;
      }
      std::vector<std::string> Key;
      for (const auto &Item : Type.Items) {
        Key.push_back(Item.first);
      }
      if (!Items.emplace(Key, Type.Items).second) {
        Ambiguous.insert(std::move(Key));
      }
    }
  }
  for (const auto &Key : Ambiguous) {
    Items.erase(Key);
  }
  return Items;
}

/// True when every interface and function that Docs names is exported.
bool docsMatch(const PackageDocs &Docs,
               const std::map<std::string, std::set<std::string>> &Exported) {
  for (const auto &[Name, Iface] : Docs.Interfaces) {
    const auto Funcs = Exported.find(Name);
    if (Funcs == Exported.end()) {
      return false;
    }
    for (const auto &Func : Iface.Funcs) {
      if (Funcs->second.count(Func.first) == 0) {
        return false;
      }
    }
  }
  return true;
}

} // namespace

cxx20::expected<LoadedTool, std::string> loadTool(const ToolSpec &Spec,
                                                  const StartWatch &Watch) {
  const std::string Path = sanitize(Spec.Path);
  LoadedTool Tool;
  Tool.Spec = Spec;
  if (auto Bytes = readFile(Spec.Path)) {
    Tool.Bytes = std::move(*Bytes);
  } else {
    return cxx20::unexpected(fmt::format("cannot read {}"sv, Path));
  }
  std::optional<PackageDocs> Docs;
  if (Spec.Docs) {
    const std::string DocsPath = sanitize(*Spec.Docs);
    auto Bytes = readFile(*Spec.Docs);
    if (!Bytes) {
      return cxx20::unexpected(fmt::format("cannot read {}"sv, DocsPath));
    }
    auto Read = readPackageDocs(*Bytes);
    if (!Read) {
      return cxx20::unexpected(
          fmt::format("{}: {}"sv, DocsPath, sanitize(Read.error())));
    }
    Docs = std::move(*Read);
  }

  auto Store = ToolStore::create(Spec, Tool.Bytes);
  if (!Store) {
    return cxx20::unexpected(std::move(Store.error()));
  }
  if (Watch) {
    Watch(Store->get());
  }
  auto Started = (*Store)->instantiate();
  if (Watch) {
    Watch(nullptr);
  }
  if (!Started) {
    return cxx20::unexpected(std::move(Started.error()));
  }
  auto &VM = (*Store)->vm();
  const auto *Active = VM.getActiveComponent();
  std::map<std::string, std::set<std::string>> Exported;
  std::set<std::string> Names;
  for (const auto &Entry : VM.getFunctionList()) {
    const std::string &Name = Entry.first;
    Names.insert(Name);
    const auto Hash = Name.find('#');
    const std::string_view Iface = Hash == std::string::npos
                                       ? ""sv
                                       : std::string_view(Name).substr(0, Hash);
    if (Iface.substr(0, ToolsPrefix.size()) == ToolsPrefix) {
      const auto Version = Iface.substr(ToolsPrefix.size());
      if (Version.substr(0, 4) == "0.4."sv) {
        Tool.Case = LoadedTool::Kind::Provider04;
      } else if (Version.substr(0, 4) == "0.5."sv) {
        Tool.Case = LoadedTool::Kind::Provider05;
      } else {
        return cxx20::unexpected(
            fmt::format("{} exports {}, and this host serves cosmonic:agent "
                        "0.4 and 0.5"sv,
                        Path, sanitize(Iface)));
      }
      Tool.ListExport = std::string(Iface) + "#list";
      Tool.CallExport = std::string(Iface) + "#call";
      continue;
    }
    if (hiddenExport(Name)) {
      spdlog::debug("{}: {} is not offered"sv, Path, sanitize(Name));
      continue;
    }
    const std::string Function =
        Hash == std::string::npos ? Name : Name.substr(Hash + 1);
    const std::string Bare = bareInterface(Iface);
    Exported[Bare].insert(Function);
    const auto *Func =
        Active != nullptr ? Active->findExportedFunction(Name) : nullptr;
    if (Func == nullptr) {
      continue;
    }
    TypedFunction Typed;
    Typed.Export = Name;
    Typed.Interface = Bare;
    Typed.Function = Function;
    Typed.Shape = shapeOf(*Func);
    if (auto Why = unsupportedPart(Typed.Shape)) {
      spdlog::debug("{}: {} is not offered: {}"sv, Path, sanitize(Name),
                    sanitize(*Why));
      continue;
    }
    Tool.Functions.push_back(std::move(Typed));
  }

  if (Active != nullptr) {
    Active->getComponentInstanceExports([&Exported](const auto &Exports) {
      for (const auto &Export : Exports) {
        Exported[bareInterface(Export.first)];
      }
    });
  }

  if (Tool.Case != LoadedTool::Kind::Typed) {
    Tool.Functions.clear();
    if (Names.count(Tool.ListExport) == 0 ||
        Names.count(Tool.CallExport) == 0) {
      return cxx20::unexpected(fmt::format(
          "{} exports {} without list and call"sv, Path,
          sanitize(Tool.ListExport.substr(0, Tool.ListExport.size() - 5))));
    }
    ProviderShapes Shapes;
    const auto Shaped = [&](const std::string &Export, std::string_view Want) {
      const auto *Got =
          Active != nullptr ? Active->findExportedFunction(Export) : nullptr;
      const auto *Shape = Shapes.findFunction(Want);
      if (Got == nullptr || Shape == nullptr) {
        return false;
      }
      auto Same = VM.getExecutor().matchFunctionTypes(*Shape, *Got);
      return Same && *Same;
    };
    const auto Line =
        Tool.Case == LoadedTool::Kind::Provider04 ? "0.4"sv : "0.5"sv;
    for (const auto &[Export, Want] : {std::pair{&Tool.ListExport, "list"sv},
                                       std::pair{&Tool.CallExport, "call"sv}}) {
      if (!Shaped(*Export, Want)) {
        return cxx20::unexpected(
            fmt::format("{} exports {}, but its shape does not match "
                        "cosmonic:agent {}"sv,
                        Path, sanitize(*Export), Line));
      }
    }
    return Tool;
  }

  if (Docs && !docsMatch(*Docs, Exported)) {
    spdlog::warn("{}: the docs name an interface or a function that the tool "
                 "does not export, so its tools have no descriptions"sv,
                 Path);
    Docs.reset();
  }
  const auto Items = Docs ? itemDocs(*Docs)
                          : std::map<std::vector<std::string>,
                                     std::map<std::string, std::string>>{};
  for (auto &Typed : Tool.Functions) {
    ShapeDocs Shaped;
    Shaped.Items = Items;
    if (Docs) {
      if (const auto It = Docs->Interfaces.find(Typed.Interface);
          It != Docs->Interfaces.end()) {
        if (const auto Func = It->second.Funcs.find(Typed.Function);
            Func != It->second.Funcs.end()) {
          Shaped.Function = Func->second;
        }
      }
    }
    Typed.Def.Description = Shaped.Function.value_or(""s);
    Typed.Freeform =
        Shaped.Function && Typed.Shape.Params.size() == 1 &&
        Typed.Shape.Params[0].second.Case == WitShape::Kind::String &&
        hasFreeformParagraph(*Shaped.Function);
    if (Typed.Freeform) {
      Typed.Def.Input = ToolDef::InputKind::Text;
    } else {
      Typed.Def.Input = ToolDef::InputKind::JsonSchema;
      Typed.Def.Schema = inputSchema(Typed.Shape, Shaped);
    }
  }
  return Tool;
}

cxx20::expected<void, std::string> nameTools(std::vector<LoadedTool> &Tools) {
  std::map<std::string, size_t> Counts;
  for (auto &Tool : Tools) {
    dropReserved(Tool, [](const TypedFunction &Func) {
      return snakeCase(Func.Function);
    });
    for (const auto &Func : Tool.Functions) {
      ++Counts[snakeCase(Func.Function)];
    }
  }
  std::map<std::string, size_t> Final;
  for (auto &Tool : Tools) {
    for (auto &Func : Tool.Functions) {
      std::string Name = snakeCase(Func.Function);
      if (Counts[Name] > 1 && !Func.Interface.empty()) {
        Name = snakeCase(Func.Interface) + "_" + Name;
      }
      Func.Def.Name = std::move(Name);
    }
    dropReserved(Tool, [](const TypedFunction &Func) { return Func.Def.Name; });
    for (const auto &Func : Tool.Functions) {
      ++Final[Func.Def.Name];
    }
  }
  for (const auto &[Name, Count] : Final) {
    if (Count > 1) {
      return cxx20::unexpected(
          fmt::format("two tools are named {}"sv, sanitize(Name)));
    }
  }
  return {};
}

} // namespace Agent
} // namespace WasmEdge
