// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/loader/PrintModuleTest.cpp - Print AST module tests -===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains unit tests for printing the AST module node in the text
/// format.
///
//===----------------------------------------------------------------------===//

#include "loader/print.h"

#include "common/configure.h"

#include <algorithm>
#include <cstdint>
#include <gtest/gtest.h>
#include <ios>
#include <ostream>
#include <sstream>
#include <streambuf>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace std::literals;

WasmEdge::Configure Conf;
WasmEdge::Loader::Printer Prt(Conf);

WasmEdge::AST::Expression createExpr(const WasmEdge::AST::InstrBuf &Instrs) {
  WasmEdge::AST::Expression Expr;
  Expr.getInstrs() = Instrs;
  Expr.getInstrs().append(WasmEdge::OpCode::End);
  return Expr;
}

WasmEdge::AST::FunctionType
createFuncType(std::vector<WasmEdge::ValType> ParamTypes,
               std::vector<WasmEdge::ValType> ReturnTypes) {
  WasmEdge::AST::FunctionType FuncType;
  FuncType.getParamTypes() = std::move(ParamTypes);
  FuncType.getReturnTypes() = std::move(ReturnTypes);
  return FuncType;
}

WasmEdge::AST::InstrBuf createI32Const(int32_t Num) {
  WasmEdge::AST::InstrBuf Instrs;
  Instrs.appendNum(WasmEdge::OpCode::I32__const, static_cast<uint32_t>(Num));
  return Instrs;
}

// A module with the function type [] -> [] and one function of that type.
WasmEdge::AST::Module createFuncModule(const WasmEdge::AST::InstrBuf &Instrs) {
  WasmEdge::AST::Module Module;
  Module.getTypeSection().getContent() = {WasmEdge::AST::FunctionType()};
  Module.getFunctionSection().getContent() = {0x00U};
  WasmEdge::AST::CodeSegment CodeSeg;
  CodeSeg.getExpr() = createExpr(Instrs);
  Module.getCodeSection().getContent() = {CodeSeg};
  return Module;
}

// The text of a module of createFuncModule with the function body Body.
std::string funcModuleText(std::string_view Body) {
  return "(module\n"
         "  (type (;0;) (func))\n"
         "  (func (;0;) (type 0)\n"s +
         std::string(Body) +
         "  )\n"
         ")\n";
}

TEST(PrintModuleTest, PrintModule) {
  // 1. Test print module.
  //
  //   1.  Print module without any section.
  //   2.  Print module with the sections in the order of the binary format.

  {
    WasmEdge::AST::Module Module;
    EXPECT_EQ(*Prt.printModule(Module), "(module)\n");
  }

  {
    WasmEdge::AST::Module Module;
    Module.getTypeSection().getContent() = {WasmEdge::AST::FunctionType()};
    WasmEdge::AST::ImportDesc ImpDesc;
    ImpDesc.setModuleName("env");
    ImpDesc.setExternalName("f");
    ImpDesc.setExternalType(WasmEdge::ExternalType::Function);
    ImpDesc.setExternalFuncTypeIdx(0);
    Module.getImportSection().getContent() = {ImpDesc};
    Module.getFunctionSection().getContent() = {0x00U};
    WasmEdge::AST::TableSegment TableSeg;
    TableSeg.getTableType() =
        WasmEdge::AST::TableType(WasmEdge::TypeCode::FuncRef, 1);
    Module.getTableSection().getContent() = {TableSeg};
    Module.getMemorySection().getContent() = {WasmEdge::AST::MemoryType(1)};
    WasmEdge::AST::TagType TagType;
    TagType.setTypeIdx(0);
    Module.getTagSection().getContent() = {TagType};
    WasmEdge::AST::GlobalSegment GlobalSeg;
    GlobalSeg.getExpr() = createExpr(createI32Const(0));
    Module.getGlobalSection().getContent() = {GlobalSeg};
    WasmEdge::AST::ExportDesc ExpDesc;
    ExpDesc.setExternalName("g");
    ExpDesc.setExternalType(WasmEdge::ExternalType::Function);
    ExpDesc.setExternalIndex(1);
    Module.getExportSection().getContent() = {ExpDesc};
    Module.getStartSection().setContent(1);
    WasmEdge::AST::ElementSegment ElemSeg;
    ElemSeg.setMode(WasmEdge::AST::ElementSegment::ElemMode::Declarative);
    ElemSeg.setRefType(WasmEdge::ValType(WasmEdge::TypeCode::Ref,
                                         WasmEdge::TypeCode::FuncRef));
    Module.getElementSection().getContent() = {ElemSeg};
    Module.getDataCountSection().setContent(1);
    WasmEdge::AST::CodeSegment CodeSeg;
    CodeSeg.getExpr() = createExpr({});
    Module.getCodeSection().getContent() = {CodeSeg};
    WasmEdge::AST::DataSegment DataSeg;
    DataSeg.setMode(WasmEdge::AST::DataSegment::DataMode::Passive);
    Module.getDataSection().getContent() = {DataSeg};
    EXPECT_EQ(*Prt.printModule(Module),
              "(module\n"
              "  (type (;0;) (func))\n"
              "  (import \"env\" \"f\" (func (;0;) (type 0)))\n"
              "  (table (;0;) 1 funcref)\n"
              "  (memory (;0;) 1)\n"
              "  (tag (;0;) (type 0))\n"
              "  (global (;0;) i32 i32.const 0)\n"
              "  (export \"g\" (func 1))\n"
              "  (start 1)\n"
              "  (elem (;0;) declare func)\n"
              "  (func (;1;) (type 0))\n"
              "  (data (;0;) \"\")\n"
              ")\n");
  }
}

TEST(PrintModuleTest, PrintCustomSection) {
  // 2. Test print custom section.
  //
  //   1.  Print custom sections at their places between the known sections.
  //   2.  Print the content with the escapes of a string.

  WasmEdge::AST::Module Module;
  Module.getTypeSection().getContent() = {WasmEdge::AST::FunctionType()};
  Module.getTypeSection().setStartOffset(20);
  Module.getMemorySection().getContent() = {WasmEdge::AST::MemoryType(1)};
  Module.getMemorySection().setStartOffset(40);
  WasmEdge::AST::CustomSection Sec1;
  Sec1.setName("last");
  Sec1.setStartOffset(50);
  Sec1.getContent() = {0x00U, 0x7FU, 0xFFU, 0x22U, 0x5CU, 0x41U};
  WasmEdge::AST::CustomSection Sec2;
  Sec2.setName("first");
  Sec2.setStartOffset(10);
  WasmEdge::AST::CustomSection Sec3;
  Sec3.setName("middle");
  Sec3.setStartOffset(30);
  Module.getCustomSections() = {Sec1, Sec2, Sec3};
  EXPECT_EQ(*Prt.printModule(Module),
            "(module\n"
            "  (@custom \"first\" (before first) \"\")\n"
            "  (type (;0;) (func))\n"
            "  (@custom \"middle\" (after type) \"\")\n"
            "  (memory (;0;) 1)\n"
            "  (@custom \"last\" (after memory) \"\\00\\7f\\ff\\22\\5cA\")\n"
            ")\n");
}

