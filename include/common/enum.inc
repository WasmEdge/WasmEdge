// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/common/enum.inc - Enumerations ---------------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains all enumerations of WasmEdge.
///
//===----------------------------------------------------------------------===//

#ifndef Line
#error "this header file must not be included directly"
#endif

// enum_ast.hpp

#ifdef UseASTNodeAttr
#define A Line

// Core WASM AST
A(Module, "module")
A(Sec_Custom, "custom section")
A(Sec_Type, "type section")
A(Sec_Import, "import section")
A(Sec_Function, "function section")
A(Sec_Table, "table section")
A(Sec_Memory, "memory section")
A(Sec_Global, "global section")
A(Sec_Export, "export section")
A(Sec_Start, "start section")
A(Sec_Element, "element section")
A(Sec_Code, "code section")
A(Sec_Data, "data section")
A(Sec_DataCount, "data count section")
A(Sec_Tag, "tag section")
A(Desc_Import, "import description")
A(Desc_Export, "export description")
A(Seg_Table, "table segment")
A(Seg_Global, "global segment")
A(Seg_Element, "element segment")
A(Seg_Code, "code segment")
A(Seg_Data, "data segment")
A(Type_Rec, "recursive type")
A(Type_Sub, "sub type")
A(Type_Limit, "limit")
A(Type_Function, "function type")
A(Type_Memory, "memory type")
A(Type_Table, "table type")
A(Type_Global, "global type")
A(Type_Tag, "tag type")
A(Expression, "expression")
A(Instruction, "instruction")
// AOT section is not in the spec and is used only by WasmEdge for AOT/JIT.
A(Sec_AOT, "aot section")
// Component model AST
A(Component, "component model module")
A(Comp_Sec_CoreMod, "component core:module section")
A(Comp_Sec_CoreInstance, "component core:instance section")
A(Comp_Sec_CoreType, "component core:type section")
A(Comp_Sec_Component, "component nested-component section")
A(Comp_Sec_Instance, "component instance section")
A(Comp_Sec_Alias, "component alias section")
A(Comp_Sec_Type, "component type section")
A(Comp_Sec_Canon, "component canonical section")
A(Comp_Sec_Start, "component start section")
A(Comp_Sec_Import, "component import section")
A(Comp_Sec_Export, "component export section")
A(Comp_Sec_Value, "component value section")
A(Comp_CoreInstance, "component core:instance expr")
A(Comp_CoreInstanceArg, "component core:instance arg")
A(Comp_CoreInlineExport, "component core:inlineexport")
A(Comp_Instance, "component instance expr")
A(Comp_InstanceArg, "component instance arg")
A(Comp_InlineExport, "component inlineexport")
A(Comp_Sort, "component sort")
A(Comp_Alias, "component alias")
A(Comp_CoreDefType, "component core:deftype")
A(Comp_DefType, "component deftype")
A(Comp_DefValType, "component defvaltype")
A(Comp_FuncType, "component functype")
A(Comp_ComponentType, "component componenttype")
A(Comp_InstanceType, "component instancetype")
A(Comp_ResourceType, "component resourcetype")
A(Comp_Start, "component start")
A(Comp_Canonical, "component canonical")
A(Comp_CanonOpt, "component canonical option")
A(Comp_Import, "component import")
A(Comp_Export, "component export")
A(Comp_Desc_CoreImport, "component core:importdesc")
A(Comp_Desc_Extern, "component extern desc")
A(Comp_Decl_CoreImport, "component core:importdecl")
A(Comp_Decl_CoreExport, "component core:exportdecl")
A(Comp_Decl_CoreModule, "component core:moduledecl")
A(Comp_Decl_Import, "component importdecl")
A(Comp_Decl_Export, "component exportdecl")
A(Comp_Decl_Instance, "component instancedecl")
A(Comp_Decl_Component, "component componentdecl")
A(Comp_Type_Record, "component record type")
A(Comp_Type_Variant, "component variant type")
A(Comp_Type_List, "component list type")
A(Comp_Type_Tuple, "component tuple type")
A(Comp_Type_Flags, "component flags type")
A(Comp_Type_Enum, "component enum type")
A(Comp_Type_Option, "component option type")
A(Comp_Type_Result, "component result type")
A(Comp_Type_Own, "component own type")
A(Comp_Type_Borrow, "component borrow type")
A(Comp_Type_Stream, "component stream type")
A(Comp_Type_Future, "component future type")
A(Comp_Type_Map, "component map type")
A(Comp_LabelValType, "component labelvaltype")
A(Comp_ValueType, "component valuetype")

#undef A
#endif // UseASTNodeAttr

#ifdef UseOpCode
#define O Line
#define OFB Line_FB
#define OFC Line_FC
#define OFD Line_FD
#define OFE Line_FE

// OpCode:
//   NAME | STRING | CODE [ | EXTEND ]

// Control instructions (part 1)
O(Unreachable, "unreachable", 0x00)
O(Nop, "nop", 0x01)
O(Block, "block", 0x02)
O(Loop, "loop", 0x03)
O(If, "if", 0x04)
O(Else, "else", 0x05)
// 0x06: Reserved (previous "try" for old EH proposal)
// 0x07: Reserved (previous "catch" for old EH proposal)
O(Throw, "throw", 0x08)
// 0x09: Reserved (previous "rethrow" for old EH proposal)
O(Throw_ref, "throw_ref", 0x0A)
O(End, "end", 0x0B)
O(Br, "br", 0x0C)
O(Br_if, "br_if", 0x0D)
O(Br_table, "br_table", 0x0E)
O(Return, "return", 0x0F)
O(Call, "call", 0x10)
O(Call_indirect, "call_indirect", 0x11)
O(Return_call, "return_call", 0x12)
O(Return_call_indirect, "return_call_indirect", 0x13)
O(Call_ref, "call_ref", 0x14)
O(Return_call_ref, "return_call_ref", 0x15)
// 0x16: Reserved
// 0x17: Reserved
// 0x18: Reserved (previous "delegate" for old EH proposal)
// 0x19: Reserved (previous "catch_all" for old EH proposal)

// Parametric Instructions
O(Drop, "drop", 0x1A)
O(Select, "select", 0x1B)
O(Select_t, "select", 0x1C)
// 0x1D: Reserved
// 0x1E: Reserved

// Control instructions (part 2)
O(Try_table, "try_table", 0x1F)

// Variable Instructions
O(Local__get, "local.get", 0x20)
O(Local__set, "local.set", 0x21)
O(Local__tee, "local.tee", 0x22)
O(Global__get, "global.get", 0x23)
O(Global__set, "global.set", 0x24)

// Table Instructions (part 1)
O(Table__get, "table.get", 0x25)
O(Table__set, "table.set", 0x26)
// 0x27: Reserved

// Memory Instructions (part 1)
O(I32__load, "i32.load", 0x28)
O(I64__load, "i64.load", 0x29)
O(F32__load, "f32.load", 0x2A)
O(F64__load, "f64.load", 0x2B)
O(I32__load8_s, "i32.load8_s", 0x2C)
O(I32__load8_u, "i32.load8_u", 0x2D)
O(I32__load16_s, "i32.load16_s", 0x2E)
O(I32__load16_u, "i32.load16_u", 0x2F)
O(I64__load8_s, "i64.load8_s", 0x30)
O(I64__load8_u, "i64.load8_u", 0x31)
O(I64__load16_s, "i64.load16_s", 0x32)
O(I64__load16_u, "i64.load16_u", 0x33)
O(I64__load32_s, "i64.load32_s", 0x34)
O(I64__load32_u, "i64.load32_u", 0x35)
O(I32__store, "i32.store", 0x36)
O(I64__store, "i64.store", 0x37)
O(F32__store, "f32.store", 0x38)
O(F64__store, "f64.store", 0x39)
O(I32__store8, "i32.store8", 0x3A)
O(I32__store16, "i32.store16", 0x3B)
O(I64__store8, "i64.store8", 0x3C)
O(I64__store16, "i64.store16", 0x3D)
O(I64__store32, "i64.store32", 0x3E)
O(Memory__size, "memory.size", 0x3F)
O(Memory__grow, "memory.grow", 0x40)

// Const numeric instructions
O(I32__const, "i32.const", 0x41)
O(I64__const, "i64.const", 0x42)
O(F32__const, "f32.const", 0x43)
O(F64__const, "f64.const", 0x44)

// Numeric instructions
O(I32__eqz, "i32.eqz", 0x45)
O(I32__eq, "i32.eq", 0x46)
O(I32__ne, "i32.ne", 0x47)
O(I32__lt_s, "i32.lt_s", 0x48)
O(I32__lt_u, "i32.lt_u", 0x49)
O(I32__gt_s, "i32.gt_s", 0x4A)
O(I32__gt_u, "i32.gt_u", 0x4B)
O(I32__le_s, "i32.le_s", 0x4C)
O(I32__le_u, "i32.le_u", 0x4D)
O(I32__ge_s, "i32.ge_s", 0x4E)
O(I32__ge_u, "i32.ge_u", 0x4F)
O(I64__eqz, "i64.eqz", 0x50)
O(I64__eq, "i64.eq", 0x51)
O(I64__ne, "i64.ne", 0x52)
O(I64__lt_s, "i64.lt_s", 0x53)
O(I64__lt_u, "i64.lt_u", 0x54)
O(I64__gt_s, "i64.gt_s", 0x55)
O(I64__gt_u, "i64.gt_u", 0x56)
O(I64__le_s, "i64.le_s", 0x57)
O(I64__le_u, "i64.le_u", 0x58)
O(I64__ge_s, "i64.ge_s", 0x59)
O(I64__ge_u, "i64.ge_u", 0x5A)
O(F32__eq, "f32.eq", 0x5B)
O(F32__ne, "f32.ne", 0x5C)
O(F32__lt, "f32.lt", 0x5D)
O(F32__gt, "f32.gt", 0x5E)
O(F32__le, "f32.le", 0x5F)
O(F32__ge, "f32.ge", 0x60)
O(F64__eq, "f64.eq", 0x61)
O(F64__ne, "f64.ne", 0x62)
O(F64__lt, "f64.lt", 0x63)
O(F64__gt, "f64.gt", 0x64)
O(F64__le, "f64.le", 0x65)
O(F64__ge, "f64.ge", 0x66)
O(I32__clz, "i32.clz", 0x67)
O(I32__ctz, "i32.ctz", 0x68)
O(I32__popcnt, "i32.popcnt", 0x69)
O(I32__add, "i32.add", 0x6A)
O(I32__sub, "i32.sub", 0x6B)
O(I32__mul, "i32.mul", 0x6C)
O(I32__div_s, "i32.div_s", 0x6D)
O(I32__div_u, "i32.div_u", 0x6E)
O(I32__rem_s, "i32.rem_s", 0x6F)
O(I32__rem_u, "i32.rem_u", 0x70)
O(I32__and, "i32.and", 0x71)
O(I32__or, "i32.or", 0x72)
O(I32__xor, "i32.xor", 0x73)
O(I32__shl, "i32.shl", 0x74)
O(I32__shr_s, "i32.shr_s", 0x75)
O(I32__shr_u, "i32.shr_u", 0x76)
O(I32__rotl, "i32.rotl", 0x77)
O(I32__rotr, "i32.rotr", 0x78)
O(I64__clz, "i64.clz", 0x79)
O(I64__ctz, "i64.ctz", 0x7A)
O(I64__popcnt, "i64.popcnt", 0x7B)
O(I64__add, "i64.add", 0x7C)
O(I64__sub, "i64.sub", 0x7D)
O(I64__mul, "i64.mul", 0x7E)
O(I64__div_s, "i64.div_s", 0x7F)
O(I64__div_u, "i64.div_u", 0x80)
O(I64__rem_s, "i64.rem_s", 0x81)
O(I64__rem_u, "i64.rem_u", 0x82)
O(I64__and, "i64.and", 0x83)
O(I64__or, "i64.or", 0x84)
O(I64__xor, "i64.xor", 0x85)
O(I64__shl, "i64.shl", 0x86)
O(I64__shr_s, "i64.shr_s", 0x87)
O(I64__shr_u, "i64.shr_u", 0x88)
O(I64__rotl, "i64.rotl", 0x89)
O(I64__rotr, "i64.rotr", 0x8A)
O(F32__abs, "f32.abs", 0x8B)
O(F32__neg, "f32.neg", 0x8C)
O(F32__ceil, "f32.ceil", 0x8D)
O(F32__floor, "f32.floor", 0x8E)
O(F32__trunc, "f32.trunc", 0x8F)
O(F32__nearest, "f32.nearest", 0x90)
O(F32__sqrt, "f32.sqrt", 0x91)
O(F32__add, "f32.add", 0x92)
O(F32__sub, "f32.sub", 0x93)
O(F32__mul, "f32.mul", 0x94)
O(F32__div, "f32.div", 0x95)
O(F32__min, "f32.min", 0x96)
O(F32__max, "f32.max", 0x97)
O(F32__copysign, "f32.copysign", 0x98)
O(F64__abs, "f64.abs", 0x99)
O(F64__neg, "f64.neg", 0x9A)
O(F64__ceil, "f64.ceil", 0x9B)
O(F64__floor, "f64.floor", 0x9C)
O(F64__trunc, "f64.trunc", 0x9D)
O(F64__nearest, "f64.nearest", 0x9E)
O(F64__sqrt, "f64.sqrt", 0x9F)
O(F64__add, "f64.add", 0xA0)
O(F64__sub, "f64.sub", 0xA1)
O(F64__mul, "f64.mul", 0xA2)
O(F64__div, "f64.div", 0xA3)
O(F64__min, "f64.min", 0xA4)
O(F64__max, "f64.max", 0xA5)
O(F64__copysign, "f64.copysign", 0xA6)
O(I32__wrap_i64, "i32.wrap_i64", 0xA7)
O(I32__trunc_f32_s, "i32.trunc_f32_s", 0xA8)
O(I32__trunc_f32_u, "i32.trunc_f32_u", 0xA9)
O(I32__trunc_f64_s, "i32.trunc_f64_s", 0xAA)
O(I32__trunc_f64_u, "i32.trunc_f64_u", 0xAB)
O(I64__extend_i32_s, "i64.extend_i32_s", 0xAC)
O(I64__extend_i32_u, "i64.extend_i32_u", 0xAD)
O(I64__trunc_f32_s, "i64.trunc_f32_s", 0xAE)
O(I64__trunc_f32_u, "i64.trunc_f32_u", 0xAF)
O(I64__trunc_f64_s, "i64.trunc_f64_s", 0xB0)
O(I64__trunc_f64_u, "i64.trunc_f64_u", 0xB1)
O(F32__convert_i32_s, "f32.convert_i32_s", 0xB2)
O(F32__convert_i32_u, "f32.convert_i32_u", 0xB3)
O(F32__convert_i64_s, "f32.convert_i64_s", 0xB4)
O(F32__convert_i64_u, "f32.convert_i64_u", 0xB5)
O(F32__demote_f64, "f32.demote_f64", 0xB6)
O(F64__convert_i32_s, "f64.convert_i32_s", 0xB7)
O(F64__convert_i32_u, "f64.convert_i32_u", 0xB8)
O(F64__convert_i64_s, "f64.convert_i64_s", 0xB9)
O(F64__convert_i64_u, "f64.convert_i64_u", 0xBA)
O(F64__promote_f32, "f64.promote_f32", 0xBB)
O(I32__reinterpret_f32, "i32.reinterpret_f32", 0xBC)
O(I64__reinterpret_f64, "i64.reinterpret_f64", 0xBD)
O(F32__reinterpret_i32, "f32.reinterpret_i32", 0xBE)
O(F64__reinterpret_i64, "f64.reinterpret_i64", 0xBF)
O(I32__extend8_s, "i32.extend8_s", 0xC0)
O(I32__extend16_s, "i32.extend16_s", 0xC1)
O(I64__extend8_s, "i64.extend8_s", 0xC2)
O(I64__extend16_s, "i64.extend16_s", 0xC3)
O(I64__extend32_s, "i64.extend32_s", 0xC4)
// 0xC5 ~ 0xCF: Reserved

