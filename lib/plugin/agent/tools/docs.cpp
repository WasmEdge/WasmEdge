// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "tools/docs.h"

#include "core/jsonread.h"

#include <cstddef>
#include <string_view>
#include <utility>

using namespace std::literals;

namespace WasmEdge {
namespace Agent {

namespace {

constexpr std::string_view SectionName = "package-docs"sv;
constexpr size_t MaxDocsBytes = 256 * 1024;

/// Reads the sections of a binary, past its 8-byte header.
class SectionReader {
public:
  explicit SectionReader(Span<const uint8_t> Wasm) noexcept : Wasm(Wasm) {}

  bool done() const noexcept { return Offset >= Wasm.size(); }

  std::optional<uint64_t> leb() noexcept {
    uint64_t Value = 0;
    for (uint32_t Shift = 0; Shift < 64; Shift += 7) {
      if (Offset >= Wasm.size()) {
        return std::nullopt;
      }
      const uint8_t Byte = Wasm[Offset++];
      Value |= static_cast<uint64_t>(Byte & 0x7f) << Shift;
      if ((Byte & 0x80) == 0) {
        return Value;
      }
    }
    return std::nullopt;
  }

  std::optional<Span<const uint8_t>> take(uint64_t Size) noexcept {
    if (Size > Wasm.size() - Offset) {
      return std::nullopt;
    }
    auto Part = Wasm.subspan(Offset, static_cast<size_t>(Size));
    Offset += static_cast<size_t>(Size);
    return Part;
  }

  size_t Offset = 8;

private:
  Span<const uint8_t> Wasm;
};

cxx20::expected<Span<const uint8_t>, std::string>
findSection(Span<const uint8_t> Wasm) {
  constexpr std::string_view Magic = "\0asm"sv;
  if (Wasm.size() < 8 ||
      std::string_view(reinterpret_cast<const char *>(Wasm.data()), 4) !=
          Magic) {
    return cxx20::unexpected("the docs file is not a WebAssembly binary"s);
  }
  SectionReader Reader(Wasm);
  while (!Reader.done()) {
    const auto Id = Reader.take(1);
    const auto Size = Reader.leb();
    if (!Id || !Size) {
      return cxx20::unexpected("the docs file is truncated"s);
    }
    const auto Body = Reader.take(*Size);
    if (!Body) {
      return cxx20::unexpected("the docs file is truncated"s);
    }
    if ((*Id)[0] != 0) {
      continue;
    }
    SectionReader Custom(*Body);
    Custom.Offset = 0;
    const auto NameSize = Custom.leb();
    if (!NameSize) {
      return cxx20::unexpected("the docs file is truncated"s);
    }
    const auto Name = Custom.take(*NameSize);
    if (!Name) {
      return cxx20::unexpected("the docs file is truncated"s);
    }
    if (std::string_view(reinterpret_cast<const char *>(Name->data()),
                         Name->size()) == SectionName) {
      return Body->subspan(Custom.Offset);
    }
  }
  return cxx20::unexpected("the docs file has no package-docs section"s);
}

std::optional<std::string> docsOf(simdjson::dom::element Value) {
  std::string_view Text;
  if (Value.get(Text) == simdjson::SUCCESS) {
    return std::string(Text);
  }
  if (auto Docs = getString(Value, "docs"sv)) {
    return std::string(*Docs);
  }
  return std::nullopt;
}

} // namespace

cxx20::expected<PackageDocs, std::string>
readPackageDocs(Span<const uint8_t> Wasm) {
  auto Section = findSection(Wasm);
  if (!Section) {
    return cxx20::unexpected(std::move(Section.error()));
  }
  if (Section->size() > MaxDocsBytes) {
    return cxx20::unexpected("the package-docs section is over 256 KiB"s);
  }
  if (Section->empty() || (*Section)[0] > 1) {
    return cxx20::unexpected(
        "the package-docs section has an unknown version"s);
  }
  const std::string_view Json(
      reinterpret_cast<const char *>(Section->data()) + 1, Section->size() - 1);
  auto Doc = JsonDoc::parse(Json);
  if (!Doc) {
    return cxx20::unexpected("the package-docs section is not JSON: "s +
                             Doc.error());
  }
  PackageDocs Docs;
  const auto Interfaces = getObject(Doc->root(), "interfaces"sv);
  if (!Interfaces) {
    return Docs;
  }
  for (const auto Field : *Interfaces) {
    PackageDocs::Interface Iface;
    if (const auto Text = getString(Field.value, "docs"sv)) {
      Iface.Docs.emplace(*Text);
    }
    if (const auto Funcs = getObject(Field.value, "funcs"sv)) {
      for (const auto Func : *Funcs) {
        if (auto Text = docsOf(Func.value)) {
          Iface.Funcs.emplace(std::string(Func.key), std::move(*Text));
        }
      }
    }
    if (const auto Types = getObject(Field.value, "types"sv)) {
      for (const auto TypeField : *Types) {
        PackageDocs::Type Type;
        if (const auto Items = getObject(TypeField.value, "items"sv)) {
          for (const auto Item : *Items) {
            if (auto Text = docsOf(Item.value)) {
              Type.Items.emplace(std::string(Item.key), std::move(*Text));
            }
          }
        }
        Iface.Types.emplace(std::string(TypeField.key), std::move(Type));
      }
    }
    Docs.Interfaces.emplace(std::string(Field.key), std::move(Iface));
  }
  return Docs;
}

} // namespace Agent
} // namespace WasmEdge