TEST(PrintModuleTest, PrintTypeSection) {
  // 3. Test print type section.
  //
  //   1.  Print function types with parameters and results.
  //   2.  Print a recursive type group, sub types, and field types.
  //   3.  Print the forms of the reference types.

  {
    WasmEdge::AST::Module Module;
    Module.getTypeSection().getContent() = {
        WasmEdge::AST::FunctionType(),
        createFuncType({WasmEdge::TypeCode::I32, WasmEdge::TypeCode::I64},
                       {WasmEdge::TypeCode::F32, WasmEdge::TypeCode::F64}),
        createFuncType({}, {WasmEdge::TypeCode::V128})};
    EXPECT_EQ(*Prt.printModule(Module),
              "(module\n"
              "  (type (;0;) (func))\n"
              "  (type (;1;) (func (param i32 i64) (result f32 f64)))\n"
              "  (type (;2;) (func (result v128)))\n"
              ")\n");
  }

  {
    WasmEdge::AST::Module Module;
    WasmEdge::AST::SubType Struct;
    Struct.getCompositeType().setStructType(
        {WasmEdge::AST::FieldType(WasmEdge::TypeCode::I32,
                                  WasmEdge::ValMut::Const),
         WasmEdge::AST::FieldType(WasmEdge::TypeCode::I8,
                                  WasmEdge::ValMut::Var)});
    Struct.setFinal(false);
    Struct.setRecursiveInfo(0, 2);
    WasmEdge::AST::SubType Array;
    Array.getCompositeType().setArrayType(WasmEdge::AST::FieldType(
        WasmEdge::TypeCode::I16, WasmEdge::ValMut::Var));
    Array.setRecursiveInfo(1, 2);
    WasmEdge::AST::SubType Final;
    Final.getCompositeType().setStructType({});
    Final.getSuperTypeIndices() = {0};
    WasmEdge::AST::SubType Open(WasmEdge::AST::FunctionType{});
    Open.setFinal(false);
    Open.setRecursiveInfo(0, 1);
    Module.getTypeSection().getContent() = {Struct, Array, Final, Open};
    EXPECT_EQ(*Prt.printModule(Module),
              "(module\n"
              "  (rec\n"
              "    (type (;0;) (sub (struct (field i32) (field (mut i8)))))\n"
              "    (type (;1;) (array (mut i16)))\n"
              "  )\n"
              "  (type (;2;) (sub final 0 (struct)))\n"
              "  (rec\n"
              "    (type (;3;) (sub (func)))\n"
              "  )\n"
              ")\n");
  }

  {
    WasmEdge::AST::Module Module;
    Module.getTypeSection().getContent() = {createFuncType(
        {WasmEdge::TypeCode::FuncRef, WasmEdge::TypeCode::ExternRef,
         WasmEdge::TypeCode::AnyRef, WasmEdge::TypeCode::NullRef,
         WasmEdge::TypeCode::NullFuncRef, WasmEdge::TypeCode::NullExternRef,
         WasmEdge::TypeCode::ExnRef, WasmEdge::TypeCode::NullExnRef},
        {WasmEdge::ValType(WasmEdge::TypeCode::Ref,
                           WasmEdge::TypeCode::FuncRef),
         WasmEdge::ValType(WasmEdge::TypeCode::Ref, 0U),
         WasmEdge::ValType(WasmEdge::TypeCode::RefNull, 0U)})};
    EXPECT_EQ(*Prt.printModule(Module),
              "(module\n"
              "  (type (;0;) (func (param funcref externref anyref nullref "
              "nullfuncref nullexternref exnref nullexnref) (result (ref func) "
              "(ref 0) (ref null 0))))\n"
              ")\n");
  }
}

TEST(PrintModuleTest, PrintImportSection) {
  // 4. Test print import section.
  //
  //   1.  Print the imports of each external type with its own indices.

  WasmEdge::AST::Module Module;
  Module.getTypeSection().getContent() = {
      createFuncType({WasmEdge::TypeCode::I32}, {})};
  WasmEdge::AST::ImportDesc Func;
  Func.setModuleName("env");
  Func.setExternalName("f\n");
  Func.setExternalType(WasmEdge::ExternalType::Function);
  Func.setExternalFuncTypeIdx(0);
  WasmEdge::AST::ImportDesc Table;
  Table.setModuleName("env");
  Table.setExternalName("t");
  Table.setExternalType(WasmEdge::ExternalType::Table);
  Table.getExternalTableType() =
      WasmEdge::AST::TableType(WasmEdge::TypeCode::ExternRef, 1, 2);
  WasmEdge::AST::ImportDesc Memory;
  Memory.setModuleName("env");
  Memory.setExternalName("m");
  Memory.setExternalType(WasmEdge::ExternalType::Memory);
  Memory.getExternalMemoryType() = WasmEdge::AST::MemoryType(1, 2, true);
  WasmEdge::AST::ImportDesc Global;
  Global.setModuleName("env");
  Global.setExternalName("g");
  Global.setExternalType(WasmEdge::ExternalType::Global);
  Global.getExternalGlobalType() =
      WasmEdge::AST::GlobalType(WasmEdge::TypeCode::I64, WasmEdge::ValMut::Var);
  WasmEdge::AST::ImportDesc Tag;
  Tag.setModuleName("env");
  Tag.setExternalName("e");
  Tag.setExternalType(WasmEdge::ExternalType::Tag);
  Tag.getExternalTagType().setTypeIdx(0);
  Module.getImportSection().getContent() = {Func,   Func,   Table,
                                            Memory, Global, Tag};
  EXPECT_EQ(*Prt.printModule(Module),
            "(module\n"
            "  (type (;0;) (func (param i32)))\n"
            "  (import \"env\" \"f\\0a\" (func (;0;) (type 0)))\n"
            "  (import \"env\" \"f\\0a\" (func (;1;) (type 0)))\n"
            "  (import \"env\" \"t\" (table (;0;) 1 2 externref))\n"
            "  (import \"env\" \"m\" (memory (;0;) 1 2 shared))\n"
            "  (import \"env\" \"g\" (global (;0;) (mut i64)))\n"
            "  (import \"env\" \"e\" (tag (;0;) (type 0) (param i32)))\n"
            ")\n");
}