// Reference Instructions
O(Ref__null, "ref.null", 0xD0)
O(Ref__is_null, "ref.is_null", 0xD1)
O(Ref__func, "ref.func", 0xD2)
O(Ref__eq, "ref.eq", 0xD3)
O(Ref__as_non_null, "ref.as_non_null", 0xD4)

// Control Instructions (part 3)
O(Br_on_null, "br_on_null", 0xD5)
O(Br_on_non_null, "br_on_non_null", 0xD6)
// 0xD7 ~ 0xFA: Reserved

// 0xFB prefix - GC Instructions
OFB(Struct__new, "struct.new", 0xFB, 0)
OFB(Struct__new_default, "struct.new_default", 0xFB, 1)
OFB(Struct__get, "struct.get", 0xFB, 2)
OFB(Struct__get_s, "struct.get_s", 0xFB, 3)
OFB(Struct__get_u, "struct.get_u", 0xFB, 4)
OFB(Struct__set, "struct.set", 0xFB, 5)
OFB(Array__new, "array.new", 0xFB, 6)
OFB(Array__new_default, "array.new_default", 0xFB, 7)
OFB(Array__new_fixed, "array.new_fixed", 0xFB, 8)
OFB(Array__new_data, "array.new_data", 0xFB, 9)
OFB(Array__new_elem, "array.new_elem", 0xFB, 10)
OFB(Array__get, "array.get", 0xFB, 11)
OFB(Array__get_s, "array.get_s", 0xFB, 12)
OFB(Array__get_u, "array.get_u", 0xFB, 13)
OFB(Array__set, "array.set", 0xFB, 14)
OFB(Array__len, "array.len", 0xFB, 15)
OFB(Array__fill, "array.fill", 0xFB, 16)
OFB(Array__copy, "array.copy", 0xFB, 17)
OFB(Array__init_data, "array.init_data", 0xFB, 18)
OFB(Array__init_elem, "array.init_elem", 0xFB, 19)
OFB(Ref__test, "ref.test (ref)", 0xFB, 20)
OFB(Ref__test_null, "ref.test (ref.null)", 0xFB, 21)
OFB(Ref__cast, "ref.cast (ref)", 0xFB, 22)
OFB(Ref__cast_null, "ref.cast (ref.null)", 0xFB, 23)
OFB(Br_on_cast, "br_on_cast", 0xFB, 24)
OFB(Br_on_cast_fail, "br_on_cast_fail", 0xFB, 25)
OFB(Any__convert_extern, "any.convert_extern", 0xFB, 26)
OFB(Extern__convert_any, "extern.convert_any", 0xFB, 27)
OFB(Ref__i31, "ref.i31", 0xFB, 28)
OFB(I31__get_s, "i31.get_s", 0xFB, 29)
OFB(I31__get_u, "i31.get_u", 0xFB, 30)

// 0xFC prefix - Saturating Truncation Instructions
OFC(I32__trunc_sat_f32_s, "i32.trunc_sat_f32_s", 0xFC, 0)
OFC(I32__trunc_sat_f32_u, "i32.trunc_sat_f32_u", 0xFC, 1)
OFC(I32__trunc_sat_f64_s, "i32.trunc_sat_f64_s", 0xFC, 2)
OFC(I32__trunc_sat_f64_u, "i32.trunc_sat_f64_u", 0xFC, 3)
OFC(I64__trunc_sat_f32_s, "i64.trunc_sat_f32_s", 0xFC, 4)
OFC(I64__trunc_sat_f32_u, "i64.trunc_sat_f32_u", 0xFC, 5)
OFC(I64__trunc_sat_f64_s, "i64.trunc_sat_f64_s", 0xFC, 6)
OFC(I64__trunc_sat_f64_u, "i64.trunc_sat_f64_u", 0xFC, 7)

// 0xFC prefix - Memory Instructions (part 2)
OFC(Memory__init, "memory.init", 0xFC, 8)
OFC(Data__drop, "data.drop", 0xFC, 9)
OFC(Memory__copy, "memory.copy", 0xFC, 10)
OFC(Memory__fill, "memory.fill", 0xFC, 11)

// 0xFC prefix - Table Instructions (part 2)
OFC(Table__init, "table.init", 0xFC, 12)
OFC(Elem__drop, "elem.drop", 0xFC, 13)
OFC(Table__copy, "table.copy", 0xFC, 14)
OFC(Table__grow, "table.grow", 0xFC, 15)
OFC(Table__size, "table.size", 0xFC, 16)
OFC(Table__fill, "table.fill", 0xFC, 17)

// 0xFC prefix - Wide Arithmetic Instructions
OFC(I64__add128, "i64.add128", 0xFC, 19)
OFC(I64__sub128, "i64.sub128", 0xFC, 20)
OFC(I64__mul_wide_s, "i64.mul_wide_s", 0xFC, 21)
OFC(I64__mul_wide_u, "i64.mul_wide_u", 0xFC, 22)

// 0xFD prefix - Vector Memory Instructions (part 1)
OFD(V128__load, "v128.load", 0xFD, 0)
OFD(V128__load8x8_s, "v128.load8x8_s", 0xFD, 1)
OFD(V128__load8x8_u, "v128.load8x8_u", 0xFD, 2)
OFD(V128__load16x4_s, "v128.load16x4_s", 0xFD, 3)
OFD(V128__load16x4_u, "v128.load16x4_u", 0xFD, 4)
OFD(V128__load32x2_s, "v128.load32x2_s", 0xFD, 5)
OFD(V128__load32x2_u, "v128.load32x2_u", 0xFD, 6)
OFD(V128__load8_splat, "v128.load8_splat", 0xFD, 7)
OFD(V128__load16_splat, "v128.load16_splat", 0xFD, 8)
OFD(V128__load32_splat, "v128.load32_splat", 0xFD, 9)
OFD(V128__load64_splat, "v128.load64_splat", 0xFD, 10)
OFD(V128__store, "v128.store", 0xFD, 11)

// 0xFD prefix - Vector Numeric Instructions (part 1)
OFD(V128__const, "v128.const", 0xFD, 12)
OFD(I8x16__shuffle, "i8x16.shuffle", 0xFD, 13)
OFD(I8x16__swizzle, "i8x16.swizzle", 0xFD, 14)
OFD(I8x16__splat, "i8x16.splat", 0xFD, 15)
OFD(I16x8__splat, "i16x8.splat", 0xFD, 16)
OFD(I32x4__splat, "i32x4.splat", 0xFD, 17)
OFD(I64x2__splat, "i64x2.splat", 0xFD, 18)
OFD(F32x4__splat, "f32x4.splat", 0xFD, 19)
OFD(F64x2__splat, "f64x2.splat", 0xFD, 20)

// 0xFD prefix - Vector Lane Instructions
OFD(I8x16__extract_lane_s, "i8x16.extract_lane_s", 0xFD, 21)
OFD(I8x16__extract_lane_u, "i8x16.extract_lane_u", 0xFD, 22)
OFD(I8x16__replace_lane, "i8x16.replace_lane", 0xFD, 23)
OFD(I16x8__extract_lane_s, "i16x8.extract_lane_s", 0xFD, 24)
OFD(I16x8__extract_lane_u, "i16x8.extract_lane_u", 0xFD, 25)
OFD(I16x8__replace_lane, "i16x8.replace_lane", 0xFD, 26)
OFD(I32x4__extract_lane, "i32x4.extract_lane", 0xFD, 27)
OFD(I32x4__replace_lane, "i32x4.replace_lane", 0xFD, 28)
OFD(I64x2__extract_lane, "i64x2.extract_lane", 0xFD, 29)
OFD(I64x2__replace_lane, "i64x2.replace_lane", 0xFD, 30)
OFD(F32x4__extract_lane, "f32x4.extract_lane", 0xFD, 31)
OFD(F32x4__replace_lane, "f32x4.replace_lane", 0xFD, 32)
OFD(F64x2__extract_lane, "f64x2.extract_lane", 0xFD, 33)
OFD(F64x2__replace_lane, "f64x2.replace_lane", 0xFD, 34)

// 0xFD prefix - Vector Numeric Instructions (part 2)
OFD(I8x16__eq, "i8x16.eq", 0xFD, 35)
OFD(I8x16__ne, "i8x16.ne", 0xFD, 36)
OFD(I8x16__lt_s, "i8x16.lt_s", 0xFD, 37)
OFD(I8x16__lt_u, "i8x16.lt_u", 0xFD, 38)
OFD(I8x16__gt_s, "i8x16.gt_s", 0xFD, 39)
OFD(I8x16__gt_u, "i8x16.gt_u", 0xFD, 40)
OFD(I8x16__le_s, "i8x16.le_s", 0xFD, 41)
OFD(I8x16__le_u, "i8x16.le_u", 0xFD, 42)
OFD(I8x16__ge_s, "i8x16.ge_s", 0xFD, 43)
OFD(I8x16__ge_u, "i8x16.ge_u", 0xFD, 44)
OFD(I16x8__eq, "i16x8.eq", 0xFD, 45)
OFD(I16x8__ne, "i16x8.ne", 0xFD, 46)
OFD(I16x8__lt_s, "i16x8.lt_s", 0xFD, 47)
OFD(I16x8__lt_u, "i16x8.lt_u", 0xFD, 48)
OFD(I16x8__gt_s, "i16x8.gt_s", 0xFD, 49)
OFD(I16x8__gt_u, "i16x8.gt_u", 0xFD, 50)
OFD(I16x8__le_s, "i16x8.le_s", 0xFD, 51)
OFD(I16x8__le_u, "i16x8.le_u", 0xFD, 52)
OFD(I16x8__ge_s, "i16x8.ge_s", 0xFD, 53)
OFD(I16x8__ge_u, "i16x8.ge_u", 0xFD, 54)
OFD(I32x4__eq, "i32x4.eq", 0xFD, 55)
OFD(I32x4__ne, "i32x4.ne", 0xFD, 56)
OFD(I32x4__lt_s, "i32x4.lt_s", 0xFD, 57)
OFD(I32x4__lt_u, "i32x4.lt_u", 0xFD, 58)
OFD(I32x4__gt_s, "i32x4.gt_s", 0xFD, 59)
OFD(I32x4__gt_u, "i32x4.gt_u", 0xFD, 60)
OFD(I32x4__le_s, "i32x4.le_s", 0xFD, 61)
OFD(I32x4__le_u, "i32x4.le_u", 0xFD, 62)
OFD(I32x4__ge_s, "i32x4.ge_s", 0xFD, 63)
OFD(I32x4__ge_u, "i32x4.ge_u", 0xFD, 64)
OFD(F32x4__eq, "f32x4.eq", 0xFD, 65)
OFD(F32x4__ne, "f32x4.ne", 0xFD, 66)
OFD(F32x4__lt, "f32x4.lt", 0xFD, 67)
OFD(F32x4__gt, "f32x4.gt", 0xFD, 68)
OFD(F32x4__le, "f32x4.le", 0xFD, 69)
OFD(F32x4__ge, "f32x4.ge", 0xFD, 70)
OFD(F64x2__eq, "f64x2.eq", 0xFD, 71)
OFD(F64x2__ne, "f64x2.ne", 0xFD, 72)
OFD(F64x2__lt, "f64x2.lt", 0xFD, 73)
OFD(F64x2__gt, "f64x2.gt", 0xFD, 74)
OFD(F64x2__le, "f64x2.le", 0xFD, 75)
OFD(F64x2__ge, "f64x2.ge", 0xFD, 76)
OFD(V128__not, "v128.not", 0xFD, 77)
OFD(V128__and, "v128.and", 0xFD, 78)
OFD(V128__andnot, "v128.andnot", 0xFD, 79)
OFD(V128__or, "v128.or", 0xFD, 80)
OFD(V128__xor, "v128.xor", 0xFD, 81)
OFD(V128__bitselect, "v128.bitselect", 0xFD, 82)
OFD(V128__any_true, "v128.any_true", 0xFD, 83)

