// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "linker/object_reader.h"

#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/Support/Allocator.h>
#include <llvm/Support/CommandLine.h>
#include <llvm/Support/StringSaver.h>

#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace WasmEdge {
namespace LLVM {
namespace Linker {

namespace Internal {

std::optional<std::map<std::string, std::string>>
parseCOFFExports(std::string_view Input) {
  constexpr llvm::StringLiteral COFFExportPrefix = "export:";
  if (std::count(Input.begin(), Input.end(), '"') % 2 != 0) {
    return std::nullopt;
  }
  llvm::BumpPtrAllocator Allocator;
  llvm::StringSaver Saver(Allocator);
  llvm::SmallVector<const char *, 16> Tokens;
  llvm::cl::TokenizeWindowsCommandLine(
      llvm::StringRef(Input.data(), Input.size()), Saver, Tokens);
  std::map<std::string, std::string> Exports;
  for (llvm::StringRef Token : Tokens) {
    if (Token.empty() || (Token.front() != '/' && Token.front() != '-')) {
      continue;
    }
    Token = Token.drop_front();
    if (Token.size() < COFFExportPrefix.size() ||
#if LLVM_VERSION_MAJOR < 13
        !Token.take_front(COFFExportPrefix.size())
             .equals_lower(COFFExportPrefix)) {
#else
        !Token.take_front(COFFExportPrefix.size())
             .equals_insensitive(COFFExportPrefix)) {
#endif
      continue;
    }
    Token = Token.drop_front(COFFExportPrefix.size());
    Token = Token.split(',').first;
    const auto [ExportName, SymbolName] = Token.split('=');
    if (ExportName.empty()) {
      return std::nullopt;
    }
    const auto Target =
        SymbolName.empty() ? ExportName.str() : SymbolName.str();
    if (const auto [Found, Inserted] =
            Exports.emplace(ExportName.str(), Target);
        !Inserted && Found->second != Target) {
      return std::nullopt;
    }
  }
  return Exports;
}

} // namespace Internal

} // namespace Linker
} // namespace LLVM
} // namespace WasmEdge