TEST(PrintModuleTest, PrintTableSection) {
  // 5. Test print table section.
  //
  //   1.  Print table types with the limits of each address type.
  //   2.  Print table segment with init expression.

  WasmEdge::AST::Module Module;
  WasmEdge::AST::TableSegment Seg1;
  Seg1.getTableType() =
      WasmEdge::AST::TableType(WasmEdge::TypeCode::FuncRef, 1, 2);
  WasmEdge::AST::TableSegment Seg2;
  Seg2.getTableType() = WasmEdge::AST::TableType(WasmEdge::TypeCode::ExternRef,
                                                 WasmEdge::AST::Limit(3, true));
  WasmEdge::AST::TableSegment Seg3;
  Seg3.getTableType() = WasmEdge::AST::TableType(
      WasmEdge::ValType(WasmEdge::TypeCode::RefNull, 0U), 4);
  WasmEdge::AST::InstrBuf RefNull;
  RefNull.appendValType(WasmEdge::OpCode::Ref__null,
                        WasmEdge::ValType(WasmEdge::TypeCode::RefNull, 0U));
  Seg3.getExpr() = createExpr(RefNull);
  Module.getTableSection().getContent() = {Seg1, Seg2, Seg3};
  EXPECT_EQ(*Prt.printModule(Module),
            "(module\n"
            "  (table (;0;) 1 2 funcref)\n"
            "  (table (;1;) i64 3 externref)\n"
            "  (table (;2;) 4 (ref null 0) ref.null 0)\n"
            ")\n");
}

TEST(PrintModuleTest, PrintGlobalSection) {
  // 6. Test print global section.
  //
  //   1.  Print global types with each mutability.
  //   2.  Print the float constants in the hexadecimal form.
  //   3.  Print init expression with several instructions.

  auto CreateGlobal = [](WasmEdge::TypeCode Code, WasmEdge::ValMut Mut,
                         const WasmEdge::AST::InstrBuf &Instrs) {
    WasmEdge::AST::GlobalSegment Seg;
    Seg.getGlobalType() = WasmEdge::AST::GlobalType(Code, Mut);
    Seg.getExpr() = createExpr(Instrs);
    return Seg;
  };
  auto CreateFloat = [](WasmEdge::OpCode Code, WasmEdge::ValVariant Num) {
    WasmEdge::AST::InstrBuf Instrs;
    Instrs.appendNum(Code, Num);
    return Instrs;
  };
  using WasmEdge::OpCode;
  using WasmEdge::TypeCode;
  using WasmEdge::ValMut;

  WasmEdge::AST::InstrBuf Sum;
  Sum.appendIndex(OpCode::Global__get, 0);
  Sum.appendNum(OpCode::I32__const, UINT32_C(1));
  Sum.append(OpCode::I32__add);

  WasmEdge::AST::Module Module;
  Module.getGlobalSection().getContent() = {
      CreateGlobal(TypeCode::I32, ValMut::Const, createI32Const(-5)),
      CreateGlobal(TypeCode::I32, ValMut::Var, Sum),
      CreateGlobal(TypeCode::F32, ValMut::Const,
                   CreateFloat(OpCode::F32__const, 1.5f)),
      CreateGlobal(TypeCode::F32, ValMut::Const,
                   CreateFloat(OpCode::F32__const, UINT32_C(0x00000001))),
      CreateGlobal(TypeCode::F32, ValMut::Const,
                   CreateFloat(OpCode::F32__const, UINT32_C(0x7FA00000))),
      CreateGlobal(TypeCode::F64, ValMut::Const,
                   CreateFloat(OpCode::F64__const, -0.0)),
      CreateGlobal(
          TypeCode::F64, ValMut::Const,
          CreateFloat(OpCode::F64__const, UINT64_C(0xFFF0000000000000))),
      CreateGlobal(
          TypeCode::F64, ValMut::Const,
          CreateFloat(OpCode::F64__const, UINT64_C(0x7FF8000000000000)))};
  EXPECT_EQ(*Prt.printModule(Module),
            "(module\n"
            "  (global (;0;) i32 i32.const -5)\n"
            "  (global (;1;) (mut i32) global.get 0 i32.const 1 i32.add)\n"
            "  (global (;2;) f32 f32.const 0x1.8p+0 (;=1.5;))\n"
            "  (global (;3;) f32 f32.const 0x1p-149 (;=1e-45;))\n"
            "  (global (;4;) f32 f32.const nan:0x200000)\n"
            "  (global (;5;) f64 f64.const -0x0p+0 (;=-0;))\n"
            "  (global (;6;) f64 f64.const -inf)\n"
            "  (global (;7;) f64 f64.const nan)\n"
            ")\n");
}

TEST(PrintModuleTest, PrintExportSection) {
  // 7. Test print export section.
  //
  //   1.  Print the exports of each external type.

  WasmEdge::AST::Module Module;
  std::vector<WasmEdge::AST::ExportDesc> Descs(5);
  for (uint32_t I = 0; I < 5; I++) {
    Descs[I].setExternalName("x");
    Descs[I].setExternalType(static_cast<WasmEdge::ExternalType>(I));
    Descs[I].setExternalIndex(I);
  }
  Module.getExportSection().getContent() = Descs;
  EXPECT_EQ(*Prt.printModule(Module), "(module\n"
                                      "  (export \"x\" (func 0))\n"
                                      "  (export \"x\" (table 1))\n"
                                      "  (export \"x\" (memory 2))\n"
                                      "  (export \"x\" (global 3))\n"
                                      "  (export \"x\" (tag 4))\n"
                                      ")\n");
}

TEST(PrintModuleTest, PrintElementSection) {
  // 8. Test print element section.
  //
  //   1.  Print active, passive, and declarative segments of function
  //       indices.
  //   2.  Print segments of element expressions with their reference type.
  //   3.  Print an offset and an item with several instructions.

  const WasmEdge::ValType NonNullFuncRef(WasmEdge::TypeCode::Ref,
                                         WasmEdge::TypeCode::FuncRef);
  WasmEdge::AST::InstrBuf RefNull;
  RefNull.appendValType(WasmEdge::OpCode::Ref__null,
                        WasmEdge::TypeCode::FuncRef);
  WasmEdge::AST::InstrBuf RefFunc;
  RefFunc.appendIndex(WasmEdge::OpCode::Ref__func, 1);
  WasmEdge::AST::InstrBuf GlobalGet;
  GlobalGet.appendIndex(WasmEdge::OpCode::Global__get, 0);
  auto CreateSum = [](uint32_t Num1, uint32_t Num2) {
    WasmEdge::AST::InstrBuf Instrs;
    Instrs.appendNum(WasmEdge::OpCode::I32__const, Num1);
    Instrs.appendNum(WasmEdge::OpCode::I32__const, Num2);
    Instrs.append(WasmEdge::OpCode::I32__add);
    return Instrs;
  };

  WasmEdge::AST::Module Module;
  WasmEdge::AST::ElementSegment Active;
  Active.setRefType(NonNullFuncRef);
  Active.getExpr() = createExpr(createI32Const(0));
  Active.getInitExprs() = {createExpr(RefFunc), createExpr(RefFunc)};
  WasmEdge::AST::ElementSegment Passive = Active;
  Passive.setMode(WasmEdge::AST::ElementSegment::ElemMode::Passive);
  WasmEdge::AST::ElementSegment Declarative = Active;
  Declarative.setMode(WasmEdge::AST::ElementSegment::ElemMode::Declarative);
  WasmEdge::AST::ElementSegment Exprs = Active;
  Exprs.setIdx(2);
  Exprs.setRefType(WasmEdge::TypeCode::FuncRef);
  Exprs.getInitExprs() = {createExpr(RefFunc), createExpr(RefNull)};
  WasmEdge::AST::ElementSegment Wrapped = Active;
  Wrapped.getExpr() = createExpr(CreateSum(1, 2));
  Wrapped.getInitExprs() = {createExpr(GlobalGet), createExpr(CreateSum(3, 4)),
                            createExpr({})};
  Module.getElementSection().getContent() = {Active, Passive, Declarative,
                                             Exprs, Wrapped};
  EXPECT_EQ(*Prt.printModule(Module),
            "(module\n"
            "  (elem (;0;) (i32.const 0) func 1 1)\n"
            "  (elem (;1;) func 1 1)\n"
            "  (elem (;2;) declare func 1 1)\n"
            "  (elem (;3;) (table 2) (i32.const 0) funcref (ref.func 1) "
            "(ref.null func))\n"
            "  (elem (;4;) (offset i32.const 1 i32.const 2 i32.add) (ref func) "
            "(global.get 0) (item i32.const 3 i32.const 4 i32.add) (item))\n"
            ")\n");
}