// 0xFD prefix - Vector Memory Instructions (part 2)
OFD(V128__load8_lane, "v128.load8_lane", 0xFD, 84)
OFD(V128__load16_lane, "v128.load16_lane", 0xFD, 85)
OFD(V128__load32_lane, "v128.load32_lane", 0xFD, 86)
OFD(V128__load64_lane, "v128.load64_lane", 0xFD, 87)
OFD(V128__store8_lane, "v128.store8_lane", 0xFD, 88)
OFD(V128__store16_lane, "v128.store16_lane", 0xFD, 89)
OFD(V128__store32_lane, "v128.store32_lane", 0xFD, 90)
OFD(V128__store64_lane, "v128.store64_lane", 0xFD, 91)
OFD(V128__load32_zero, "v128.load32_zero", 0xFD, 92)
OFD(V128__load64_zero, "v128.load64_zero", 0xFD, 93)

// 0xFD prefix - Vector Numeric Instructions (part 3)
OFD(F32x4__demote_f64x2_zero, "f32x4.demote_f64x2_zero", 0xFD, 94)
OFD(F64x2__promote_low_f32x4, "f64x2.promote_low_f32x4", 0xFD, 95)
OFD(I8x16__abs, "i8x16.abs", 0xFD, 96)
OFD(I8x16__neg, "i8x16.neg", 0xFD, 97)
OFD(I8x16__popcnt, "i8x16.popcnt", 0xFD, 98)
OFD(I8x16__all_true, "i8x16.all_true", 0xFD, 99)
OFD(I8x16__bitmask, "i8x16.bitmask", 0xFD, 100)
OFD(I8x16__narrow_i16x8_s, "i8x16.narrow_i16x8_s", 0xFD, 101)
OFD(I8x16__narrow_i16x8_u, "i8x16.narrow_i16x8_u", 0xFD, 102)
OFD(F32x4__ceil, "f32x4.ceil", 0xFD, 103)
OFD(F32x4__floor, "f32x4.floor", 0xFD, 104)
OFD(F32x4__trunc, "f32x4.trunc", 0xFD, 105)
OFD(F32x4__nearest, "f32x4.nearest", 0xFD, 106)
OFD(I8x16__shl, "i8x16.shl", 0xFD, 107)
OFD(I8x16__shr_s, "i8x16.shr_s", 0xFD, 108)
OFD(I8x16__shr_u, "i8x16.shr_u", 0xFD, 109)
OFD(I8x16__add, "i8x16.add", 0xFD, 110)
OFD(I8x16__add_sat_s, "i8x16.add_sat_s", 0xFD, 111)
OFD(I8x16__add_sat_u, "i8x16.add_sat_u", 0xFD, 112)
OFD(I8x16__sub, "i8x16.sub", 0xFD, 113)
OFD(I8x16__sub_sat_s, "i8x16.sub_sat_s", 0xFD, 114)
OFD(I8x16__sub_sat_u, "i8x16.sub_sat_u", 0xFD, 115)
OFD(F64x2__ceil, "f64x2.ceil", 0xFD, 116)
OFD(F64x2__floor, "f64x2.floor", 0xFD, 117)
OFD(I8x16__min_s, "i8x16.min_s", 0xFD, 118)
OFD(I8x16__min_u, "i8x16.min_u", 0xFD, 119)
OFD(I8x16__max_s, "i8x16.max_s", 0xFD, 120)
OFD(I8x16__max_u, "i8x16.max_u", 0xFD, 121)
OFD(F64x2__trunc, "f64x2.trunc", 0xFD, 122)
OFD(I8x16__avgr_u, "i8x16.avgr_u", 0xFD, 123)
OFD(I16x8__extadd_pairwise_i8x16_s, "i16x8.extadd_pairwise_i8x16_s", 0xFD, 124)
OFD(I16x8__extadd_pairwise_i8x16_u, "i16x8.extadd_pairwise_i8x16_u", 0xFD, 125)
OFD(I32x4__extadd_pairwise_i16x8_s, "i32x4.extadd_pairwise_i16x8_s", 0xFD, 126)
OFD(I32x4__extadd_pairwise_i16x8_u, "i32x4.extadd_pairwise_i16x8_u", 0xFD, 127)
OFD(I16x8__abs, "i16x8.abs", 0xFD, 128)
OFD(I16x8__neg, "i16x8.neg", 0xFD, 129)
OFD(I16x8__q15mulr_sat_s, "i16x8.q15mulr_sat_s", 0xFD, 130)
OFD(I16x8__all_true, "i16x8.all_true", 0xFD, 131)
OFD(I16x8__bitmask, "i16x8.bitmask", 0xFD, 132)
OFD(I16x8__narrow_i32x4_s, "i16x8.narrow_i32x4_s", 0xFD, 133)
OFD(I16x8__narrow_i32x4_u, "i16x8.narrow_i32x4_u", 0xFD, 134)
OFD(I16x8__extend_low_i8x16_s, "i16x8.extend_low_i8x16_s", 0xFD, 135)
OFD(I16x8__extend_high_i8x16_s, "i16x8.extend_high_i8x16_s", 0xFD, 136)
OFD(I16x8__extend_low_i8x16_u, "i16x8.extend_low_i8x16_u", 0xFD, 137)
OFD(I16x8__extend_high_i8x16_u, "i16x8.extend_high_i8x16_u", 0xFD, 138)
OFD(I16x8__shl, "i16x8.shl", 0xFD, 139)
OFD(I16x8__shr_s, "i16x8.shr_s", 0xFD, 140)
OFD(I16x8__shr_u, "i16x8.shr_u", 0xFD, 141)
OFD(I16x8__add, "i16x8.add", 0xFD, 142)
OFD(I16x8__add_sat_s, "i16x8.add_sat_s", 0xFD, 143)
OFD(I16x8__add_sat_u, "i16x8.add_sat_u", 0xFD, 144)
OFD(I16x8__sub, "i16x8.sub", 0xFD, 145)
OFD(I16x8__sub_sat_s, "i16x8.sub_sat_s", 0xFD, 146)
OFD(I16x8__sub_sat_u, "i16x8.sub_sat_u", 0xFD, 147)
OFD(F64x2__nearest, "f64x2.nearest", 0xFD, 148)
OFD(I16x8__mul, "i16x8.mul", 0xFD, 149)
OFD(I16x8__min_s, "i16x8.min_s", 0xFD, 150)
OFD(I16x8__min_u, "i16x8.min_u", 0xFD, 151)
OFD(I16x8__max_s, "i16x8.max_s", 0xFD, 152)
OFD(I16x8__max_u, "i16x8.max_u", 0xFD, 153)
// 0xFD 154: Reserved
OFD(I16x8__avgr_u, "i16x8.avgr_u", 0xFD, 155)
OFD(I16x8__extmul_low_i8x16_s, "i16x8.extmul_low_i8x16_s", 0xFD, 156)
OFD(I16x8__extmul_high_i8x16_s, "i16x8.extmul_high_i8x16_s", 0xFD, 157)
OFD(I16x8__extmul_low_i8x16_u, "i16x8.extmul_low_i8x16_u", 0xFD, 158)
OFD(I16x8__extmul_high_i8x16_u, "i16x8.extmul_high_i8x16_u", 0xFD, 159)
OFD(I32x4__abs, "i32x4.abs", 0xFD, 160)
OFD(I32x4__neg, "i32x4.neg", 0xFD, 161)
// 0xFD 162: Reserved
OFD(I32x4__all_true, "i32x4.all_true", 0xFD, 163)
OFD(I32x4__bitmask, "i32x4.bitmask", 0xFD, 164)
// 0xFD 165: Reserved
// 0xFD 166: Reserved
OFD(I32x4__extend_low_i16x8_s, "i32x4.extend_low_i16x8_s", 0xFD, 167)
OFD(I32x4__extend_high_i16x8_s, "i32x4.extend_high_i16x8_s", 0xFD, 168)
OFD(I32x4__extend_low_i16x8_u, "i32x4.extend_low_i16x8_u", 0xFD, 169)
OFD(I32x4__extend_high_i16x8_u, "i32x4.extend_high_i16x8_u", 0xFD, 170)
OFD(I32x4__shl, "i32x4.shl", 0xFD, 171)
OFD(I32x4__shr_s, "i32x4.shr_s", 0xFD, 172)
OFD(I32x4__shr_u, "i32x4.shr_u", 0xFD, 173)
OFD(I32x4__add, "i32x4.add", 0xFD, 174)
// 0xFD 175: Reserved
// 0xFD 176: Reserved
OFD(I32x4__sub, "i32x4.sub", 0xFD, 177)
// 0xFD 178: Reserved
// 0xFD 179: Reserved
// 0xFD 180: Reserved
OFD(I32x4__mul, "i32x4.mul", 0xFD, 181)
OFD(I32x4__min_s, "i32x4.min_s", 0xFD, 182)
OFD(I32x4__min_u, "i32x4.min_u", 0xFD, 183)
OFD(I32x4__max_s, "i32x4.max_s", 0xFD, 184)
OFD(I32x4__max_u, "i32x4.max_u", 0xFD, 185)
OFD(I32x4__dot_i16x8_s, "i32x4.dot_i16x8_s", 0xFD, 186)
// 0xFD 187: Reserved
OFD(I32x4__extmul_low_i16x8_s, "i32x4.extmul_low_i16x8_s", 0xFD, 188)
OFD(I32x4__extmul_high_i16x8_s, "i32x4.extmul_high_i16x8_s", 0xFD, 189)
OFD(I32x4__extmul_low_i16x8_u, "i32x4.extmul_low_i16x8_u", 0xFD, 190)
OFD(I32x4__extmul_high_i16x8_u, "i32x4.extmul_high_i16x8_u", 0xFD, 191)
OFD(I64x2__abs, "i64x2.abs", 0xFD, 192)
OFD(I64x2__neg, "i64x2.neg", 0xFD, 193)
// 0xFD 194: Reserved
OFD(I64x2__all_true, "i64x2.all_true", 0xFD, 195)
OFD(I64x2__bitmask, "i64x2.bitmask", 0xFD, 196)
// 0xFD 197: Reserved
// 0xFD 198: Reserved
OFD(I64x2__extend_low_i32x4_s, "i64x2.extend_low_i32x4_s", 0xFD, 199)
OFD(I64x2__extend_high_i32x4_s, "i64x2.extend_high_i32x4_s", 0xFD, 200)
OFD(I64x2__extend_low_i32x4_u, "i64x2.extend_low_i32x4_u", 0xFD, 201)
OFD(I64x2__extend_high_i32x4_u, "i64x2.extend_high_i32x4_u", 0xFD, 202)
OFD(I64x2__shl, "i64x2.shl", 0xFD, 203)
OFD(I64x2__shr_s, "i64x2.shr_s", 0xFD, 204)
OFD(I64x2__shr_u, "i64x2.shr_u", 0xFD, 205)
OFD(I64x2__add, "i64x2.add", 0xFD, 206)
// 0xFD 207: Reserved
// 0xFD 208: Reserved
OFD(I64x2__sub, "i64x2.sub", 0xFD, 209)
// 0xFD 210: Reserved
// 0xFD 211: Reserved
// 0xFD 212: Reserved
OFD(I64x2__mul, "i64x2.mul", 0xFD, 213)
OFD(I64x2__eq, "i64x2.eq", 0xFD, 214)
OFD(I64x2__ne, "i64x2.ne", 0xFD, 215)
OFD(I64x2__lt_s, "i64x2.lt_s", 0xFD, 216)
OFD(I64x2__gt_s, "i64x2.gt_s", 0xFD, 217)
OFD(I64x2__le_s, "i64x2.le_s", 0xFD, 218)
OFD(I64x2__ge_s, "i64x2.ge_s", 0xFD, 219)
OFD(I64x2__extmul_low_i32x4_s, "i64x2.extmul_low_i32x4_s", 0xFD, 220)
OFD(I64x2__extmul_high_i32x4_s, "i64x2.extmul_high_i32x4_s", 0xFD, 221)
OFD(I64x2__extmul_low_i32x4_u, "i64x2.extmul_low_i32x4_u", 0xFD, 222)
OFD(I64x2__extmul_high_i32x4_u, "i64x2.extmul_high_i32x4_u", 0xFD, 223)
OFD(F32x4__abs, "f32x4.abs", 0xFD, 224)
OFD(F32x4__neg, "f32x4.neg", 0xFD, 225)
// 0xFD 226: Reserved
OFD(F32x4__sqrt, "f32x4.sqrt", 0xFD, 227)
OFD(F32x4__add, "f32x4.add", 0xFD, 228)
OFD(F32x4__sub, "f32x4.sub", 0xFD, 229)
OFD(F32x4__mul, "f32x4.mul", 0xFD, 230)
OFD(F32x4__div, "f32x4.div", 0xFD, 231)
OFD(F32x4__min, "f32x4.min", 0xFD, 232)
OFD(F32x4__max, "f32x4.max", 0xFD, 233)
OFD(F32x4__pmin, "f32x4.pmin", 0xFD, 234)
OFD(F32x4__pmax, "f32x4.pmax", 0xFD, 235)
OFD(F64x2__abs, "f64x2.abs", 0xFD, 236)
OFD(F64x2__neg, "f64x2.neg", 0xFD, 237)
// 0xFD 238: Reserved
OFD(F64x2__sqrt, "f64x2.sqrt", 0xFD, 239)
OFD(F64x2__add, "f64x2.add", 0xFD, 240)
OFD(F64x2__sub, "f64x2.sub", 0xFD, 241)
OFD(F64x2__mul, "f64x2.mul", 0xFD, 242)
OFD(F64x2__div, "f64x2.div", 0xFD, 243)
OFD(F64x2__min, "f64x2.min", 0xFD, 244)
OFD(F64x2__max, "f64x2.max", 0xFD, 245)
OFD(F64x2__pmin, "f64x2.pmin", 0xFD, 246)
OFD(F64x2__pmax, "f64x2.pmax", 0xFD, 247)
OFD(I32x4__trunc_sat_f32x4_s, "i32x4.trunc_sat_f32x4_s", 0xFD, 248)
OFD(I32x4__trunc_sat_f32x4_u, "i32x4.trunc_sat_f32x4_u", 0xFD, 249)
OFD(F32x4__convert_i32x4_s, "f32x4.convert_i32x4_s", 0xFD, 250)
OFD(F32x4__convert_i32x4_u, "f32x4.convert_i32x4_u", 0xFD, 251)
OFD(I32x4__trunc_sat_f64x2_s_zero, "i32x4.trunc_sat_f64x2_s_zero", 0xFD, 252)
OFD(I32x4__trunc_sat_f64x2_u_zero, "i32x4.trunc_sat_f64x2_u_zero", 0xFD, 253)
OFD(F64x2__convert_low_i32x4_s, "f64x2.convert_low_i32x4_s", 0xFD, 254)
OFD(F64x2__convert_low_i32x4_u, "f64x2.convert_low_i32x4_u", 0xFD, 255)

