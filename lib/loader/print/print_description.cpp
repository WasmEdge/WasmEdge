// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "loader/print.h"

using namespace std::literals;

namespace WasmEdge {
namespace Loader {

// Print import description. See "include/loader/print.h".
void Printer::printDesc(const AST::ImportDesc &Desc, uint32_t Idx) {
  // Import description: (import modname extname importdesc).
  startLine();
  Out += "(import "sv;
  printString(Desc.getModuleName());
  Out += ' ';
  printString(Desc.getExternalName());

  // Import Desc: (func id typeuse) | (table id tabletype) | (tag id typeuse)
  //             |(memory id memorytype) | (global id globaltype)
  switch (Desc.getExternalType()) {
  case ExternalType::Function:
    Out += " (func"sv;
    printId(IndexSpace::Func, Idx);
    printTypeUse(Desc.getExternalFuncTypeIdx(), false);
    break;
  case ExternalType::Table:
    Out += " (table"sv;
    printId(IndexSpace::Table, Idx);
    Out += ' ';
    printType(Desc.getExternalTableType());
    break;
  case ExternalType::Memory:
    Out += " (memory"sv;
    printId(IndexSpace::Memory, Idx);
    Out += ' ';
    printType(Desc.getExternalMemoryType());
    break;
  case ExternalType::Global:
    Out += " (global"sv;
    printId(IndexSpace::Global, Idx);
    Out += ' ';
    printType(Desc.getExternalGlobalType());
    break;
  case ExternalType::Tag:
    Out += " (tag"sv;
    printId(IndexSpace::Tag, Idx);
    printType(Desc.getExternalTagType());
    break;
  default:
    assumingUnreachable();
  }
  Out += "))"sv;
}

// Print export description. See "include/loader/print.h".
void Printer::printDesc(const AST::ExportDesc &Desc) {
  // Export description: (export extname exportdesc).
  startLine();
  Out += "(export "sv;
  printString(Desc.getExternalName());

  // Export Desc: (func funcidx) | (table tableidx) | (memory memidx)
  //             |(global globalidx) | (tag tagidx)
  const uint32_t Idx = Desc.getExternalIndex();
  switch (Desc.getExternalType()) {
  case ExternalType::Function:
    Out += " (func "sv;
    printIndex(IndexSpace::Func, Idx);
    break;
  case ExternalType::Table:
    Out += " (table "sv;
    printIndex(IndexSpace::Table, Idx);
    break;
  case ExternalType::Memory:
    Out += " (memory "sv;
    printIndex(IndexSpace::Memory, Idx);
    break;
  case ExternalType::Global:
    Out += " (global "sv;
    printIndex(IndexSpace::Global, Idx);
    break;
  case ExternalType::Tag:
    Out += " (tag "sv;
    printIndex(IndexSpace::Tag, Idx);
    break;
  default:
    assumingUnreachable();
  }
  Out += "))"sv;
}

} // namespace Loader
} // namespace WasmEdge