TEST(PrintModuleTest, PrintCodeSection) {
  // 9. Test print code section.
  //
  //   1.  Print function without locals and instructions on one line.
  //   2.  Print the parameters, the results, and the locals of a function.
  //   3.  Print the blocks with their indentation and their labels.
  //   4.  Print function with too many locals.

  using WasmEdge::OpCode;
  using WasmEdge::TypeCode;

  {
    WasmEdge::AST::Module Module = createFuncModule({});
    EXPECT_EQ(*Prt.printModule(Module), "(module\n"
                                        "  (type (;0;) (func))\n"
                                        "  (func (;0;) (type 0))\n"
                                        ")\n");
  }

  {
    WasmEdge::AST::Module Module;
    Module.getTypeSection().getContent() = {
        createFuncType({TypeCode::I32, TypeCode::I64}, {TypeCode::I32})};
    Module.getFunctionSection().getContent() = {0x00U, 0x00U};
    WasmEdge::AST::CodeSegment CodeSeg1;
    CodeSeg1.getLocals() = {{2, TypeCode::I32}, {1, TypeCode::ExternRef}};
    CodeSeg1.getExpr() = createExpr({});
    WasmEdge::AST::CodeSegment CodeSeg2;
    WasmEdge::AST::InstrBuf Instrs;
    Instrs.appendIndices(OpCode::Local__get, 0, 0);
    CodeSeg2.getExpr() = createExpr(Instrs);
    Module.getCodeSection().getContent() = {CodeSeg1, CodeSeg2};
    EXPECT_EQ(*Prt.printModule(Module),
              "(module\n"
              "  (type (;0;) (func (param i32 i64) (result i32)))\n"
              "  (func (;0;) (type 0) (param i32 i64) (result i32)\n"
              "    (local i32 i32 externref)\n"
              "  )\n"
              "  (func (;1;) (type 0) (param i32 i64) (result i32)\n"
              "    local.get 0\n"
              "  )\n"
              ")\n");
  }

  {
    WasmEdge::BlockType Type;
    WasmEdge::AST::InstrBuf Instrs;
    Type.setData(WasmEdge::ValType(TypeCode::I32));
    Instrs.appendBlock(OpCode::Block, Type);
    Instrs.appendNum(OpCode::I32__const, UINT32_C(1));
    Type.setData(1U);
    Instrs.appendBlock(OpCode::Loop, Type);
    Instrs.appendJump(OpCode::Br_if, 0);
    Type.setEmpty();
    Instrs.appendBlock(OpCode::If, Type);
    Instrs.appendNum(OpCode::I32__const, UINT32_C(2));
    Instrs.append(OpCode::Else);
    Instrs.appendJump(OpCode::Br, 2);
    Instrs.append(OpCode::End);
    Instrs.appendBrTable(std::vector<uint32_t>{0, 1, 2, 3});
    Instrs.append(OpCode::End);
    Instrs.append(OpCode::End);
    Instrs.append(OpCode::Drop);
    WasmEdge::AST::Module Module = createFuncModule(Instrs);
    Module.getTypeSection().getContent().push_back(
        createFuncType({TypeCode::I32}, {TypeCode::I32}));
    EXPECT_EQ(*Prt.printModule(Module),
              "(module\n"
              "  (type (;0;) (func))\n"
              "  (type (;1;) (func (param i32) (result i32)))\n"
              "  (func (;0;) (type 0)\n"
              "    block (result i32) ;; label = @1\n"
              "      i32.const 1\n"
              "      loop (type 1) (param i32) (result i32) ;; label = @2\n"
              "        br_if 0 (;@2;)\n"
              "        if ;; label = @3\n"
              "          i32.const 2\n"
              "        else\n"
              "          br 2 (;@1;)\n"
              "        end\n"
              "        br_table 0 (;@2;) 1 (;@1;) 2 3\n"
              "      end\n"
              "    end\n"
              "    drop\n"
              "  )\n"
              ")\n");
  }

  {
    WasmEdge::AST::Module Module = createFuncModule({});
    Module.getCodeSection().getContent()[0].getLocals() = {
        {50001, TypeCode::I32}};
    auto Res = Prt.printModule(Module);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::TooManyLocals);
    Module.getCodeSection().getContent()[0].getLocals() = {
        {25000, TypeCode::I32}, {25000, TypeCode::I64}};
    EXPECT_TRUE(Prt.printModule(Module));

    // The limit is the one of the configuration, and counts the parameters.
    WasmEdge::Configure LimitConf;
    LimitConf.getRuntimeConfigure().setMaxFuncLocalCount(3);
    WasmEdge::Loader::Printer Limited(LimitConf);
    Module.getTypeSection().getContent() = {
        createFuncType({TypeCode::I32}, {})};
    Module.getCodeSection().getContent()[0].getLocals() = {{2, TypeCode::I32}};
    EXPECT_TRUE(Limited.printModule(Module));
    Module.getCodeSection().getContent()[0].getLocals() = {{3, TypeCode::I32}};
    Res = Limited.printModule(Module);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::TooManyLocals);
    LimitConf.getRuntimeConfigure().setMaxFuncLocalCount(50002);
    Module.getCodeSection().getContent()[0].getLocals() = {
        {50001, TypeCode::I32}};
    EXPECT_TRUE(WasmEdge::Loader::Printer(LimitConf).printModule(Module));
  }
}