// 0xFD prefix - Relaxed SIMD Instructions (part 4)
OFD(I8x16__relaxed_swizzle, "i8x16.relaxed_swizzle", 0xFD, 256)
OFD(I32x4__relaxed_trunc_f32x4_s, "i32x4.relaxed_trunc_f32x4_s", 0xFD, 257)
OFD(I32x4__relaxed_trunc_f32x4_u, "i32x4.relaxed_trunc_f32x4_u", 0xFD, 258)
OFD(I32x4__relaxed_trunc_f64x2_s_zero, "i32x4.relaxed_trunc_f64x2_s_zero", 0xFD,
    259)
OFD(I32x4__relaxed_trunc_f64x2_u_zero, "i32x4.relaxed_trunc_f64x2_u_zero", 0xFD,
    260)
OFD(F32x4__relaxed_madd, "f32x4.relaxed_madd", 0xFD, 261)
OFD(F32x4__relaxed_nmadd, "f32x4.relaxed_nmadd", 0xFD, 262)
OFD(F64x2__relaxed_madd, "f64x2.relaxed_madd", 0xFD, 263)
OFD(F64x2__relaxed_nmadd, "f64x2.relaxed_nmadd", 0xFD, 264)
OFD(I8x16__relaxed_laneselect, "i8x16.relaxed_laneselect", 0xFD, 265)
OFD(I16x8__relaxed_laneselect, "i16x8.relaxed_laneselect", 0xFD, 266)
OFD(I32x4__relaxed_laneselect, "i32x4.relaxed_laneselect", 0xFD, 267)
OFD(I64x2__relaxed_laneselect, "i64x2.relaxed_laneselect", 0xFD, 268)
OFD(F32x4__relaxed_min, "f32x4.relaxed_min", 0xFD, 269)
OFD(F32x4__relaxed_max, "f32x4.relaxed_max", 0xFD, 270)
OFD(F64x2__relaxed_min, "f64x2.relaxed_min", 0xFD, 271)
OFD(F64x2__relaxed_max, "f64x2.relaxed_max", 0xFD, 272)
OFD(I16x8__relaxed_q15mulr_s, "i16x8.relaxed_q15mulr_s", 0xFD, 273)
OFD(I16x8__relaxed_dot_i8x16_i7x16_s, "i16x8.relaxed_dot_i8x16_i7x16_s", 0xFD,
    274)
OFD(I32x4__relaxed_dot_i8x16_i7x16_add_s, "i32x4.relaxed_dot_i8x16_i7x16_add_s",
    0xFD, 275)
// 0xFD 276 ~ 303: Reserved

// 0xFE prefix - Atomic instructions
OFE(Memory__atomic__notify, "memory.atomic.notify", 0xFE, 0)
OFE(Memory__atomic__wait32, "memory.atomic.wait32", 0xFE, 1)
OFE(Memory__atomic__wait64, "memory.atomic.wait64", 0xFE, 2)
OFE(Atomic__fence, "atomic.fence", 0xFE, 3)
// 0xFE 4 ~ 15: Reserved
OFE(I32__atomic__load, "i32.atomic.load", 0xFE, 16)
OFE(I64__atomic__load, "i64.atomic.load", 0xFE, 17)
OFE(I32__atomic__load8_u, "i32.atomic.load8_u", 0xFE, 18)
OFE(I32__atomic__load16_u, "i32.atomic.load16_u", 0xFE, 19)
OFE(I64__atomic__load8_u, "i64.atomic.load8_u", 0xFE, 20)
OFE(I64__atomic__load16_u, "i64.atomic.load16_u", 0xFE, 21)
OFE(I64__atomic__load32_u, "i64.atomic.load32_u", 0xFE, 22)
OFE(I32__atomic__store, "i32.atomic.store", 0xFE, 23)
OFE(I64__atomic__store, "i64.atomic.store", 0xFE, 24)
OFE(I32__atomic__store8, "i32.atomic.store8", 0xFE, 25)
OFE(I32__atomic__store16, "i32.atomic.store16", 0xFE, 26)
OFE(I64__atomic__store8, "i64.atomic.store8", 0xFE, 27)
OFE(I64__atomic__store16, "i64.atomic.store16", 0xFE, 28)
OFE(I64__atomic__store32, "i64.atomic.store32", 0xFE, 29)
OFE(I32__atomic__rmw__add, "i32.atomic.rmw.add", 0xFE, 30)
OFE(I64__atomic__rmw__add, "i64.atomic.rmw.add", 0xFE, 31)
OFE(I32__atomic__rmw8__add_u, "i32.atomic.rmw8.add_u", 0xFE, 32)
OFE(I32__atomic__rmw16__add_u, "i32.atomic.rmw16.add_u", 0xFE, 33)
OFE(I64__atomic__rmw8__add_u, "i64.atomic.rmw8.add_u", 0xFE, 34)
OFE(I64__atomic__rmw16__add_u, "i64.atomic.rmw16.add_u", 0xFE, 35)
OFE(I64__atomic__rmw32__add_u, "i64.atomic.rmw32.add_u", 0xFE, 36)
OFE(I32__atomic__rmw__sub, "i32.atomic.rmw.sub", 0xFE, 37)
OFE(I64__atomic__rmw__sub, "i64.atomic.rmw.sub", 0xFE, 38)
OFE(I32__atomic__rmw8__sub_u, "i32.atomic.rmw8.sub_u", 0xFE, 39)
OFE(I32__atomic__rmw16__sub_u, "i32.atomic.rmw16.sub_u", 0xFE, 40)
OFE(I64__atomic__rmw8__sub_u, "i64.atomic.rmw8.sub_u", 0xFE, 41)
OFE(I64__atomic__rmw16__sub_u, "i64.atomic.rmw16.sub_u", 0xFE, 42)
OFE(I64__atomic__rmw32__sub_u, "i64.atomic.rmw32.sub_u", 0xFE, 43)
OFE(I32__atomic__rmw__and, "i32.atomic.rmw.and", 0xFE, 44)
OFE(I64__atomic__rmw__and, "i64.atomic.rmw.and", 0xFE, 45)
OFE(I32__atomic__rmw8__and_u, "i32.atomic.rmw8.and_u", 0xFE, 46)
OFE(I32__atomic__rmw16__and_u, "i32.atomic.rmw16.and_u", 0xFE, 47)
OFE(I64__atomic__rmw8__and_u, "i64.atomic.rmw8.and_u", 0xFE, 48)
OFE(I64__atomic__rmw16__and_u, "i64.atomic.rmw16.and_u", 0xFE, 49)
OFE(I64__atomic__rmw32__and_u, "i64.atomic.rmw32.and_u", 0xFE, 50)
OFE(I32__atomic__rmw__or, "i32.atomic.rmw.or", 0xFE, 51)
OFE(I64__atomic__rmw__or, "i64.atomic.rmw.or", 0xFE, 52)
OFE(I32__atomic__rmw8__or_u, "i32.atomic.rmw8.or_u", 0xFE, 53)
OFE(I32__atomic__rmw16__or_u, "i32.atomic.rmw16.or_u", 0xFE, 54)
OFE(I64__atomic__rmw8__or_u, "i64.atomic.rmw8.or_u", 0xFE, 55)
OFE(I64__atomic__rmw16__or_u, "i64.atomic.rmw16.or_u", 0xFE, 56)
OFE(I64__atomic__rmw32__or_u, "i64.atomic.rmw32.or_u", 0xFE, 57)
OFE(I32__atomic__rmw__xor, "i32.atomic.rmw.xor", 0xFE, 58)
OFE(I64__atomic__rmw__xor, "i64.atomic.rmw.xor", 0xFE, 59)
OFE(I32__atomic__rmw8__xor_u, "i32.atomic.rmw8.xor_u", 0xFE, 60)
OFE(I32__atomic__rmw16__xor_u, "i32.atomic.rmw16.xor_u", 0xFE, 61)
OFE(I64__atomic__rmw8__xor_u, "i64.atomic.rmw8.xor_u", 0xFE, 62)
OFE(I64__atomic__rmw16__xor_u, "i64.atomic.rmw16.xor_u", 0xFE, 63)
OFE(I64__atomic__rmw32__xor_u, "i64.atomic.rmw32.xor_u", 0xFE, 64)
OFE(I32__atomic__rmw__xchg, "i32.atomic.rmw.xchg", 0xFE, 65)
OFE(I64__atomic__rmw__xchg, "i64.atomic.rmw.xchg", 0xFE, 66)
OFE(I32__atomic__rmw8__xchg_u, "i32.atomic.rmw8.xchg_u", 0xFE, 67)
OFE(I32__atomic__rmw16__xchg_u, "i32.atomic.rmw16.xchg_u", 0xFE, 68)
OFE(I64__atomic__rmw8__xchg_u, "i64.atomic.rmw8.xchg_u", 0xFE, 69)
OFE(I64__atomic__rmw16__xchg_u, "i64.atomic.rmw16.xchg_u", 0xFE, 70)
OFE(I64__atomic__rmw32__xchg_u, "i64.atomic.rmw32.xchg_u", 0xFE, 71)
OFE(I32__atomic__rmw__cmpxchg, "i32.atomic.rmw.cmpxchg", 0xFE, 72)
OFE(I64__atomic__rmw__cmpxchg, "i64.atomic.rmw.cmpxchg", 0xFE, 73)
OFE(I32__atomic__rmw8__cmpxchg_u, "i32.atomic.rmw8.cmpxchg_u", 0xFE, 74)
OFE(I32__atomic__rmw16__cmpxchg_u, "i32.atomic.rmw16.cmpxchg_u", 0xFE, 75)
OFE(I64__atomic__rmw8__cmpxchg_u, "i64.atomic.rmw8.cmpxchg_u", 0xFE, 76)
OFE(I64__atomic__rmw16__cmpxchg_u, "i64.atomic.rmw16.cmpxchg_u", 0xFE, 77)
OFE(I64__atomic__rmw32__cmpxchg_u, "i64.atomic.rmw32.cmpxchg_u", 0xFE, 78)

#undef O
#undef OFB
#undef OFC
#undef OFD
#undef OFE
#endif // UseOpCode

// enum_configure.h

#ifdef UseStandard
#define S Line
S(WASM_1)
S(WASM_2)
S(WASM_3)
#undef S
#endif // UseStandard

#ifdef UseProposal
#define P Line
// Proposals of WASM 1.0
P(ImportExportMutGlobals, "Import/Export of Mutable Globals")
// Proposals of WASM 2.0
P(NonTrapFloatToIntConversions, "Non-trapping float-to-int Conversions")
P(SignExtensionOperators, "Sign-extension Operators")
P(MultiValue, "Multi-value")
P(BulkMemoryOperations, "Bulk Memory Operations")
P(ReferenceTypes, "Reference Types")
P(SIMD, "Fixed-width SIMD")
// Proposals of WASM 3.0
P(TailCall, "Tail Call")
P(ExtendedConst, "Extended Const Expressions")
P(FunctionReferences, "Typed Function References")
P(GC, "Garbage Collection")
P(MultiMemories, "Multiple Memories")
P(RelaxSIMD, "Relaxed SIMD")
P(Annotations, "Custom Annotation Syntax in the Text Format")
P(ExceptionHandling, "Exception Handling")
P(Memory64, "Memory64")
// Phase 4 proposals
P(Threads, "Threads")
P(WideArithmetic, "Wide Arithmetic")
// Phase 1 proposals
P(Component, "Component Model")
#undef P
#endif // UseProposal

#ifdef UseHostRegistration
#define H Line
H(Wasi)
#undef H
#endif // UseHostRegistration

#ifdef UseRunMode
#define R Line
R(Interpreter)
R(JIT)
R(AOT)
R(LazyJIT)
#undef R
#endif // UseRunMode

