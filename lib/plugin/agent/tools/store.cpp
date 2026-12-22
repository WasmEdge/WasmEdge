// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "tools/store.h"

#include "ast/component/component.h"
#include "ast/component/section.h"
#include "common/configure.h"
#include "common/spdlog.h"
#include "core/text.h"
#include "host/instances.h"
#include "host/wasi/component/hosts.h"
#include "plugin/plugin.h"
#include "wit/lines.h"

#include <filesystem>
#include <system_error>
#include <utility>
#include <variant>

using namespace std::literals;

namespace WasmEdge {
namespace Agent {

namespace {

/// The preopen text of each grant: GUEST:HOST or GUEST:HOST:readonly.
cxx20::expected<std::vector<std::string>, std::string>
preopens(const ToolSpec &Spec) {
  std::vector<std::string> Dirs;
  for (const auto &Grant : Spec.Dirs) {
    std::error_code Error;
    if (!std::filesystem::is_directory(Grant.HostDir, Error)) {
      return cxx20::unexpected(
          fmt::format("{} grants the directory {}, which does not exist"sv,
                      sanitize(Spec.Path), sanitize(Grant.HostDir)));
    }
    std::string Text = Grant.GuestDir.empty() ? Grant.HostDir : Grant.GuestDir;
    Text += ':';
    Text += Grant.HostDir;
    if (Grant.ReadOnly) {
      Text += ":readonly"sv;
    }
    Dirs.push_back(std::move(Text));
  }
  return Dirs;
}

} // namespace

ToolStore::~ToolStore() noexcept {
  VM.reset();
  for (auto &Inst : Insts) {
    Inst.release()->terminate();
  }
}

void ToolStore::stop() noexcept {
  if (VM) {
    VM->stop();
  }
}

cxx20::expected<std::unique_ptr<ToolStore>, std::string>
ToolStore::open(const ToolSpec &Spec, Span<const uint8_t> Bytes) {
  auto Store = create(Spec, Bytes);
  if (!Store) {
    return Store;
  }
  if (auto Res = (*Store)->instantiate(); !Res) {
    return cxx20::unexpected(std::move(Res.error()));
  }
  return Store;
}

cxx20::expected<std::unique_ptr<ToolStore>, std::string>
ToolStore::create(const ToolSpec &Spec, Span<const uint8_t> Bytes) {
  const std::string Path = sanitize(Spec.Path);
  auto Dirs = preopens(Spec);
  if (!Dirs) {
    return cxx20::unexpected(std::move(Dirs.error()));
  }
  std::unique_ptr<ToolStore> Store(new ToolStore());
  Store->Path = Path;
  if (!Store->Streams.open()) {
    return cxx20::unexpected(
        fmt::format("cannot open the standard streams of {}"sv, Path));
  }
  Store->Insts = newTypeInstances<Line04>();
  for (auto &Inst : newTypeInstances<Line05>()) {
    Store->Insts.push_back(std::move(Inst));
  }
  Configure Conf;
  Conf.addProposal(Proposal::Component);
  Conf.addHostRegistration(HostRegistration::Wasi);
  for (const auto &Plugin : Plugin::Plugin::plugins()) {
    Conf.addForbiddenPlugins(Plugin.name());
  }
  Store->VM = std::make_unique<VM::ComponentVM>(Conf);
  auto &VM = *Store->VM;
  auto *Hosts = static_cast<Host::WasiComponent::WasiHosts *>(
      VM.getImportComponent(HostRegistration::Wasi));
  if (Hosts == nullptr) {
    return cxx20::unexpected("a tool store has no WASI host"s);
  }
  if (!Hosts->getNetwork().allowOnly(Spec.AllowHosts)) {
    return cxx20::unexpected(
        fmt::format("{} has an allow-host that is not valid"sv, Path));
  }
  for (auto &Inst : Store->Insts) {
    if (auto Res = VM.registerComponent(*Inst); !Res) {
      return cxx20::unexpected(fmt::format(
          "cannot register {}: {}"sv, Inst->getComponentName(), Res.error()));
    }
  }
  if (!Hosts->getEnv().initWithFds(*Dirs, {}, {}, {}, Store->Streams.in(),
                                   Store->Streams.out(),
                                   Store->Streams.out())) {
    return cxx20::unexpected(
        fmt::format("cannot set up the WASI environment of {}"sv, Path));
  }

  auto Comp = VM.getLoader().parseComponent(Bytes);
  if (!Comp) {
    return cxx20::unexpected(
        fmt::format("cannot load {}: {}"sv, Path, Comp.error()));
  }
  for (const auto &Sec : (*Comp)->getSections()) {
    const auto *Imports = std::get_if<AST::Component::ImportSection>(&Sec);
    if (Imports == nullptr) {
      continue;
    }
    for (const auto &Import : Imports->getContent()) {
      if (VM.getStoreManager().findInstance(Import.getName()) == nullptr) {
        return cxx20::unexpected(
            fmt::format("{} imports {}, which a tool store does not have"sv,
                        Path, sanitize(Import.getName())));
      }
    }
  }
  if (auto Res = VM.loadWasm(std::move(*Comp)); !Res) {
    return cxx20::unexpected(
        fmt::format("cannot load {}: {}"sv, Path, Res.error()));
  }
  if (auto Res = VM.validate(); !Res) {
    return cxx20::unexpected(
        fmt::format("{} is not valid: {}"sv, Path, Res.error()));
  }
  return Store;
}

cxx20::expected<void, std::string> ToolStore::instantiate() {
  if (auto Res = VM->instantiate(); !Res) {
    return cxx20::unexpected(
        fmt::format("cannot instantiate {}: {}"sv, Path, Res.error()));
  }
  return {};
}

} // namespace Agent
} // namespace WasmEdge