TEST(PrintModuleTest, PrintDataSection) {
  // 10. Test print data section.
  //
  //   1.  Print active and passive segments with the escapes of the bytes.

  WasmEdge::AST::Module Module;
  WasmEdge::AST::DataSegment Active;
  Active.getExpr() = createExpr(createI32Const(8));
  Active.getData() = {'h', 'i', '\n', 0x00U, 0xFFU, '"', '\\', ' ', '~', 0x7FU};
  WasmEdge::AST::DataSegment Passive;
  Passive.setMode(WasmEdge::AST::DataSegment::DataMode::Passive);
  Passive.getData() = {'x'};
  WasmEdge::AST::DataSegment Other;
  Other.setIdx(1);
  WasmEdge::AST::InstrBuf Offset;
  Offset.appendIndex(WasmEdge::OpCode::Global__get, 0);
  Offset.appendNum(WasmEdge::OpCode::I32__const, UINT32_C(1));
  Offset.append(WasmEdge::OpCode::I32__add);
  Other.getExpr() = createExpr(Offset);
  Module.getDataSection().getContent() = {Active, Passive, Other};
  EXPECT_EQ(*Prt.printModule(Module),
            "(module\n"
            "  (data (;0;) (i32.const 8) \"hi\\0a\\00\\ff\\22\\5c ~\\7f\")\n"
            "  (data (;1;) \"x\")\n"
            "  (data (;2;) (memory 1) (offset global.get 0 i32.const 1 "
            "i32.add) \"\")\n"
            ")\n");
}

TEST(PrintModuleTest, PrintInstruction) {
  // 11. Test print instruction.
  //
  //   1.  Print the constant instructions.
  //   2.  Print the memory instructions without the default memarg.
  //   3.  Print the call, reference, and aggregate instructions.
  //   4.  Print the table and memory instructions without the index 0.
  //   5.  Print the branch on cast and exception instructions.

  using WasmEdge::OpCode;
  using WasmEdge::TypeCode;

  {
    const WasmEdge::uint128_t V128 =
        (static_cast<WasmEdge::uint128_t>(0x0F0E0D0C0B0A0908ULL) << 64) |
        static_cast<WasmEdge::uint128_t>(0x0706050403020100ULL);
    WasmEdge::AST::InstrBuf Instrs;
    Instrs.appendNum(OpCode::I32__const, static_cast<uint32_t>(-1));
    Instrs.appendNum(OpCode::I64__const, static_cast<uint64_t>(INT64_MIN));
    Instrs.appendNum(OpCode::F64__const, 0x1.fffffffffffffp+1023);
    Instrs.appendNum(OpCode::V128__const, V128);
    Instrs.appendNum(OpCode::I8x16__shuffle, V128);
    Instrs.appendLane(OpCode::I8x16__extract_lane_s, 3);
    EXPECT_EQ(*Prt.printModule(createFuncModule(Instrs)),
              funcModuleText(
                  "    i32.const -1\n"
                  "    i64.const -9223372036854775808\n"
                  "    f64.const 0x1.fffffffffffffp+1023 "
                  "(;=1.7976931348623157e+308;)\n"
                  "    v128.const i32x4 0x03020100 0x07060504 0x0b0a0908 "
                  "0x0f0e0d0c\n"
                  "    i8x16.shuffle 0 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15\n"
                  "    i8x16.extract_lane_s 3\n"));
  }

  {
    // The arguments are the memory index, the alignment, and the offset.
    WasmEdge::AST::InstrBuf Instrs;
    Instrs.appendMemory(OpCode::I32__load, 0, 2, 0);
    Instrs.appendMemory(OpCode::I32__load, 0, 0, 0);
    Instrs.appendMemory(OpCode::I64__store8, 0, 0, 1);
    Instrs.appendMemory(OpCode::I32__load16_u, 1, 0, 16);
    Instrs.appendMemoryLane(OpCode::V128__load32_lane, 1, 2, 4, 2);
    Instrs.appendMemoryLane(OpCode::V128__store8_lane, 0, 0, 0, 3);
    Instrs.appendMemory(OpCode::I64__atomic__rmw32__add_u, 1, 2, 0);
    Instrs.append(OpCode::Atomic__fence);
    EXPECT_EQ(*Prt.printModule(createFuncModule(Instrs)),
              funcModuleText("    i32.load\n"
                             "    i32.load align=1\n"
                             "    i64.store8 offset=1\n"
                             "    i32.load16_u 1 offset=16 align=1\n"
                             "    v128.load32_lane 1 offset=4 2\n"
                             "    v128.store8_lane 3\n"
                             "    i64.atomic.rmw32.add_u 1\n"
                             "    atomic.fence\n"));
  }

  {
    WasmEdge::AST::InstrBuf Instrs;
    Instrs.appendIndex(OpCode::Call, 0);
    Instrs.appendIndices(OpCode::Call_indirect, 0, 0);
    Instrs.appendIndices(OpCode::Return_call_indirect, 0, 1);
    Instrs.appendIndex(OpCode::Call_ref, 0);
    Instrs.appendValType(OpCode::Ref__null, TypeCode::ExternRef);
    Instrs.appendValType(OpCode::Ref__null,
                         WasmEdge::ValType(TypeCode::RefNull, 1U));
    Instrs.appendIndex(OpCode::Ref__func, 0);
    Instrs.appendValType(OpCode::Ref__test,
                         WasmEdge::ValType(TypeCode::Ref, 1U));
    Instrs.appendValType(OpCode::Ref__cast_null, TypeCode::AnyRef);
    Instrs.appendIndex(OpCode::Struct__new, 1);
    Instrs.appendIndices(OpCode::Struct__get_u, 1, 2);
    Instrs.appendIndices(OpCode::Array__new_fixed, 2, 3);
    Instrs.appendIndices(OpCode::Array__new_data, 2, 4);
    Instrs.appendIndices(OpCode::Array__init_elem, 2, 5);
    Instrs.appendIndices(OpCode::Array__copy, 2, 3);
    Instrs.append(OpCode::Select);
    Instrs.appendSelectT(std::vector<WasmEdge::ValType>{TypeCode::I32});
    Instrs.appendIndices(OpCode::Local__tee, 6, 0);
    Instrs.appendIndex(OpCode::Global__set, 7);
    EXPECT_EQ(*Prt.printModule(createFuncModule(Instrs)),
              funcModuleText("    call 0\n"
                             "    call_indirect (type 0)\n"
                             "    return_call_indirect 1 (type 0)\n"
                             "    call_ref 0\n"
                             "    ref.null extern\n"
                             "    ref.null 1\n"
                             "    ref.func 0\n"
                             "    ref.test (ref 1)\n"
                             "    ref.cast anyref\n"
                             "    struct.new 1\n"
                             "    struct.get_u 1 2\n"
                             "    array.new_fixed 2 3\n"
                             "    array.new_data 2 4\n"
                             "    array.init_elem 2 5\n"
                             "    array.copy 2 3\n"
                             "    select\n"
                             "    select (result i32)\n"
                             "    local.tee 6\n"
                             "    global.set 7\n"));
  }

  {
    WasmEdge::AST::InstrBuf Instrs;
    Instrs.appendIndex(OpCode::Table__get, 0);
    Instrs.appendIndices(OpCode::Table__copy, 0, 0);
    Instrs.appendIndices(OpCode::Table__copy, 1, 0);
    Instrs.appendIndices(OpCode::Table__init, 0, 2);
    Instrs.appendIndices(OpCode::Table__init, 1, 2);
    Instrs.appendIndex(OpCode::Elem__drop, 2);
    Instrs.appendIndex(OpCode::Memory__size, 0);
    Instrs.appendIndex(OpCode::Memory__grow, 1);
    Instrs.appendIndices(OpCode::Memory__copy, 0, 0);
    Instrs.appendIndices(OpCode::Memory__copy, 0, 1);
    Instrs.appendIndices(OpCode::Memory__init, 0, 2);
    Instrs.appendIndices(OpCode::Memory__init, 1, 2);
    Instrs.appendIndex(OpCode::Data__drop, 2);
    EXPECT_EQ(*Prt.printModule(createFuncModule(Instrs)),
              funcModuleText("    table.get 0\n"
                             "    table.copy\n"
                             "    table.copy 1 0\n"
                             "    table.init 2\n"
                             "    table.init 1 2\n"
                             "    elem.drop 2\n"
                             "    memory.size\n"
                             "    memory.grow 1\n"
                             "    memory.copy\n"
                             "    memory.copy 0 1\n"
                             "    memory.init 2\n"
                             "    memory.init 1 2\n"
                             "    data.drop 2\n"));
  }

  {
    std::vector<WasmEdge::AST::Instruction::CatchDescriptor> Catch(4);
    for (uint32_t I = 0; I < 4; I++) {
      Catch[I].IsRef = (I & 0x01U) != 0;
      Catch[I].IsAll = (I & 0x02U) != 0;
      Catch[I].TagIndex = 5;
      Catch[I].Jump.TargetIndex = I & 0x01U;
    }
    WasmEdge::BlockType Type;
    WasmEdge::AST::InstrBuf Instrs;
    Type.setEmpty();
    Instrs.appendBlock(OpCode::Block, Type);
    Instrs.appendBrCast(OpCode::Br_on_cast, 0, TypeCode::AnyRef,
                        WasmEdge::ValType(TypeCode::Ref, TypeCode::I31Ref));
    Type.setData(WasmEdge::ValType(TypeCode::I32));
    Instrs.appendTryTable(Type, Catch);
    Instrs.appendIndex(OpCode::Throw, 5);
    Instrs.append(OpCode::End);
    Instrs.append(OpCode::Throw_ref);
    Instrs.append(OpCode::End);
    EXPECT_EQ(
        *Prt.printModule(createFuncModule(Instrs)),
        funcModuleText("    block ;; label = @1\n"
                       "      br_on_cast 0 (;@1;) anyref (ref i31)\n"
                       "      try_table (result i32) (catch 5 0 (;@1;)) "
                       "(catch_ref 5 1) (catch_all 0 (;@1;)) (catch_all_ref 1) "
                       ";; label = @2\n"
                       "        throw 5\n"
                       "      end\n"
                       "      throw_ref\n"
                       "    end\n"));
  }
}