#ifdef UseConfigureFlag
#define F Line
// The loader accepts the WebAssembly text format. Experimental.
F(WAT, 0x00)
// AF_UNIX support in the WASI socket.
F(AllowAFUNIX, 0x01)
// Write a coredump file when a function fails in the interpreter.
F(Coredump, 0x02)
// Write the coredump in the layout of the wasmgdb debugger.
F(CoredumpWasmgdb, 0x03)
// AOT compiler: dump the LLVM IR.
F(CompilerDumpIR, 0x20)
// AOT compiler: generate the generic binary.
F(CompilerGenericBinary, 0x21)
// AOT compiler: generate the interruptible binary.
F(CompilerInterruptible, 0x22)
// AOT compiler: link with the native linker instead of lld. A build without
// lld always uses the native linker.
F(CompilerNativeLinker, 0x23)
// AOT compiler and JIT: translate the DWARF of a trusted module into native
// debug info. Ignored with a warning for the universal wasm output, for the
// native linker, and for the JIT on Windows or on macOS with LLVM 14 or
// older. On macOS, the AOT debug info is in an object file next to the
// library.
F(CompilerDebugInfo, 0x24)
// Statistics: count the instructions.
F(StatisticsInstructionCounting, 0x40)
// Statistics: measure the cost.
F(StatisticsCostMeasuring, 0x41)
// Statistics: measure the time.
F(StatisticsTimeMeasuring, 0x42)
#undef F
#endif // UseConfigureFlag

#ifdef UseConfigureLimit
#define L Line
// Limits of a module, checked in the named phase. Functions, tables, memories,
// globals, and tags count the imports.
// Bytes of a module or a component (loading). Default: UINT64_MAX.
L(ModuleSize, 0x00)
// Types (validation). Default: 1000000.
L(TypeCount, 0x01)
// Imports (validation). Default: 1000000.
L(ImportCount, 0x02)
// Functions (validation). Default: 1000000.
L(FuncCount, 0x03)
// Tables (validation). Default: 100.
L(TableCount, 0x04)
// Memories (validation). Default: 100.
L(MemoryCount, 0x05)
// Globals (validation). Default: 1000000.
L(GlobalCount, 0x06)
// Tags (validation). Default: 1000000.
L(TagCount, 0x07)
// Exports (validation). Default: 1000000.
L(ExportCount, 0x08)
// Element segments (validation). Default: 100000.
L(ElementSegmentCount, 0x09)
// Data segments (validation). Default: 100000.
L(DataSegmentCount, 0x0A)
// Parameters of a function type (loading). Default: 1000.
L(FuncParamCount, 0x0B)
// Results of a function type (loading). Default: 1000.
L(FuncReturnCount, 0x0C)
// Fields of a structure type (loading). Default: 10000.
L(StructFieldCount, 0x0D)
// Locals of a function, parameters included (validation). Default: 50000.
L(FuncLocalCount, 0x0E)
// Bytes of a function body in a binary module (validation). Default: 7654321.
L(FuncSize, 0x0F)
// Items of an element segment (validation). Default: 10000000.
L(ElementSegmentLength, 0x10)
// Operands of an array.new_fixed instruction (validation). Default: 10000.
L(ArrayNewFixedLength, 0x11)

// Limits of an instance
// Pages (64KiB per page) of a memory instance. Default: 65536.
L(MemoryPage, 0x40)
// Elements of a table instance. Default: 10000000.
L(TableSize, 0x41)

// Limits of an execution
// Stack bytes. 0 selects the default of the engine: 8 MiB for the interpreter
// and 512 KiB for the compiled code. Default: 0.
L(StackSize, 0x80)
// Cost, with the cost measuring flag on. Default: UINT64_MAX.
L(Cost, 0x81)
#undef L
#endif // UseConfigureLimit

// enum_errcode.h

#ifdef UseErrCategory
#define C Line

C(WASM, 0x00)
C(UserLevelError, 0x01)

#undef C
#endif // UseErrCategory

#ifdef UseErrCode
#define E Line

E(Success, 0x0000, "success")
// Exit and return success.
E(Terminated, 0x0001, "terminated")
// Generic runtime error.
E(RuntimeError, 0x0002, "generic runtime error")

// VM workflow and API usage
// Wrong VM's workflow
E(WrongVMWorkflow, 0x0003, "wrong VM workflow")
// Wasm function not found
E(FuncNotFound, 0x0004, "wasm function not found")
// Not validated module
E(NotValidated, 0x0005, "wasm module hasn't passed validation yet")
// Non-null value is required
E(NonNullRequired, 0x0006, "set null value into non-nullable value type")
// Unable to set value due to const
E(SetValueToConst, 0x0007, "set value into const")
// Setting value failed due to mismatched value type
E(SetValueTypeMismatch, 0x0008, "set value type mismatch")
// User defined error
E(UserDefinedError, 0x0009, "user defined error code")

// Execution limits and interruption
// Exceeded cost limit (out of gas).
E(CostLimitExceeded, 0x000A, "cost limit exceeded")
// Execution interrupted
E(Interrupted, 0x000B, "execution interrupted")

// AOT and JIT
// AOT runtime is disabled
E(AOTDisabled, 0x000C, "AOT runtime is disabled in this build")
// Invalid AOT/JIT configure
E(InvalidAOTConfigure, 0x000D, "invalid AOT/JIT configure")
// Instruction not implemented in AOT/JIT
E(AOTNotImpl, 0x000E, "Not implemented instructions in AOT/JIT")
// Lazy JIT Compilation Error
E(LazyCompilationError, 0x000F, "Lazy JIT compilation failure")

// Coredump restore
E(CoredumpMalformed, 0x0010, "coredump malformed")
E(CoredumpMismatch, 0x0011, "coredump mismatch")
E(CoredumpUnsupported, 0x0012, "coredump state unsupported")
E(CoredumpAllocationFailed, 0x0013, "coredump allocation failed")

// Load phase
// @{

// Input
// File not found
E(IllegalPath, 0x0100, "invalid path")
// Error when reading
E(ReadError, 0x0101, "read error")
// Reach end of file when reading
E(UnexpectedEnd, 0x0102, "unexpected end")

// Module structure and sections
// Not detected magic header
E(MalformedMagic, 0x0103, "magic header not detected")
// Unsupported version
E(MalformedVersion, 0x0104, "unknown binary version")
// Malformed section ID
E(MalformedSection, 0x0105, "malformed section id")
// Section size mismatched
E(SectionSizeMismatch, 0x0106, "section size mismatch")
// Junk sections
E(JunkSection, 0x0107, "unexpected content after last section")
// Incompatible function and code section
E(IncompatibleFuncCode, 0x0108,
  "function and code section have inconsistent lengths")
// Incompatible data and datacount section
E(IncompatibleDataCount, 0x0109,
  "data count and data section have inconsistent lengths")
// Datacount section required
E(DataCountRequired, 0x010A, "data count section required")

// Integers, lengths, and names
// Invalid too large integer
E(IntegerTooLarge, 0x010B, "integer too large")
// Invalid presentation too long integer
E(IntegerTooLong, 0x010C, "integer representation too long")
// Length out of bounds
E(LengthOutOfBounds, 0x010D, "length out of bounds")
// Invalid utf-8 encoding
E(MalformedUTF8, 0x010E, "malformed UTF-8 encoding")
// Did not load an expected zero byte
E(ZeroByteExpected, 0x010F, "zero byte expected")

// Types
// Malformed value type
E(MalformedValType, 0x0110, "malformed value type")
// Malformed reference type (Ref-types proposal)
E(MalformedRefType, 0x0111, "malformed reference type")
// Malformed element type (Bulk-mem proposal)
E(MalformedElemType, 0x0112, "malformed element type")
// Malformed mutability
E(MalformedMutability, 0x0113, "malformed mutability")
// Malformed limit flag (Mem64 proposal).
E(MalformedLimitFlags, 0x0114, "malformed limits flags")
// Malformed table (Func-ref proposal)
E(MalformedTable, 0x0115, "malformed table")

// Imports and exports
// Malformed import kind
E(MalformedImportKind, 0x0116, "malformed import kind")
// Malformed export kind
E(MalformedExportKind, 0x0117, "malformed export kind")

// Function bodies and instructions
// Local size too large
E(TooManyLocals, 0x0118, "too many locals")
// Illegal OpCode
E(IllegalOpCode, 0x0119, "illegal opcode")
// END OpCode expected
E(EndOpCodeExpected, 0x011A, "END opcode expected")
// Alignment flag >= 128 (Multi-mem proposal).
E(MalformedMemoryOpFlags, 0x011B, "malformed memop flags")
// Malformed catch flag (Exception-handling proposal).
E(MalformedCatchFlags, 0x011C, "malformed catch flags")
// Malformed cast flag (GC proposal).
E(MalformedCastFlags, 0x011D, "malformed cast flags")

// Others
// Parsing error
E(IllegalGrammar, 0x011E, "invalid wasm grammar")

// Implementation limits
// Module size > implementation limit
E(ModuleTooLarge, 0x011F, "module too large")
// #Parameters of a function type > implementation limit
E(TooManyFuncParams, 0x0120, "too many parameters")
// #Results of a function type > implementation limit
E(TooManyFuncReturns, 0x0121, "too many results")
// #Fields of a structure type > implementation limit
E(TooManyStructFields, 0x0122, "too many fields")
// @}

// The load phase of the text format
// @{

// The lexical errors
E(WatIllegalCharacter, 0x0150, "illegal character")
E(WatIllegalControlChar, 0x0151, "illegal control character")
E(WatIllegalEscape, 0x0152, "illegal escape")
E(WatMalformedCodepoint, 0x0153, "malformed UTF-8 codepoint")
E(WatUnexpectedToken, 0x0154, "unexpected token")
E(WatUnknownOperator, 0x0155, "unknown operator")
E(WatUnexpectedEnd, 0x0156, "unexpected end of input")
E(WatUnclosedString, 0x0157, "unclosed string")
E(WatUnclosedComment, 0x0158, "unclosed comment")
E(WatUnclosedAnnotation, 0x0159, "unclosed annotation")
E(WatEmptyAnnotationId, 0x015A, "empty annotation id")
E(WatEmptyIdentifier, 0x015B, "empty identifier")

// The literal errors and the constant errors
E(WatMalformedNumber, 0x015C, "malformed number literal")
E(WatConstantOutOfRange, 0x015D, "constant out of range")
E(WatI32ConstOutOfRange, 0x015E, "i32 constant out of range")
E(WatI32Constant, 0x015F, "i32 constant")
E(WatI8ConstOutOfRange, 0x0160, "i8 constant out of range")
E(WatAlignmentPow2, 0x0161, "alignment")

// The SIMD lane errors
E(WatWrongLaneIndexCount, 0x0162, "wrong number of lane indices")
E(WatWrongLaneCount, 0x0163, "wrong number of lane literals")

// The identifier errors
E(WatDuplicateId, 0x0164, "duplicate identifier")
E(WatDuplicateFunc, 0x0165, "duplicate func")
E(WatDuplicateTable, 0x0166, "duplicate table")
E(WatDuplicateMemory, 0x0167, "duplicate memory")
E(WatDuplicateGlobal, 0x0168, "duplicate global")
E(WatDuplicateElem, 0x0169, "duplicate elem segment")
E(WatDuplicateData, 0x016A, "duplicate data segment")
E(WatDuplicateLocal, 0x016B, "duplicate local")
E(WatDuplicateField, 0x016C, "duplicate field")
E(WatUnknownId, 0x016D, "unknown identifier")
E(WatUnknownLabel, 0x016E, "unknown label")
E(WatUnknownType, 0x016F, "unknown type")

// The structure errors and the order errors
E(WatImportAfterFunc, 0x0170, "import after function")
E(WatImportAfterTable, 0x0171, "import after table")
E(WatImportAfterMemory, 0x0172, "import after memory")
E(WatImportAfterGlobal, 0x0173, "import after global")
E(WatImportAfterTag, 0x0174, "import after tag")
E(WatMultipleStart, 0x0175, "multiple start sections")
E(WatResultBeforeParam, 0x0176, "result before parameter")
E(WatMismatchingLabel, 0x0177, "mismatching label")
E(WatInlineFuncType, 0x0178, "inline function type")
// @}

// Component model load phase
// @{

// Component structure
// Component model nesting level exceeded
E(ComponentNestLevelExceeded, 0x1100, "component nesting level exceeded")

// Sorts, aliases, and instances
// Malformed sort
E(ComponentMalformedSort, 0x1101, "malformed sort")
// Malformed alias target
E(ComponentMalformedAliasTarget, 0x1102, "malformed alias target")
// Malformed core instance
E(ComponentMalformedCoreInstance, 0x1103, "malformed core instance")
// Malformed instance
E(ComponentMalformedInstance, 0x1104, "malformed instance")

// Types
// Malformed defined type
E(ComponentMalformedDefinedType, 0x1105, "malformed defined type")
// Malformed variant type
E(ComponentMalformedVariantType, 0x1106, "malformed variant type")

// Canonical definitions
// Malformed canonical
E(ComponentMalformedCanonical, 0x1107, "malformed canonical")
// Unknown canonical option
E(ComponentUnknownCanonOption, 0x1108, "unknown canonical option")
// Non-zero reserved byte in a canonical definition
E(ComponentNonZeroReservedByte, 0x1109, "non-zero reserved byte")

// Extern names
// Malformed name
E(ComponentMalformedName, 0x110A, "malformed name")
// More than one `implements` attribute on the same extern name
E(ComponentDuplicateImplements, 0x110B, "duplicate 'implements' option in name")
// More than one `version-suffix` attribute on the same extern name
E(ComponentDuplicateVersionSuffix, 0x110C,
  "duplicate 'version-suffix' option in name")
// More than one `external-id` attribute on the same extern name
E(ComponentDuplicateExternalId, 0x110D,
  "duplicate 'external-id' option in name")

// Others
// Component model not implemented
E(ComponentNotImplLoader, 0x110E, "component model (loader) not implemented")
// @}

// Validation phase
// @{

// Types
// Got unexpected type when checking
E(TypeMismatch, 0x0200, "type mismatch")
// Invalid result arity in select t* instruction
E(InvalidResultArity, 0x0201, "invalid result arity")
// Sub type matching or validation failed
E(InvalidSubType, 0x0202, "sub type")
// Super type index not smaller than the sub type index
E(InvalidForwardTypeUse, 0x0203, "forward use of type")
// Sub type declares more than one super type
E(MultipleSuperTypes, 0x0204, "multiple supertypes")
// Invalid Tag type
E(InvalidTagResultType, 0x0205, "non-empty tag result type")

// Index spaces
// Type index not defined
E(InvalidTypeIdx, 0x0206, "unknown type")
// Function index not defined
E(InvalidFuncIdx, 0x0207, "unknown function")
// Table index not defined
E(InvalidTableIdx, 0x0208, "unknown table")
// Memory index not defined
E(InvalidMemoryIdx, 0x0209, "unknown memory")
// Global index not defined
E(InvalidGlobalIdx, 0x020A, "unknown global")
// Tag index not defined
E(InvalidTagIdx, 0x020B, "unknown tag")
// Element segment index not defined
E(InvalidElemIdx, 0x020C, "unknown elem segment")
// Data segment index not defined
E(InvalidDataIdx, 0x020D, "unknown data segment")
// Access unknown local index
E(InvalidLocalIdx, 0x020E, "unknown local")
// Branch to unknown label index
E(InvalidLabelIdx, 0x020F, "unknown label")
// Access unknown field index
E(InvalidFieldIdx, 0x0210, "unknown field")
// Undeclared reference
E(InvalidRefIdx, 0x0211, "undeclared function reference")

// Limits, tables, and memories
// Invalid Limit grammar
E(InvalidLimit, 0x0212, "size minimum must not be greater than maximum")
// Memory pages > 2^16 (without Mem64 proposal)
E(InvalidMemPages, 0x0213, "memory size must be at most 65536 pages (4GiB)")
// Memory pages > 2^32 (Mem64 proposal)
E(InvalidMemPages64, 0x0214, "memory size")
// Table size > addr_type::max (Mem64 proposal)
E(InvalidTableSize64, 0x0215, "table size")
// Shared memory must have max
E(SharedMemoryNoMax, 0x0216, "shared memory must have maximum")
// #Tables > 1 (without Ref-types proposal)
E(MultiTables, 0x0217, "multiple tables")
// #Memories > 1 (without Multi-mem proposal)
E(MultiMemories, 0x0218, "multiple memories")
// #Tables > implementation limit
E(TooManyTables, 0x0219, "too many tables")
// #Memories > implementation limit
E(TooManyMemories, 0x021A, "too many memories")

// Module fields
// Should be constant expression
E(ConstExprRequired, 0x021B, "constant expression required")
// Export name conflicted
E(DuplicateExportName, 0x021C, "duplicate export name")
// Invalid start function signature
E(InvalidStartFunc, 0x021D, "start function")

// Instructions
// Alignment != natural
E(InvalidAlignment, 0x021E, "atomic alignment must be natural")
// Alignment > natural
E(AlignmentTooLarge, 0x021F, "alignment must not be larger than natural")
// Offset out of range (Mem64 proposal)
E(InvalidOffset, 0x0220, "offset out of range")
// Invalid lane index
E(InvalidLaneIdx, 0x0221, "invalid lane index")
// Tried to store to const global value
E(ImmutableGlobal, 0x0222, "immutable global")
// Invalid uninitialized local
E(InvalidUninitLocal, 0x0223, "uninitialized local")
// Invalid Br ref type
E(InvalidBrRefType, 0x0224, "invalid br ref type")

// Structure and array types
// Tried to store to const field of structure
E(ImmutableField, 0x0225, "immutable field")
// Tried to store to const array
E(ImmutableArray, 0x0226, "immutable array")
// Defaultable field type required
E(InvalidNotDefaultableField, 0x0227, "field type is not defaultable")
// Defaultable array type required
E(InvalidNotDefaultableArray, 0x0228, "array type is not defaultable")
// Unpacked field type required, but got packed one
E(InvalidPackedField, 0x0229, "field is packed")
// Unpacked array type required, but got packed one
E(InvalidPackedArray, 0x022A, "array is packed")
// Packed field type required, but got unpacked one
E(InvalidUnpackedField, 0x022B, "field is unpacked")
// Packed array type required, but got unpacked one
E(InvalidUnpackedArray, 0x022C, "array is unpacked")
// Two array types do not match
E(ArrayTypesMismatch, 0x022D, "array types do not match")
// Should be a numeric type in the array type
E(ArrayTypesNumtypeRequired, 0x022E, "array type is not numeric or vector")

// Implementation limits
// #Types > implementation limit
E(TooManyTypes, 0x022F, "too many types")
// #Imports > implementation limit
E(TooManyImports, 0x0230, "too many imports")
// #Functions > implementation limit
E(TooManyFuncs, 0x0231, "too many functions")
// #Globals > implementation limit
E(TooManyGlobals, 0x0232, "too many globals")
// #Tags > implementation limit
E(TooManyTags, 0x0233, "too many tags")
// #Exports > implementation limit
E(TooManyExports, 0x0234, "too many exports")
// #Element segments > implementation limit
E(TooManyElemSegs, 0x0235, "too many element segments")
// #Data segments > implementation limit
E(TooManyDataSegs, 0x0236, "too many data segments")
// Element segment length > implementation limit
E(ElemSegTooLong, 0x0237, "element segment too long")
// Function body size > implementation limit
E(FuncTooLarge, 0x0238, "function body too large")
// #Locals of a function > implementation limit
E(TooManyFuncLocals, 0x0239, "too many function locals")
// Array length of array.new_fixed > implementation limit
E(FixedArrayTooLong, 0x023A, "fixed array too long")
// @}

// Component model validation phase
// @{

// Index spaces and sort references
// Invalid Index
E(ComponentInvalidIndex, 0x1200, "invalid index")
// Index out of bounds in an index space
E(ComponentIndexOutOfBounds, 0x1201, "index out of bounds")
E(ComponentTypeIndexOutOfBounds, 0x1202, "type index out of bounds")
E(ComponentFunctionIndexOutOfBounds, 0x1203, "function index out of bounds")
E(ComponentMemoryIndexOutOfBounds, 0x1204, "memory index out of bounds")
E(ComponentInstanceIndexOutOfBounds, 0x1205, "instance index out of bounds")
E(ComponentModuleIndexOutOfBounds, 0x1206, "module index out of bounds")
// Invalid Type Reference
E(ComponentInvalidTypeReference, 0x1207, "invalid type reference")
// Core tag referenced by a core-export alias or inline-export does not exist
E(ComponentUnknownCoreTag, 0x1208, "unknown tag")
// Component alias references an export the instance does not provide
E(ComponentUnknownExport, 0x1209, "unknown export")
E(ComponentUnknownFunctionType, 0x120A, "unknown function type")
E(ComponentUnknownInstanceType, 0x120B, "unknown instance type")
E(ComponentUnknownModule, 0x120C, "unknown module")
E(ComponentUnknownComponent, 0x120D, "unknown component")
// Value type index does not refer to a defined value type
E(ComponentNotDefinedType, 0x120E, "not a defined type")
E(ComponentNotFunctionType, 0x120F, "not a function type")
E(ComponentNotModuleType, 0x1210, "not a module type")
E(ComponentNotInstanceType, 0x1211, "not an instance type")
E(ComponentNotResourceType, 0x1212, "not a resource type")
E(ComponentNotLocalResource, 0x1213, "not a local resource")
E(ComponentExportNotModule, 0x1214, "export is not a module")

// Extern names
// Extern (import/export) name fails the extern-name grammar
E(ComponentInvalidExternName, 0x1215, "not a valid extern name")
// Component model invalid name
E(ComponentInvalidName, 0x1216, "invalid component name")
E(ComponentNameUnexpectedCharacter, 0x1217, "unexpected character")
E(ComponentNameUnexpectedEnd, 0x1218, "unexpected end of input")
E(ComponentNameEmptyString, 0x1219, "empty string")
E(ComponentNameEmptyIdentifierSegment, 0x121A, "empty identifier segment")
E(ComponentNameExpectedSlashAfterPackage, 0x121B,
  "expected `/` after package name")
E(ComponentNameTrailingCharacters, 0x121C, "trailing characters found")
E(ComponentNameFailedToFindDot, 0x121D, "failed to find `.` character")
// Component name label is not in kebab case
E(ComponentNameNotKebab, 0x121E, "not in kebab case")
// Component package name/namespace is not lowercase
E(ComponentPackageNameNotLowercase, 0x121F,
  "not lowercase in package name/namespace")
// The version-suffix does not complete the interface version canonically
E(ComponentVersionSuffixNotCanonical, 0x1220, "is not the canonical version")
// A `version-suffix` attribute on an import or export that is not an instance
E(ComponentVersionSuffixInstance, 0x1221,
  "only instances can have a `version-suffix`")
// A `version-suffix` attribute with an empty value
E(ComponentVersionSuffixEmpty, 0x1222, "version suffix cannot be empty")
// A `version-suffix` attribute on a plain name that has no `implements`
E(ComponentVersionSuffixName, 0x1223,
  "`version-suffix` requires an interface name or `implements`")
// A `version-suffix` attribute for an interface name that has no version
E(ComponentVersionSuffixNoVersion, 0x1224,
  "a version suffix requires the name to have a version")
E(ComponentImplementsInterface, 0x1225, "must be an interface")
E(ComponentImplementsName, 0x1226, "`implements` name is not a valid name")
E(ComponentImplementsInstance, 0x1227,
  "only instances can have an `implements`")
E(ComponentImplementsPlain, 0x1228, "is not valid with `implements`")

// Import and export name uniqueness
E(ComponentDuplicateImportName, 0x1229, "duplicate import name")
E(ComponentImportNameConflict, 0x122A,
  "import name conflicts with previous name")
E(ComponentExportNameConflict, 0x122B,
  "export name conflicts with previous name")
E(ComponentDeclImportNameConflict, 0x122C,
  "conflicts with previous import name")
E(ComponentDeclExportNameConflict, 0x122D,
  "conflicts with previous export name")

// Defined value types and function types
E(ComponentRecordFieldNameEmpty, 0x122E, "record field name cannot be empty")
E(ComponentVariantCaseNameEmpty, 0x122F, "variant case name cannot be empty")
E(ComponentFlagNameEmpty, 0x1230, "flag name cannot be empty")
E(ComponentEnumTagNameEmpty, 0x1231, "enum tag name cannot be empty")
E(ComponentFuncParamNameEmpty, 0x1232,
  "function parameter name cannot be empty")
// Record field name conflicts
E(ComponentRecordFieldNameConflict, 0x1233,
  "record field name conflicts with previous field name")
// Variant case name conflicts
E(ComponentVariantCaseNameConflict, 0x1234,
  "variant case name conflicts with previous case name")
// Flag name conflicts
E(ComponentFlagNameConflict, 0x1235,
  "flag name conflicts with previous flag name")
// Enum tag name conflicts
E(ComponentEnumTagNameConflict, 0x1236,
  "enum tag name conflicts with previous tag name")
E(ComponentFuncParamNameConflict, 0x1237,
  "function parameter name conflicts with previous parameter name")
E(ComponentRecordMustHaveField, 0x1238,
  "record type must have at least one field")
// Type must have at least one case/field/element
E(ComponentVariantMustHaveCase, 0x1239,
  "variant type must have at least one case")
E(ComponentEnumMustHaveVariant, 0x123A,
  "enum type must have at least one variant")
E(ComponentFlagsMustHaveEntry, 0x123B, "flags must have at least one entry")
E(ComponentTupleMustHaveType, 0x123C, "tuple type must have at least one type")
// Cannot have more than 32 flags
E(ComponentCannotHaveMoreThan32Flags, 0x123D, "cannot have more than 32 flags")
// Fixed-length list declares more elements than the limit
E(ComponentFixedListTooLarge, 0x123E,
  "fixed-length list element count exceeds limit")
// The key of a map type is outside the `keytype` subset
E(ComponentInvalidMapKeyType, 0x123F, "invalid map key type")
// The value type of a map transitively contains a handle
E(ComponentMapValueContainsHandle, 0x1240,
  "map value type cannot contain a handle")
E(ComponentStreamCharInvalid, 0x1241, "`stream<char>` is not valid")
// A stream or future element type transitively contains a borrow handle
E(ComponentStreamFutureContainsBorrow, 0x1242,
  "stream or future element type cannot contain a `borrow` type")
E(ComponentFuncResultContainsBorrow, 0x1243,
  "function result cannot contain a `borrow` type")
// The Canonical ABI element size of a defvaltype reaches 2^28 bytes
E(ComponentValueSizeTooLarge, 0x1244, "exceeds maximum byte size")
E(ComponentTypeSizeLimit, 0x1245, "effective type size exceeds the limit")
E(ComponentTypeNestingDepth, 0x1246, "type nesting is too deep")

// Type matching of imports, exports, and instantiation arguments
// Type mismatch
E(ComponentTypeMismatch, 0x1247, "type mismatch")
// Export ascription is not a supertype of the inferred externdesc
E(ComponentExportAscriptionIncompatible, 0x1248,
  "ascribed type of export is not compatible")