TEST(PrintModuleTest, PrintNameSection) {
  // 12. Test print the names of the name section as identifiers.
  //
  //   1.  Print the names of the module, the functions, and the locals.
  //   2.  Print a name that is not an identifier in the quoted form.
  //   3.  Print the index for a name that another index has, for an empty
  //       name, and for a name of an index out of range.
  //   4.  Print the names before a malformed subsection.
  //   5.  Print the last name of an index with two names.
  //   6.  Print the last local name of a function with two name maps.
  //   7.  Ignore the names of a subsection with a byte after them.

  using WasmEdge::OpCode;
  using WasmEdge::TypeCode;

  WasmEdge::AST::Module Module;
  Module.getTypeSection().getContent() = {createFuncType({TypeCode::I32}, {})};
  Module.getFunctionSection().getContent() = {0x00U, 0x00U, 0x00U, 0x00U};
  WasmEdge::AST::CodeSegment CodeSeg;
  CodeSeg.getLocals() = {{2, TypeCode::I64}};
  WasmEdge::AST::InstrBuf Instrs;
  Instrs.appendIndices(OpCode::Local__get, 0, 0);
  Instrs.appendIndices(OpCode::Local__get, 2, 0);
  Instrs.appendIndex(OpCode::Call, 1);
  Instrs.appendIndex(OpCode::Call, 2);
  Instrs.appendIndex(OpCode::Call, 3);
  Instrs.appendIndex(OpCode::Call, 4);
  CodeSeg.getExpr() = createExpr(Instrs);
  Module.getCodeSection().getContent() = {CodeSeg, CodeSeg, CodeSeg, CodeSeg};
  WasmEdge::AST::CustomSection Sec;
  Sec.setName("name");
  Sec.getContent() = {
      0x00U, 0x04U,                      // Module name subsection
      0x03U, 0x6DU, 0x6FU, 0x64U,        // Module name "mod"
      0x01U, 0x13U,                      // Function name subsection
      0x05U,                             // Vector length = 5
      0x00U, 0x01U, 0x66U,               // Function 0 "f"
      0x01U, 0x03U, 0x61U, 0x20U, 0x22U, // Function 1 "a \""
      0x02U, 0x01U, 0x66U,               // Function 2 "f"
      0x03U, 0x00U,                      // Function 3 ""
      0x04U, 0x03U, 0x6FU, 0x75U, 0x74U, // Function 4 "out"
      0x02U, 0x13U,                      // Local name subsection
      0x02U,                             // Vector length = 2
      0x00U,                             // Function 0
      0x04U,                             // Vector length = 4
      0x00U, 0x01U, 0x70U,               // Local 0 "p"
      0x02U, 0x01U, 0x78U,               // Local 2 "x"
      0x02U, 0x01U, 0x6CU,               // Local 2 "l"
      0x03U, 0x00U,                      // Local 3 ""
      0x00U,                             // Function 0
      0x01U,                             // Vector length = 1
      0x00U, 0x01U, 0x71U,               // Local 0 "q"
      0x04U, 0x05U,                      // Type name subsection
      0x01U,                             // Vector length = 1
      0x00U, 0x01U, 0x74U,               // Type 0 "t"
      0x00U,                             // Byte after the names
      0x07U, 0x7FU                       // Truncated subsection
  };
  Module.getCustomSections() = {Sec};
  const std::string Body = "    local.get 0\n"
                           "    local.get 2\n"
                           "    call $\"a \\22\"\n"
                           "    call 2\n"
                           "    call 3\n"
                           "    call 4\n"
                           "  )\n";
  EXPECT_EQ(*Prt.printModule(Module),
            "(module $mod\n"
            "  (type (;0;) (func (param i32)))\n"
            "  (func $f (;0;) (type 0) (param $q i32)\n"
            "    (local i64) (local $l i64)\n"
            "    local.get $q\n"
            "    local.get $l\n"
            "    call $\"a \\22\"\n"
            "    call 2\n"
            "    call 3\n"
            "    call 4\n"
            "  )\n"
            "  (func $\"a \\22\" (;1;) (type 0) (param i32)\n"
            "    (local i64 i64)\n" +
                Body +
                "  (func (;2;) (type 0) (param i32)\n"
                "    (local i64 i64)\n" +
                Body +
                "  (func (;3;) (type 0) (param i32)\n"
                "    (local i64 i64)\n" +
                Body + ")\n");
}