// Instance argument is missing an export the import type requires
E(ComponentMissingExpectedExport, 0x1249, "missing expected export")
E(ComponentMissingImport, 0x124A, "missing import")
E(ComponentMissingExpectedImport, 0x124B, "missing expected import")
E(ComponentMissingModuleArg, 0x124C, "missing module instantiation argument")
E(ComponentDuplicateModuleArg, 0x124D,
  "duplicate module instantiation argument")
E(ComponentDuplicateArg, 0x124E,
  "instantiation argument conflicts with previous argument")
// Core instance arg memory index type does not match the import (i32 vs i64)
E(ComponentMemoryIndexTypeMismatch, 0x124F,
  "mismatch in index type used for memories")
E(ComponentMemoryLimitsMismatch, 0x1250, "mismatch in memory limits")
E(ComponentMemorySharedMismatch, 0x1251,
  "mismatch in the shared flag for memories")
// Core instance arg table limits do not match the import
E(ComponentTableLimitsMismatch, 0x1252, "mismatch in table limits")
E(ComponentPrimitiveMismatch, 0x1253, "primitive mismatch")
E(ComponentEnumMismatch, 0x1254, "mismatch in enum elements")
E(ComponentResourceMismatch, 0x1255, "resource types are not the same")
E(ComponentExpectedDefinedType, 0x1256, "expected defined type")
E(ComponentExpectedResource, 0x1257, "expected resource")
E(ComponentExpectedComponent, 0x1258, "expected component")
E(ComponentExpectedFunc, 0x1259, "expected func")
E(ComponentExpectedFuncParen, 0x125A, "expected: (func)")
E(ComponentExpectedGlobal, 0x125B, "expected global")
E(ComponentExpectedResult, 0x125C, "expected a result")
E(ComponentExpectedNoOkType, 0x125D, "expected ok type to not be present")
E(ComponentExpectedNoErrType, 0x125E, "expected err type to not be present")
E(ComponentExpectedOwn, 0x125F, "expected own")
E(ComponentExpectedBorrow, 0x1260, "expected borrow")

// Aliases
E(ComponentInvalidOuterAliasCount, 0x1261, "invalid outer alias count")
E(ComponentAliasResourceLeak, 0x1262,
  "refers to resources not defined in the current component")

// Extern positions: a resource must be introduced before its use
E(ComponentFuncNotValidExport, 0x1263, "func not valid to be used as export")
E(ComponentFuncNotValidImport, 0x1264, "func not valid to be used as import")
E(ComponentTypeNotValidExport, 0x1265, "type not valid to be used as export")
E(ComponentTypeNotValidImport, 0x1266, "type not valid to be used as import")
E(ComponentInstanceNotValidExport, 0x1267,
  "instance not valid to be used as export")
E(ComponentInstanceNotValidImport, 0x1268,
  "instance not valid to be used as import")

// Value definitions: decoding and linearity
// The payload of a value definition does not decode against its declared type
E(ComponentMalformedValue, 0x1269, "malformed value")
// The type of a value definition contains a handle
E(ComponentValueContainsHandle, 0x126A,
  "value type cannot contain a handle type")
E(ComponentValueAlreadyConsumed, 0x126B, "value has already been consumed")
E(ComponentValueNotConsumed, 0x126C,
  "value was not consumed before end of component")

// Canonical options
E(CanonEncodingConflict, 0x126D, "canonical encoding option conflicts")
E(CanonMemoryRequired, 0x126E, "canonical option `memory` is required")
E(CanonMemoryDuplicated, 0x126F,
  "canonical option `memory` is specified more than once")
E(CanonReallocRequired, 0x1270, "canonical option `realloc` is required")
E(CanonReallocDuplicated, 0x1271,
  "canonical option `realloc` is specified more than once")
E(CanonReallocSignature, 0x1272,
  "canonical option `realloc` uses a core function with an incorrect "
  "signature")
E(CanonPostReturnOnLower, 0x1273,
  "canonical option `post-return` cannot be specified for lowerings")
E(CanonPostReturnDuplicated, 0x1274,
  "canonical option `post-return` is specified more than once")
E(CanonPostReturnSignature, 0x1275,
  "canonical option `post-return` uses a core function with an incorrect "
  "signature")
E(CanonPostReturnWithAsync, 0x1276,
  "canonical option `post-return` cannot be specified together with `async`")
E(CanonCallbackOnLower, 0x1277,
  "canonical option `callback` cannot be specified for lowerings")
E(CanonCallbackDuplicated, 0x1278,
  "canonical option `callback` is specified more than once")
E(CanonCallbackRequiresAsync, 0x1279,
  "canonical option `callback` requires the `async` option")
// The `callback` core function does not have type [i32 i32 i32] -> [i32]
E(CanonCallbackSignature, 0x127A,
  "canonical option `callback` uses a core function with an incorrect "
  "signature")
E(CanonAsyncDuplicated, 0x127B,
  "canonical option `async` is specified more than once")
E(CanonAsyncRequiresAsyncType, 0x127C,
  "the `async` canonical option requires an async function type")
E(CanonLoweredParamsMismatch, 0x127D,
  "lowered parameter types do not match parameter types")
E(CanonLoweredResultsMismatch, 0x127E,
  "lowered result types do not match result types")

// Canonical built-ins
// The canonical built-in accepts no options at all
E(CanonOptionOnBuiltin, 0x127F,
  "canonical options cannot be specified for this built-in")
// The canonical built-in never allocates, so `realloc` is not applicable
E(CanonReallocOnBuiltin, 0x1280,
  "canonical option `realloc` cannot be specified for this built-in")
// The canonical built-in is synchronous, so `async` is not applicable
E(CanonAsyncOnBuiltin, 0x1281,
  "canonical option `async` cannot be specified for this built-in")
// The context.get/context.set type immediate is neither `i32` nor `i64`
E(ComponentContextTypeInvalid, 0x1282, "only supports `i32` or `i64`")
// Two context built-ins of one component declare different types
E(ComponentContextTypeMismatch, 0x1283, "type must match previous context type")
// Context slot index of context.get/context.set out of bounds
E(ComponentContextSlotOutOfBounds, 0x1284, "context slot out of bounds")
// The type immediate of a stream built-in is not a stream type
E(ComponentStreamTypeRequired, 0x1285, "requires a stream type")
// The type immediate of a future built-in is not a future type
E(ComponentFutureTypeRequired, 0x1286, "requires a future type")
// The result type of task.return transitively contains a borrow handle
E(ComponentTaskReturnContainsBorrow, 0x1287,
  "`task.return` result cannot contain a `borrow` type")
// The table of thread.new-indirect does not have the element type `funcref`
E(ComponentThreadTableType, 0x1288,
  "`thread.new-indirect` table element type must be `funcref`")

// Resources and annotated function names
E(ComponentResourceOutsideComponent, 0x1289,
  "resources can only be defined within a concrete component")
E(ComponentDtorSignature, 0x128A, "wrong signature for a destructor")
E(ComponentResourceNotNamed, 0x128B,
  "resource used in function does not have a name in this context")
E(ComponentAnnotatedNotFunc, 0x128C, "is not a func")
E(ComponentAnnotatedMethodSelf, 0x128D,
  "should have a first argument called `self`")
E(ComponentAnnotatedMethodBorrow, 0x128E,
  "should take a first argument of `(borrow $T)`")
E(ComponentAnnotatedMethodArgs, 0x128F, "should have at least one argument")
E(ComponentAnnotatedCtorReturn, 0x1290,
  "function should return `(own $T)` or `(result (own $T))`")
E(ComponentAnnotatedCtorReturnOne, 0x1291, "should return one value")
E(ComponentAnnotatedFuncResourceName, 0x1292,
  "function does not match expected resource name")
E(ComponentAnnotatedStaticUnknown, 0x1293,
  "static resource name is not known in this context")

// Others
// Component model not implemented
E(ComponentNotImplValidator, 0x1294,
  "component model (validator) not implemented")
// @}

// Instantiation phase
// @{
// Module name conflicted when importing.
E(ModuleNameConflict, 0x0300, "module name conflict")
// Import matching failed
E(IncompatibleImportType, 0x0301, "incompatible import type")
// Unknown import instances
E(UnknownImport, 0x0302, "unknown import")
// Init failed when instantiating data segment
E(DataSegDoesNotFit, 0x0303, "data segment does not fit")
// Init failed when instantiating element segment
E(ElemSegDoesNotFit, 0x0304, "elements segment does not fit")
// Canonical type table is full
E(TypeTableFull, 0x0305, "type table full")
// @}

// Component model instantiation phase
// @{
// Registering a name the component store already holds
E(ComponentRegistrationConflict, 0x1300, "component registration name conflict")
// An import provided with another sort or type
E(ComponentIncompatibleImportType, 0x1301, "incompatible import type")
// An import nothing provides
E(ComponentUnknownImport, 0x1302, "unknown import")
// A type index names a definition of an unexpected kind
E(ComponentUnexpectedType, 0x1303, "unexpected type")
// Canonical option lifting failed
E(ComponentInvalidCanonOption, 0x1304, "invalid canonical option")
// Component model not implemented
E(ComponentNotImplInstantiate, 0x1305,
  "component model (instantiation) not implemented")
// @}

// Execution phase
// @{

// Instance accesses and signatures
// Invalid access to instance addresses
E(WrongInstanceAddress, 0x0400, "wrong instance address")
// Invalid access to instance indices
E(WrongInstanceIndex, 0x0401, "wrong instance index")
// Function signature does not match when invoking
E(FuncSigMismatch, 0x0402, "function signature mismatch")

// Numeric traps
// Divide by zero
E(DivideByZero, 0x0403, "integer divide by zero")
// Integer overflow
E(IntegerOverflow, 0x0404, "integer overflow")
// Cannot do convert to integer
E(InvalidConvToInt, 0x0405, "invalid conversion to integer")

// Out of bounds accesses
// Out of bounds table access
E(TableOutOfBounds, 0x0406, "out of bounds table access")
// Out of bounds memory access
E(MemoryOutOfBounds, 0x0407, "out of bounds memory access")
// Out of bounds array access
E(ArrayOutOfBounds, 0x0408, "out of bounds array access")

// Control flow
// Encounter an unreachable instruction
E(Unreachable, 0x0409, "unreachable")
// Call stack exhausted (e.g. unbounded recursion)
E(CallStackExhausted, 0x040A, "call stack exhausted")

// Table elements and indirect calls
// Uninitialized element in table instance
E(UninitializedElement, 0x040B, "uninitialized element")
// Access undefined element in table instances
E(UndefinedElement, 0x040C, "undefined element")
// Func type mismatch in call_indirect
E(IndirectCallTypeMismatch, 0x040D, "indirect call type mismatch")

// References
// Reference type does not match
E(RefTypeMismatch, 0x040E, "reference type mismatch")
// Cast null pointer to non null
E(CastNullToNonNull, 0x040F, "null reference")
// Access to null function reference
E(AccessNullFunc, 0x0410, "null function reference")
// Access to null structure reference
E(AccessNullStruct, 0x0411, "null structure reference")
// Access to null array reference
E(AccessNullArray, 0x0412, "null array reference")
// Access to null i31 reference
E(AccessNullI31, 0x0413, "null i31 reference")
// Access to null exception reference
E(AccessNullException, 0x0414, "null exception reference")
// Failed to cast reference
E(CastFailed, 0x0415, "cast failure")

// Atomic memory accesses
// Unaligned atomic memory access
E(UnalignedAtomicAccess, 0x0416, "unaligned atomic")
// wait32/wait64 on unshared memory
E(SharedMemoryExpected, 0x0417, "expected shared memory")

// Exceptions
// Uncaught Exception
E(UncaughtException, 0x0418, "uncaught exception")
// Exception pending for propagating through the native frames
E(PendingException, 0x0419, "pending exception")

// Host functions and allocation
// Host function execution failed
E(HostFuncError, 0x041A, "host function failed")
// Allocation of a table or an array failed
E(AllocationFailed, 0x041B, "allocation failed")
// Reference heap full
E(RefHeapFull, 0x041C, "reference heap full")
// This host cannot create a reference heap in the requested mode
E(RefHeapUnsupported, 0x041D, "reference heap mode unsupported")
// @}

// Component model execution phase
// @{
// Component model canonical ABI trap (guest-observable)
E(ComponentTrap, 0x1400, "component canonical ABI trap")

// Calls into and out of a component instance
E(ComponentCannotEnter, 0x1401, "cannot enter component instance")
E(ComponentCannotLeave, 0x1402, "cannot leave component instance")

// Values
E(ComponentInvalidChar, 0x1403, "invalid `char` bit pattern")
E(ComponentInvalidDiscriminant, 0x1404, "invalid variant discriminant")
E(ComponentUnalignedPointer, 0x1405, "unaligned pointer")
E(ComponentReallocOutOfBounds, 0x1406, "realloc return: beyond end of memory")

// Strings
E(ComponentStringContentOutOfBounds, 0x1407, "string content out-of-bounds")
E(ComponentStringPointerOutOfBounds, 0x1408,
  "string pointer/length out of bounds of memory")
E(ComponentInvalidUTF8, 0x1409, "invalid utf-8")
E(ComponentIncompleteUTF8, 0x140A, "incomplete utf-8 byte sequence")
E(ComponentInvalidUTF16, 0x140B, "invalid utf-16")

// Handles and resources
E(ComponentUnknownHandle, 0x140C, "unknown handle index")
E(ComponentWrongHandleType, 0x140D, "used with the wrong type")
E(ComponentResourceBorrowed, 0x140E,
  "cannot remove owned resource while borrowed")