TEST(PrintModuleTest, PrintSkeleton) {
  // 13. Test print the outline of a module.
  //
  //   1.  Print "..." in place of the body of a function, and of the content
  //       of a segment and of a custom section.

  using WasmEdge::OpCode;
  using WasmEdge::TypeCode;

  WasmEdge::AST::InstrBuf Nop;
  Nop.append(OpCode::Nop);
  WasmEdge::AST::InstrBuf RefFunc;
  RefFunc.appendIndex(OpCode::Ref__func, 0);
  WasmEdge::AST::Module Module = createFuncModule(Nop);
  Module.getTypeSection().setStartOffset(20);
  Module.getCodeSection().getContent()[0].getLocals() = {{1, TypeCode::I32}};
  WasmEdge::AST::ElementSegment Active;
  Active.setRefType(WasmEdge::ValType(TypeCode::Ref, TypeCode::FuncRef));
  Active.getExpr() = createExpr(createI32Const(0));
  Active.getInitExprs() = {createExpr(RefFunc)};
  WasmEdge::AST::ElementSegment Declarative = Active;
  Declarative.setMode(WasmEdge::AST::ElementSegment::ElemMode::Declarative);
  Module.getElementSection().getContent() = {Active, Declarative};
  WasmEdge::AST::DataSegment Data;
  Data.getExpr() = createExpr(createI32Const(8));
  Data.getData() = {'h', 'i'};
  WasmEdge::AST::DataSegment Passive;
  Passive.setMode(WasmEdge::AST::DataSegment::DataMode::Passive);
  Module.getDataSection().getContent() = {Data, Passive};
  WasmEdge::AST::CustomSection Sec;
  Sec.setName("c");
  Sec.setStartOffset(10);
  Sec.getContent() = {0x00U};
  Module.getCustomSections() = {Sec};

  WasmEdge::Loader::Printer Skeleton(Conf);
  Skeleton.setSkeleton(true);
  EXPECT_EQ(*Skeleton.printModule(Module),
            "(module\n"
            "  (@custom \"c\" (before first) ...)\n"
            "  (type (;0;) (func))\n"
            "  (elem (;0;) (i32.const 0) ...)\n"
            "  (elem (;1;) declare ...)\n"
            "  (func (;0;) (type 0) ...)\n"
            "  (data (;0;) (i32.const 8) ...)\n"
            "  (data (;1;) ...)\n"
            ")\n");
}

TEST(PrintModuleTest, PrintFoldedForm) {
  // 14. Test print the instructions in the folded form.
  //
  //   1.  Print an instruction with the instructions that give its operands.
  //   2.  Print the blocks, and an if with its condition and its branches.
  //   3.  Print an instruction that takes a part of the results of another
  //       one without operands.
  //   4.  Print a constant expression on one line.
  //   5.  Print a deep chain of operands.

  using WasmEdge::OpCode;
  using WasmEdge::TypeCode;

  WasmEdge::Loader::Printer Folded(Conf);
  Folded.setFoldInstructions(true);
  WasmEdge::BlockType Type;
  Type.setEmpty();

  {
    WasmEdge::AST::InstrBuf Instrs;
    Instrs.appendNum(OpCode::I32__const, UINT32_C(1));
    Instrs.appendNum(OpCode::I32__const, UINT32_C(2));
    Instrs.appendIndex(OpCode::Call, 1);
    Instrs.append(OpCode::Drop);
    Instrs.appendBlock(OpCode::Block, Type);
    Instrs.append(OpCode::End);
    Instrs.appendNum(OpCode::I32__const, UINT32_C(0));
    Instrs.appendBlock(OpCode::If, Type);
    Instrs.append(OpCode::Nop);
    Instrs.append(OpCode::Else);
    Instrs.appendIndex(OpCode::Call, 2);
    Instrs.append(OpCode::I32__add);
    Instrs.append(OpCode::Drop);
    Instrs.append(OpCode::End);
    Instrs.appendIndex(OpCode::Call, 2);
    Instrs.append(OpCode::Drop);
    WasmEdge::AST::Module Module = createFuncModule(Instrs);
    Module.getTypeSection().getContent().push_back(
        createFuncType({TypeCode::I32, TypeCode::I32}, {TypeCode::I32}));
    Module.getTypeSection().getContent().push_back(
        createFuncType({}, {TypeCode::I32, TypeCode::I32}));
    Module.getFunctionSection().getContent() = {0x00U, 0x01U, 0x02U};
    Module.getCodeSection().getContent().resize(3);
    Module.getCodeSection().getContent()[1].getExpr() = createExpr({});
    Module.getCodeSection().getContent()[2].getExpr() = createExpr({});
    WasmEdge::AST::GlobalSegment Global;
    Global.getGlobalType() =
        WasmEdge::AST::GlobalType(TypeCode::I32, WasmEdge::ValMut::Const);
    WasmEdge::AST::InstrBuf Sum;
    Sum.appendNum(OpCode::I32__const, UINT32_C(1));
    Sum.appendNum(OpCode::I32__const, UINT32_C(2));
    Sum.append(OpCode::I32__add);
    Global.getExpr() = createExpr(Sum);
    Module.getGlobalSection().getContent() = {Global};
    EXPECT_EQ(*Folded.printModule(Module),
              "(module\n"
              "  (type (;0;) (func))\n"
              "  (type (;1;) (func (param i32 i32) (result i32)))\n"
              "  (type (;2;) (func (result i32 i32)))\n"
              "  (global (;0;) i32 (i32.add (i32.const 1) (i32.const 2)))\n"
              "  (func (;0;) (type 0)\n"
              "    (drop\n"
              "      (call 1\n"
              "        (i32.const 1)\n"
              "        (i32.const 2)))\n"
              "    (block ;; label = @1\n"
              "    )\n"
              "    (if ;; label = @1\n"
              "      (i32.const 0)\n"
              "      (then\n"
              "        (nop))\n"
              "      (else\n"
              "        (drop\n"
              "          (i32.add\n"
              "            (call 2)))))\n"
              "    (call 2)\n"
              "    (drop)\n"
              "  )\n"
              "  (func (;1;) (type 1) (param i32 i32) (result i32))\n"
              "  (func (;2;) (type 2) (result i32 i32))\n"
              ")\n");
  }

  {
    // Each instruction takes the one before it, so the form has the depth of
    // the count of the instructions.
    WasmEdge::AST::InstrBuf Instrs;
    Instrs.appendNum(OpCode::I32__const, UINT32_C(0));
    for (uint32_t I = 0; I < 50000; I++) {
      Instrs.append(OpCode::I32__eqz);
    }
    Instrs.append(OpCode::Drop);
    const auto Text = Folded.printModule(createFuncModule(Instrs));
    ASSERT_TRUE(Text);
    EXPECT_EQ(Text->substr(0, 63), "(module\n"
                                   "  (type (;0;) (func))\n"
                                   "  (func (;0;) (type 0)\n"
                                   "    (drop\n");
    EXPECT_EQ(Text->substr(Text->size() - 20),
              std::string(13, ')') + "\n  )\n)\n");
  }
}

TEST(PrintModuleTest, PrintNameUnnamed) {
  // 15. Test print an identifier for each index.
  //
  //   1.  Print the identifiers of the indices without a name, and of the
  //       labels of the blocks.
  //   2.  Print the index that is out of range, and the label of the function
  //       body.
  //   3.  Print the made identifier in place of a name of its form.

  using WasmEdge::OpCode;
  using WasmEdge::TypeCode;

  WasmEdge::BlockType Type;
  Type.setEmpty();
  WasmEdge::AST::InstrBuf Instrs;
  Instrs.appendBlock(OpCode::Block, Type);
  Instrs.appendIndices(OpCode::Local__get, 0, 0);
  Instrs.appendJump(OpCode::Br, 0);
  Instrs.appendJump(OpCode::Br, 1);
  Instrs.append(OpCode::End);
  Instrs.appendIndex(OpCode::Call, 0);
  Instrs.appendIndex(OpCode::Call, 7);
  Instrs.appendIndices(OpCode::Local__get, 5, 0);
  WasmEdge::AST::Module Module;
  Module.getTypeSection().getContent() = {createFuncType({TypeCode::I32}, {})};
  WasmEdge::AST::ImportDesc Func;
  Func.setModuleName("env");
  Func.setExternalName("f");
  Func.setExternalType(WasmEdge::ExternalType::Function);
  Func.setExternalFuncTypeIdx(0);
  Module.getImportSection().getContent() = {Func};
  Module.getFunctionSection().getContent() = {0x00U};
  Module.getMemorySection().getContent() = {WasmEdge::AST::MemoryType(1)};
  WasmEdge::AST::ExportDesc Memory;
  Memory.setExternalName("m");
  Memory.setExternalType(WasmEdge::ExternalType::Memory);
  Memory.setExternalIndex(0);
  Module.getExportSection().getContent() = {Memory};
  WasmEdge::AST::CodeSegment CodeSeg;
  CodeSeg.getLocals() = {{1, TypeCode::I64}};
  CodeSeg.getExpr() = createExpr(Instrs);
  Module.getCodeSection().getContent() = {CodeSeg};
  WasmEdge::AST::CustomSection Sec;
  Sec.setName("name");
  Sec.getContent() = {
      0x01U, 0x0CU,                                           // Function names
      0x02U,                                                  // Vector length
      0x00U, 0x06U, 0x23U, 0x66U, 0x75U, 0x6EU, 0x63U, 0x39U, // 0 "#func9"
      0x01U, 0x01U, 0x67U                                     // 1 "g"
  };
  Module.getCustomSections() = {Sec};

  WasmEdge::Loader::Printer Named(Conf);
  Named.setNameUnnamed(true);
  EXPECT_EQ(*Named.printModule(Module),
            "(module\n"
            "  (type $#type0 (;0;) (func (param i32)))\n"
            "  (import \"env\" \"f\" (func $#func0 (;0;) (type $#type0)))\n"
            "  (memory $#memory0 (;0;) 1)\n"
            "  (export \"m\" (memory $#memory0))\n"
            "  (func $g (;1;) (type $#type0) (param $#local0 i32)\n"
            "    (local $#local1 i64)\n"
            "    block $#label0\n"
            "      local.get $#local0\n"
            "      br $#label0\n"
            "      br 1\n"
            "    end\n"
            "    call $#func0\n"
            "    call 7\n"
            "    local.get 5\n"
            "  )\n"
            ")\n");
}

TEST(PrintModuleTest, PrintToStream) {
  // 16. Test print module to a stream.
  //
  //   1.  Print the text of the string form.
  //   2.  Print a long module a piece at a time.
  //   3.  Print nothing of a module that does not print.

  using WasmEdge::OpCode;
  using WasmEdge::TypeCode;

  // A stream buffer that keeps the text and the size of its largest piece.
  struct PieceBuf : std::streambuf {
    std::streamsize xsputn(const char *Str, std::streamsize Size) override {
      Text.append(Str, static_cast<size_t>(Size));
      MaxPiece = std::max(MaxPiece, Size);
      return Size;
    }
    std::string Text;
    std::streamsize MaxPiece = 0;
  };

  {
    WasmEdge::AST::InstrBuf Instrs;
    Instrs.appendNum(OpCode::I32__const, UINT32_C(1));
    Instrs.append(OpCode::Drop);
    WasmEdge::AST::Module Module = createFuncModule(Instrs);
    std::ostringstream OS;
    ASSERT_TRUE(Prt.printModule(Module, OS));
    EXPECT_EQ(OS.str(), funcModuleText("    i32.const 1\n    drop\n"));
  }

  {
    // Each of the 8 functions has 50000 locals, which are one long line.
    WasmEdge::AST::Module Module = createFuncModule({});
    WasmEdge::AST::CodeSegment CodeSeg =
        Module.getCodeSection().getContent()[0];
    CodeSeg.getLocals() = {{50000, TypeCode::I32}};
    Module.getFunctionSection().getContent().assign(8, 0x00U);
    Module.getCodeSection().getContent().assign(8, CodeSeg);
    PieceBuf Buf;
    std::ostream OS(&Buf);
    ASSERT_TRUE(Prt.printModule(Module, OS));
    const auto Text = Prt.printModule(Module);
    ASSERT_TRUE(Text);
    EXPECT_EQ(Buf.Text, *Text);
    EXPECT_LT(static_cast<size_t>(Buf.MaxPiece), Text->size() / 4);
  }

  {
    // The second function has too many locals.
    WasmEdge::AST::Module Module = createFuncModule({});
    WasmEdge::AST::CodeSegment CodeSeg =
        Module.getCodeSection().getContent()[0];
    CodeSeg.getLocals() = {{50001, TypeCode::I32}};
    Module.getFunctionSection().getContent().push_back(0x00U);
    Module.getCodeSection().getContent().push_back(CodeSeg);
    EXPECT_FALSE(Prt.checkModule(Module));
    PieceBuf Buf;
    std::ostream OS(&Buf);
    auto Res = Prt.printModule(Module, OS);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::TooManyLocals);
    EXPECT_TRUE(Buf.Text.empty());
  }
}

} // namespace