E(ComponentBorrowsRemain, 0x140F,
  "borrow handles still remain at the end of the call")

// Tasks
E(ComponentCannotBlockSync, 0x1410,
  "cannot block a synchronous task before returning")
E(ComponentAsyncDeadlock, 0x1411,
  "deadlock detected: event loop cannot make further progress")
E(ComponentAsyncAborted, 0x1412, "async execution aborted")
E(ComponentUnsupportedCallbackCode, 0x1413, "unsupported callback code")
E(ComponentBackpressureOverflow, 0x1414, "backpressure counter overflow")
E(ComponentInvalidTaskReturn, 0x1415,
  "invalid `task.return` signature and/or options for current task")
E(ComponentTaskResolvedTwice, 0x1416,
  "`task.return` or `task.cancel` called more than once for current task")
E(ComponentTaskNotCancelled, 0x1417,
  "`task.cancel` called by task which has not been cancelled")

// Subtasks
E(ComponentSubtaskNotResolved, 0x1418,
  "cannot drop a subtask which has not yet resolved")
E(ComponentSubtaskCancelTerminal, 0x1419,
  "`subtask.cancel` called after terminal status delivered")

// Waitables and waitable sets
E(ComponentWaitableSetNotEmpty, 0x141A, "cannot drop waitable set with waiters")
E(ComponentWaitableInSetSyncUse, 0x141B,
  "waitable cannot be used synchronously while added to a waitable set")

// Streams and futures
E(ComponentCopyBusy, 0x141C,
  "cannot have concurrent operations active on a future/stream")
E(ComponentIntraCopy, 0x141D,
  "cannot read from and write to intra-component future")
E(ComponentStreamCountTooLarge, 0x141E, "stream read/write count too large")
E(ComponentStreamReadAfterDrop, 0x141F,
  "cannot read from stream after being notified that the writable end "
  "dropped")
E(ComponentStreamWriteAfterDrop, 0x1420,
  "cannot write to stream after being notified that the readable end "
  "dropped")
E(ComponentFutureReadAfterSuccess, 0x1421,
  "cannot read from future after previous read succeeded")
E(ComponentFutureWriteAfterSuccess, 0x1422,
  "cannot write to future after previous write succeeded")
E(ComponentFutureWriteAfterSuccessOrDrop, 0x1423,
  "cannot write to future after previous write succeeded or readable end "
  "dropped")
E(ComponentCancelReadNotPending, 0x1424,
  "stream or future read cancelled when no read is pending")
E(ComponentCancelWriteNotPending, 0x1425,
  "stream or future write cancelled when no write is pending")
E(ComponentStreamDropBusy, 0x1426, "cannot drop busy stream")
E(ComponentFutureWriteEndNoValue, 0x1427,
  "cannot drop future write end without first writing a value")
E(ComponentStreamRemoveBusy, 0x1428, "cannot remove busy stream")
E(ComponentStreamLiftInSet, 0x1429,
  "cannot lift stream while it's in a waitable set")
E(ComponentFutureLiftInSet, 0x142A,
  "cannot lift future while it's in a waitable set")
E(ComponentStreamLiftAfterDrop, 0x142B,
  "cannot lift stream after being notified that the writable end dropped")
E(ComponentFutureLiftAfterSuccess, 0x142C,
  "cannot lift future after previous read succeeded")
E(ComponentStreamForwardBusy, 0x142D, "cannot forward busy stream")
E(ComponentFutureForwardBusy, 0x142E, "cannot forward busy future")
E(ComponentStreamForwardInSet, 0x142F,
  "cannot forward stream while it's in a waitable set")
E(ComponentFutureForwardInSet, 0x1430,
  "cannot forward future while it's in a waitable set")
E(ComponentStreamForwardAfterWriterDrop, 0x1431,
  "cannot forward stream after being notified that the writable end dropped")
E(ComponentStreamForwardAfterReaderDrop, 0x1432,
  "cannot forward stream after being notified that the readable end dropped")
E(ComponentFutureForwardAfterDone, 0x1433,
  "cannot forward future after it completed")

// Threads
E(ComponentThreadNotSuspended, 0x1434,
  "cannot resume thread which is not suspended")
E(ComponentThreadStartTypeMismatch, 0x1435,
  "start function does not match expected type")
// @}

#undef E
#endif // UseErrCode

#ifdef UseWasmPhase
#define P Line

P(WasmEdge, 0x00, "wasmedge runtime")
P(Loading, 0x01, "loading")
P(Validation, 0x02, "validation")
P(Instantiation, 0x03, "instantiation")
P(Execution, 0x04, "execution")
P(UserDefined, 0x05, "user defined")

#undef P
#endif // UseWasmPhase

// enum_errinfo.hpp

#ifdef UsePtrType
#define P Line

P(Index, "index")     // Index of instances
P(Address, "address") // Absolute address

#undef P
#endif // UsePtrType

#ifdef UseMismatchCategory
#define M Line

M(Alignment, "memory alignment") // Alignment in memory instructions
M(ValueType, "value type")       // Value type
M(ValueTypes, "value types")     // Value type list
M(Mutation, "mutation")          // Const or Var
M(ExternalType, "external type") // External typing
M(FunctionType, "function type") // Function type
M(Table, "table")                // Table instance
M(Memory, "memory")              // Memory instance
M(Global, "global")              // Global instance
M(Version, "version")            // Versions
M(CompFunctionType, "component function type") // (Component) Function type
M(Count, "count")                              // Number of values

#undef M
#endif // UseMismatchCategory

#ifdef UseIndexCategory
#define I Line

I(Label, "label")
I(Local, "local")
I(DefinedType, "defined type")
I(FunctionType, "function type")
I(Function, "function")
I(Table, "table")
I(Memory, "memory")
I(Global, "global")
I(Element, "element")
I(Data, "data")
I(Lane, "lane")
I(Field, "field")
I(TagType, "tag type")
I(Tag, "tag")

#undef I
#endif // UseIndexCategory

// enum_types.h

#ifdef UseTypeCode
#define T Line

T(TypeIndex, 0x00, "type_index")   // 0x00 reserved for type index case
T(I32, 0x7F, "i32")                // -0x01 for number type
T(I64, 0x7E, "i64")                // -0x02 for number type
T(F32, 0x7D, "f32")                // -0x03 for number type
T(F64, 0x7C, "f64")                // -0x04 for number type
T(V128, 0x7B, "v128")              // -0x05 for vector type
T(I8, 0x78, "i8")                  // -0x08 for packed type
T(I16, 0x77, "i16")                // -0x09 for packed type
T(NullExnRef, 0x74, "noexn")       // -0x0C for heap type
T(NullFuncRef, 0x73, "nofunc")     // -0x0D for heap type
T(NullExternRef, 0x72, "noextern") // -0x0E for heap type
T(NullRef, 0x71, "none")           // -0x0F for heap type
T(FuncRef, 0x70, "func")           // -0x10 for heap type
T(ExternRef, 0x6F, "extern")       // -0x11 for heap type
T(AnyRef, 0x6E, "any")             // -0x12 for heap type
T(EqRef, 0x6D, "eq")               // -0x13 for heap type
T(I31Ref, 0x6C, "i31")             // -0x14 for heap type
T(StructRef, 0x6B, "struct")       // -0x15 for heap type
T(ArrayRef, 0x6A, "array")         // -0x16 for heap type
T(ExnRef, 0x69, "exn")             // -0x17 for reference type
T(Ref, 0x64, "ref")                // -0x1C for reference type
T(RefNull, 0x63, "ref_null")       // -0x1D for reference type
T(Func, 0x60, "func")              // -0x20 for composite type
T(Struct, 0x5F, "struct")          // -0x21 for composite type
T(Array, 0x5E, "array")            // -0x22 for composite type
T(Sub, 0x50, "sub")                // -0x30 for sub type
T(SubFinal, 0x4F, "sub_final")     // -0x31 for sub type
T(Rec, 0x4E, "rec")                // -0x32 for recursive type
T(Epsilon, 0x40, "-")              // -0x40 for result type

#undef T
#endif // UseTypeCode

#ifdef UseValMut
#define M Line

M(Const, 0x00, "const")
M(Var, 0x01, "var")

#undef M
#endif // UseValMut

#ifdef UseExternalType
#define E Line

E(Function, 0x00U, "function")
E(Table, 0x01U, "table")
E(Memory, 0x02U, "memory")
E(Global, 0x03U, "global")
E(Tag, 0x04U, "tag")

#undef E
#endif // UseExternalType

#ifdef UseComponentTypeCode
#define T Line

// component model: wasm interface types
T(TypeIndex, 0x00, "type_index")     // 0x00 reserved for type index case
T(Bool, 0x7F, "bool")                // bool
T(S8, 0x7E, "s8")                    // int8
T(U8, 0x7D, "u8")                    // uint8
T(S16, 0x7C, "s16")                  // int16
T(U16, 0x7B, "u16")                  // uint16
T(S32, 0x7A, "s32")                  // int32
T(U32, 0x79, "u32")                  // uint32
T(S64, 0x78, "s64")                  // int64
T(U64, 0x77, "u64")                  // uint64
T(F32, 0x76, "f32")                  // float
T(F64, 0x75, "f64")                  // double
T(Char, 0x74, "char")                // char
T(String, 0x73, "string")            // string
T(Record, 0x72, "record")            // record type
T(Variant, 0x71, "variant")          // variant type
T(List, 0x70, "list")                // list type
T(Tuple, 0x6F, "tuple")              // tuple type
T(Flags, 0x6E, "flags")              // flags type
T(Enum, 0x6D, "enum")                // enum type
T(Option, 0x6B, "option")            // option type
T(Result, 0x6A, "result")            // result type
T(Own, 0x69, "own")                  // own type
T(Borrow, 0x68, "borrow")            // borrow type
T(ListLen, 0x67, "list_len")         // list type with length
T(Stream, 0x66, "stream")            // stream type
T(Future, 0x65, "future")            // future type
T(ErrContext, 0x64, "error-context") // error-context
T(Map, 0x63, "map")                  // map type

#undef T
#endif // UseComponentTypeCode

#ifdef UseComponentCanonOpCode
#define T Line

T(Lift, 0x00, "lift")
T(Lower, 0x01, "lower")
T(Resource__new, 0x02, "resource.new")
T(Resource__drop, 0x03, "resource.drop")
T(Resource__rep, 0x04, "resource.rep")
T(Task__cancel, 0x05, "task.cancel")
T(Subtask__cancel, 0x06, "subtask.cancel")
T(Task__return, 0x09, "task.return")
T(Context__get, 0x0A, "context.get")
T(Context__set, 0x0B, "context.set")
T(Thread__yield, 0x0C, "thread.yield")
T(Subtask__drop, 0x0D, "subtask.drop")
T(Stream__new, 0x0E, "stream.new")
T(Stream__read, 0x0F, "stream.read")
T(Stream__write, 0x10, "stream.write")
T(Stream__cancel_read, 0x11, "stream.cancel-read")
T(Stream__cancel_write, 0x12, "stream.cancel-write")
T(Stream__drop_readable, 0x13, "stream.drop-readable")
T(Stream__drop_writable, 0x14, "stream.drop-writable")
T(Future__new, 0x15, "future.new")
T(Future__read, 0x16, "future.read")
T(Future__write, 0x17, "future.write")
T(Future__cancel_read, 0x18, "future.cancel-read")
T(Future__cancel_write, 0x19, "future.cancel-write")
T(Future__drop_readable, 0x1A, "future.drop-readable")
T(Future__drop_writable, 0x1B, "future.drop-writable")
T(Error_context__new, 0x1C, "error-context.new")
T(Error_context__debug_message, 0x1D, "error-context.debug-message")
T(Error_context__drop, 0x1E, "error-context.drop")
T(Waitable_set__new, 0x1F, "waitable-set.new")
T(Waitable_set__wait, 0x20, "waitable-set.wait")
T(Waitable_set__poll, 0x21, "waitable-set.poll")
T(Waitable_set__drop, 0x22, "waitable-set.drop")
T(Waitable__join, 0x23, "waitable.join")
T(Backpressure__inc, 0x24, "backpressure.inc")
T(Backpressure__dec, 0x25, "backpressure.dec")
T(Thread__index, 0x26, "thread.index")
T(Thread__new_indirect, 0x27, "thread.new-indirect")
T(Thread__resume_later, 0x28, "thread.resume-later")
T(Thread__suspend, 0x29, "thread.suspend")
T(Thread__suspend_then_resume, 0x2A, "thread.suspend-then-resume")
T(Thread__yield_then_resume, 0x2B, "thread.yield-then-resume")
T(Thread__suspend_then_promote, 0x2C, "thread.suspend-then-promote")
T(Thread__yield_then_promote, 0x2D, "thread.yield-then-promote")
T(Stream__forward, 0x2E, "stream.forward")
T(Future__forward, 0x2F, "future.forward")
T(Thread__spawn_ref, 0x40, "thread.spawn-ref")
T(Thread__spawn_indirect, 0x41, "thread.spawn-indirect")
T(Thread__available_parallelism, 0x42, "thread.available-parallelism")

#undef T
#endif // UseComponentCanonOpCode

#ifdef UseComponentCanonOptCode
#define T Line

T(Encode_UTF8, 0x00, "string-encoding=utf8")
T(Encode_UTF16, 0x01, "string-encoding=utf16")
T(Encode_Latin1, 0x02, "string-encoding=latin1+utf16")
T(Memory, 0x03, "memory")
T(Realloc, 0x04, "realloc")
T(PostReturn, 0x05, "post-return")
T(Async, 0x06, "async")
T(Callback, 0x07, "callback")

#undef T
#endif // UseComponentCanonOptCode
