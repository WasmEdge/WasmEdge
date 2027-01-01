// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/defines.h"
#include "common/filesystem.h"
#include "experimental/span.hpp"
#include "runtime/instance/module.h"
#include "runtime/refheap.h"
#include "wasm.h"
#include "wasmedge/wasmedge.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fmt/format.h>
#include <fstream>
#include <functional>
#include <gtest/gtest.h>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include "../common/allocfail.h"
#include "../common/subprocess.h"
#if !WASMEDGE_OS_WINDOWS
#include <chrono>
#include <unistd.h>
#endif
#if WASMEDGE_OS_WINDOWS
#include "system/winapi.h"
#endif
#if defined(__ELF__) && (defined(__linux__) || defined(__ANDROID__))
#include <dlfcn.h>
#endif

using namespace std::literals;

namespace {

// (module
//   (type $type0 (;0;) (func (result i32)))
//   (type $type1 (;1;) (func (param externref i32) (result i32)))
//   (type (;2;) (func (param i32 i32) (result i32)))
//   (type (;3;) (func (param i32 i32) (result i32 i32)))
//   (type (;4;) (func (param i32) (result i32)))
//   (import "extern" "func-add" (func $e-f-add (;0;) (type $type1)))
//   (import "extern" "func-sub" (func $e-f-sub (;1;) (type $type1)))
//   (import "extern" "func-mul" (func $e-f-mul (;2;) (type $type1)))
//   (import "extern" "func-div" (func $e-f-div (;3;) (type $type1)))
//   (import "extern" "func-term" (func $e-f-term (;4;) (type $type0)))
//   (import "extern" "func-fail" (func $e-f-fail (;5;) (type $type0)))
//   (table $t-f (;0;) 10 funcref)
//   (table $t-e (;1;) 10 externref)
//   (memory $m (;0;) 1 3)
//   (global $g-mi (;0;) (mut i32) i32.const 142)
//   (global $g-cf (;1;) f32 f32.const 0x1.8a8f5cp+9 (;=789.12;))
//   (export "func-1" (func $f-1))
//   (export "func-2" (func $f-2))
//   (export "func-3" (func $f-3))
//   (export "func-4" (func $f-4))
//   (export "func-add" (func $f-add))
//   (export "func-mul-2" (func $f-mul-2))
//   (export "func-call-indirect" (func $f-call-ind))
//   (export "func-host-add" (func $f-e-add))
//   (export "func-host-sub" (func $f-e-sub))
//   (export "func-host-mul" (func $f-e-mul))
//   (export "func-host-div" (func $f-e-div))
//   (export "tab-func" (table $t-f))
//   (export "tab-ext" (table $t-e))
//   (export "mem" (memory $m))
//   (export "glob-mut-i32" (global $g-mi))
//   (export "glob-const-f32" (global $g-cf))
//   (elem (;0;) (i32.const 2) func $f-1 $f-2 $f-3 $f-4)
//   (func $f-1 (;6;) (type $type0) (result i32)
//     i32.const 1
//   )
//   (func $f-2 (;7;) (type $type0) (result i32)
//     i32.const 2
//   )
//   (func $f-3 (;8;) (type $type0) (result i32)
//     i32.const 3
//   )
//   (func $f-4 (;9;) (type $type0) (result i32)
//     i32.const 4
//   )
//   (func $f-add (;10;) (type 2) (param i32 i32) (result i32)
//     local.get 0
//     local.get 1
//     i32.add
//   )
//   (func $f-mul-2 (;11;) (type 3) (param i32 i32) (result i32 i32)
//     local.get 0
//     i32.const 2
//     i32.mul
//     local.get 1
//     i32.const 2
//     i32.mul
//   )
//   (func $f-call-ind (;12;) (type 4) (param i32) (result i32)
//     local.get 0
//     call_indirect (type $type0)
//   )
//   (func $f-e-add (;13;) (type 4) (param i32) (result i32)
//     i32.const 0
//     table.get $t-e
//     local.get 0
//     call $e-f-add
//   )
//   (func $f-e-sub (;14;) (type 4) (param i32) (result i32)
//     i32.const 1
//     table.get $t-e
//     local.get 0
//     call $e-f-sub
//   )
//   (func $f-e-mul (;15;) (type 4) (param i32) (result i32)
//     i32.const 2
//     table.get $t-e
//     local.get 0
//     call $e-f-mul
//   )
//   (func $f-e-div (;16;) (type 4) (param i32) (result i32)
//     i32.const 3
//     table.get $t-e
//     local.get 0
//     call $e-f-div
//   )
//   (data (;0;) (i32.const 10) "\00\01\02\03\04\05\06\07\08\09")
// )
std::array<uint8_t, 806> TestWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x1d, 0x05, 0x60,
    0x00, 0x01, 0x7f, 0x60, 0x02, 0x6f, 0x7f, 0x01, 0x7f, 0x60, 0x02, 0x7f,
    0x7f, 0x01, 0x7f, 0x60, 0x02, 0x7f, 0x7f, 0x02, 0x7f, 0x7f, 0x60, 0x01,
    0x7f, 0x01, 0x7f, 0x02, 0x6f, 0x06, 0x06, 0x65, 0x78, 0x74, 0x65, 0x72,
    0x6e, 0x08, 0x66, 0x75, 0x6e, 0x63, 0x2d, 0x61, 0x64, 0x64, 0x00, 0x01,
    0x06, 0x65, 0x78, 0x74, 0x65, 0x72, 0x6e, 0x08, 0x66, 0x75, 0x6e, 0x63,
    0x2d, 0x73, 0x75, 0x62, 0x00, 0x01, 0x06, 0x65, 0x78, 0x74, 0x65, 0x72,
    0x6e, 0x08, 0x66, 0x75, 0x6e, 0x63, 0x2d, 0x6d, 0x75, 0x6c, 0x00, 0x01,
    0x06, 0x65, 0x78, 0x74, 0x65, 0x72, 0x6e, 0x08, 0x66, 0x75, 0x6e, 0x63,
    0x2d, 0x64, 0x69, 0x76, 0x00, 0x01, 0x06, 0x65, 0x78, 0x74, 0x65, 0x72,
    0x6e, 0x09, 0x66, 0x75, 0x6e, 0x63, 0x2d, 0x74, 0x65, 0x72, 0x6d, 0x00,
    0x00, 0x06, 0x65, 0x78, 0x74, 0x65, 0x72, 0x6e, 0x09, 0x66, 0x75, 0x6e,
    0x63, 0x2d, 0x66, 0x61, 0x69, 0x6c, 0x00, 0x00, 0x03, 0x0c, 0x0b, 0x00,
    0x00, 0x00, 0x00, 0x02, 0x03, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x07,
    0x02, 0x70, 0x00, 0x0a, 0x6f, 0x00, 0x0a, 0x05, 0x04, 0x01, 0x01, 0x01,
    0x03, 0x06, 0x0f, 0x02, 0x7f, 0x01, 0x41, 0x8e, 0x01, 0x0b, 0x7d, 0x00,
    0x43, 0xae, 0x47, 0x45, 0x44, 0x0b, 0x07, 0xcd, 0x01, 0x10, 0x06, 0x66,
    0x75, 0x6e, 0x63, 0x2d, 0x31, 0x00, 0x06, 0x06, 0x66, 0x75, 0x6e, 0x63,
    0x2d, 0x32, 0x00, 0x07, 0x06, 0x66, 0x75, 0x6e, 0x63, 0x2d, 0x33, 0x00,
    0x08, 0x06, 0x66, 0x75, 0x6e, 0x63, 0x2d, 0x34, 0x00, 0x09, 0x08, 0x66,
    0x75, 0x6e, 0x63, 0x2d, 0x61, 0x64, 0x64, 0x00, 0x0a, 0x0a, 0x66, 0x75,
    0x6e, 0x63, 0x2d, 0x6d, 0x75, 0x6c, 0x2d, 0x32, 0x00, 0x0b, 0x12, 0x66,
    0x75, 0x6e, 0x63, 0x2d, 0x63, 0x61, 0x6c, 0x6c, 0x2d, 0x69, 0x6e, 0x64,
    0x69, 0x72, 0x65, 0x63, 0x74, 0x00, 0x0c, 0x0d, 0x66, 0x75, 0x6e, 0x63,
    0x2d, 0x68, 0x6f, 0x73, 0x74, 0x2d, 0x61, 0x64, 0x64, 0x00, 0x0d, 0x0d,
    0x66, 0x75, 0x6e, 0x63, 0x2d, 0x68, 0x6f, 0x73, 0x74, 0x2d, 0x73, 0x75,
    0x62, 0x00, 0x0e, 0x0d, 0x66, 0x75, 0x6e, 0x63, 0x2d, 0x68, 0x6f, 0x73,
    0x74, 0x2d, 0x6d, 0x75, 0x6c, 0x00, 0x0f, 0x0d, 0x66, 0x75, 0x6e, 0x63,
    0x2d, 0x68, 0x6f, 0x73, 0x74, 0x2d, 0x64, 0x69, 0x76, 0x00, 0x10, 0x08,
    0x74, 0x61, 0x62, 0x2d, 0x66, 0x75, 0x6e, 0x63, 0x01, 0x00, 0x07, 0x74,
    0x61, 0x62, 0x2d, 0x65, 0x78, 0x74, 0x01, 0x01, 0x03, 0x6d, 0x65, 0x6d,
    0x02, 0x00, 0x0c, 0x67, 0x6c, 0x6f, 0x62, 0x2d, 0x6d, 0x75, 0x74, 0x2d,
    0x69, 0x33, 0x32, 0x03, 0x00, 0x0e, 0x67, 0x6c, 0x6f, 0x62, 0x2d, 0x63,
    0x6f, 0x6e, 0x73, 0x74, 0x2d, 0x66, 0x33, 0x32, 0x03, 0x01, 0x09, 0x0a,
    0x01, 0x00, 0x41, 0x02, 0x0b, 0x04, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x5e,
    0x0b, 0x04, 0x00, 0x41, 0x01, 0x0b, 0x04, 0x00, 0x41, 0x02, 0x0b, 0x04,
    0x00, 0x41, 0x03, 0x0b, 0x04, 0x00, 0x41, 0x04, 0x0b, 0x07, 0x00, 0x20,
    0x00, 0x20, 0x01, 0x6a, 0x0b, 0x0c, 0x00, 0x20, 0x00, 0x41, 0x02, 0x6c,
    0x20, 0x01, 0x41, 0x02, 0x6c, 0x0b, 0x07, 0x00, 0x20, 0x00, 0x11, 0x00,
    0x00, 0x0b, 0x0a, 0x00, 0x41, 0x00, 0x25, 0x01, 0x20, 0x00, 0x10, 0x00,
    0x0b, 0x0a, 0x00, 0x41, 0x01, 0x25, 0x01, 0x20, 0x00, 0x10, 0x01, 0x0b,
    0x0a, 0x00, 0x41, 0x02, 0x25, 0x01, 0x20, 0x00, 0x10, 0x02, 0x0b, 0x0a,
    0x00, 0x41, 0x03, 0x25, 0x01, 0x20, 0x00, 0x10, 0x03, 0x0b, 0x0b, 0x10,
    0x01, 0x00, 0x41, 0x0a, 0x0b, 0x0a, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05,
    0x06, 0x07, 0x08, 0x09, 0x00, 0x8f, 0x02, 0x04, 0x6e, 0x61, 0x6d, 0x65,
    0x01, 0x8d, 0x01, 0x11, 0x00, 0x07, 0x65, 0x2d, 0x66, 0x2d, 0x61, 0x64,
    0x64, 0x01, 0x07, 0x65, 0x2d, 0x66, 0x2d, 0x73, 0x75, 0x62, 0x02, 0x07,
    0x65, 0x2d, 0x66, 0x2d, 0x6d, 0x75, 0x6c, 0x03, 0x07, 0x65, 0x2d, 0x66,
    0x2d, 0x64, 0x69, 0x76, 0x04, 0x08, 0x65, 0x2d, 0x66, 0x2d, 0x74, 0x65,
    0x72, 0x6d, 0x05, 0x08, 0x65, 0x2d, 0x66, 0x2d, 0x66, 0x61, 0x69, 0x6c,
    0x06, 0x03, 0x66, 0x2d, 0x31, 0x07, 0x03, 0x66, 0x2d, 0x32, 0x08, 0x03,
    0x66, 0x2d, 0x33, 0x09, 0x03, 0x66, 0x2d, 0x34, 0x0a, 0x05, 0x66, 0x2d,
    0x61, 0x64, 0x64, 0x0b, 0x07, 0x66, 0x2d, 0x6d, 0x75, 0x6c, 0x2d, 0x32,
    0x0c, 0x0a, 0x66, 0x2d, 0x63, 0x61, 0x6c, 0x6c, 0x2d, 0x69, 0x6e, 0x64,
    0x0d, 0x07, 0x66, 0x2d, 0x65, 0x2d, 0x61, 0x64, 0x64, 0x0e, 0x07, 0x66,
    0x2d, 0x65, 0x2d, 0x73, 0x75, 0x62, 0x0f, 0x07, 0x66, 0x2d, 0x65, 0x2d,
    0x6d, 0x75, 0x6c, 0x10, 0x07, 0x66, 0x2d, 0x65, 0x2d, 0x64, 0x69, 0x76,
    0x02, 0x45, 0x11, 0x00, 0x02, 0x00, 0x00, 0x01, 0x00, 0x01, 0x02, 0x00,
    0x00, 0x01, 0x00, 0x02, 0x02, 0x00, 0x00, 0x01, 0x00, 0x03, 0x02, 0x00,
    0x00, 0x01, 0x00, 0x04, 0x00, 0x05, 0x00, 0x06, 0x00, 0x07, 0x00, 0x08,
    0x00, 0x09, 0x00, 0x0a, 0x02, 0x00, 0x00, 0x01, 0x00, 0x0b, 0x02, 0x00,
    0x00, 0x01, 0x00, 0x0c, 0x01, 0x00, 0x00, 0x0d, 0x01, 0x00, 0x00, 0x0e,
    0x01, 0x00, 0x00, 0x0f, 0x01, 0x00, 0x00, 0x10, 0x01, 0x00, 0x00, 0x04,
    0x0f, 0x02, 0x00, 0x05, 0x74, 0x79, 0x70, 0x65, 0x30, 0x01, 0x05, 0x74,
    0x79, 0x70, 0x65, 0x31, 0x05, 0x0b, 0x02, 0x00, 0x03, 0x74, 0x2d, 0x66,
    0x01, 0x03, 0x74, 0x2d, 0x65, 0x06, 0x04, 0x01, 0x00, 0x01, 0x6d, 0x07,
    0x0d, 0x02, 0x00, 0x04, 0x67, 0x2d, 0x6d, 0x69, 0x01, 0x04, 0x67, 0x2d,
    0x63, 0x66};

// (module
//   (type $type0 (;0;) (func (result i32)))
//   (type $type1 (;1;) (func (param externref i32) (result i32)))
//   (type (;2;) (func (param f64)))
//   (type (;3;) (func (param f64 i64)))
//   (type (;4;) (func))
//   (type (;5;) (func (param i32 i64 f32 f64)))
//   (type (;6;) (func (param f32)))
//   (type (;7;) (func (param i32 i32) (result i32)))
//   (type (;8;) (func (param i32 i32) (result i32 i32)))
//   (type (;9;) (func (param i32) (result i32)))
//   (import "extern" "func-add" (func $e-f-add (;0;) (type $type1)))
//   (import "extern" "func-sub" (func $e-f-sub (;1;) (type $type1)))
//   (import "extern" "func-mul" (func $e-f-mul (;2;) (type $type1)))
//   (import "extern" "func-div" (func $e-f-div (;3;) (type $type1)))
//   (import "extern" "func-term" (func $e-f-term (;4;) (type $type0)))
//   (import "extern" "func-fail" (func $e-f-fail (;5;) (type $type0)))
//   (import "dummy" "glob-i32" (global (;0;) (mut i32)))
//   (import "dummy" "glob-i64" (global (;1;) i64))
//   (import "dummy" "glob-f32" (global (;2;) (mut f32)))
//   (import "dummy" "glob-f64" (global (;3;) f64))
//   (import "dummy" "tab-func" (table (;0;) 10 20 funcref))
//   (import "dummy" "tab-ext" (table (;1;) 10 30 externref))
//   (import "dummy" "mem1" (memory (;0;) 1 3))
//   (import "dummy" "mem2" (memory (;1;) 2))
//   (import "dummy" "tag1" (tag (;0;) (type 2) (param f64)))
//   (import "dummy" "tag2" (tag (;1;) (type 3) (param f64 i64)))
//   (import "dummy" "tag3" (tag (;2;) (type 4)))
//   (table $t-f (;2;) 10 funcref)
//   (table $t-e (;3;) 10 externref)
//   (memory $m (;2;) 1 3)
//   (tag $tag-1 (;3;) (type 5) (param i32 i64 f32 f64))
//   (tag $tag-2 (;4;) (type 4))
//   (tag $tag-3 (;5;) (type 6) (param f32))
//   (global $g-mi (;4;) (mut i32) i32.const 142)
//   (global $g-cf (;5;) f32 f32.const 0x1.8a8f5cp+9 (;=789.12;))
//   (export "func-1" (func $f-1))
//   (export "func-2" (func $f-2))
//   (export "func-3" (func $f-3))
//   (export "func-4" (func $f-4))
//   (export "func-add" (func $f-add))
//   (export "func-mul-2" (func $f-mul-2))
//   (export "func-call-indirect" (func $f-call-ind))
//   (export "func-host-add" (func $f-e-add))
//   (export "func-host-sub" (func $f-e-sub))
//   (export "func-host-mul" (func $f-e-mul))
//   (export "func-host-div" (func $f-e-div))
//   (export "tab-func" (table $t-f))
//   (export "tab-ext" (table $t-e))
//   (export "mem" (memory $m))
//   (export "tag-1" (tag 3))
//   (export "tag-2" (tag 4))
//   (export "tag-3" (tag 5))
//   (export "glob-mut-i32" (global $g-mi))
//   (export "glob-const-f32" (global $g-cf))
//   (elem (;0;) (table $t-f) (i32.const 2) func $f-1 $f-2 $f-3 $f-4)
//   (func $f-1 (;6;) (type $type0) (result i32)
//     i32.const 1
//   )
//   (func $f-2 (;7;) (type $type0) (result i32)
//     i32.const 2
//   )
//   (func $f-3 (;8;) (type $type0) (result i32)
//     i32.const 3
//   )
//   (func $f-4 (;9;) (type $type0) (result i32)
//     i32.const 4
//   )
//   (func $f-add (;10;) (type 7) (param i32 i32) (result i32)
//     local.get 0
//     local.get 1
//     i32.add
//   )
//   (func $f-mul-2 (;11;) (type 8) (param i32 i32) (result i32 i32)
//     local.get 0
//     i32.const 2
//     i32.mul
//     local.get 1
//     i32.const 2
//     i32.mul
//   )
//   (func $f-call-ind (;12;) (type 9) (param i32) (result i32)
//     local.get 0
//     call_indirect $t-f (type $type0)
//   )
//   (func $f-e-add (;13;) (type 9) (param i32) (result i32)
//     i32.const 0
//     table.get $t-e
//     local.get 0
//     call $e-f-add
//   )
//   (func $f-e-sub (;14;) (type 9) (param i32) (result i32)
//     i32.const 1
//     table.get $t-e
//     local.get 0
//     call $e-f-sub
//   )
//   (func $f-e-mul (;15;) (type 9) (param i32) (result i32)
//     i32.const 2
//     table.get $t-e
//     local.get 0
//     call $e-f-mul
//   )
//   (func $f-e-div (;16;) (type 9) (param i32) (result i32)
//     i32.const 3
//     table.get $t-e
//     local.get 0
//     call $e-f-div
//   )
//   (data (;0;) (i32.const 10) "\00\01\02\03\04\05\06\07\08\09")
// )
std::array<uint8_t, 1000> ImportWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x34, 0x0a, 0x60,
    0x00, 0x01, 0x7f, 0x60, 0x02, 0x6f, 0x7f, 0x01, 0x7f, 0x60, 0x01, 0x7c,
    0x00, 0x60, 0x02, 0x7c, 0x7e, 0x00, 0x60, 0x00, 0x00, 0x60, 0x04, 0x7f,
    0x7e, 0x7d, 0x7c, 0x00, 0x60, 0x01, 0x7d, 0x00, 0x60, 0x02, 0x7f, 0x7f,
    0x01, 0x7f, 0x60, 0x02, 0x7f, 0x7f, 0x02, 0x7f, 0x7f, 0x60, 0x01, 0x7f,
    0x01, 0x7f, 0x02, 0xa5, 0x02, 0x11, 0x06, 0x65, 0x78, 0x74, 0x65, 0x72,
    0x6e, 0x08, 0x66, 0x75, 0x6e, 0x63, 0x2d, 0x61, 0x64, 0x64, 0x00, 0x01,
    0x06, 0x65, 0x78, 0x74, 0x65, 0x72, 0x6e, 0x08, 0x66, 0x75, 0x6e, 0x63,
    0x2d, 0x73, 0x75, 0x62, 0x00, 0x01, 0x06, 0x65, 0x78, 0x74, 0x65, 0x72,
    0x6e, 0x08, 0x66, 0x75, 0x6e, 0x63, 0x2d, 0x6d, 0x75, 0x6c, 0x00, 0x01,
    0x06, 0x65, 0x78, 0x74, 0x65, 0x72, 0x6e, 0x08, 0x66, 0x75, 0x6e, 0x63,
    0x2d, 0x64, 0x69, 0x76, 0x00, 0x01, 0x06, 0x65, 0x78, 0x74, 0x65, 0x72,
    0x6e, 0x09, 0x66, 0x75, 0x6e, 0x63, 0x2d, 0x74, 0x65, 0x72, 0x6d, 0x00,
    0x00, 0x06, 0x65, 0x78, 0x74, 0x65, 0x72, 0x6e, 0x09, 0x66, 0x75, 0x6e,
    0x63, 0x2d, 0x66, 0x61, 0x69, 0x6c, 0x00, 0x00, 0x05, 0x64, 0x75, 0x6d,
    0x6d, 0x79, 0x08, 0x67, 0x6c, 0x6f, 0x62, 0x2d, 0x69, 0x33, 0x32, 0x03,
    0x7f, 0x01, 0x05, 0x64, 0x75, 0x6d, 0x6d, 0x79, 0x08, 0x67, 0x6c, 0x6f,
    0x62, 0x2d, 0x69, 0x36, 0x34, 0x03, 0x7e, 0x00, 0x05, 0x64, 0x75, 0x6d,
    0x6d, 0x79, 0x08, 0x67, 0x6c, 0x6f, 0x62, 0x2d, 0x66, 0x33, 0x32, 0x03,
    0x7d, 0x01, 0x05, 0x64, 0x75, 0x6d, 0x6d, 0x79, 0x08, 0x67, 0x6c, 0x6f,
    0x62, 0x2d, 0x66, 0x36, 0x34, 0x03, 0x7c, 0x00, 0x05, 0x64, 0x75, 0x6d,
    0x6d, 0x79, 0x08, 0x74, 0x61, 0x62, 0x2d, 0x66, 0x75, 0x6e, 0x63, 0x01,
    0x70, 0x01, 0x0a, 0x14, 0x05, 0x64, 0x75, 0x6d, 0x6d, 0x79, 0x07, 0x74,
    0x61, 0x62, 0x2d, 0x65, 0x78, 0x74, 0x01, 0x6f, 0x01, 0x0a, 0x1e, 0x05,
    0x64, 0x75, 0x6d, 0x6d, 0x79, 0x04, 0x6d, 0x65, 0x6d, 0x31, 0x02, 0x01,
    0x01, 0x03, 0x05, 0x64, 0x75, 0x6d, 0x6d, 0x79, 0x04, 0x6d, 0x65, 0x6d,
    0x32, 0x02, 0x00, 0x02, 0x05, 0x64, 0x75, 0x6d, 0x6d, 0x79, 0x04, 0x74,
    0x61, 0x67, 0x31, 0x04, 0x00, 0x02, 0x05, 0x64, 0x75, 0x6d, 0x6d, 0x79,
    0x04, 0x74, 0x61, 0x67, 0x32, 0x04, 0x00, 0x03, 0x05, 0x64, 0x75, 0x6d,
    0x6d, 0x79, 0x04, 0x74, 0x61, 0x67, 0x33, 0x04, 0x00, 0x04, 0x03, 0x0c,
    0x0b, 0x00, 0x00, 0x00, 0x00, 0x07, 0x08, 0x09, 0x09, 0x09, 0x09, 0x09,
    0x04, 0x07, 0x02, 0x70, 0x00, 0x0a, 0x6f, 0x00, 0x0a, 0x05, 0x04, 0x01,
    0x01, 0x01, 0x03, 0x0d, 0x07, 0x03, 0x00, 0x05, 0x00, 0x04, 0x00, 0x06,
    0x06, 0x0f, 0x02, 0x7f, 0x01, 0x41, 0x8e, 0x01, 0x0b, 0x7d, 0x00, 0x43,
    0xae, 0x47, 0x45, 0x44, 0x0b, 0x07, 0xe5, 0x01, 0x13, 0x06, 0x66, 0x75,
    0x6e, 0x63, 0x2d, 0x31, 0x00, 0x06, 0x06, 0x66, 0x75, 0x6e, 0x63, 0x2d,
    0x32, 0x00, 0x07, 0x06, 0x66, 0x75, 0x6e, 0x63, 0x2d, 0x33, 0x00, 0x08,
    0x06, 0x66, 0x75, 0x6e, 0x63, 0x2d, 0x34, 0x00, 0x09, 0x08, 0x66, 0x75,
    0x6e, 0x63, 0x2d, 0x61, 0x64, 0x64, 0x00, 0x0a, 0x0a, 0x66, 0x75, 0x6e,
    0x63, 0x2d, 0x6d, 0x75, 0x6c, 0x2d, 0x32, 0x00, 0x0b, 0x12, 0x66, 0x75,
    0x6e, 0x63, 0x2d, 0x63, 0x61, 0x6c, 0x6c, 0x2d, 0x69, 0x6e, 0x64, 0x69,
    0x72, 0x65, 0x63, 0x74, 0x00, 0x0c, 0x0d, 0x66, 0x75, 0x6e, 0x63, 0x2d,
    0x68, 0x6f, 0x73, 0x74, 0x2d, 0x61, 0x64, 0x64, 0x00, 0x0d, 0x0d, 0x66,
    0x75, 0x6e, 0x63, 0x2d, 0x68, 0x6f, 0x73, 0x74, 0x2d, 0x73, 0x75, 0x62,
    0x00, 0x0e, 0x0d, 0x66, 0x75, 0x6e, 0x63, 0x2d, 0x68, 0x6f, 0x73, 0x74,
    0x2d, 0x6d, 0x75, 0x6c, 0x00, 0x0f, 0x0d, 0x66, 0x75, 0x6e, 0x63, 0x2d,
    0x68, 0x6f, 0x73, 0x74, 0x2d, 0x64, 0x69, 0x76, 0x00, 0x10, 0x08, 0x74,
    0x61, 0x62, 0x2d, 0x66, 0x75, 0x6e, 0x63, 0x01, 0x02, 0x07, 0x74, 0x61,
    0x62, 0x2d, 0x65, 0x78, 0x74, 0x01, 0x03, 0x03, 0x6d, 0x65, 0x6d, 0x02,
    0x02, 0x05, 0x74, 0x61, 0x67, 0x2d, 0x31, 0x04, 0x03, 0x05, 0x74, 0x61,
    0x67, 0x2d, 0x32, 0x04, 0x04, 0x05, 0x74, 0x61, 0x67, 0x2d, 0x33, 0x04,
    0x05, 0x0c, 0x67, 0x6c, 0x6f, 0x62, 0x2d, 0x6d, 0x75, 0x74, 0x2d, 0x69,
    0x33, 0x32, 0x03, 0x04, 0x0e, 0x67, 0x6c, 0x6f, 0x62, 0x2d, 0x63, 0x6f,
    0x6e, 0x73, 0x74, 0x2d, 0x66, 0x33, 0x32, 0x03, 0x05, 0x09, 0x0c, 0x01,
    0x02, 0x02, 0x41, 0x02, 0x0b, 0x00, 0x04, 0x06, 0x07, 0x08, 0x09, 0x0a,
    0x5e, 0x0b, 0x04, 0x00, 0x41, 0x01, 0x0b, 0x04, 0x00, 0x41, 0x02, 0x0b,
    0x04, 0x00, 0x41, 0x03, 0x0b, 0x04, 0x00, 0x41, 0x04, 0x0b, 0x07, 0x00,
    0x20, 0x00, 0x20, 0x01, 0x6a, 0x0b, 0x0c, 0x00, 0x20, 0x00, 0x41, 0x02,
    0x6c, 0x20, 0x01, 0x41, 0x02, 0x6c, 0x0b, 0x07, 0x00, 0x20, 0x00, 0x11,
    0x00, 0x02, 0x0b, 0x0a, 0x00, 0x41, 0x00, 0x25, 0x03, 0x20, 0x00, 0x10,
    0x00, 0x0b, 0x0a, 0x00, 0x41, 0x01, 0x25, 0x03, 0x20, 0x00, 0x10, 0x01,
    0x0b, 0x0a, 0x00, 0x41, 0x02, 0x25, 0x03, 0x20, 0x00, 0x10, 0x02, 0x0b,
    0x0a, 0x00, 0x41, 0x03, 0x25, 0x03, 0x20, 0x00, 0x10, 0x03, 0x0b, 0x0b,
    0x10, 0x01, 0x00, 0x41, 0x0a, 0x0b, 0x0a, 0x00, 0x01, 0x02, 0x03, 0x04,
    0x05, 0x06, 0x07, 0x08, 0x09, 0x00, 0xe0, 0x01, 0x04, 0x6e, 0x61, 0x6d,
    0x65, 0x01, 0x8d, 0x01, 0x11, 0x00, 0x07, 0x65, 0x2d, 0x66, 0x2d, 0x61,
    0x64, 0x64, 0x01, 0x07, 0x65, 0x2d, 0x66, 0x2d, 0x73, 0x75, 0x62, 0x02,
    0x07, 0x65, 0x2d, 0x66, 0x2d, 0x6d, 0x75, 0x6c, 0x03, 0x07, 0x65, 0x2d,
    0x66, 0x2d, 0x64, 0x69, 0x76, 0x04, 0x08, 0x65, 0x2d, 0x66, 0x2d, 0x74,
    0x65, 0x72, 0x6d, 0x05, 0x08, 0x65, 0x2d, 0x66, 0x2d, 0x66, 0x61, 0x69,
    0x6c, 0x06, 0x03, 0x66, 0x2d, 0x31, 0x07, 0x03, 0x66, 0x2d, 0x32, 0x08,
    0x03, 0x66, 0x2d, 0x33, 0x09, 0x03, 0x66, 0x2d, 0x34, 0x0a, 0x05, 0x66,
    0x2d, 0x61, 0x64, 0x64, 0x0b, 0x07, 0x66, 0x2d, 0x6d, 0x75, 0x6c, 0x2d,
    0x32, 0x0c, 0x0a, 0x66, 0x2d, 0x63, 0x61, 0x6c, 0x6c, 0x2d, 0x69, 0x6e,
    0x64, 0x0d, 0x07, 0x66, 0x2d, 0x65, 0x2d, 0x61, 0x64, 0x64, 0x0e, 0x07,
    0x66, 0x2d, 0x65, 0x2d, 0x73, 0x75, 0x62, 0x0f, 0x07, 0x66, 0x2d, 0x65,
    0x2d, 0x6d, 0x75, 0x6c, 0x10, 0x07, 0x66, 0x2d, 0x65, 0x2d, 0x64, 0x69,
    0x76, 0x04, 0x0f, 0x02, 0x00, 0x05, 0x74, 0x79, 0x70, 0x65, 0x30, 0x01,
    0x05, 0x74, 0x79, 0x70, 0x65, 0x31, 0x05, 0x0b, 0x02, 0x02, 0x03, 0x74,
    0x2d, 0x66, 0x03, 0x03, 0x74, 0x2d, 0x65, 0x06, 0x04, 0x01, 0x02, 0x01,
    0x6d, 0x07, 0x0d, 0x02, 0x04, 0x04, 0x67, 0x2d, 0x6d, 0x69, 0x05, 0x04,
    0x67, 0x2d, 0x63, 0x66, 0x0b, 0x16, 0x03, 0x03, 0x05, 0x74, 0x61, 0x67,
    0x2d, 0x31, 0x04, 0x05, 0x74, 0x61, 0x67, 0x2d, 0x32, 0x05, 0x05, 0x74,
    0x61, 0x67, 0x2d, 0x33};

#ifdef WASMEDGE_USE_LLVM
// (module
//   (type (;0;) (func (param i32) (result i32)))
//   (export "fib" (func $fib))
//   (func $fib (;0;) (type 0) (param $n i32) (result i32)
//     local.get $n
//     i32.const 2
//     i32.lt_s
//     if ;; label = @1
//       i32.const 1
//       return
//     end
//     local.get $n
//     i32.const 2
//     i32.sub
//     call $fib
//     local.get $n
//     i32.const 1
//     i32.sub
//     call $fib
//     i32.add
//     return
//   )
// )
std::array<uint8_t, 85> FibonacciWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06, 0x01,
    0x60, 0x01, 0x7f, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x07, 0x07,
    0x01, 0x03, 0x66, 0x69, 0x62, 0x00, 0x00, 0x0a, 0x1f, 0x01, 0x1d,
    0x00, 0x20, 0x00, 0x41, 0x02, 0x48, 0x04, 0x40, 0x41, 0x01, 0x0f,
    0x0b, 0x20, 0x00, 0x41, 0x02, 0x6b, 0x10, 0x00, 0x20, 0x00, 0x41,
    0x01, 0x6b, 0x10, 0x00, 0x6a, 0x0f, 0x0b, 0x00, 0x15, 0x04, 0x6e,
    0x61, 0x6d, 0x65, 0x01, 0x06, 0x01, 0x00, 0x03, 0x66, 0x69, 0x62,
    0x02, 0x06, 0x01, 0x00, 0x01, 0x00, 0x01, 0x6e};
#endif

std::vector<char> ArgsVec = {
    'a', 'r', 'g', '1', '\0',
    // arg1
    'a', 'r', 'g', '2', '\0'
    // arg2
};
std::vector<char> EnvsVec = {
    'E', 'N', 'V', '1', '=', 'V', 'A', 'L', '1', '\0',
    // ENV1=VAL1
    'E', 'N', 'V', '2', '=', 'V', 'A', 'L', '2', '\0',
    // ENV2=VAL2
    'E', 'N', 'V', '3', '=', 'V', 'A', 'L', '3', '\0'
    // ENV3=VAL3
};
std::vector<char> PreopensVec = {
    'a', 'p', 'i', 'T', 'e', 's', 't', 'D', 'a', 't', 'a', '\0',
    // apiTestData
    'M', 'a', 'k', 'e', 'f', 'i', 'l', 'e', '\0',
    // Makefile
    'C', 'M', 'a', 'k', 'e', 'F', 'i', 'l', 'e', 's', '\0',
    // CMakeFiles
    'w', 'a', 's', 'm', 'e', 'd', 'g', 'e', 'A', 'P', 'I', 'T', 'e', 's', 't',
    's', '\0',
    // wasmedgeAPITests
    '.', ':', '.', '\0'
    // .:.
};
char *Args[] = {&ArgsVec[0], &ArgsVec[5]};
char *Envs[] = {&EnvsVec[0], &EnvsVec[10], &EnvsVec[20]};
char *Preopens[] = {&PreopensVec[0], &PreopensVec[12], &PreopensVec[21],
                    &PreopensVec[32], &PreopensVec[49]};
char TPath[] = "apiTestData/test.wasm";

// (module
//   (func $add (param i32 i32) (result i32)
//     local.get 0
//     local.get 1
//     i32.add)
//   (export "add_func" (func $add))
// )
std::array<uint8_t, 46> Provider1Wasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x07, 0x01, 0x60,
    0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x07, 0x0c, 0x01,
    0x08, 0x61, 0x64, 0x64, 0x5f, 0x66, 0x75, 0x6e, 0x63, 0x00, 0x00, 0x0a,
    0x09, 0x01, 0x07, 0x00, 0x20, 0x00, 0x20, 0x01, 0x6a, 0x0b};

// (module
//   (func $add (param i32 i32) (result i32)
//     local.get 0
//     local.get 1
//     i32.add
//     i32.const 100
//     i32.add)
//   (export "add_func" (func $add))
// )
std::array<uint8_t, 50> Provider2Wasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x07,
    0x01, 0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x03, 0x02, 0x01,
    0x00, 0x07, 0x0c, 0x01, 0x08, 0x61, 0x64, 0x64, 0x5f, 0x66,
    0x75, 0x6e, 0x63, 0x00, 0x00, 0x0a, 0x0d, 0x01, 0x0b, 0x00,
    0x20, 0x00, 0x20, 0x01, 0x6a, 0x41, 0xe4, 0x00, 0x6a, 0x0b};

// (module
//   (import "provider" "add_func" (func $add (param i32 i32) (result i32)))
//
//   (func (export "call_add") (param i32 i32) (result i32)
//    local.get 0
//    local.get 1
//    call $add)
// )
std::array<uint8_t, 70> ConsumerWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x07, 0x01, 0x60,
    0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x02, 0x15, 0x01, 0x08, 0x70, 0x72, 0x6f,
    0x76, 0x69, 0x64, 0x65, 0x72, 0x08, 0x61, 0x64, 0x64, 0x5f, 0x66, 0x75,
    0x6e, 0x63, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x07, 0x0c, 0x01, 0x08,
    0x63, 0x61, 0x6c, 0x6c, 0x5f, 0x61, 0x64, 0x64, 0x00, 0x01, 0x0a, 0x0a,
    0x01, 0x08, 0x00, 0x20, 0x00, 0x20, 0x01, 0x10, 0x00, 0x0b};

void hexToFile(cxx20::span<const uint8_t> Wasm, const char *Path) {
  std::ofstream TFile(WasmEdge::u8path(Path), std::ios_base::binary);
  TFile.write(reinterpret_cast<const char *>(Wasm.data()),
              static_cast<std::streamsize>(Wasm.size()));
  TFile.close();
}

WasmEdge_Result externAdd(void *, const WasmEdge_CallingFrameContext *,
                          const WasmEdge_Value *In, WasmEdge_Value *Out) {
  // {externref, i32} -> {i32}
  int32_t *Val1 = static_cast<int32_t *>(WasmEdge_ValueGetExternRef(In[0]));
  const int32_t Val2 = WasmEdge_ValueGetI32(In[1]);
  Out[0] = WasmEdge_ValueGenI32(*Val1 + Val2);
  return WasmEdge_Result_Success;
}

WasmEdge_Result externSub(void *, const WasmEdge_CallingFrameContext *,
                          const WasmEdge_Value *In, WasmEdge_Value *Out) {
  // {externref, i32} -> {i32}
  int32_t *Val1 = static_cast<int32_t *>(WasmEdge_ValueGetExternRef(In[0]));
  const int32_t Val2 = WasmEdge_ValueGetI32(In[1]);
  Out[0] = WasmEdge_ValueGenI32(*Val1 - Val2);
  return WasmEdge_Result_Success;
}

WasmEdge_Result externMul(void *, const WasmEdge_CallingFrameContext *,
                          const WasmEdge_Value *In, WasmEdge_Value *Out) {
  // {externref, i32} -> {i32}
  int32_t *Val1 = static_cast<int32_t *>(WasmEdge_ValueGetExternRef(In[0]));
  const int32_t Val2 = WasmEdge_ValueGetI32(In[1]);
  Out[0] = WasmEdge_ValueGenI32(*Val1 * Val2);
  return WasmEdge_Result_Success;
}

WasmEdge_Result externDiv(void *, const WasmEdge_CallingFrameContext *,
                          const WasmEdge_Value *In, WasmEdge_Value *Out) {
  // {externref, i32} -> {i32}
  int32_t *Val1 = static_cast<int32_t *>(WasmEdge_ValueGetExternRef(In[0]));
  const int32_t Val2 = WasmEdge_ValueGetI32(In[1]);
  Out[0] = WasmEdge_ValueGenI32(*Val1 / Val2);
  return WasmEdge_Result_Success;
}

WasmEdge_Result externTerm(void *, const WasmEdge_CallingFrameContext *,
                           const WasmEdge_Value *, WasmEdge_Value *Out) {
  // {} -> {i32}
  Out[0] = WasmEdge_ValueGenI32(1234);
  return WasmEdge_Result_Terminate;
}

WasmEdge_Result externFail(void *, const WasmEdge_CallingFrameContext *,
                           const WasmEdge_Value *, WasmEdge_Value *Out) {
  // {} -> {i32}
  Out[0] = WasmEdge_ValueGenI32(5678);
  return WasmEdge_ResultGen(WasmEdge_ErrCategory_UserLevelError, 0x5678);
}

bool upperRefBytesZero(const WasmEdge_Value &Val) {
  uint8_t Bytes[sizeof(Val.Value)];
  std::memcpy(Bytes, &Val.Value, sizeof(Bytes));
  const uint8_t Zero[sizeof(Bytes) - sizeof(uint64_t)] = {};
  return std::memcmp(Bytes + sizeof(uint64_t), Zero, sizeof(Zero)) == 0;
}

WasmEdge_Result externEcho(void *Data, const WasmEdge_CallingFrameContext *,
                           const WasmEdge_Value *In, WasmEdge_Value *Out) {
  // {externref} -> {externref}
  *static_cast<bool *>(Data) = upperRefBytesZero(In[0]);
  Out[0] = In[0];
  std::memset(reinterpret_cast<uint8_t *>(&Out[0].Value) + sizeof(uint64_t),
              0x5A, sizeof(Out[0].Value) - sizeof(uint64_t));
  return WasmEdge_Result_Success;
}

WasmEdge_Result externWrap(void *This, void *Data,
                           const WasmEdge_CallingFrameContext *MemCxt,
                           const WasmEdge_Value *In, const uint32_t,
                           WasmEdge_Value *Out, const uint32_t) {
  using HostFuncType =
      WasmEdge_Result(void *, const WasmEdge_CallingFrameContext *,
                      const WasmEdge_Value *, WasmEdge_Value *);
  HostFuncType *Func = reinterpret_cast<HostFuncType *>(This);
  return Func(Data, MemCxt, In, Out);
}

// Helper function to create import module instance with host functions
WasmEdge_ModuleInstanceContext *createExternModule
    [[maybe_unused]] (std::string_view Name, bool IsWrap = false) {
  // Create module instance
  WasmEdge_String HostName =
      WasmEdge_StringWrap(Name.data(), static_cast<uint32_t>(Name.length()));
  WasmEdge_ModuleInstanceContext *HostMod =
      WasmEdge_ModuleInstanceCreate(HostName);
  WasmEdge_ValType Param[2] = {WasmEdge_ValTypeGenExternRef(),
                               WasmEdge_ValTypeGenI32()},
                   Result[1] = {WasmEdge_ValTypeGenI32()};
  WasmEdge_FunctionTypeContext *HostFType =
      WasmEdge_FunctionTypeCreate(Param, 2, Result, 1);
  WasmEdge_FunctionInstanceContext *HostFunc = nullptr;

  // Add host function "func-add"
  HostName = WasmEdge_StringCreateByCString("func-add");
  if (IsWrap) {
    HostFunc = WasmEdge_FunctionInstanceCreateBinding(
        HostFType, externWrap, reinterpret_cast<void *>(externAdd), nullptr, 0);
  } else {
    HostFunc =
        WasmEdge_FunctionInstanceCreate(HostFType, externAdd, nullptr, 0);
  }
  WasmEdge_ModuleInstanceAddFunction(HostMod, HostName, HostFunc);
  WasmEdge_StringDelete(HostName);
  // Add host function "func-sub"
  HostName = WasmEdge_StringCreateByCString("func-sub");
  if (IsWrap) {
    HostFunc = WasmEdge_FunctionInstanceCreateBinding(
        HostFType, externWrap, reinterpret_cast<void *>(externSub), nullptr, 0);
  } else {
    HostFunc =
        WasmEdge_FunctionInstanceCreate(HostFType, externSub, nullptr, 0);
  }
  WasmEdge_ModuleInstanceAddFunction(HostMod, HostName, HostFunc);
  WasmEdge_StringDelete(HostName);
  // Add host function "func-mul"
  HostName = WasmEdge_StringCreateByCString("func-mul");
  if (IsWrap) {
    HostFunc = WasmEdge_FunctionInstanceCreateBinding(
        HostFType, externWrap, reinterpret_cast<void *>(externMul), nullptr, 0);
  } else {
    HostFunc =
        WasmEdge_FunctionInstanceCreate(HostFType, externMul, nullptr, 0);
  }
  WasmEdge_ModuleInstanceAddFunction(HostMod, HostName, HostFunc);
  WasmEdge_StringDelete(HostName);
  // Add host function "func-div"
  HostName = WasmEdge_StringCreateByCString("func-div");
  if (IsWrap) {
    HostFunc = WasmEdge_FunctionInstanceCreateBinding(
        HostFType, externWrap, reinterpret_cast<void *>(externDiv), nullptr, 0);
  } else {
    HostFunc =
        WasmEdge_FunctionInstanceCreate(HostFType, externDiv, nullptr, 0);
  }
  WasmEdge_ModuleInstanceAddFunction(HostMod, HostName, HostFunc);
  WasmEdge_StringDelete(HostName);

  WasmEdge_FunctionTypeDelete(HostFType);
  HostFType = WasmEdge_FunctionTypeCreate(nullptr, 0, Result, 1);

  // Add host function "func-term"
  HostName = WasmEdge_StringCreateByCString("func-term");
  if (IsWrap) {
    HostFunc = WasmEdge_FunctionInstanceCreateBinding(
        HostFType, externWrap, reinterpret_cast<void *>(externTerm), nullptr,
        0);
  } else {
    HostFunc =
        WasmEdge_FunctionInstanceCreate(HostFType, externTerm, nullptr, 0);
  }
  WasmEdge_ModuleInstanceAddFunction(HostMod, HostName, HostFunc);
  WasmEdge_StringDelete(HostName);
  // Add host function "func-fail"
  HostName = WasmEdge_StringCreateByCString("func-fail");
  if (IsWrap) {
    HostFunc = WasmEdge_FunctionInstanceCreateBinding(
        HostFType, externWrap, reinterpret_cast<void *>(externFail), nullptr,
        0);
  } else {
    HostFunc =
        WasmEdge_FunctionInstanceCreate(HostFType, externFail, nullptr, 0);
  }
  WasmEdge_ModuleInstanceAddFunction(HostMod, HostName, HostFunc);
  WasmEdge_StringDelete(HostName);

  WasmEdge_FunctionTypeDelete(HostFType);
  return HostMod;
}

// Helper function to read file into a buffer.
bool readToVector(const char *Path, std::vector<uint8_t> &Buf) {
  std::ifstream F(Path, std::ios::binary | std::ios::ate);
  if (!F) {
    return false;
  }
  F.seekg(0, std::ios::end);
  Buf.resize(static_cast<uint32_t>(F.tellg()));
  F.seekg(0, std::ios::beg);
  if (!F.read(reinterpret_cast<char *>(Buf.data()),
              static_cast<uint32_t>(Buf.size()))) {
    return false;
  }
  F.close();
  return true;
}

// Helper function to check error code.
bool isErrMatch(WasmEdge_ErrCode Err, WasmEdge_Result Res) {
  return static_cast<uint32_t>(Err) == WasmEdge_ResultGetCode(Res);
}
bool isErrMatch(WasmEdge_ErrCategory ErrCate, uint32_t Code,
                WasmEdge_Result Res) {
  return ErrCate == WasmEdge_ResultGetCategory(Res) &&
         Code == WasmEdge_ResultGetCode(Res);
}

// (module
//   (type $s (struct (field i32)))
//   (import "host" "call" (func $call (param structref)))
//   (table (export "t") 2 (ref null $s) (struct.new $s (i32.const 8)))
//   (global (export "g") (ref $s) (struct.new $s (i32.const 7)))
//   (func (export "one") (param i32) (result (ref $s))
//     (struct.new $s (local.get 0)))
//   (func (export "two") (param i32) (result (ref $s) (ref $s))
//     (struct.new $s (local.get 0))
//     (struct.new $s (i32.add (local.get 0) (i32.const 1))))
//   (func (export "extern") (param i32) (result externref)
//     (extern.convert_any (struct.new $s (local.get 0))))
//   (func (export "get") (param structref) (result i32)
//     (struct.get $s 0 (ref.cast (ref $s) (local.get 0))))
//   (func (export "pass") (param externref) (result externref) (local.get 0))
//   (func (export "run") (param structref) (call $call (local.get 0))))
const std::array<uint8_t, 211> GCRefWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x26, 0x07, 0x5f,
    0x01, 0x7f, 0x00, 0x60, 0x01, 0x7f, 0x01, 0x64, 0x00, 0x60, 0x01, 0x7f,
    0x02, 0x64, 0x00, 0x64, 0x00, 0x60, 0x01, 0x7f, 0x01, 0x6f, 0x60, 0x01,
    0x6b, 0x00, 0x60, 0x01, 0x6b, 0x01, 0x7f, 0x60, 0x01, 0x6f, 0x01, 0x6f,
    0x02, 0x0d, 0x01, 0x04, 0x68, 0x6f, 0x73, 0x74, 0x04, 0x63, 0x61, 0x6c,
    0x6c, 0x00, 0x04, 0x03, 0x07, 0x06, 0x01, 0x02, 0x03, 0x05, 0x06, 0x04,
    0x04, 0x0d, 0x01, 0x40, 0x00, 0x63, 0x00, 0x00, 0x02, 0x41, 0x08, 0xfb,
    0x00, 0x00, 0x0b, 0x06, 0x0a, 0x01, 0x64, 0x00, 0x00, 0x41, 0x07, 0xfb,
    0x00, 0x00, 0x0b, 0x07, 0x31, 0x08, 0x01, 0x67, 0x03, 0x00, 0x01, 0x74,
    0x01, 0x00, 0x03, 0x6f, 0x6e, 0x65, 0x00, 0x01, 0x03, 0x74, 0x77, 0x6f,
    0x00, 0x02, 0x06, 0x65, 0x78, 0x74, 0x65, 0x72, 0x6e, 0x00, 0x03, 0x03,
    0x67, 0x65, 0x74, 0x00, 0x04, 0x04, 0x70, 0x61, 0x73, 0x73, 0x00, 0x05,
    0x03, 0x72, 0x75, 0x6e, 0x00, 0x06, 0x0a, 0x3b, 0x06, 0x07, 0x00, 0x20,
    0x00, 0xfb, 0x00, 0x00, 0x0b, 0x0f, 0x00, 0x20, 0x00, 0xfb, 0x00, 0x00,
    0x20, 0x00, 0x41, 0x01, 0x6a, 0xfb, 0x00, 0x00, 0x0b, 0x09, 0x00, 0x20,
    0x00, 0xfb, 0x00, 0x00, 0xfb, 0x1b, 0x0b, 0x0b, 0x00, 0x20, 0x00, 0xfb,
    0x16, 0x00, 0xfb, 0x02, 0x00, 0x00, 0x0b, 0x04, 0x00, 0x20, 0x00, 0x0b,
    0x06, 0x00, 0x20, 0x00, 0x10, 0x00, 0x0b};

/// A VM with an instance of GCRefWasm, and another executor.
struct GCRefVM {
  using HostBody = std::function<void()>;

  GCRefVM() {
    WasmEdge_ValType Param;
    const auto Raw =
        WasmEdge::ValType(WasmEdge::TypeCode::StructRef).getRawData();
    std::copy(Raw.begin(), Raw.end(), Param.Data);
    WasmEdge_FunctionTypeContext *const Type =
        WasmEdge_FunctionTypeCreate(&Param, 1, nullptr, 0);
    const auto Call = [](void *Data, const WasmEdge_CallingFrameContext *,
                         const WasmEdge_Value *, WasmEdge_Value *) {
      static_cast<GCRefVM *>(Data)->Body();
      return WasmEdge_Result_Success;
    };
    WasmEdge_ModuleInstanceAddFunction(
        Host, WasmEdge_StringWrap("call", 4),
        WasmEdge_FunctionInstanceCreate(Type, Call, this, 0));
    WasmEdge_FunctionTypeDelete(Type);
    EXPECT_TRUE(
        WasmEdge_ResultOK(WasmEdge_VMRegisterModuleFromImport(VM, Host)));
    EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMLoadWasmFromBytes(
        VM, WasmEdge_BytesWrap(GCRefWasm.data(),
                               static_cast<uint32_t>(GCRefWasm.size())))));
    EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMValidate(VM)));
    EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMInstantiate(VM)));
    const auto *const Mod = WasmEdge_VMGetActiveModule(VM);
    Global =
        WasmEdge_ModuleInstanceFindGlobal(Mod, WasmEdge_StringWrap("g", 1));
    Table = WasmEdge_ModuleInstanceFindTable(Mod, WasmEdge_StringWrap("t", 1));
  }
  ~GCRefVM() {
    WasmEdge_ExecutorDelete(Other);
    WasmEdge_VMDelete(VM);
    WasmEdge_ModuleInstanceDelete(Host);
  }
  GCRefVM(const GCRefVM &) = delete;
  GCRefVM &operator=(const GCRefVM &) = delete;

  static WasmEdge_String wrap(std::string_view Name) {
    return WasmEdge_StringWrap(Name.data(), static_cast<uint32_t>(Name.size()));
  }
  bool execute(std::string_view Name, WasmEdge_Value Param,
               WasmEdge_Value *Returns, uint32_t Len) const {
    return WasmEdge_ResultOK(
        WasmEdge_VMExecute(VM, wrap(Name), &Param, 1, Returns, Len));
  }
  /// The field of a struct.
  int32_t getField(WasmEdge_Value Struct) const {
    WasmEdge_Value Field = WasmEdge_ValueGenI32(-1);
    EXPECT_TRUE(execute("get", Struct, &Field, 1));
    return WasmEdge_ValueGetI32(Field);
  }

  WasmEdge_VMContext *const VM = WasmEdge_VMCreate(nullptr, nullptr);
  WasmEdge_ModuleInstanceContext *const Host =
      WasmEdge_ModuleInstanceCreate(WasmEdge_StringWrap("host", 4));
  /// The executor of the VM.
  WasmEdge_ExecutorContext *const Ex = WasmEdge_VMGetExecutorContext(VM);
  WasmEdge_ExecutorContext *const Other =
      WasmEdge_ExecutorCreate(nullptr, nullptr);
  WasmEdge_GlobalInstanceContext *Global = nullptr;
  WasmEdge_TableInstanceContext *Table = nullptr;
  /// Body of the host function.
  HostBody Body = [] {};
};

/// The word of a reference.
uint64_t getRefWord(const WasmEdge_Value &Ref) {
  uint64_t Word;
  std::memcpy(&Word, &Ref.Value, sizeof(Word));
  return Word;
}

/// Number of the roots that `Ex` has on `Ref`. Releases them.
uint32_t dropRoots(WasmEdge_ExecutorContext *Ex, WasmEdge_Value Ref) {
  uint32_t Count = 0;
  while (WasmEdge_ExecutorReleaseRef(Ex, Ref)) {
    ++Count;
  }
  return Count;
}

TEST(APIUnitTest, Version) {
  EXPECT_EQ(std::string_view(WASMEDGE_VERSION),
            std::string_view(WasmEdge_VersionGet()));
  EXPECT_EQ(static_cast<uint32_t>(WASMEDGE_VERSION_MAJOR),
            WasmEdge_VersionGetMajor());
  EXPECT_EQ(static_cast<uint32_t>(WASMEDGE_VERSION_MINOR),
            WasmEdge_VersionGetMinor());
  EXPECT_EQ(static_cast<uint32_t>(WASMEDGE_VERSION_PATCH),
            WasmEdge_VersionGetPatch());
}

// The number of messages that the log callback got, and the level of the last.
uint32_t LogMessageCount = 0;
WasmEdge_LogLevel LastLogLevel = WasmEdge_LogLevel_Trace;

TEST(APIUnitTest, Log) {
  WasmEdge_LogSetCallback([](const WasmEdge_LogMessage *) {});
  EXPECT_TRUE(true);
  std::vector<WasmEdge_LogLevel> LogLevels = {
      WasmEdge_LogLevel_Trace, WasmEdge_LogLevel_Debug,
      WasmEdge_LogLevel_Info,  WasmEdge_LogLevel_Warn,
      WasmEdge_LogLevel_Error, WasmEdge_LogLevel_Critical,
  };
  for (auto Level : LogLevels) {
    WasmEdge_LogSetLevel(Level);
    EXPECT_TRUE(true);
  }
  WasmEdge_LogSetDebugLevel();
  EXPECT_TRUE(true);
  WasmEdge_LogSetErrorLevel();
  EXPECT_TRUE(true);
  WasmEdge_LogOff();
  EXPECT_TRUE(true);

  // The callback gets the messages of the enabled levels.
  WasmEdge_LogSetCallback([](const WasmEdge_LogMessage *Message) {
    LogMessageCount++;
    LastLogLevel = Message->Level;
  });
  WasmEdge_LogSetErrorLevel();
  WasmEdge_LoaderContext *Loader = WasmEdge_LoaderCreate(nullptr);
  WasmEdge_ASTModuleContext *Mod = nullptr;
  const std::array<uint8_t, 4> NotWasm{0x7f, 0x7f, 0x7f, 0x7f};
  EXPECT_FALSE(WasmEdge_ResultOK(WasmEdge_LoaderParseFromBytes(
      Loader, &Mod,
      WasmEdge_BytesWrap(NotWasm.data(),
                         static_cast<uint32_t>(NotWasm.size())))));
  WasmEdge_LoaderDelete(Loader);
  EXPECT_GT(LogMessageCount, 0U);
  EXPECT_EQ(LastLogLevel, WasmEdge_LogLevel_Error);
  WasmEdge_LogOff();
  WasmEdge_LogSetCallback(nullptr);
}

TEST(APIUnitTest, ValType) {
  WasmEdge_ValType VT;

  VT = WasmEdge_ValTypeGenI32();
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(VT));
  EXPECT_FALSE(WasmEdge_ValTypeIsRef(VT));

  VT = WasmEdge_ValTypeGenI64();
  EXPECT_TRUE(WasmEdge_ValTypeIsI64(VT));
  EXPECT_FALSE(WasmEdge_ValTypeIsRef(VT));

  VT = WasmEdge_ValTypeGenF32();
  EXPECT_TRUE(WasmEdge_ValTypeIsF32(VT));
  EXPECT_FALSE(WasmEdge_ValTypeIsRef(VT));

  VT = WasmEdge_ValTypeGenF64();
  EXPECT_TRUE(WasmEdge_ValTypeIsF64(VT));
  EXPECT_FALSE(WasmEdge_ValTypeIsRef(VT));

  VT = WasmEdge_ValTypeGenV128();
  EXPECT_TRUE(WasmEdge_ValTypeIsV128(VT));
  EXPECT_FALSE(WasmEdge_ValTypeIsRef(VT));

  VT = WasmEdge_ValTypeGenFuncRef();
  EXPECT_TRUE(WasmEdge_ValTypeIsFuncRef(VT));
  EXPECT_TRUE(WasmEdge_ValTypeIsRef(VT));
  EXPECT_TRUE(WasmEdge_ValTypeIsRefNull(VT));

  VT = WasmEdge_ValTypeGenExternRef();
  EXPECT_TRUE(WasmEdge_ValTypeIsExternRef(VT));
  EXPECT_TRUE(WasmEdge_ValTypeIsRef(VT));
  EXPECT_TRUE(WasmEdge_ValTypeIsRefNull(VT));
}

TEST(APIUnitTest, Value) {
#if defined(_WIN64) || defined(__x86_64__) || defined(__aarch64__) ||          \
    defined(__s390x__) || (defined(__riscv) && __riscv_xlen == 64)
  EXPECT_EQ(sizeof(WasmEdge_Value), 32U);
  EXPECT_EQ(alignof(WasmEdge_Value), 16U);
#endif
  std::vector<uint32_t> Vec = {1U, 2U, 3U};
  WasmEdge_Value Val = WasmEdge_ValueGenI32(INT32_MAX);
  EXPECT_EQ(WasmEdge_ValueGetI32(Val), INT32_MAX);
  EXPECT_FALSE(WasmEdge_ValueIsNullRef(Val));
  Val = WasmEdge_ValueGenI64(INT64_MAX);
  EXPECT_EQ(WasmEdge_ValueGetI64(Val), INT64_MAX);
  EXPECT_FALSE(WasmEdge_ValueIsNullRef(Val));
  Val = WasmEdge_ValueGenF32(std::numeric_limits<float>::infinity());
  EXPECT_EQ(WasmEdge_ValueGetF32(Val), std::numeric_limits<float>::infinity());
  EXPECT_FALSE(WasmEdge_ValueIsNullRef(Val));
  Val = WasmEdge_ValueGenF64(-std::numeric_limits<double>::infinity());
  EXPECT_EQ(WasmEdge_ValueGetF64(Val),
            -std::numeric_limits<double>::infinity());
  EXPECT_FALSE(WasmEdge_ValueIsNullRef(Val));
#if !defined(_WIN64) &&                                                        \
    (defined(__x86_64__) || defined(__aarch64__) || defined(__s390x__) ||      \
     (defined(__riscv) && __riscv_xlen == 64))
  Val = WasmEdge_ValueGenV128(static_cast<int128_t>(INT64_MAX) * 2 + 1);
  EXPECT_EQ(WasmEdge_ValueGetV128(Val),
            static_cast<int128_t>(INT64_MAX) * 2 + 1);
  EXPECT_FALSE(WasmEdge_ValueIsNullRef(Val));
#else
  int128_t V = {/* Low */ UINT64_MAX, /* High */ INT64_MAX};
  Val = WasmEdge_ValueGenV128(V);
  EXPECT_TRUE(0 == std::memcmp(&V, &Val, sizeof(V)));
  EXPECT_EQ(WasmEdge_ValueGetV128(Val).Low, UINT64_MAX);
  EXPECT_EQ(WasmEdge_ValueGetV128(Val).High, INT64_MAX);
  EXPECT_FALSE(WasmEdge_ValueIsNullRef(Val));
#endif
  Val = WasmEdge_ValueGenFuncRef(nullptr);
  EXPECT_TRUE(WasmEdge_ValTypeIsFuncRef(Val.Type));
  EXPECT_TRUE(WasmEdge_ValueIsNullRef(Val));
  EXPECT_EQ(WasmEdge_ValueGetFuncRef(Val), nullptr);
  EXPECT_EQ(WasmEdge_ValueGetExternRef(Val), nullptr);

  WasmEdge_FunctionTypeContext *FuncType =
      WasmEdge_FunctionTypeCreate(nullptr, 0, nullptr, 0);
  WasmEdge_FunctionInstanceContext *HostFunc = WasmEdge_FunctionInstanceCreate(
      FuncType,
      [](void *, const WasmEdge_CallingFrameContext *, const WasmEdge_Value *,
         WasmEdge_Value *) -> WasmEdge_Result {
        return WasmEdge_Result_Success;
      },
      nullptr, 0);
  Val = WasmEdge_ValueGenFuncRef(HostFunc);
  EXPECT_TRUE(WasmEdge_ValTypeIsFuncRef(Val.Type));
  EXPECT_FALSE(WasmEdge_ValueIsNullRef(Val));
  EXPECT_EQ(WasmEdge_ValueGetFuncRef(Val), HostFunc);
  EXPECT_EQ(WasmEdge_ValueGetExternRef(Val), nullptr);
  WasmEdge_Value Mistyped = Val;
  Mistyped.Type = WasmEdge_ValTypeGenExternRef();
  EXPECT_EQ(WasmEdge_ValueGetFuncRef(Mistyped), nullptr);
  WasmEdge_FunctionInstanceDelete(HostFunc);
  WasmEdge_FunctionTypeDelete(FuncType);

  Val = WasmEdge_ValueGenExternRef(nullptr);
  EXPECT_TRUE(WasmEdge_ValTypeIsExternRef(Val.Type));
  EXPECT_TRUE(WasmEdge_ValueIsNullRef(Val));
  EXPECT_EQ(WasmEdge_ValueGetExternRef(Val), nullptr);
  EXPECT_EQ(WasmEdge_ValueGetFuncRef(Val), nullptr);

  Val = WasmEdge_ValueGenExternRef(&Vec);
  EXPECT_TRUE(WasmEdge_ValTypeIsExternRef(Val.Type));
  EXPECT_EQ(WasmEdge_ValueGetFuncRef(Val), nullptr);
  EXPECT_TRUE(upperRefBytesZero(Val));
  EXPECT_EQ(
      static_cast<std::vector<uint32_t> *>(WasmEdge_ValueGetExternRef(Val))
          ->data()[1],
      2U);
  Val = WasmEdge_ValueGenExternRef(nullptr);
  EXPECT_TRUE(WasmEdge_ValueIsNullRef(Val));
  EXPECT_EQ(WasmEdge_ValueGetExternRef(Val), nullptr);
  {
    WasmEdge_FunctionTypeContext *EmptyFuncType =
        WasmEdge_FunctionTypeCreate(nullptr, 0, nullptr, 0);
    WasmEdge_FunctionInstanceContext *FuncCxt =
        WasmEdge_FunctionInstanceCreate(EmptyFuncType, externTerm, nullptr, 0);
    ASSERT_NE(FuncCxt, nullptr);
    Val = WasmEdge_ValueGenFuncRef(FuncCxt);
    Val.Type = WasmEdge_ValTypeGenExternRef();
    EXPECT_EQ(WasmEdge_ValueGetExternRef(Val), nullptr);
    WasmEdge_FunctionInstanceDelete(FuncCxt);
    WasmEdge_FunctionTypeDelete(EmptyFuncType);
  }
}

TEST(APIUnitTest, ValueRefRoundTrip) {
  WasmEdge_ValType RefType = WasmEdge_ValTypeGenExternRef();
  WasmEdge_FunctionTypeContext *FuncType =
      WasmEdge_FunctionTypeCreate(&RefType, 1, &RefType, 1);
  bool ParamZeroed = false;
  WasmEdge_FunctionInstanceContext *FuncCxt =
      WasmEdge_FunctionInstanceCreate(FuncType, externEcho, &ParamZeroed, 0);
  WasmEdge_FunctionTypeDelete(FuncType);
  ASSERT_NE(FuncCxt, nullptr);
  WasmEdge_ExecutorContext *ExecCxt = WasmEdge_ExecutorCreate(nullptr, nullptr);
  ASSERT_NE(ExecCxt, nullptr);

  int32_t Object = 7;
  WasmEdge_Value P = WasmEdge_ValueGenExternRef(&Object);
  std::memset(reinterpret_cast<uint8_t *>(&P.Value) + sizeof(uint64_t), 0xA5,
              sizeof(P.Value) - sizeof(uint64_t));
  WasmEdge_Value R = WasmEdge_ValueGenI32(-1);
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_ExecutorInvoke(ExecCxt, FuncCxt, &P, 1, &R, 1)));
  EXPECT_TRUE(ParamZeroed);
  EXPECT_TRUE(WasmEdge_ValTypeIsExternRef(R.Type));
  EXPECT_TRUE(upperRefBytesZero(R));
  EXPECT_EQ(WasmEdge_ValueGetExternRef(R), &Object);

  WasmEdge_ExecutorDelete(ExecCxt);
  WasmEdge_FunctionInstanceDelete(FuncCxt);
}

TEST(APIUnitTest, ValueGCRefRoundTrip) {
  // (module
  //   (type $s (struct (field i32)))
  //   (type $a (array i32))
  //   (func (export "struct") (param i32) (result anyref)
  //     (struct.new $s (local.get 0)))
  //   (func (export "array") (param i32) (result anyref)
  //     (array.new $a (local.get 0) (i32.const 1)))
  //   (func (export "get") (param anyref) (result i32)
  //     (struct.get $s 0 (ref.cast (ref $s) (local.get 0))))
  //   (func (export "elem") (param anyref) (result i32)
  //     (array.get $a (ref.cast (ref $a) (local.get 0)) (i32.const 0))))
  const std::array<uint8_t, 114> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x12, 0x04, 0x5f,
      0x01, 0x7f, 0x00, 0x5e, 0x7f, 0x00, 0x60, 0x01, 0x7f, 0x01, 0x6e, 0x60,
      0x01, 0x6e, 0x01, 0x7f, 0x03, 0x05, 0x04, 0x02, 0x02, 0x03, 0x03, 0x07,
      0x1f, 0x04, 0x06, 0x73, 0x74, 0x72, 0x75, 0x63, 0x74, 0x00, 0x00, 0x05,
      0x61, 0x72, 0x72, 0x61, 0x79, 0x00, 0x01, 0x03, 0x67, 0x65, 0x74, 0x00,
      0x02, 0x04, 0x65, 0x6c, 0x65, 0x6d, 0x00, 0x03, 0x0a, 0x2c, 0x04, 0x07,
      0x00, 0x20, 0x00, 0xfb, 0x00, 0x00, 0x0b, 0x09, 0x00, 0x20, 0x00, 0x41,
      0x01, 0xfb, 0x06, 0x01, 0x0b, 0x0b, 0x00, 0x20, 0x00, 0xfb, 0x16, 0x00,
      0xfb, 0x02, 0x00, 0x00, 0x0b, 0x0c, 0x00, 0x20, 0x00, 0xfb, 0x16, 0x01,
      0x41, 0x00, 0xfb, 0x0b, 0x01, 0x0b};
  WasmEdge_VMContext *VM = WasmEdge_VMCreate(nullptr, nullptr);
  ASSERT_NE(VM, nullptr);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMLoadWasmFromBuffer(
      VM, Wasm.data(), static_cast<uint32_t>(Wasm.size()))));
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMValidate(VM)));
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMInstantiate(VM)));
  const auto Call = [VM](const char *Name, WasmEdge_Value P,
                         WasmEdge_Value &R) {
    return WasmEdge_VMExecute(
        VM, WasmEdge_StringWrap(Name, static_cast<uint32_t>(std::strlen(Name))),
        &P, 1, &R, 1);
  };

  // The guest gets its own object back, not the one allocated after it.
  WasmEdge_Value Struct = WasmEdge_ValueGenExternRef(nullptr);
  WasmEdge_Value Array = WasmEdge_ValueGenExternRef(nullptr);
  WasmEdge_Value R = WasmEdge_ValueGenI32(-1);
  EXPECT_TRUE(
      WasmEdge_ResultOK(Call("struct", WasmEdge_ValueGenI32(42), Struct)));
  EXPECT_TRUE(WasmEdge_ResultOK(Call("array", WasmEdge_ValueGenI32(7), Array)));
  EXPECT_FALSE(WasmEdge_ValueIsNullRef(Struct));
  EXPECT_FALSE(WasmEdge_ValueIsNullRef(Array));
  EXPECT_TRUE(WasmEdge_ResultOK(Call("get", Struct, R)));
  EXPECT_EQ(WasmEdge_ValueGetI32(R), 42);
  EXPECT_TRUE(WasmEdge_ResultOK(Call("elem", Array, R)));
  EXPECT_EQ(WasmEdge_ValueGetI32(R), 7);

  // The array keeps its type, so the cast to the struct type traps.
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_CastFailed, Call("get", Array, R)));
  EXPECT_TRUE(WasmEdge_VMReleaseRef(VM, Struct));
  EXPECT_TRUE(WasmEdge_VMReleaseRef(VM, Array));
  EXPECT_FALSE(WasmEdge_VMReleaseRef(VM, Struct));
  WasmEdge_VMDelete(VM);
}

TEST(APIUnitTest, PlainGetterGivesNullableNull) {
  // Test the plain getters on a struct. They give a null reference of the
  // nullable form of the declared type, and the retained ones the struct.
  const GCRefVM Env;
  const WasmEdge_ValType Nullable = WasmEdge_TableTypeGetRefType(
      WasmEdge_TableInstanceGetTableType(Env.Table));
  ASSERT_TRUE(WasmEdge_ValTypeIsRefNull(Nullable));
  const WasmEdge_ValType Declared = WasmEdge_GlobalTypeGetValType(
      WasmEdge_GlobalInstanceGetGlobalType(Env.Global));
  ASSERT_FALSE(WasmEdge_ValTypeIsRefNull(Declared));

  const WasmEdge_Value Plain = WasmEdge_GlobalInstanceGetValue(Env.Global);
  EXPECT_TRUE(WasmEdge_ValueIsNullRef(Plain));
  EXPECT_TRUE(WasmEdge_ValTypeIsEqual(Plain.Type, Nullable));
  WasmEdge_Value Data = WasmEdge_ValueGenI32(0);
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_TableInstanceGetData(Env.Table, &Data, 0)));
  EXPECT_TRUE(WasmEdge_ValueIsNullRef(Data));
  EXPECT_TRUE(WasmEdge_ValTypeIsEqual(Data.Type, Nullable));

  WasmEdge_Value Struct = WasmEdge_ValueGenI32(0);
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_GlobalInstanceGetValueRetained(Env.Ex, Env.Global, &Struct)));
  EXPECT_TRUE(WasmEdge_ValTypeIsEqual(Struct.Type, Declared));
  EXPECT_EQ(Env.getField(Struct), 7);
  EXPECT_EQ(dropRoots(Env.Ex, Struct), 1U);
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_TableInstanceGetDataRetained(Env.Ex, Env.Table, &Struct, 1)));
  EXPECT_TRUE(WasmEdge_ValTypeIsEqual(Struct.Type, Nullable));
  EXPECT_EQ(Env.getField(Struct), 8);
  EXPECT_EQ(dropRoots(Env.Ex, Struct), 1U);
}

TEST(APIUnitTest, ReleaseInsideCallbackIsMarked) {
  // Test the releases of a host function. A released root leaves its executor
  // at once, and the object stays valid until the host function returns.
  GCRefVM Env;
  WasmEdge_Value Kept = WasmEdge_ValueGenI32(0);
  WasmEdge_Value Inner = WasmEdge_ValueGenI32(0);
  ASSERT_TRUE(Env.execute("one", WasmEdge_ValueGenI32(5), &Kept, 1));
  bool Called = false;
  Env.Body = [&] {
    Called = true;
    EXPECT_TRUE(WasmEdge_ExecutorReleaseRef(Env.Ex, Kept));
    EXPECT_FALSE(WasmEdge_ExecutorReleaseRef(Env.Ex, Kept));
    EXPECT_FALSE(WasmEdge_VMReleaseRef(Env.VM, Kept));
    WasmEdge_ExecutorReleaseAllRefs(Env.Ex);
    // A new root of the same object is independent of the released one.
    EXPECT_TRUE(Env.execute("one", WasmEdge_ValueGenI32(6), &Inner, 1));
    EXPECT_TRUE(WasmEdge_ExecutorReleaseRef(Env.Ex, Inner));
    EXPECT_FALSE(WasmEdge_ExecutorReleaseRef(Env.Ex, Inner));
    EXPECT_EQ(Env.getField(Kept), 5);
    EXPECT_EQ(Env.getField(Inner), 6);
  };
  EXPECT_TRUE(Env.execute("run", Kept, nullptr, 0));
  EXPECT_TRUE(Called);
  EXPECT_FALSE(WasmEdge_ExecutorReleaseRef(Env.Ex, Kept));
  EXPECT_FALSE(WasmEdge_ExecutorReleaseRef(Env.Ex, Inner));
}

TEST(APIUnitTest, ReleaseRefsCountsMatches) {
  // Test the number of roots that a release of an array ends, through the
  // executor and through its VM, which have the same roots.
  //
  //   1.  No array, and no context.
  //   2.  Two retained values and a borrowed one.
  //   3.  The same value twice, with one root and with two.
  const GCRefVM Env;
  WasmEdge_Async *const Call = [&Env] {
    const WasmEdge_Value Param = WasmEdge_ValueGenI32(9);
    return WasmEdge_VMAsyncExecute(Env.VM, GCRefVM::wrap("one"), &Param, 1);
  }();
  WasmEdge_Value Borrowed = WasmEdge_ValueGenI32(0);
  ASSERT_TRUE(WasmEdge_ResultOK(WasmEdge_AsyncGet(Call, &Borrowed, 1)));
  for (const bool OnVM : {false, true}) {
    SCOPED_TRACE(OnVM ? "VM" : "executor");
    const auto ReleaseRefs = [&](const WasmEdge_Value *Refs, uint32_t Len) {
      return OnVM ? WasmEdge_VMReleaseRefs(Env.VM, Refs, Len)
                  : WasmEdge_ExecutorReleaseRefs(Env.Ex, Refs, Len);
    };
    const auto ReleaseRef = [&](WasmEdge_Value Ref) {
      return OnVM ? WasmEdge_VMReleaseRef(Env.VM, Ref)
                  : WasmEdge_ExecutorReleaseRef(Env.Ex, Ref);
    };
    const auto ReleaseAllRefs = [&] {
      OnVM ? WasmEdge_VMReleaseAllRefs(Env.VM)
           : WasmEdge_ExecutorReleaseAllRefs(Env.Ex);
    };
    WasmEdge_Value First = WasmEdge_ValueGenI32(0);
    WasmEdge_Value Second = WasmEdge_ValueGenI32(0);
    ASSERT_TRUE(Env.execute("one", WasmEdge_ValueGenI32(1), &First, 1));
    ASSERT_TRUE(Env.execute("one", WasmEdge_ValueGenI32(2), &Second, 1));

    // 1.
    EXPECT_EQ(ReleaseRefs(nullptr, 0), 0U);
    EXPECT_EQ(ReleaseRefs(nullptr, 2), 0U);
    EXPECT_EQ(ReleaseRefs(&First, 0), 0U);

    // 2.
    const WasmEdge_Value Vals[3] = {First, Second, Borrowed};
    EXPECT_EQ(ReleaseRefs(Vals, 3), 2U);
    EXPECT_FALSE(ReleaseRef(First));
    EXPECT_FALSE(ReleaseRef(Second));
    ReleaseAllRefs();
    EXPECT_EQ(ReleaseRefs(Vals, 3), 0U);

    // 3.
    ASSERT_TRUE(Env.execute("one", WasmEdge_ValueGenI32(3), &First, 1));
    WasmEdge_Value Same[2] = {First, First};
    EXPECT_EQ(ReleaseRefs(Same, 2), 1U);
    for (auto &Val : Same) {
      ASSERT_TRUE(WasmEdge_ResultOK(
          WasmEdge_GlobalInstanceGetValueRetained(Env.Ex, Env.Global, &Val)));
    }
    EXPECT_EQ(ReleaseRefs(Same, 2), 2U);
    ASSERT_TRUE(WasmEdge_ResultOK(
        WasmEdge_GlobalInstanceGetValueRetained(Env.Ex, Env.Global, &First)));
    ReleaseAllRefs();
    EXPECT_FALSE(ReleaseRef(First));
  }
  WasmEdge_AsyncDelete(Call);

  // 1.
  EXPECT_FALSE(WasmEdge_ExecutorReleaseRef(nullptr, Borrowed));
  EXPECT_FALSE(WasmEdge_VMReleaseRef(nullptr, Borrowed));
  EXPECT_EQ(WasmEdge_ExecutorReleaseRefs(nullptr, &Borrowed, 1), 0U);
  EXPECT_EQ(WasmEdge_VMReleaseRefs(nullptr, &Borrowed, 1), 0U);
  WasmEdge_ExecutorReleaseAllRefs(nullptr);
  WasmEdge_VMReleaseAllRefs(nullptr);
}

TEST(APIUnitTest, ShortBufferRetainsOnlyCopies) {
  // Test a buffer that is too short for the results. The call keeps only the
  // references that it copies.
  const GCRefVM Env;
  WasmEdge_Value Vals[2] = {WasmEdge_ValueGenI32(0), WasmEdge_ValueGenI32(0)};
  ASSERT_TRUE(Env.execute("two", WasmEdge_ValueGenI32(1), Vals, 2));
  EXPECT_EQ(dropRoots(Env.Ex, Vals[0]), 1U);
  EXPECT_EQ(dropRoots(Env.Ex, Vals[1]), 1U);

  // The objects of one call are next to each other in their slots and in their
  // generations, so the distance of their words gives the second result of the
  // next call.
  const uint64_t Distance = getRefWord(Vals[1]) - getRefWord(Vals[0]);
  const auto GetSecond = [&](WasmEdge_Value First) {
    const uint64_t Word = getRefWord(First) + Distance;
    std::memcpy(&First.Value, &Word, sizeof(Word));
    return First;
  };
  const auto *const Func = WasmEdge_ModuleInstanceFindFunction(
      WasmEdge_VMGetActiveModule(Env.VM), GCRefVM::wrap("two"));
  const WasmEdge_Value Param = WasmEdge_ValueGenI32(3);
  for (const bool OnVM : {false, true}) {
    SCOPED_TRACE(OnVM ? "VM" : "executor");
    const auto Call = [&](WasmEdge_Value *Returns, uint32_t Len) {
      return WasmEdge_ResultOK(
          OnVM
              ? WasmEdge_VMExecute(Env.VM, GCRefVM::wrap("two"), &Param, 1,
                                   Returns, Len)
              : WasmEdge_ExecutorInvoke(Env.Ex, Func, &Param, 1, Returns, Len));
    };
    WasmEdge_Value First = WasmEdge_ValueGenI32(0);
    ASSERT_TRUE(Call(&First, 1));
    EXPECT_EQ(Env.getField(GetSecond(First)), 4);
    EXPECT_TRUE(WasmEdge_ExecutorReleaseRef(Env.Ex, First));
    EXPECT_FALSE(WasmEdge_ExecutorReleaseRef(Env.Ex, GetSecond(First)));
    EXPECT_FALSE(WasmEdge_ExecutorReleaseRef(Env.Ex, First));

    // A buffer of zero length, and no buffer.
    WasmEdge_Value Next = First;
    ASSERT_TRUE(Call(&Next, 0));
    ASSERT_TRUE(Call(nullptr, 2));
    for (uint32_t I = 1; I <= 4; ++I) {
      const uint64_t Word = getRefWord(First) + Distance * (I + 1);
      std::memcpy(&Next.Value, &Word, sizeof(Word));
      EXPECT_EQ(Env.getField(Next), I % 2 == 1 ? 3 : 4);
      EXPECT_FALSE(WasmEdge_ExecutorReleaseRef(Env.Ex, Next));
    }
  }
}

TEST(APIUnitTest, DiscardedResultKeepsOtherRoots) {
  // Test a call that discards its result while another thread retains the same
  // struct. Only the other thread releases its root. This is a best-effort
  // race.
  const GCRefVM Env;
  WasmEdge_Value Struct = WasmEdge_ValueGenI32(0);
  ASSERT_TRUE(WasmEdge_ResultOK(
      WasmEdge_GlobalInstanceGetValueRetained(Env.Ex, Env.Global, &Struct)));
  WasmEdge_Value Extern = Struct;
  Extern.Type = WasmEdge_ValTypeGenExternRef();
  WasmEdge_Value Same = WasmEdge_ValueGenI32(0);
  ASSERT_TRUE(Env.execute("pass", Extern, &Same, 1));
  ASSERT_EQ(getRefWord(Same), getRefWord(Struct));
  EXPECT_EQ(dropRoots(Env.Ex, Struct), 2U);

  std::atomic<bool> Done = false;
  std::atomic<uint32_t> Calls = 0;
  uint32_t Failed = 0;
  std::thread Caller([&] {
    while (!Done) {
      Failed += Env.execute("pass", Extern, nullptr, 0) ? 0 : 1;
      ++Calls;
    }
  });
  while (Calls == 0) {
    std::this_thread::yield();
  }
  uint32_t Lost = 0;
  for (uint32_t I = 0; I < 100000; ++I) {
    WasmEdge_VMReleaseAllRefs(Env.VM);
    EXPECT_TRUE(WasmEdge_ResultOK(
        WasmEdge_GlobalInstanceGetValueRetained(Env.Ex, Env.Global, &Struct)));
    Lost += WasmEdge_VMReleaseRef(Env.VM, Struct) ? 0 : 1;
  }
  Done = true;
  Caller.join();
  EXPECT_EQ(Lost, 0U);
  EXPECT_EQ(Failed, 0U);
  EXPECT_FALSE(WasmEdge_VMReleaseRef(Env.VM, Struct));
}

TEST(APIUnitTest, OneShotRetainsOnlyCopies) {
  // Test the calls that find a registered module or run a module at once, with
  // a buffer for one of two results. The second result has no root.
  const GCRefVM Env;
  const WasmEdge_String Two = GCRefVM::wrap("two");
  const WasmEdge_String Name = GCRefVM::wrap("mod");
  const WasmEdge_Value Param = WasmEdge_ValueGenI32(3);
  const WasmEdge_Bytes Bytes = WasmEdge_BytesWrap(
      GCRefWasm.data(), static_cast<uint32_t>(GCRefWasm.size()));
  const std::string Path = "gcref_one_shot.wasm";
  std::ofstream(Path, std::ios::binary)
      .write(reinterpret_cast<const char *>(GCRefWasm.data()),
             static_cast<std::streamsize>(GCRefWasm.size()));
  WasmEdge_LoaderContext *const Loader = WasmEdge_LoaderCreate(nullptr);
  WasmEdge_ASTModuleContext *Mod = nullptr;
  ASSERT_TRUE(
      WasmEdge_ResultOK(WasmEdge_LoaderParseFromBytes(Loader, &Mod, Bytes)));
  ASSERT_TRUE(WasmEdge_ResultOK(
      WasmEdge_VMRegisterModuleFromBytes(Env.VM, Name, Bytes)));

  using Call = std::function<WasmEdge_Result(WasmEdge_Value *, uint32_t)>;
  const Call Runs[] = {[&](WasmEdge_Value *Rets, uint32_t Len) {
                         return WasmEdge_VMExecuteRegistered(
                             Env.VM, Name, Two, &Param, 1, Rets, Len);
                       },
                       [&](WasmEdge_Value *Rets, uint32_t Len) {
                         return WasmEdge_VMRunWasmFromFile(
                             Env.VM, Path.c_str(), Two, &Param, 1, Rets, Len);
                       },
                       [&](WasmEdge_Value *Rets, uint32_t Len) {
                         return WasmEdge_VMRunWasmFromBytes(
                             Env.VM, Bytes, Two, &Param, 1, Rets, Len);
                       },
                       [&](WasmEdge_Value *Rets, uint32_t Len) {
                         return WasmEdge_VMRunWasmFromASTModule(
                             Env.VM, Mod, Two, &Param, 1, Rets, Len);
                       }};
  for (const Call &Run : Runs) {
    SCOPED_TRACE(&Run - Runs);
    WasmEdge_Value Vals[2] = {WasmEdge_ValueGenI32(0), WasmEdge_ValueGenI32(0)};
    ASSERT_TRUE(WasmEdge_ResultOK(Run(Vals, 2)));
    EXPECT_EQ(WasmEdge_VMReleaseRefs(Env.VM, Vals, 2), 2U);
    const uint64_t Distance = getRefWord(Vals[1]) - getRefWord(Vals[0]);

    // The distance between the two structs of one call is the same.
    ASSERT_TRUE(WasmEdge_ResultOK(Run(Vals, 1)));
    const uint64_t Word = getRefWord(Vals[0]) + Distance;
    std::memcpy(&Vals[1].Value, &Word, sizeof(Word));
    EXPECT_TRUE(WasmEdge_VMReleaseRef(Env.VM, Vals[0]));
    EXPECT_EQ(Env.getField(Vals[1]), 4);
    EXPECT_FALSE(WasmEdge_VMReleaseRef(Env.VM, Vals[1]));
  }
  WasmEdge_ASTModuleDelete(Mod);
  WasmEdge_LoaderDelete(Loader);
  std::remove(Path.c_str());
}

TEST(APIUnitTest, ExternalizedStructIsRetained) {
  // Test results of the type externref. A struct has one root, also if the
  // caller gives it with another type. The box of a host pointer has none.
  const GCRefVM Env;
  WasmEdge_Value Struct = WasmEdge_ValueGenI32(0);
  ASSERT_TRUE(Env.execute("extern", WasmEdge_ValueGenI32(5), &Struct, 1));
  ASSERT_TRUE(WasmEdge_ValTypeIsExternRef(Struct.Type));
  EXPECT_EQ(WasmEdge_ValueGetExternRef(Struct), nullptr);
  EXPECT_EQ(dropRoots(Env.Ex, Struct), 1U);

  WasmEdge_Value Again = WasmEdge_ValueGenI32(0);
  ASSERT_TRUE(Env.execute("pass", Struct, &Again, 1));
  EXPECT_EQ(getRefWord(Again), getRefWord(Struct));
  Again.Type = WasmEdge_TableTypeGetRefType(
      WasmEdge_TableInstanceGetTableType(Env.Table));
  EXPECT_EQ(dropRoots(Env.Ex, Again), 1U);
  ASSERT_TRUE(Env.execute("pass", Struct, nullptr, 0));
  EXPECT_FALSE(WasmEdge_ExecutorReleaseRef(Env.Ex, Struct));

  int32_t Object = 0;
  WasmEdge_Value Box = WasmEdge_ValueGenI32(0);
  ASSERT_TRUE(
      Env.execute("pass", WasmEdge_ValueGenExternRef(&Object), &Box, 1));
  EXPECT_EQ(WasmEdge_ValueGetExternRef(Box), &Object);
  EXPECT_FALSE(WasmEdge_ExecutorReleaseRef(Env.Ex, Box));
  EXPECT_FALSE(
      WasmEdge_ExecutorReleaseRef(Env.Ex, WasmEdge_ValueGenExternRef(nullptr)));
}

TEST(APIUnitTest, RetainedGetterNeedsProducer) {
  // Test the errors of the retained getters. They add no root and write no
  // value. A root belongs to the executor of the call.
  const GCRefVM Env;
  WasmEdge_Value Struct = WasmEdge_ValueGenI32(0);
  ASSERT_TRUE(WasmEdge_ResultOK(
      WasmEdge_GlobalInstanceGetValueRetained(Env.Other, Env.Global, &Struct)));
  WasmEdge_Value Entry = WasmEdge_ValueGenI32(0);
  ASSERT_TRUE(WasmEdge_ResultOK(
      WasmEdge_TableInstanceGetDataRetained(Env.Other, Env.Table, &Entry, 0)));

  WasmEdge_Value Out = WasmEdge_ValueGenI32(3);
  const auto Global = [&](WasmEdge_ExecutorContext *Ex,
                          const WasmEdge_GlobalInstanceContext *Cxt,
                          WasmEdge_Value *Val) {
    return WasmEdge_GlobalInstanceGetValueRetained(Ex, Cxt, Val);
  };
  const auto Table = [&](WasmEdge_ExecutorContext *Ex,
                         const WasmEdge_TableInstanceContext *Cxt,
                         WasmEdge_Value *Val, uint64_t Offset) {
    return WasmEdge_TableInstanceGetDataRetained(Ex, Cxt, Val, Offset);
  };
  for (const auto &Res :
       {Global(nullptr, Env.Global, &Out), Global(Env.Ex, nullptr, &Out),
        Global(Env.Ex, Env.Global, nullptr), Table(nullptr, Env.Table, &Out, 0),
        Table(Env.Ex, nullptr, &Out, 0),
        Table(Env.Ex, Env.Table, nullptr, 0)}) {
    EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow, Res));
  }
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_TableOutOfBounds,
                         Table(Env.Ex, Env.Table, &Out, 2)));
  EXPECT_EQ(WasmEdge_ValueGetI32(Out), 3);
  EXPECT_EQ(dropRoots(Env.Ex, Struct), 0U);
  EXPECT_EQ(dropRoots(Env.Ex, Entry), 0U);
  EXPECT_EQ(dropRoots(Env.Other, Struct), 1U);
  EXPECT_EQ(dropRoots(Env.Other, Entry), 1U);

  // A value that is no object needs no root.
  WasmEdge_GlobalTypeContext *const Type = WasmEdge_GlobalTypeCreate(
      WasmEdge_ValTypeGenI32(), WasmEdge_Mutability_Const);
  WasmEdge_GlobalInstanceContext *const Num =
      WasmEdge_GlobalInstanceCreate(Type, WasmEdge_ValueGenI32(6));
  WasmEdge_GlobalTypeDelete(Type);
  EXPECT_TRUE(WasmEdge_ResultOK(Global(Env.Ex, Num, &Out)));
  EXPECT_EQ(WasmEdge_ValueGetI32(Out), 6);
  EXPECT_FALSE(WasmEdge_ExecutorReleaseRef(Env.Ex, Out));
  WasmEdge_GlobalInstanceDelete(Num);
}

TEST(APIUnitTest, AsyncGetRetainedAddsRoots) {
  // Test the retained results of an async call.
  //
  //   1.  Each call adds one root for each reference that it returns. The roots
  //       belong to the given executor, and stay after the handle.
  //   2.  A null executor, a null handle, and a failed call add no root.
  //   3.  The finalizer of a module instance gets an error.
  const GCRefVM Env;
  const auto Launch = [&Env](std::string_view Name) {
    const WasmEdge_Value Param = WasmEdge_ValueGenI32(1);
    return WasmEdge_VMAsyncExecute(Env.VM, GCRefVM::wrap(Name), &Param, 1);
  };
  WasmEdge_Async *const Call = Launch("two");
  WasmEdge_Value Vals[2] = {WasmEdge_ValueGenI32(0), WasmEdge_ValueGenI32(0)};
  ASSERT_TRUE(WasmEdge_ResultOK(WasmEdge_AsyncGet(Call, Vals, 2)));
  const WasmEdge_Value First = Vals[0], Second = Vals[1];
  EXPECT_FALSE(WasmEdge_ExecutorReleaseRef(Env.Ex, First));

  // 2.
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                         WasmEdge_AsyncGetRetained(nullptr, Call, Vals, 2)));
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                 WasmEdge_AsyncGetRetained(Env.Other, nullptr, Vals, 2)));
  WasmEdge_Async *const Failed = Launch("none");
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_FuncNotFound,
                 WasmEdge_AsyncGetRetained(Env.Other, Failed, Vals, 2)));
  WasmEdge_AsyncDelete(Failed);

  // 3.
  struct Finalizer {
    WasmEdge_ExecutorContext *Ex;
    WasmEdge_Async *Call;
    WasmEdge_Result Res = WasmEdge_Result_Success;
  } Data{Env.Other, Call};
  WasmEdge_ModuleInstanceDelete(WasmEdge_ModuleInstanceCreateWithData(
      WasmEdge_StringWrap("m", 1), &Data, [](void *Raw) {
        auto &On = *static_cast<Finalizer *>(Raw);
        WasmEdge_Value Val = WasmEdge_ValueGenI32(0);
        On.Res = WasmEdge_AsyncGetRetained(On.Ex, On.Call, &Val, 1);
      }));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow, Data.Res));
  EXPECT_FALSE(WasmEdge_ExecutorReleaseRef(Env.Other, First));
  EXPECT_FALSE(WasmEdge_ExecutorReleaseRef(Env.Other, Second));

  // 1.
  for (const uint32_t Len : {2U, 1U, 0U, 4U}) {
    WasmEdge_Value Out[4];
    std::fill_n(Out, 4, WasmEdge_ValueGenI32(3));
    EXPECT_TRUE(WasmEdge_ResultOK(
        WasmEdge_AsyncGetRetained(Env.Other, Call, Out, Len)));
    EXPECT_EQ(getRefWord(Out[0]) == getRefWord(First), Len > 0);
    EXPECT_EQ(getRefWord(Out[1]) == getRefWord(Second), Len > 1);
    EXPECT_EQ(WasmEdge_ValueGetI32(Out[2]), 3);
  }
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_AsyncGetRetained(Env.Other, Call, nullptr, 2)));
  WasmEdge_AsyncDelete(Call);
  EXPECT_EQ(Env.getField(First), 1);
  EXPECT_EQ(dropRoots(Env.Ex, First), 0U);
  EXPECT_EQ(dropRoots(Env.Other, First), 3U);
  EXPECT_EQ(dropRoots(Env.Other, Second), 2U);
}

TEST(APIUnitTest, AsyncGetRetainedOutlivesHandle) {
  // Test a struct result that `WasmEdge_AsyncGetRetained` retains. It stays
  // alive after the delete of the handle, through a cycle that frees a dropped
  // struct, and the next cycle after its release frees it. The guest runs a
  // cycle after the interval of the automatic cycles.
  const GCRefVM Env;
  auto *const Heap = WasmEdge::Runtime::RefHeap::getGlobal();
  // Whether the slot of `Ref` holds a struct with the field `Value`. A freed
  // slot is empty, or holds a later struct with the field 0.
  const auto IsLive = [Heap](WasmEdge_Value Ref, int32_t Value) {
    const auto *Header = Heap->getHeader(getRefWord(Ref));
    int32_t Field = 0;
    if (Header != nullptr) {
      std::memcpy(&Field,
                  reinterpret_cast<const uint8_t *>(Header) +
                      sizeof(WasmEdge::Runtime::HeapHeader),
                  sizeof(Field));
    }
    return Header != nullptr && Field == Value;
  };
  const WasmEdge_FunctionInstanceContext *const One =
      WasmEdge_ModuleInstanceFindFunction(WasmEdge_VMGetActiveModule(Env.VM),
                                          GCRefVM::wrap("one"));
  ASSERT_NE(One, nullptr);
  // Allocate outside of the lock of the VM until `Ref` is freed, or for 30
  // seconds.
  const auto WaitForCycle = [&](WasmEdge_Value Ref, int32_t Value) {
    const auto Deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (IsLive(Ref, Value) && std::chrono::steady_clock::now() < Deadline) {
      const WasmEdge_Value Zero = WasmEdge_ValueGenI32(0);
      WasmEdge_Value Garbage = WasmEdge_ValueGenI32(0);
      EXPECT_TRUE(WasmEdge_ResultOK(
          WasmEdge_ExecutorInvoke(Env.Other, One, &Zero, 1, &Garbage, 1)));
      EXPECT_EQ(dropRoots(Env.Other, Garbage), 1U);
    }
    return !IsLive(Ref, Value);
  };
  const WasmEdge_Value Param = WasmEdge_ValueGenI32(9);
  WasmEdge_Async *const Call =
      WasmEdge_VMAsyncExecute(Env.VM, GCRefVM::wrap("one"), &Param, 1);
  WasmEdge_Value Kept = WasmEdge_ValueGenI32(0);
  ASSERT_TRUE(
      WasmEdge_ResultOK(WasmEdge_AsyncGetRetained(Env.Other, Call, &Kept, 1)));
  WasmEdge_AsyncDelete(Call);
  WasmEdge_Value Dropped = WasmEdge_ValueGenI32(0);
  ASSERT_TRUE(Env.execute("one", WasmEdge_ValueGenI32(5), &Dropped, 1));
  EXPECT_EQ(dropRoots(Env.Ex, Dropped), 1U);
  EXPECT_TRUE(WaitForCycle(Dropped, 5));
  EXPECT_TRUE(IsLive(Kept, 9));
  EXPECT_EQ(Env.getField(Kept), 9);
  EXPECT_EQ(dropRoots(Env.Other, Kept), 1U);
  EXPECT_TRUE(WaitForCycle(Kept, 9));
}

// (module
//   (type $f (func (result i32)))
//   (table (export "t") 1 funcref)
//   (global (export "g") funcref (ref.func $a))
//   (elem (i32.const 0) $a)
//   (func $a (type $f) i32.const 11)
//   (func (export "get") (result funcref) ref.func $a)
//   (func (export "pass") (param externref) (result externref) local.get 0))
const std::array<uint8_t, 114> FuncRefWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0e, 0x03, 0x60,
    0x00, 0x01, 0x7f, 0x60, 0x00, 0x01, 0x70, 0x60, 0x01, 0x6f, 0x01, 0x6f,
    0x03, 0x04, 0x03, 0x00, 0x01, 0x02, 0x04, 0x04, 0x01, 0x70, 0x00, 0x01,
    0x06, 0x06, 0x01, 0x70, 0x00, 0xd2, 0x00, 0x0b, 0x07, 0x16, 0x04, 0x01,
    0x74, 0x01, 0x00, 0x01, 0x67, 0x03, 0x00, 0x03, 0x67, 0x65, 0x74, 0x00,
    0x01, 0x04, 0x70, 0x61, 0x73, 0x73, 0x00, 0x02, 0x09, 0x07, 0x01, 0x00,
    0x41, 0x00, 0x0b, 0x01, 0x00, 0x0a, 0x10, 0x03, 0x04, 0x00, 0x41, 0x0b,
    0x0b, 0x04, 0x00, 0xd2, 0x00, 0x0b, 0x04, 0x00, 0x20, 0x00, 0x0b, 0x00,
    0x11, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x01, 0x04, 0x01, 0x00, 0x01, 0x61,
    0x04, 0x04, 0x01, 0x00, 0x01, 0x66};

/// A VM with an instance of FuncRefWasm, and another executor.
struct FuncRefVM {
  FuncRefVM() {
    EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMLoadWasmFromBytes(
        VM, WasmEdge_BytesWrap(FuncRefWasm.data(),
                               static_cast<uint32_t>(FuncRefWasm.size())))));
    EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMValidate(VM)));
    EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMInstantiate(VM)));
    const auto *const Mod = WasmEdge_VMGetActiveModule(VM);
    Global =
        WasmEdge_ModuleInstanceFindGlobal(Mod, WasmEdge_StringWrap("g", 1));
    Table = WasmEdge_ModuleInstanceFindTable(Mod, WasmEdge_StringWrap("t", 1));
  }
  ~FuncRefVM() {
    WasmEdge_ExecutorDelete(Other);
    WasmEdge_VMDelete(VM);
  }
  FuncRefVM(const FuncRefVM &) = delete;
  FuncRefVM &operator=(const FuncRefVM &) = delete;

  /// The funcref that `get` returns.
  WasmEdge_Value get() const {
    WasmEdge_Value Ref = WasmEdge_ValueGenI32(0);
    EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMExecute(
        VM, WasmEdge_StringWrap("get", 3), nullptr, 0, &Ref, 1)));
    return Ref;
  }
  /// The result of a call of the function of `Ref`.
  int32_t call(WasmEdge_Value Ref) const {
    WasmEdge_Value Result = WasmEdge_ValueGenI32(-1);
    EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_ExecutorInvoke(
        Ex, WasmEdge_ValueGetFuncRef(Ref), nullptr, 0, &Result, 1)));
    return WasmEdge_ValueGetI32(Result);
  }

  WasmEdge_VMContext *const VM = WasmEdge_VMCreate(nullptr, nullptr);
  /// The executor of the VM.
  WasmEdge_ExecutorContext *const Ex = WasmEdge_VMGetExecutorContext(VM);
  WasmEdge_ExecutorContext *const Other =
      WasmEdge_ExecutorCreate(nullptr, nullptr);
  WasmEdge_GlobalInstanceContext *Global = nullptr;
  WasmEdge_TableInstanceContext *Table = nullptr;
};

TEST(APIUnitTest, FuncRefIsRetained) {
  // Test the retention of a funcref.
  //
  //   1.  Each way that retains gives one root, which one release ends.
  //   2.  Two retentions need two releases.
  //   3.  The release of an array counts the funcrefs.
  //   4.  A retained funcref names its function after the slot changed.
  WasmEdge::Subprocess::runWithPendingModules([] {
    const FuncRefVM Env;

    // 1.
    for (const int Way : {0, 1, 2, 3}) {
      WasmEdge_Value Ref = WasmEdge_ValueGenI32(0);
      WasmEdge_ExecutorContext *Ex = Env.Ex;
      if (Way == 0) {
        Ref = Env.get();
      } else if (Way == 1) {
        EXPECT_TRUE(WasmEdge_ResultOK(
            WasmEdge_GlobalInstanceGetValueRetained(Ex, Env.Global, &Ref)));
      } else if (Way == 2) {
        EXPECT_TRUE(WasmEdge_ResultOK(
            WasmEdge_TableInstanceGetDataRetained(Ex, Env.Table, &Ref, 0)));
      } else {
        Ex = Env.Other;
        WasmEdge_Async *const Call = WasmEdge_VMAsyncExecute(
            Env.VM, WasmEdge_StringWrap("get", 3), nullptr, 0);
        EXPECT_TRUE(
            WasmEdge_ResultOK(WasmEdge_AsyncGetRetained(Ex, Call, &Ref, 1)));
        WasmEdge_AsyncDelete(Call);
      }
      EXPECT_FALSE(WasmEdge_ValueIsNullRef(Ref));
      EXPECT_TRUE(WasmEdge_ExecutorReleaseRef(Ex, Ref));
      EXPECT_FALSE(WasmEdge_ExecutorReleaseRef(Ex, Ref));
    }

    // 2.
    const WasmEdge_Value First = Env.get();
    const WasmEdge_Value Second = Env.get();
    EXPECT_EQ(dropRoots(Env.Ex, First), 2U);
    EXPECT_FALSE(WasmEdge_ExecutorReleaseRef(Env.Ex, Second));

    // 3.
    const WasmEdge_Value Refs[3] = {Env.get(), Env.get(),
                                    WasmEdge_ValueGenI32(1)};
    EXPECT_EQ(WasmEdge_VMReleaseRefs(Env.VM, Refs, 3), 2U);
    EXPECT_EQ(WasmEdge_VMReleaseRefs(Env.VM, Refs, 3), 0U);

    // 4.
    WasmEdge_Value Kept = WasmEdge_ValueGenI32(0);
    EXPECT_TRUE(WasmEdge_ResultOK(
        WasmEdge_TableInstanceGetDataRetained(Env.Ex, Env.Table, &Kept, 0)));
    EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_TableInstanceSetData(
        Env.Table, WasmEdge_ValueGenFuncRef(nullptr), 0)));
    EXPECT_EQ(Env.call(Kept), 11);
    EXPECT_EQ(dropRoots(Env.Ex, Kept), 1U);
  });
}

TEST(APIUnitTest, BorrowedValueHasNoRoot) {
  // Test the values that no executor retains.
  //
  //   1.  A funcref of a plain getter.
  //   2.  An external reference of each getter.
  WasmEdge::Subprocess::runWithPendingModules([] {
    const FuncRefVM Env;

    // 1.
    WasmEdge_Value Data = WasmEdge_ValueGenI32(0);
    EXPECT_TRUE(
        WasmEdge_ResultOK(WasmEdge_TableInstanceGetData(Env.Table, &Data, 0)));
    for (const WasmEdge_Value Ref :
         {WasmEdge_GlobalInstanceGetValue(Env.Global), Data}) {
      EXPECT_FALSE(WasmEdge_ValueIsNullRef(Ref));
      EXPECT_FALSE(WasmEdge_ExecutorReleaseRef(Env.Ex, Ref));
    }

    // 2.
    uint32_t HostValue = 0;
    const WasmEdge_Value Box = WasmEdge_ValueGenExternRef(&HostValue);
    WasmEdge_GlobalTypeContext *const GlobalType = WasmEdge_GlobalTypeCreate(
        WasmEdge_ValTypeGenExternRef(), WasmEdge_Mutability_Var);
    WasmEdge_GlobalInstanceContext *const Global =
        WasmEdge_GlobalInstanceCreate(GlobalType, Box);
    WasmEdge_GlobalTypeDelete(GlobalType);
    WasmEdge_LimitContext *const Limit = WasmEdge_LimitCreate(1, false);
    WasmEdge_TableTypeContext *const TableType =
        WasmEdge_TableTypeCreate(WasmEdge_ValTypeGenExternRef(), Limit);
    WasmEdge_TableInstanceContext *const Table =
        WasmEdge_TableInstanceCreateWithInit(TableType, Box);
    WasmEdge_TableTypeDelete(TableType);
    WasmEdge_LimitDelete(Limit);

    WasmEdge_Value Out[6];
    std::fill_n(Out, 6, WasmEdge_ValueGenI32(0));
    EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMExecute(
        Env.VM, WasmEdge_StringWrap("pass", 4), &Box, 1, &Out[0], 1)));
    EXPECT_TRUE(WasmEdge_ResultOK(
        WasmEdge_GlobalInstanceGetValueRetained(Env.Ex, Global, &Out[1])));
    EXPECT_TRUE(WasmEdge_ResultOK(
        WasmEdge_TableInstanceGetDataRetained(Env.Ex, Table, &Out[2], 0)));
    WasmEdge_Async *const Call = WasmEdge_VMAsyncExecute(
        Env.VM, WasmEdge_StringWrap("pass", 4), &Box, 1);
    EXPECT_TRUE(
        WasmEdge_ResultOK(WasmEdge_AsyncGetRetained(Env.Ex, Call, &Out[3], 1)));
    WasmEdge_AsyncDelete(Call);
    Out[4] = WasmEdge_GlobalInstanceGetValue(Global);
    EXPECT_TRUE(
        WasmEdge_ResultOK(WasmEdge_TableInstanceGetData(Table, &Out[5], 0)));
    for (const WasmEdge_Value Ref : Out) {
      EXPECT_EQ(WasmEdge_ValueGetExternRef(Ref), &HostValue);
      EXPECT_FALSE(WasmEdge_ExecutorReleaseRef(Env.Ex, Ref));
    }
    WasmEdge_GlobalInstanceDelete(Global);
    WasmEdge_TableInstanceDelete(Table);
  });
}

// (module
//   (import "host" "f" (func))
//   (tag $e)
//   (table (export "t") 1 exnref)
//   (global $g (export "g") (mut exnref) (ref.null exn))
//   (func $make (export "make") (result exnref)
//     (block $h (result exnref)
//       (try_table (catch_all_ref $h) (throw $e))
//       unreachable))
//   (func (export "keep")
//     (global.set $g (call $make))
//     (table.set 0 (i32.const 0) (global.get $g))))
const std::array<uint8_t, 146> ExnRefWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x60,
    0x00, 0x00, 0x60, 0x00, 0x01, 0x69, 0x02, 0x0a, 0x01, 0x04, 0x68, 0x6f,
    0x73, 0x74, 0x01, 0x66, 0x00, 0x00, 0x03, 0x03, 0x02, 0x01, 0x00, 0x04,
    0x04, 0x01, 0x69, 0x00, 0x01, 0x0d, 0x03, 0x01, 0x00, 0x00, 0x06, 0x06,
    0x01, 0x69, 0x01, 0xd0, 0x69, 0x0b, 0x07, 0x17, 0x04, 0x01, 0x74, 0x01,
    0x00, 0x01, 0x67, 0x03, 0x00, 0x04, 0x6d, 0x61, 0x6b, 0x65, 0x00, 0x01,
    0x04, 0x6b, 0x65, 0x65, 0x70, 0x00, 0x02, 0x0a, 0x1d, 0x02, 0x0e, 0x00,
    0x02, 0x69, 0x1f, 0x40, 0x01, 0x03, 0x00, 0x08, 0x00, 0x0b, 0x00, 0x0b,
    0x0b, 0x0c, 0x00, 0x10, 0x01, 0x24, 0x00, 0x41, 0x00, 0x23, 0x00, 0x26,
    0x00, 0x0b, 0x00, 0x22, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x01, 0x07, 0x01,
    0x01, 0x04, 0x6d, 0x61, 0x6b, 0x65, 0x03, 0x06, 0x01, 0x01, 0x01, 0x00,
    0x01, 0x68, 0x07, 0x04, 0x01, 0x00, 0x01, 0x67, 0x0b, 0x04, 0x01, 0x00,
    0x01, 0x65};

/// A VM with an instance of ExnRefWasm, and the host module that it imports.
/// `Ended` counts the ends of the host module, which each importer keeps.
struct ExnRefVM {
  explicit ExnRefVM(uint32_t &Ended)
      : Host(WasmEdge_ModuleInstanceCreateWithData(
            WasmEdge_StringWrap("host", 4), &Ended,
            [](void *Data) { ++*static_cast<uint32_t *>(Data); })) {
    WasmEdge_FunctionTypeContext *const Type =
        WasmEdge_FunctionTypeCreate(nullptr, 0, nullptr, 0);
    const auto Nop = [](void *, const WasmEdge_CallingFrameContext *,
                        const WasmEdge_Value *,
                        WasmEdge_Value *) { return WasmEdge_Result_Success; };
    EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_ModuleInstanceAddFunction(
        Host, WasmEdge_StringWrap("f", 1),
        WasmEdge_FunctionInstanceCreate(Type, Nop, nullptr, 0))));
    WasmEdge_FunctionTypeDelete(Type);
    EXPECT_TRUE(
        WasmEdge_ResultOK(WasmEdge_VMRegisterModuleFromImport(VM, Host)));
    EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMLoadWasmFromBytes(
        VM, WasmEdge_BytesWrap(ExnRefWasm.data(),
                               static_cast<uint32_t>(ExnRefWasm.size())))));
    EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMValidate(VM)));
    EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMInstantiate(VM)));
    const auto *const Mod = WasmEdge_VMGetActiveModule(VM);
    Global =
        WasmEdge_ModuleInstanceFindGlobal(Mod, WasmEdge_StringWrap("g", 1));
    Table = WasmEdge_ModuleInstanceFindTable(Mod, WasmEdge_StringWrap("t", 1));
  }
  /// The instance of ExnRefWasm ends first, unless it escaped.
  ~ExnRefVM() {
    WasmEdge_VMDelete(VM);
    WasmEdge_ModuleInstanceDelete(Host);
  }
  ExnRefVM(const ExnRefVM &) = delete;
  ExnRefVM &operator=(const ExnRefVM &) = delete;

  /// Store an exnref in the global and in the table.
  void keep() const {
    EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMExecute(
        VM, WasmEdge_StringWrap("keep", 4), nullptr, 0, nullptr, 0)));
  }

  WasmEdge_ModuleInstanceContext *const Host;
  WasmEdge_VMContext *const VM = WasmEdge_VMCreate(nullptr, nullptr);
  WasmEdge_GlobalInstanceContext *Global = nullptr;
  WasmEdge_TableInstanceContext *Table = nullptr;
};

TEST(APIUnitTest, ExnRefGetters) {
  // Test the getters of an exnref.
  //
  //   1.  The plain getters give a null reference of the nullable type, and the
  //       module of the tag does not escape.
  //   2.  The retained getters and a call give the exnref, which one release
  //       ends.

  // 1.
  uint32_t Ended = 0;
  {
    const ExnRefVM Env(Ended);
    Env.keep();
    const WasmEdge_ValType Nullable = WasmEdge_TableTypeGetRefType(
        WasmEdge_TableInstanceGetTableType(Env.Table));
    WasmEdge_Value Data = WasmEdge_ValueGenI32(0);
    EXPECT_TRUE(
        WasmEdge_ResultOK(WasmEdge_TableInstanceGetData(Env.Table, &Data, 0)));
    for (const WasmEdge_Value Ref :
         {WasmEdge_GlobalInstanceGetValue(Env.Global), Data}) {
      EXPECT_TRUE(WasmEdge_ValueIsNullRef(Ref));
      EXPECT_TRUE(WasmEdge_ValTypeIsEqual(Ref.Type, Nullable));
    }
  }
  EXPECT_EQ(Ended, 1U);

  // 2.
  WasmEdge::Subprocess::runWithPendingModules([] {
    uint32_t Kept = 0;
    {
      const ExnRefVM Env(Kept);
      Env.keep();
      WasmEdge_ExecutorContext *const Ex =
          WasmEdge_VMGetExecutorContext(Env.VM);
      WasmEdge_Value Refs[3] = {WasmEdge_ValueGenI32(0),
                                WasmEdge_ValueGenI32(0),
                                WasmEdge_ValueGenI32(0)};
      EXPECT_TRUE(WasmEdge_ResultOK(
          WasmEdge_GlobalInstanceGetValueRetained(Ex, Env.Global, &Refs[0])));
      EXPECT_TRUE(WasmEdge_ResultOK(
          WasmEdge_TableInstanceGetDataRetained(Ex, Env.Table, &Refs[1], 0)));
      EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMExecute(
          Env.VM, WasmEdge_StringWrap("make", 4), nullptr, 0, &Refs[2], 1)));
      for (const WasmEdge_Value Ref : Refs) {
        EXPECT_FALSE(WasmEdge_ValueIsNullRef(Ref));
        EXPECT_TRUE(WasmEdge_ExecutorReleaseRef(Ex, Ref));
      }
      for (const WasmEdge_Value Ref : Refs) {
        EXPECT_FALSE(WasmEdge_ExecutorReleaseRef(Ex, Ref));
      }
    }
    // The module of the tag escaped, so it still keeps the host module.
    EXPECT_EQ(Kept, 0U);
  });
}

TEST(APIUnitTest, String) {
  // Test to delete nullptr.
  WasmEdge_String Str = {/* Length */ 0, /* Buf */ nullptr};
  WasmEdge_StringDelete(Str);
  EXPECT_TRUE(true);
  // Test strings.
  WasmEdge_String Str1 = WasmEdge_StringCreateByCString("test_string");
  WasmEdge_String Str2 = WasmEdge_StringCreateByCString("test_string");
  EXPECT_TRUE(WasmEdge_StringIsEqual(Str1, Str2));
  const char CStr[] = "test_string_.....";
  WasmEdge_String Str3 = WasmEdge_StringCreateByBuffer(CStr, 11);
  EXPECT_TRUE(WasmEdge_StringIsEqual(Str1, Str3));
  WasmEdge_String Str4 = WasmEdge_StringWrap(CStr, 11);
  EXPECT_TRUE(WasmEdge_StringIsEqual(Str3, Str4));
  WasmEdge_String Str5 = WasmEdge_StringWrap(CStr, 13);
  EXPECT_FALSE(WasmEdge_StringIsEqual(Str3, Str5));
  WasmEdge_String Str6 = WasmEdge_StringCreateByCString(nullptr);
  EXPECT_EQ(Str6.Length, 0U);
  EXPECT_EQ(Str6.Buf, nullptr);
  WasmEdge_String Str7 = WasmEdge_StringCreateByBuffer(CStr, 0);
  EXPECT_EQ(Str7.Length, 0U);
  EXPECT_EQ(Str7.Buf, nullptr);
  WasmEdge_String Str8 = WasmEdge_StringCreateByBuffer(nullptr, 11);
  EXPECT_EQ(Str8.Length, 0U);
  EXPECT_EQ(Str8.Buf, nullptr);
  char Buf[256];
  EXPECT_EQ(WasmEdge_StringCopy(Str3, nullptr, 0), 0U);
  EXPECT_EQ(WasmEdge_StringCopy(Str3, Buf, 5), 5U);
  EXPECT_EQ(std::strncmp(Str3.Buf, Buf, 5), 0);
  EXPECT_EQ(WasmEdge_StringCopy(Str3, Buf, 256), 11U);
  WasmEdge_StringDelete(Str1);
  WasmEdge_StringDelete(Str2);
  WasmEdge_StringDelete(Str3);

  // Boundary check for empty string
  WasmEdge_String EmptyStr = WasmEdge_StringCreateByCString("");
  EXPECT_TRUE(WasmEdge_StringIsEqual(EmptyStr, WasmEdge_StringWrap("", 0)));
  WasmEdge_StringDelete(EmptyStr);
}

TEST(APIUnitTest, Bytes) {
  // Test to delete nullptr.
  WasmEdge_Bytes Buf = {/* Length */ 0, /* Buf */ nullptr};
  WasmEdge_BytesDelete(Buf);
  EXPECT_TRUE(true);
  // Test buffers.
  const uint8_t CBuf[] = {'t', 'e', 's', 't', '_', 'b', 'u', 'f'};
  WasmEdge_Bytes Buf1 = WasmEdge_BytesCreate(CBuf, 8U);
  EXPECT_EQ(Buf1.Length, 8U);
  EXPECT_NE(Buf1.Buf, nullptr);
  WasmEdge_Bytes Buf2 = WasmEdge_BytesCreate(nullptr, 0U);
  EXPECT_EQ(Buf2.Length, 0U);
  EXPECT_EQ(Buf2.Buf, nullptr);
  WasmEdge_Bytes Buf3 = WasmEdge_BytesCreate(CBuf, 0U);
  EXPECT_EQ(Buf3.Length, 0U);
  EXPECT_EQ(Buf3.Buf, nullptr);
  WasmEdge_Bytes Buf4 = WasmEdge_BytesCreate(nullptr, 8U);
  EXPECT_EQ(Buf4.Length, 0U);
  EXPECT_EQ(Buf4.Buf, nullptr);
  WasmEdge_Bytes Buf5 = WasmEdge_BytesWrap(CBuf, 8U);
  EXPECT_EQ(Buf5.Length, 8U);
  EXPECT_EQ(Buf5.Buf, CBuf);
  WasmEdge_BytesDelete(Buf1);
}

TEST(APIUnitTest, Result) {
  WasmEdge_Result Res1 = WasmEdge_Result_Success;   // Success
  WasmEdge_Result Res2 = WasmEdge_Result_Terminate; // Terminated -> Success
  WasmEdge_Result Res3 = WasmEdge_Result_Fail;      // Failed
  EXPECT_TRUE(WasmEdge_ResultOK(Res1));
  EXPECT_TRUE(WasmEdge_ResultOK(Res2));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_RuntimeError, Res3));
  EXPECT_EQ(WasmEdge_ResultGetCode(Res1), 0x00U);
  EXPECT_EQ(WasmEdge_ResultGetCode(Res2), 0x01U);
  EXPECT_EQ(WasmEdge_ResultGetCode(Res3), 0x02U);
  EXPECT_NE(WasmEdge_ResultGetMessage(Res1), nullptr);
  EXPECT_NE(WasmEdge_ResultGetMessage(Res2), nullptr);
  EXPECT_NE(WasmEdge_ResultGetMessage(Res3), nullptr);
  // Result with a code out of the error codes
  WasmEdge_Result Res4 =
      WasmEdge_ResultGen(WasmEdge_ErrCategory_WASM, 0x00FFFFFFU);
  EXPECT_NE(WasmEdge_ResultGetMessage(Res4), nullptr);
}

TEST(APIUnitTest, Configure) {
  WasmEdge_ConfigureContext *ConfNull = nullptr;
  WasmEdge_ConfigureContext *Conf = WasmEdge_ConfigureCreate();
  // Tests for proposals.
  WasmEdge_ConfigureAddProposal(ConfNull, WasmEdge_Proposal_SIMD);
  WasmEdge_ConfigureAddProposal(Conf, WasmEdge_Proposal_SIMD);
  WasmEdge_ConfigureAddProposal(ConfNull, WasmEdge_Proposal_Memory64);
  WasmEdge_ConfigureAddProposal(Conf, WasmEdge_Proposal_Memory64);
  EXPECT_FALSE(WasmEdge_ConfigureHasProposal(ConfNull, WasmEdge_Proposal_SIMD));
  EXPECT_TRUE(WasmEdge_ConfigureHasProposal(Conf, WasmEdge_Proposal_SIMD));
  EXPECT_FALSE(
      WasmEdge_ConfigureHasProposal(ConfNull, WasmEdge_Proposal_Memory64));
  EXPECT_TRUE(WasmEdge_ConfigureHasProposal(Conf, WasmEdge_Proposal_Memory64));
  WasmEdge_ConfigureRemoveProposal(Conf, WasmEdge_Proposal_SIMD);
  WasmEdge_ConfigureRemoveProposal(ConfNull, WasmEdge_Proposal_SIMD);
  EXPECT_FALSE(WasmEdge_ConfigureHasProposal(ConfNull, WasmEdge_Proposal_SIMD));
  EXPECT_FALSE(WasmEdge_ConfigureHasProposal(Conf, WasmEdge_Proposal_SIMD));
  EXPECT_FALSE(
      WasmEdge_ConfigureHasProposal(ConfNull, WasmEdge_Proposal_Memory64));
  EXPECT_TRUE(WasmEdge_ConfigureHasProposal(Conf, WasmEdge_Proposal_Memory64));
  // Tests for proposal dependencies.
  EXPECT_FALSE(
      WasmEdge_ConfigureHasProposal(Conf, WasmEdge_Proposal_RelaxSIMD));
  WasmEdge_ConfigureAddProposal(Conf, WasmEdge_Proposal_RelaxSIMD);
  EXPECT_TRUE(WasmEdge_ConfigureHasProposal(Conf, WasmEdge_Proposal_SIMD));
  WasmEdge_ConfigureRemoveProposal(Conf,
                                   WasmEdge_Proposal_BulkMemoryOperations);
  for (auto Prop :
       {WasmEdge_Proposal_ReferenceTypes, WasmEdge_Proposal_FunctionReferences,
        WasmEdge_Proposal_GC, WasmEdge_Proposal_ExceptionHandling}) {
    EXPECT_FALSE(WasmEdge_ConfigureHasProposal(Conf, Prop));
  }
  WasmEdge_ConfigureAddProposal(Conf, WasmEdge_Proposal_GC);
  for (auto Prop : {WasmEdge_Proposal_BulkMemoryOperations,
                    WasmEdge_Proposal_ReferenceTypes,
                    WasmEdge_Proposal_FunctionReferences}) {
    EXPECT_TRUE(WasmEdge_ConfigureHasProposal(Conf, Prop));
  }
  EXPECT_FALSE(
      WasmEdge_ConfigureHasProposal(Conf, WasmEdge_Proposal_ExceptionHandling));
  WasmEdge_ConfigureRemoveProposal(Conf, WasmEdge_Proposal_FunctionReferences);
  EXPECT_FALSE(WasmEdge_ConfigureHasProposal(Conf, WasmEdge_Proposal_GC));
  EXPECT_TRUE(
      WasmEdge_ConfigureHasProposal(Conf, WasmEdge_Proposal_ReferenceTypes));
  WasmEdge_ConfigureRemoveProposal(Conf, WasmEdge_Proposal_ReferenceTypes);
  WasmEdge_ConfigureAddProposal(Conf, WasmEdge_Proposal_ExceptionHandling);
  EXPECT_TRUE(
      WasmEdge_ConfigureHasProposal(Conf, WasmEdge_Proposal_ReferenceTypes));
  WasmEdge_ConfigureRemoveProposal(Conf, WasmEdge_Proposal_ReferenceTypes);
  EXPECT_FALSE(
      WasmEdge_ConfigureHasProposal(Conf, WasmEdge_Proposal_ExceptionHandling));
  // Tests for proposals out of the enumeration.
  for (auto Prop : {static_cast<WasmEdge_Proposal>(0xFFU),
                    static_cast<WasmEdge_Proposal>(0x100U)}) {
    WasmEdge_ConfigureAddProposal(Conf, Prop);
    EXPECT_FALSE(WasmEdge_ConfigureHasProposal(Conf, Prop));
    WasmEdge_ConfigureRemoveProposal(Conf, Prop);
  }
  EXPECT_TRUE(WasmEdge_ConfigureHasProposal(
      Conf, WasmEdge_Proposal_ImportExportMutGlobals));
  // Tests for WASM standards out of the enumeration.
  for (auto Std : {static_cast<WasmEdge_Standard>(0xFFU),
                   static_cast<WasmEdge_Standard>(0x100U)}) {
    WasmEdge_ConfigureSetWASMStandard(Conf, Std);
    EXPECT_TRUE(
        WasmEdge_ConfigureHasProposal(Conf, WasmEdge_Proposal_MultiValue));
  }
  // Tests for host registrations.
  WasmEdge_ConfigureAddHostRegistration(ConfNull,
                                        WasmEdge_HostRegistration_Wasi);
  WasmEdge_ConfigureAddHostRegistration(Conf, WasmEdge_HostRegistration_Wasi);
  EXPECT_FALSE(WasmEdge_ConfigureHasHostRegistration(
      ConfNull, WasmEdge_HostRegistration_Wasi));
  EXPECT_TRUE(WasmEdge_ConfigureHasHostRegistration(
      Conf, WasmEdge_HostRegistration_Wasi));
  WasmEdge_ConfigureRemoveHostRegistration(ConfNull,
                                           WasmEdge_HostRegistration_Wasi);
  WasmEdge_ConfigureRemoveHostRegistration(Conf,
                                           WasmEdge_HostRegistration_Wasi);
  EXPECT_FALSE(WasmEdge_ConfigureHasHostRegistration(
      ConfNull, WasmEdge_HostRegistration_Wasi));
  EXPECT_FALSE(WasmEdge_ConfigureHasHostRegistration(
      Conf, WasmEdge_HostRegistration_Wasi));
  // Tests for host registrations out of the enumeration.
  for (auto Host : {static_cast<WasmEdge_HostRegistration>(0xFFU),
                    static_cast<WasmEdge_HostRegistration>(0x100U)}) {
    WasmEdge_ConfigureAddHostRegistration(Conf, Host);
    EXPECT_FALSE(WasmEdge_ConfigureHasHostRegistration(Conf, Host));
    WasmEdge_ConfigureRemoveHostRegistration(Conf, Host);
  }
  EXPECT_FALSE(WasmEdge_ConfigureHasHostRegistration(
      Conf, WasmEdge_HostRegistration_Wasi));
  // Tests for the WAT loader and the AF_UNIX sockets.
  WasmEdge_ConfigureSetEnableWAT(ConfNull, true);
  WasmEdge_ConfigureSetEnableWAT(Conf, true);
  EXPECT_NE(WasmEdge_ConfigureIsEnableWAT(ConfNull), true);
  EXPECT_EQ(WasmEdge_ConfigureIsEnableWAT(Conf), true);
  WasmEdge_ConfigureSetAllowAFUNIX(ConfNull, true);
  WasmEdge_ConfigureSetAllowAFUNIX(Conf, true);
  EXPECT_NE(WasmEdge_ConfigureIsAllowAFUNIX(ConfNull), true);
  EXPECT_EQ(WasmEdge_ConfigureIsAllowAFUNIX(Conf), true);
  // Tests for memory limits.
  WasmEdge_ConfigureSetMaxMemoryPage(ConfNull, 1234U);
  WasmEdge_ConfigureSetMaxMemoryPage(Conf, 1234U);
  EXPECT_NE(WasmEdge_ConfigureGetMaxMemoryPage(ConfNull), 1234U);
  EXPECT_EQ(WasmEdge_ConfigureGetMaxMemoryPage(Conf), 1234U);
  // Tests for table size limit.
  EXPECT_EQ(WasmEdge_ConfigureGetMaxTableSize(Conf), 10000000U);
  WasmEdge_ConfigureSetMaxTableSize(ConfNull, 1234U);
  WasmEdge_ConfigureSetMaxTableSize(Conf, 1234U);
  EXPECT_NE(WasmEdge_ConfigureGetMaxTableSize(ConfNull), 1234U);
  EXPECT_EQ(WasmEdge_ConfigureGetMaxTableSize(Conf), 1234U);
  // Tests for stack size limit.
  EXPECT_EQ(WasmEdge_ConfigureGetMaxStackSize(Conf), 0U);
  WasmEdge_ConfigureSetMaxStackSize(ConfNull, 65536U);
  WasmEdge_ConfigureSetMaxStackSize(Conf, 65536U);
  EXPECT_NE(WasmEdge_ConfigureGetMaxStackSize(ConfNull), 65536U);
  EXPECT_EQ(WasmEdge_ConfigureGetMaxStackSize(Conf), 65536U);
  // Force interpreter (deprecated API). Start from JIT so that
  // SetForceInterpreter(true) is observable.
  WasmEdge_ConfigureSetRunMode(Conf, WasmEdge_RunMode_JIT);
  WasmEdge_ConfigureSetForceInterpreter(ConfNull, true);
  EXPECT_EQ(WasmEdge_ConfigureIsForceInterpreter(Conf), false);
  WasmEdge_ConfigureSetForceInterpreter(Conf, true);
  EXPECT_NE(WasmEdge_ConfigureIsForceInterpreter(ConfNull), true);
  EXPECT_EQ(WasmEdge_ConfigureIsForceInterpreter(Conf), true);
  // Tests for run mode (round-trip).
  WasmEdge_ConfigureSetRunMode(ConfNull, WasmEdge_RunMode_JIT);
  EXPECT_EQ(WasmEdge_ConfigureGetRunMode(ConfNull),
            WasmEdge_RunMode_Interpreter);
  WasmEdge_ConfigureSetRunMode(Conf, WasmEdge_RunMode_JIT);
  EXPECT_EQ(WasmEdge_ConfigureGetRunMode(Conf), WasmEdge_RunMode_JIT);
  WasmEdge_ConfigureSetRunMode(Conf, WasmEdge_RunMode_AOT);
  EXPECT_EQ(WasmEdge_ConfigureGetRunMode(Conf), WasmEdge_RunMode_AOT);
  WasmEdge_ConfigureSetRunMode(Conf, WasmEdge_RunMode_Interpreter);
  EXPECT_EQ(WasmEdge_ConfigureGetRunMode(Conf), WasmEdge_RunMode_Interpreter);
  WasmEdge_ConfigureSetRunMode(Conf, WasmEdge_RunMode_LazyJIT);
  EXPECT_EQ(WasmEdge_ConfigureGetRunMode(Conf), WasmEdge_RunMode_LazyJIT);
  // Tests for run modes out of the enumeration.
  for (auto Mode : {static_cast<WasmEdge_RunMode>(0xFFU),
                    static_cast<WasmEdge_RunMode>(0x100U)}) {
    WasmEdge_ConfigureSetRunMode(Conf, Mode);
    EXPECT_EQ(WasmEdge_ConfigureGetRunMode(Conf), WasmEdge_RunMode_LazyJIT);
  }
  // Cross-API consistency with deprecated SetForceInterpreter /
  // IsForceInterpreter.
  WasmEdge_ConfigureSetRunMode(Conf, WasmEdge_RunMode_JIT);
  EXPECT_FALSE(WasmEdge_ConfigureIsForceInterpreter(Conf));
  WasmEdge_ConfigureSetRunMode(Conf, WasmEdge_RunMode_Interpreter);
  EXPECT_TRUE(WasmEdge_ConfigureIsForceInterpreter(Conf));
  WasmEdge_ConfigureSetForceInterpreter(Conf, true);
  EXPECT_EQ(WasmEdge_ConfigureGetRunMode(Conf), WasmEdge_RunMode_Interpreter);
  // Reset to a deterministic mode for the rest of the test.
  WasmEdge_ConfigureSetRunMode(Conf, WasmEdge_RunMode_Interpreter);
  // Tests for AOT compiler configurations.
  WasmEdge_ConfigureCompilerSetOptimizationLevel(
      Conf, WasmEdge_CompilerOptimizationLevel_Og);
  EXPECT_EQ(WasmEdge_ConfigureCompilerGetOptimizationLevel(Conf),
            WasmEdge_CompilerOptimizationLevel_Og);
  WasmEdge_ConfigureCompilerSetOptimizationLevel(
      ConfNull, WasmEdge_CompilerOptimizationLevel_Os);
  WasmEdge_ConfigureCompilerSetOptimizationLevel(
      Conf, WasmEdge_CompilerOptimizationLevel_Os);
  EXPECT_NE(WasmEdge_ConfigureCompilerGetOptimizationLevel(ConfNull),
            WasmEdge_CompilerOptimizationLevel_Os);
  EXPECT_EQ(WasmEdge_ConfigureCompilerGetOptimizationLevel(Conf),
            WasmEdge_CompilerOptimizationLevel_Os);
  // Tests for an optimization level out of the enumeration.
  WasmEdge_ConfigureCompilerSetOptimizationLevel(
      Conf, static_cast<WasmEdge_CompilerOptimizationLevel>(0xFFU));
  EXPECT_EQ(WasmEdge_ConfigureCompilerGetOptimizationLevel(Conf),
            WasmEdge_CompilerOptimizationLevel_Os);
  WasmEdge_ConfigureCompilerSetOutputFormat(
      ConfNull, WasmEdge_CompilerOutputFormat_Native);
  WasmEdge_ConfigureCompilerSetOutputFormat(
      Conf, WasmEdge_CompilerOutputFormat_Native);
  EXPECT_NE(WasmEdge_ConfigureCompilerGetOutputFormat(ConfNull),
            WasmEdge_CompilerOutputFormat_Native);
  EXPECT_EQ(WasmEdge_ConfigureCompilerGetOutputFormat(Conf),
            WasmEdge_CompilerOutputFormat_Native);
  // Tests for an output format out of the enumeration.
  WasmEdge_ConfigureCompilerSetOutputFormat(
      Conf, static_cast<WasmEdge_CompilerOutputFormat>(0xFFU));
  EXPECT_EQ(WasmEdge_ConfigureCompilerGetOutputFormat(Conf),
            WasmEdge_CompilerOutputFormat_Native);
  WasmEdge_ConfigureCompilerSetDumpIR(ConfNull, true);
  WasmEdge_ConfigureCompilerSetDumpIR(Conf, true);
  EXPECT_NE(WasmEdge_ConfigureCompilerIsDumpIR(ConfNull), true);
  EXPECT_EQ(WasmEdge_ConfigureCompilerIsDumpIR(Conf), true);
  WasmEdge_ConfigureCompilerSetGenericBinary(ConfNull, true);
  WasmEdge_ConfigureCompilerSetGenericBinary(Conf, true);
  EXPECT_NE(WasmEdge_ConfigureCompilerIsGenericBinary(ConfNull), true);
  EXPECT_EQ(WasmEdge_ConfigureCompilerIsGenericBinary(Conf), true);
  WasmEdge_ConfigureCompilerSetInterruptible(ConfNull, true);
  WasmEdge_ConfigureCompilerSetInterruptible(Conf, true);
  EXPECT_NE(WasmEdge_ConfigureCompilerIsInterruptible(ConfNull), true);
  EXPECT_EQ(WasmEdge_ConfigureCompilerIsInterruptible(Conf), true);
  EXPECT_FALSE(WasmEdge_ConfigureCompilerIsDebugInfo(Conf));
  WasmEdge_ConfigureCompilerSetDebugInfo(ConfNull, true);
  WasmEdge_ConfigureCompilerSetDebugInfo(Conf, true);
  EXPECT_NE(WasmEdge_ConfigureCompilerIsDebugInfo(ConfNull), true);
  EXPECT_EQ(WasmEdge_ConfigureCompilerIsDebugInfo(Conf), true);
  WasmEdge_ConfigureCompilerSetDebugInfo(Conf, false);
  EXPECT_FALSE(WasmEdge_ConfigureCompilerIsDebugInfo(Conf));
  // Tests for Statistics configurations.
  WasmEdge_ConfigureStatisticsSetInstructionCounting(ConfNull, true);
  WasmEdge_ConfigureStatisticsSetInstructionCounting(Conf, true);
  EXPECT_NE(WasmEdge_ConfigureStatisticsIsInstructionCounting(ConfNull), true);
  EXPECT_EQ(WasmEdge_ConfigureStatisticsIsInstructionCounting(Conf), true);
  WasmEdge_ConfigureStatisticsSetCostMeasuring(ConfNull, true);
  WasmEdge_ConfigureStatisticsSetCostMeasuring(Conf, true);
  EXPECT_NE(WasmEdge_ConfigureStatisticsIsCostMeasuring(ConfNull), true);
  EXPECT_EQ(WasmEdge_ConfigureStatisticsIsCostMeasuring(Conf), true);
  WasmEdge_ConfigureStatisticsSetTimeMeasuring(ConfNull, true);
  WasmEdge_ConfigureStatisticsSetTimeMeasuring(Conf, true);
  EXPECT_NE(WasmEdge_ConfigureStatisticsIsTimeMeasuring(ConfNull), true);
  EXPECT_EQ(WasmEdge_ConfigureStatisticsIsTimeMeasuring(Conf), true);
  // Test to delete nullptr.
  WasmEdge_ConfigureDelete(ConfNull);
  EXPECT_TRUE(true);
  WasmEdge_ConfigureDelete(Conf);
  EXPECT_TRUE(true);
}

TEST(APIUnitTest, FunctionType) {
  std::vector<WasmEdge_ValType> Param = {
      WasmEdge_ValTypeGenI32(),       WasmEdge_ValTypeGenI64(),
      WasmEdge_ValTypeGenExternRef(), WasmEdge_ValTypeGenV128(),
      WasmEdge_ValTypeGenF64(),       WasmEdge_ValTypeGenF32()};
  std::vector<WasmEdge_ValType> Result = {WasmEdge_ValTypeGenFuncRef(),
                                          WasmEdge_ValTypeGenExternRef(),
                                          WasmEdge_ValTypeGenV128()};
  WasmEdge_ValType Buf1[6], Buf2[2];
  WasmEdge_FunctionTypeContext *FType =
      WasmEdge_FunctionTypeCreate(&Param[0], 6, &Result[0], 3);
  EXPECT_EQ(WasmEdge_FunctionTypeGetParametersLength(FType), 6U);
  EXPECT_EQ(WasmEdge_FunctionTypeGetParametersLength(nullptr), 0U);
  EXPECT_EQ(WasmEdge_FunctionTypeGetReturnsLength(FType), 3U);
  EXPECT_EQ(WasmEdge_FunctionTypeGetReturnsLength(nullptr), 0U);
  EXPECT_EQ(WasmEdge_FunctionTypeGetParameters(FType, Buf1, 6), 6U);
  for (uint32_t I = 0; I < 6; I++) {
    EXPECT_TRUE(WasmEdge_ValTypeIsEqual(Param[I], Buf1[I]));
  }
  EXPECT_EQ(WasmEdge_FunctionTypeGetParameters(FType, Buf2, 2), 6U);
  for (uint32_t I = 0; I < 2; I++) {
    EXPECT_TRUE(WasmEdge_ValTypeIsEqual(Param[I], Buf2[I]));
  }
  EXPECT_EQ(WasmEdge_FunctionTypeGetParameters(nullptr, Buf1, 6), 0U);
  EXPECT_EQ(WasmEdge_FunctionTypeGetReturns(FType, Buf1, 6), 3U);
  for (uint32_t I = 0; I < 3; I++) {
    EXPECT_TRUE(WasmEdge_ValTypeIsEqual(Result[I], Buf1[I]));
  }
  EXPECT_EQ(WasmEdge_FunctionTypeGetReturns(FType, Buf2, 2), 3U);
  for (uint32_t I = 0; I < 2; I++) {
    EXPECT_TRUE(WasmEdge_ValTypeIsEqual(Result[I], Buf2[I]));
  }
  EXPECT_EQ(WasmEdge_FunctionTypeGetReturns(nullptr, Buf1, 6), 0U);
  WasmEdge_FunctionTypeDelete(FType);
  WasmEdge_FunctionTypeDelete(nullptr);

  FType = WasmEdge_FunctionTypeCreate(nullptr, 0, nullptr, 0);
  EXPECT_EQ(WasmEdge_FunctionTypeGetParameters(FType, Buf1, 6), 0U);
  EXPECT_EQ(WasmEdge_FunctionTypeGetReturns(FType, Buf1, 6), 0U);
  WasmEdge_FunctionTypeDelete(FType);

  // Function type with a type out of the value types
  Param[0] = WasmEdge_ValType{};
  FType = WasmEdge_FunctionTypeCreate(&Param[0], 6, &Result[0], 3);
  EXPECT_EQ(FType, nullptr);
  Param[0] = WasmEdge_ValTypeGenI32();
  Result[2] = WasmEdge_ValType{};
  FType = WasmEdge_FunctionTypeCreate(&Param[0], 6, &Result[0], 3);
  EXPECT_EQ(FType, nullptr);
}

TEST(APIUnitTest, Limit) {
  // Limit without a maximum
  WasmEdge_LimitContext *Lim = WasmEdge_LimitCreate(30, false);
  EXPECT_EQ(WasmEdge_LimitGetMin(Lim), 30U);
  EXPECT_FALSE(WasmEdge_LimitHasMax(Lim));
  EXPECT_FALSE(WasmEdge_LimitIsShared(Lim));
  EXPECT_FALSE(WasmEdge_LimitIs64Bit(Lim));
  WasmEdge_LimitDelete(Lim);
  // Shared 64-bit limit with a maximum
  Lim = WasmEdge_LimitCreateWithMax(10, 20, true, true);
  EXPECT_EQ(WasmEdge_LimitGetMin(Lim), 10U);
  EXPECT_EQ(WasmEdge_LimitGetMax(Lim), 20U);
  EXPECT_TRUE(WasmEdge_LimitHasMax(Lim));
  EXPECT_TRUE(WasmEdge_LimitIsShared(Lim));
  EXPECT_TRUE(WasmEdge_LimitIs64Bit(Lim));
  WasmEdge_LimitDelete(Lim);
  // Null limit
  EXPECT_EQ(WasmEdge_LimitGetMin(nullptr), 0U);
  EXPECT_EQ(WasmEdge_LimitGetMax(nullptr), 0U);
  EXPECT_FALSE(WasmEdge_LimitHasMax(nullptr));
  EXPECT_FALSE(WasmEdge_LimitIsShared(nullptr));
  EXPECT_FALSE(WasmEdge_LimitIs64Bit(nullptr));
  WasmEdge_LimitDelete(nullptr);
}

TEST(APIUnitTest, TableType) {
  WasmEdge_LimitContext *Lim1 =
      WasmEdge_LimitCreateWithMax(10, 20, false, false);
  WasmEdge_LimitContext *Lim2 = WasmEdge_LimitCreate(30, false);
  WasmEdge_TableTypeContext *TType =
      WasmEdge_TableTypeCreate(WasmEdge_ValTypeGenExternRef(), Lim1);
  EXPECT_TRUE(WasmEdge_ValTypeIsExternRef(WasmEdge_TableTypeGetRefType(TType)));
  EXPECT_TRUE(WasmEdge_ValTypeIsFuncRef(WasmEdge_TableTypeGetRefType(nullptr)));
  EXPECT_TRUE(WasmEdge_LimitIsEqual(WasmEdge_TableTypeGetLimit(TType), Lim1));
  EXPECT_FALSE(
      WasmEdge_LimitIsEqual(WasmEdge_TableTypeGetLimit(nullptr), Lim1));
  WasmEdge_LimitDelete(Lim1);
  WasmEdge_TableTypeDelete(TType);
  WasmEdge_TableTypeDelete(nullptr);
  TType = WasmEdge_TableTypeCreate(WasmEdge_ValTypeGenFuncRef(), Lim2);
  EXPECT_TRUE(WasmEdge_ValTypeIsFuncRef(WasmEdge_TableTypeGetRefType(TType)));
  EXPECT_TRUE(WasmEdge_LimitIsEqual(WasmEdge_TableTypeGetLimit(TType), Lim2));
  WasmEdge_LimitDelete(Lim2);
  WasmEdge_TableTypeDelete(TType);
  WasmEdge_TableTypeDelete(nullptr);
}

TEST(APIUnitTest, MemoryType) {
  WasmEdge_LimitContext *Lim1 =
      WasmEdge_LimitCreateWithMax(10, 20, false, false);
  WasmEdge_LimitContext *Lim2 = WasmEdge_LimitCreate(30, false);
  WasmEdge_MemoryTypeContext *MType = WasmEdge_MemoryTypeCreate(Lim1);
  EXPECT_TRUE(WasmEdge_LimitIsEqual(WasmEdge_MemoryTypeGetLimit(MType), Lim1));
  EXPECT_FALSE(
      WasmEdge_LimitIsEqual(WasmEdge_MemoryTypeGetLimit(nullptr), Lim1));
  WasmEdge_LimitDelete(Lim1);
  WasmEdge_MemoryTypeDelete(MType);
  WasmEdge_MemoryTypeDelete(nullptr);
  MType = WasmEdge_MemoryTypeCreate(Lim2);
  EXPECT_TRUE(WasmEdge_LimitIsEqual(WasmEdge_MemoryTypeGetLimit(MType), Lim2));
  WasmEdge_LimitDelete(Lim2);
  WasmEdge_MemoryTypeDelete(MType);
  WasmEdge_MemoryTypeDelete(nullptr);
}

TEST(APIUnitTest, GlobalType) {
  WasmEdge_GlobalTypeContext *GType = WasmEdge_GlobalTypeCreate(
      WasmEdge_ValTypeGenV128(), WasmEdge_Mutability_Var);
  EXPECT_TRUE(WasmEdge_ValTypeIsV128(WasmEdge_GlobalTypeGetValType(GType)));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(WasmEdge_GlobalTypeGetValType(nullptr)));
  EXPECT_EQ(WasmEdge_GlobalTypeGetMutability(GType), WasmEdge_Mutability_Var);
  EXPECT_EQ(WasmEdge_GlobalTypeGetMutability(nullptr),
            WasmEdge_Mutability_Const);
  WasmEdge_GlobalTypeDelete(GType);
  WasmEdge_GlobalTypeDelete(nullptr);

  // Global type with a type out of the value types
  GType =
      WasmEdge_GlobalTypeCreate(WasmEdge_ValType{}, WasmEdge_Mutability_Var);
  EXPECT_EQ(GType, nullptr);
  // Global type with a mutability out of the enumeration
  for (auto Mut : {static_cast<WasmEdge_Mutability>(0xFFU),
                   static_cast<WasmEdge_Mutability>(0x100U)}) {
    GType = WasmEdge_GlobalTypeCreate(WasmEdge_ValTypeGenV128(), Mut);
    EXPECT_EQ(GType, nullptr);
  }
}

TEST(APIUnitTest, ImportType) {
  // (module
  //   (import "m" "t" (tag (;0;) (type 5)))
  // )
  std::array<uint8_t, 18> UnknownTypeImportedTagWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x02,
      0x08, 0x01, 0x01, 0x6d, 0x01, 0x74, 0x04, 0x00, 0x05};

  WasmEdge_ASTModuleContext *Mod = nullptr;
  const WasmEdge_ImportTypeContext *ImpTypes[20];
  WasmEdge_LimitContext *Lim = nullptr;
  WasmEdge_String Name;
  WasmEdge_ConfigureContext *Conf = WasmEdge_ConfigureCreate();
  WasmEdge_LoaderContext *Loader = WasmEdge_LoaderCreate(Conf);
  WasmEdge_ConfigureDelete(Conf);

  // Load AST module from buffer
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_LoaderParseFromBytes(
      Loader, &Mod,
      WasmEdge_BytesWrap(ImportWasm.data(),
                         static_cast<uint32_t>(ImportWasm.size())))));
  EXPECT_NE(Mod, nullptr);

  // AST list imports
  EXPECT_EQ(WasmEdge_ASTModuleListImportsLength(nullptr), 0U);
  EXPECT_EQ(WasmEdge_ASTModuleListImportsLength(Mod), 17U);
  EXPECT_EQ(WasmEdge_ASTModuleListImports(nullptr, ImpTypes, 20), 0U);
  EXPECT_EQ(WasmEdge_ASTModuleListImports(Mod, nullptr, 20), 17U);
  std::memset(ImpTypes, 0, sizeof(const WasmEdge_ImportTypeContext *) * 20);
  EXPECT_EQ(WasmEdge_ASTModuleListImports(Mod, ImpTypes, 4), 17U);
  EXPECT_EQ(WasmEdge_ImportTypeGetExternalType(ImpTypes[0]),
            WasmEdge_ExternalType_Function);
  Name = WasmEdge_ImportTypeGetExternalName(ImpTypes[0]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "func-add"sv);
  Name = WasmEdge_ImportTypeGetModuleName(ImpTypes[0]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "extern"sv);
  EXPECT_EQ(WasmEdge_ImportTypeGetExternalType(ImpTypes[1]),
            WasmEdge_ExternalType_Function);
  Name = WasmEdge_ImportTypeGetExternalName(ImpTypes[1]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "func-sub"sv);
  Name = WasmEdge_ImportTypeGetModuleName(ImpTypes[1]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "extern"sv);
  EXPECT_EQ(WasmEdge_ImportTypeGetExternalType(ImpTypes[2]),
            WasmEdge_ExternalType_Function);
  Name = WasmEdge_ImportTypeGetExternalName(ImpTypes[2]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "func-mul"sv);
  Name = WasmEdge_ImportTypeGetModuleName(ImpTypes[2]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "extern"sv);
  EXPECT_EQ(WasmEdge_ImportTypeGetExternalType(ImpTypes[3]),
            WasmEdge_ExternalType_Function);
  Name = WasmEdge_ImportTypeGetExternalName(ImpTypes[3]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "func-div"sv);
  Name = WasmEdge_ImportTypeGetModuleName(ImpTypes[3]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "extern"sv);
  std::memset(ImpTypes, 0, sizeof(const WasmEdge_ImportTypeContext *) * 20);
  EXPECT_EQ(WasmEdge_ASTModuleListImports(Mod, ImpTypes, 20), 17U);
  EXPECT_EQ(WasmEdge_ImportTypeGetExternalType(ImpTypes[4]),
            WasmEdge_ExternalType_Function);
  Name = WasmEdge_ImportTypeGetExternalName(ImpTypes[4]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "func-term"sv);
  Name = WasmEdge_ImportTypeGetModuleName(ImpTypes[4]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "extern"sv);
  EXPECT_EQ(WasmEdge_ImportTypeGetExternalType(ImpTypes[5]),
            WasmEdge_ExternalType_Function);
  Name = WasmEdge_ImportTypeGetExternalName(ImpTypes[5]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "func-fail"sv);
  Name = WasmEdge_ImportTypeGetModuleName(ImpTypes[5]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "extern"sv);
  EXPECT_EQ(WasmEdge_ImportTypeGetExternalType(ImpTypes[6]),
            WasmEdge_ExternalType_Global);
  Name = WasmEdge_ImportTypeGetExternalName(ImpTypes[6]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "glob-i32"sv);
  Name = WasmEdge_ImportTypeGetModuleName(ImpTypes[6]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "dummy"sv);
  EXPECT_EQ(WasmEdge_ImportTypeGetExternalType(ImpTypes[7]),
            WasmEdge_ExternalType_Global);
  Name = WasmEdge_ImportTypeGetExternalName(ImpTypes[7]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "glob-i64"sv);
  Name = WasmEdge_ImportTypeGetModuleName(ImpTypes[7]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "dummy"sv);
  EXPECT_EQ(WasmEdge_ImportTypeGetExternalType(ImpTypes[8]),
            WasmEdge_ExternalType_Global);
  Name = WasmEdge_ImportTypeGetExternalName(ImpTypes[8]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "glob-f32"sv);
  Name = WasmEdge_ImportTypeGetModuleName(ImpTypes[8]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "dummy"sv);
  EXPECT_EQ(WasmEdge_ImportTypeGetExternalType(ImpTypes[9]),
            WasmEdge_ExternalType_Global);
  Name = WasmEdge_ImportTypeGetExternalName(ImpTypes[9]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "glob-f64"sv);
  Name = WasmEdge_ImportTypeGetModuleName(ImpTypes[9]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "dummy"sv);
  EXPECT_EQ(WasmEdge_ImportTypeGetExternalType(ImpTypes[10]),
            WasmEdge_ExternalType_Table);
  Name = WasmEdge_ImportTypeGetExternalName(ImpTypes[10]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "tab-func"sv);
  Name = WasmEdge_ImportTypeGetModuleName(ImpTypes[10]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "dummy"sv);
  EXPECT_EQ(WasmEdge_ImportTypeGetExternalType(ImpTypes[11]),
            WasmEdge_ExternalType_Table);
  Name = WasmEdge_ImportTypeGetExternalName(ImpTypes[11]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "tab-ext"sv);
  Name = WasmEdge_ImportTypeGetModuleName(ImpTypes[11]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "dummy"sv);
  EXPECT_EQ(WasmEdge_ImportTypeGetExternalType(ImpTypes[12]),
            WasmEdge_ExternalType_Memory);
  Name = WasmEdge_ImportTypeGetExternalName(ImpTypes[12]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "mem1"sv);
  Name = WasmEdge_ImportTypeGetModuleName(ImpTypes[12]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "dummy"sv);
  EXPECT_EQ(WasmEdge_ImportTypeGetExternalType(ImpTypes[13]),
            WasmEdge_ExternalType_Memory);
  Name = WasmEdge_ImportTypeGetExternalName(ImpTypes[13]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "mem2"sv);
  Name = WasmEdge_ImportTypeGetModuleName(ImpTypes[13]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "dummy"sv);
  EXPECT_EQ(WasmEdge_ImportTypeGetExternalType(ImpTypes[14]),
            WasmEdge_ExternalType_Tag);
  Name = WasmEdge_ImportTypeGetExternalName(ImpTypes[14]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "tag1"sv);
  Name = WasmEdge_ImportTypeGetModuleName(ImpTypes[14]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "dummy"sv);
  EXPECT_EQ(WasmEdge_ImportTypeGetExternalType(ImpTypes[15]),
            WasmEdge_ExternalType_Tag);
  Name = WasmEdge_ImportTypeGetExternalName(ImpTypes[15]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "tag2"sv);
  Name = WasmEdge_ImportTypeGetModuleName(ImpTypes[15]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "dummy"sv);
  EXPECT_EQ(WasmEdge_ImportTypeGetExternalType(ImpTypes[16]),
            WasmEdge_ExternalType_Tag);
  Name = WasmEdge_ImportTypeGetExternalName(ImpTypes[16]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "tag3"sv);
  Name = WasmEdge_ImportTypeGetModuleName(ImpTypes[16]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "dummy"sv);

  // Get the external type from an import type.
  EXPECT_EQ(WasmEdge_ImportTypeGetExternalType(nullptr),
            WasmEdge_ExternalType_Function);
  EXPECT_EQ(WasmEdge_ImportTypeGetExternalType(ImpTypes[13]),
            WasmEdge_ExternalType_Memory);

  // Get the module name from an import type.
  Name = WasmEdge_ImportTypeGetModuleName(nullptr);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), ""sv);
  Name = WasmEdge_ImportTypeGetModuleName(ImpTypes[0]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "extern"sv);

  // Get the external name from an import type.
  Name = WasmEdge_ImportTypeGetExternalName(nullptr);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), ""sv);
  Name = WasmEdge_ImportTypeGetExternalName(ImpTypes[0]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "func-add"sv);

  // Get the function type from an import type.
  EXPECT_EQ(WasmEdge_ImportTypeGetFunctionType(nullptr, nullptr), nullptr);
  EXPECT_EQ(WasmEdge_ImportTypeGetFunctionType(Mod, nullptr), nullptr);
  EXPECT_EQ(WasmEdge_ImportTypeGetFunctionType(nullptr, ImpTypes[4]), nullptr);
  EXPECT_EQ(WasmEdge_ImportTypeGetFunctionType(Mod, ImpTypes[8]), nullptr);
  EXPECT_NE(WasmEdge_ImportTypeGetFunctionType(Mod, ImpTypes[4]), nullptr);
  EXPECT_EQ(WasmEdge_FunctionTypeGetParametersLength(
                WasmEdge_ImportTypeGetFunctionType(Mod, ImpTypes[4])),
            0U);
  EXPECT_EQ(WasmEdge_FunctionTypeGetReturnsLength(
                WasmEdge_ImportTypeGetFunctionType(Mod, ImpTypes[4])),
            1U);

  // Get the table type from an import type.
  EXPECT_EQ(WasmEdge_ImportTypeGetTableType(nullptr, nullptr), nullptr);
  EXPECT_EQ(WasmEdge_ImportTypeGetTableType(Mod, nullptr), nullptr);
  EXPECT_EQ(WasmEdge_ImportTypeGetTableType(nullptr, ImpTypes[11]), nullptr);
  EXPECT_EQ(WasmEdge_ImportTypeGetTableType(Mod, ImpTypes[0]), nullptr);
  EXPECT_NE(WasmEdge_ImportTypeGetTableType(Mod, ImpTypes[11]), nullptr);
  EXPECT_TRUE(WasmEdge_ValTypeIsExternRef(WasmEdge_TableTypeGetRefType(
      WasmEdge_ImportTypeGetTableType(Mod, ImpTypes[11]))));
  Lim = WasmEdge_LimitCreateWithMax(10, 30, false, false);
  EXPECT_TRUE(WasmEdge_LimitIsEqual(
      WasmEdge_TableTypeGetLimit(
          WasmEdge_ImportTypeGetTableType(Mod, ImpTypes[11])),
      Lim));
  WasmEdge_LimitDelete(Lim);

  // Get the memory type from an import type.
  EXPECT_EQ(WasmEdge_ImportTypeGetMemoryType(nullptr, nullptr), nullptr);
  EXPECT_EQ(WasmEdge_ImportTypeGetMemoryType(Mod, nullptr), nullptr);
  EXPECT_EQ(WasmEdge_ImportTypeGetMemoryType(nullptr, ImpTypes[13]), nullptr);
  EXPECT_EQ(WasmEdge_ImportTypeGetMemoryType(Mod, ImpTypes[0]), nullptr);
  EXPECT_NE(WasmEdge_ImportTypeGetMemoryType(Mod, ImpTypes[13]), nullptr);
  Lim = WasmEdge_LimitCreate(2, false);
  EXPECT_TRUE(WasmEdge_LimitIsEqual(
      WasmEdge_MemoryTypeGetLimit(
          WasmEdge_ImportTypeGetMemoryType(Mod, ImpTypes[13])),
      Lim));
  WasmEdge_LimitDelete(Lim);

  // Get the tag type from an import type.
  EXPECT_EQ(WasmEdge_ImportTypeGetTagType(nullptr, nullptr), nullptr);
  EXPECT_EQ(WasmEdge_ImportTypeGetTagType(Mod, nullptr), nullptr);
  EXPECT_EQ(WasmEdge_ImportTypeGetTagType(nullptr, ImpTypes[15]), nullptr);
  EXPECT_EQ(WasmEdge_ImportTypeGetTagType(Mod, ImpTypes[0]), nullptr);
  EXPECT_NE(WasmEdge_ImportTypeGetTagType(Mod, ImpTypes[15]), nullptr);
  EXPECT_EQ(WasmEdge_TagTypeGetFunctionType(nullptr), nullptr);
  EXPECT_NE(WasmEdge_TagTypeGetFunctionType(
                WasmEdge_ImportTypeGetTagType(Mod, ImpTypes[15])),
            nullptr);
  EXPECT_EQ(
      WasmEdge_FunctionTypeGetParametersLength(WasmEdge_TagTypeGetFunctionType(
          WasmEdge_ImportTypeGetTagType(Mod, ImpTypes[15]))),
      2U);
  EXPECT_EQ(
      WasmEdge_FunctionTypeGetReturnsLength(WasmEdge_TagTypeGetFunctionType(
          WasmEdge_ImportTypeGetTagType(Mod, ImpTypes[15]))),
      0U);

  // Get the global type from an import type.
  EXPECT_EQ(WasmEdge_ImportTypeGetGlobalType(nullptr, nullptr), nullptr);
  EXPECT_EQ(WasmEdge_ImportTypeGetGlobalType(Mod, nullptr), nullptr);
  EXPECT_EQ(WasmEdge_ImportTypeGetGlobalType(nullptr, ImpTypes[7]), nullptr);
  EXPECT_EQ(WasmEdge_ImportTypeGetGlobalType(Mod, ImpTypes[0]), nullptr);
  EXPECT_NE(WasmEdge_ImportTypeGetGlobalType(Mod, ImpTypes[7]), nullptr);
  EXPECT_TRUE(WasmEdge_ValTypeIsI64(WasmEdge_GlobalTypeGetValType(
      WasmEdge_ImportTypeGetGlobalType(Mod, ImpTypes[7]))));
  EXPECT_EQ(WasmEdge_GlobalTypeGetMutability(
                WasmEdge_ImportTypeGetGlobalType(Mod, ImpTypes[7])),
            WasmEdge_Mutability_Const);

  // Test retrieving the type of an imported tag with an unknown type index.
  WasmEdge_ASTModuleDelete(Mod);
  Mod = nullptr;
  ASSERT_TRUE(WasmEdge_ResultOK(WasmEdge_LoaderParseFromBytes(
      Loader, &Mod,
      WasmEdge_BytesWrap(
          UnknownTypeImportedTagWasm.data(),
          static_cast<uint32_t>(UnknownTypeImportedTagWasm.size())))));
  EXPECT_NE(Mod, nullptr);

  const WasmEdge_ImportTypeContext *UnknownTypeTagImport = nullptr;
  EXPECT_EQ(WasmEdge_ASTModuleListImportsLength(Mod), 1U);
  EXPECT_EQ(WasmEdge_ASTModuleListImports(Mod, &UnknownTypeTagImport, 1), 1U);
  ASSERT_NE(UnknownTypeTagImport, nullptr);
  const WasmEdge_TagTypeContext *UnknownTypeTagType =
      WasmEdge_ImportTypeGetTagType(Mod, UnknownTypeTagImport);
  ASSERT_NE(UnknownTypeTagType, nullptr);
  EXPECT_EQ(WasmEdge_TagTypeGetFunctionType(UnknownTypeTagType), nullptr);

  WasmEdge_LoaderDelete(Loader);
  WasmEdge_ASTModuleDelete(Mod);
}

TEST(APIUnitTest, ExportType) {
  // (module
  //   (type (;0;) (func (param i32)))
  //   (import "m" "t" (tag (;0;) (type 0) (param i32)))
  //   (export "t" (tag 0))
  // )
  std::array<uint8_t, 32> ReexportedImportedTagWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01,
      0x60, 0x01, 0x7f, 0x00, 0x02, 0x08, 0x01, 0x01, 0x6d, 0x01, 0x74,
      0x04, 0x00, 0x00, 0x07, 0x05, 0x01, 0x01, 0x74, 0x04, 0x00};

  WasmEdge_ASTModuleContext *Mod = nullptr;
  const WasmEdge_ExportTypeContext *ExpTypes[20];
  WasmEdge_LimitContext *Lim = nullptr;
  WasmEdge_String Name;
  WasmEdge_ConfigureContext *Conf = WasmEdge_ConfigureCreate();
  WasmEdge_LoaderContext *Loader = WasmEdge_LoaderCreate(Conf);
  WasmEdge_ConfigureDelete(Conf);

  // Load AST module from buffer
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_LoaderParseFromBytes(
      Loader, &Mod,
      WasmEdge_BytesWrap(ImportWasm.data(),
                         static_cast<uint32_t>(ImportWasm.size())))));
  EXPECT_NE(Mod, nullptr);

  // AST list exports
  EXPECT_EQ(WasmEdge_ASTModuleListExportsLength(nullptr), 0U);
  EXPECT_EQ(WasmEdge_ASTModuleListExportsLength(Mod), 19U);
  EXPECT_EQ(WasmEdge_ASTModuleListExports(nullptr, ExpTypes, 20), 0U);
  EXPECT_EQ(WasmEdge_ASTModuleListExports(Mod, nullptr, 20), 19U);
  std::memset(ExpTypes, 0, sizeof(const WasmEdge_ExportTypeContext *) * 20);
  EXPECT_EQ(WasmEdge_ASTModuleListExports(Mod, ExpTypes, 4), 19U);
  EXPECT_EQ(WasmEdge_ExportTypeGetExternalType(ExpTypes[0]),
            WasmEdge_ExternalType_Function);
  Name = WasmEdge_ExportTypeGetExternalName(ExpTypes[0]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "func-1"sv);
  EXPECT_EQ(WasmEdge_ExportTypeGetExternalType(ExpTypes[1]),
            WasmEdge_ExternalType_Function);
  Name = WasmEdge_ExportTypeGetExternalName(ExpTypes[1]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "func-2"sv);
  EXPECT_EQ(WasmEdge_ExportTypeGetExternalType(ExpTypes[2]),
            WasmEdge_ExternalType_Function);
  Name = WasmEdge_ExportTypeGetExternalName(ExpTypes[2]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "func-3"sv);
  EXPECT_EQ(WasmEdge_ExportTypeGetExternalType(ExpTypes[3]),
            WasmEdge_ExternalType_Function);
  Name = WasmEdge_ExportTypeGetExternalName(ExpTypes[3]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "func-4"sv);
  std::memset(ExpTypes, 0, sizeof(const WasmEdge_ExportTypeContext *) * 20);
  EXPECT_EQ(WasmEdge_ASTModuleListExports(Mod, ExpTypes, 20), 19U);
  EXPECT_EQ(WasmEdge_ExportTypeGetExternalType(ExpTypes[4]),
            WasmEdge_ExternalType_Function);
  Name = WasmEdge_ExportTypeGetExternalName(ExpTypes[4]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "func-add"sv);
  EXPECT_EQ(WasmEdge_ExportTypeGetExternalType(ExpTypes[5]),
            WasmEdge_ExternalType_Function);
  Name = WasmEdge_ExportTypeGetExternalName(ExpTypes[5]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "func-mul-2"sv);
  EXPECT_EQ(WasmEdge_ExportTypeGetExternalType(ExpTypes[6]),
            WasmEdge_ExternalType_Function);
  Name = WasmEdge_ExportTypeGetExternalName(ExpTypes[6]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "func-call-indirect"sv);
  EXPECT_EQ(WasmEdge_ExportTypeGetExternalType(ExpTypes[7]),
            WasmEdge_ExternalType_Function);
  Name = WasmEdge_ExportTypeGetExternalName(ExpTypes[7]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "func-host-add"sv);
  EXPECT_EQ(WasmEdge_ExportTypeGetExternalType(ExpTypes[8]),
            WasmEdge_ExternalType_Function);
  Name = WasmEdge_ExportTypeGetExternalName(ExpTypes[8]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "func-host-sub"sv);
  EXPECT_EQ(WasmEdge_ExportTypeGetExternalType(ExpTypes[9]),
            WasmEdge_ExternalType_Function);
  Name = WasmEdge_ExportTypeGetExternalName(ExpTypes[9]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "func-host-mul"sv);
  EXPECT_EQ(WasmEdge_ExportTypeGetExternalType(ExpTypes[10]),
            WasmEdge_ExternalType_Function);
  Name = WasmEdge_ExportTypeGetExternalName(ExpTypes[10]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "func-host-div"sv);
  EXPECT_EQ(WasmEdge_ExportTypeGetExternalType(ExpTypes[11]),
            WasmEdge_ExternalType_Table);
  Name = WasmEdge_ExportTypeGetExternalName(ExpTypes[11]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "tab-func"sv);
  EXPECT_EQ(WasmEdge_ExportTypeGetExternalType(ExpTypes[12]),
            WasmEdge_ExternalType_Table);
  Name = WasmEdge_ExportTypeGetExternalName(ExpTypes[12]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "tab-ext"sv);
  EXPECT_EQ(WasmEdge_ExportTypeGetExternalType(ExpTypes[13]),
            WasmEdge_ExternalType_Memory);
  Name = WasmEdge_ExportTypeGetExternalName(ExpTypes[13]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "mem"sv);
  EXPECT_EQ(WasmEdge_ExportTypeGetExternalType(ExpTypes[14]),
            WasmEdge_ExternalType_Tag);
  Name = WasmEdge_ExportTypeGetExternalName(ExpTypes[14]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "tag-1"sv);
  EXPECT_EQ(WasmEdge_ExportTypeGetExternalType(ExpTypes[15]),
            WasmEdge_ExternalType_Tag);
  Name = WasmEdge_ExportTypeGetExternalName(ExpTypes[15]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "tag-2"sv);
  EXPECT_EQ(WasmEdge_ExportTypeGetExternalType(ExpTypes[16]),
            WasmEdge_ExternalType_Tag);
  Name = WasmEdge_ExportTypeGetExternalName(ExpTypes[16]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "tag-3"sv);
  EXPECT_EQ(WasmEdge_ExportTypeGetExternalType(ExpTypes[17]),
            WasmEdge_ExternalType_Global);
  Name = WasmEdge_ExportTypeGetExternalName(ExpTypes[17]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "glob-mut-i32"sv);
  EXPECT_EQ(WasmEdge_ExportTypeGetExternalType(ExpTypes[18]),
            WasmEdge_ExternalType_Global);
  Name = WasmEdge_ExportTypeGetExternalName(ExpTypes[18]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "glob-const-f32"sv);

  // Get the external type from an export type.
  EXPECT_EQ(WasmEdge_ExportTypeGetExternalType(nullptr),
            WasmEdge_ExternalType_Function);
  EXPECT_EQ(WasmEdge_ExportTypeGetExternalType(ExpTypes[18]),
            WasmEdge_ExternalType_Global);

  // Get the external name from an export type.
  Name = WasmEdge_ExportTypeGetExternalName(nullptr);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), ""sv);
  Name = WasmEdge_ExportTypeGetExternalName(ExpTypes[0]);
  EXPECT_EQ(std::string_view(Name.Buf, Name.Length), "func-1"sv);

  // Get the function type from an export type.
  EXPECT_EQ(WasmEdge_ExportTypeGetFunctionType(nullptr, nullptr), nullptr);
  EXPECT_EQ(WasmEdge_ExportTypeGetFunctionType(Mod, nullptr), nullptr);
  EXPECT_EQ(WasmEdge_ExportTypeGetFunctionType(nullptr, ExpTypes[4]), nullptr);
  EXPECT_EQ(WasmEdge_ExportTypeGetFunctionType(Mod, ExpTypes[15]), nullptr);
  EXPECT_NE(WasmEdge_ExportTypeGetFunctionType(Mod, ExpTypes[4]), nullptr);
  EXPECT_EQ(WasmEdge_FunctionTypeGetParametersLength(
                WasmEdge_ExportTypeGetFunctionType(Mod, ExpTypes[4])),
            2U);
  EXPECT_EQ(WasmEdge_FunctionTypeGetReturnsLength(
                WasmEdge_ExportTypeGetFunctionType(Mod, ExpTypes[4])),
            1U);

  // Get the table type from an export type.
  EXPECT_EQ(WasmEdge_ExportTypeGetTableType(nullptr, nullptr), nullptr);
  EXPECT_EQ(WasmEdge_ExportTypeGetTableType(Mod, nullptr), nullptr);
  EXPECT_EQ(WasmEdge_ExportTypeGetTableType(nullptr, ExpTypes[12]), nullptr);
  EXPECT_EQ(WasmEdge_ExportTypeGetTableType(Mod, ExpTypes[0]), nullptr);
  EXPECT_NE(WasmEdge_ExportTypeGetTableType(Mod, ExpTypes[12]), nullptr);
  EXPECT_TRUE(WasmEdge_ValTypeIsExternRef(WasmEdge_TableTypeGetRefType(
      WasmEdge_ExportTypeGetTableType(Mod, ExpTypes[12]))));
  Lim = WasmEdge_LimitCreate(10, false);
  EXPECT_TRUE(WasmEdge_LimitIsEqual(
      WasmEdge_TableTypeGetLimit(
          WasmEdge_ExportTypeGetTableType(Mod, ExpTypes[12])),
      Lim));
  WasmEdge_LimitDelete(Lim);

  // Get the memory type from an export type.
  EXPECT_EQ(WasmEdge_ExportTypeGetMemoryType(nullptr, nullptr), nullptr);
  EXPECT_EQ(WasmEdge_ExportTypeGetMemoryType(Mod, nullptr), nullptr);
  EXPECT_EQ(WasmEdge_ExportTypeGetMemoryType(nullptr, ExpTypes[13]), nullptr);
  EXPECT_EQ(WasmEdge_ExportTypeGetMemoryType(Mod, ExpTypes[0]), nullptr);
  EXPECT_NE(WasmEdge_ExportTypeGetMemoryType(Mod, ExpTypes[13]), nullptr);
  Lim = WasmEdge_LimitCreateWithMax(1, 3, false, false);
  EXPECT_TRUE(WasmEdge_LimitIsEqual(
      WasmEdge_MemoryTypeGetLimit(
          WasmEdge_ExportTypeGetMemoryType(Mod, ExpTypes[13])),
      Lim));
  WasmEdge_LimitDelete(Lim);

  // Get the tag type from an export type.
  EXPECT_EQ(WasmEdge_ExportTypeGetTagType(nullptr, nullptr), nullptr);
  EXPECT_EQ(WasmEdge_ExportTypeGetTagType(Mod, nullptr), nullptr);
  EXPECT_EQ(WasmEdge_ExportTypeGetTagType(nullptr, ExpTypes[14]), nullptr);
  EXPECT_EQ(WasmEdge_ExportTypeGetTagType(Mod, ExpTypes[0]), nullptr);
  EXPECT_NE(WasmEdge_ExportTypeGetTagType(Mod, ExpTypes[14]), nullptr);
  EXPECT_EQ(WasmEdge_TagTypeGetFunctionType(nullptr), nullptr);
  EXPECT_NE(WasmEdge_TagTypeGetFunctionType(
                WasmEdge_ExportTypeGetTagType(Mod, ExpTypes[14])),
            nullptr);
  EXPECT_EQ(
      WasmEdge_FunctionTypeGetParametersLength(WasmEdge_TagTypeGetFunctionType(
          WasmEdge_ExportTypeGetTagType(Mod, ExpTypes[14]))),
      4U);
  EXPECT_EQ(
      WasmEdge_FunctionTypeGetReturnsLength(WasmEdge_TagTypeGetFunctionType(
          WasmEdge_ExportTypeGetTagType(Mod, ExpTypes[14]))),
      0U);

  // Get the global type from an export type.
  EXPECT_EQ(WasmEdge_ExportTypeGetGlobalType(nullptr, nullptr), nullptr);
  EXPECT_EQ(WasmEdge_ExportTypeGetGlobalType(Mod, nullptr), nullptr);
  EXPECT_EQ(WasmEdge_ExportTypeGetGlobalType(nullptr, ExpTypes[18]), nullptr);
  EXPECT_EQ(WasmEdge_ExportTypeGetGlobalType(Mod, ExpTypes[0]), nullptr);
  EXPECT_NE(WasmEdge_ExportTypeGetGlobalType(Mod, ExpTypes[18]), nullptr);
  EXPECT_TRUE(WasmEdge_ValTypeIsF32(WasmEdge_GlobalTypeGetValType(
      WasmEdge_ExportTypeGetGlobalType(Mod, ExpTypes[18]))));
  EXPECT_EQ(WasmEdge_GlobalTypeGetMutability(
                WasmEdge_ExportTypeGetGlobalType(Mod, ExpTypes[18])),
            WasmEdge_Mutability_Const);

  // Test retrieving the type of a re-exported imported tag.
  WasmEdge_ASTModuleDelete(Mod);
  Mod = nullptr;
  ASSERT_TRUE(WasmEdge_ResultOK(WasmEdge_LoaderParseFromBytes(
      Loader, &Mod,
      WasmEdge_BytesWrap(
          ReexportedImportedTagWasm.data(),
          static_cast<uint32_t>(ReexportedImportedTagWasm.size())))));
  EXPECT_NE(Mod, nullptr);

  const WasmEdge_ExportTypeContext *ImportedTagExport = nullptr;
  EXPECT_EQ(WasmEdge_ASTModuleListExportsLength(Mod), 1U);
  EXPECT_EQ(WasmEdge_ASTModuleListExports(Mod, &ImportedTagExport, 1), 1U);
  ASSERT_NE(ImportedTagExport, nullptr);
  EXPECT_EQ(WasmEdge_ExportTypeGetExternalType(ImportedTagExport),
            WasmEdge_ExternalType_Tag);
  const WasmEdge_TagTypeContext *ImportedTagType =
      WasmEdge_ExportTypeGetTagType(Mod, ImportedTagExport);
  ASSERT_NE(ImportedTagType, nullptr);
  const WasmEdge_FunctionTypeContext *ImportedTagFuncType =
      WasmEdge_TagTypeGetFunctionType(ImportedTagType);
  ASSERT_NE(ImportedTagFuncType, nullptr);
  EXPECT_EQ(WasmEdge_FunctionTypeGetParametersLength(ImportedTagFuncType), 1U);
  EXPECT_EQ(WasmEdge_FunctionTypeGetReturnsLength(ImportedTagFuncType), 0U);

  // Test retrieving the types of the other re-exported imports, and of
  // exports with an index out of range, which only the validator rejects.
  // (module
  //   (type (func (param i32)))
  //   (import "m" "f" (func (type 0)))
  //   (import "m" "t" (table 1 funcref))
  //   (import "m" "mem" (memory 1))
  //   (import "m" "g" (global i64))
  //   (export "f" (func 0))
  //   (export "t" (table 0))
  //   (export "mem" (memory 0))
  //   (export "g" (global 0))
  //   (export "f9" (func 9))
  //   (export "t9" (table 9))
  //   (export "mem9" (memory 9))
  //   (export "g9" (global 9))
  //   (export "tag9" (tag 9)))
  std::array<uint8_t, 98> ReexportedImportsWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01,
      0x60, 0x01, 0x7f, 0x00, 0x02, 0x1f, 0x04, 0x01, 0x6d, 0x01, 0x66,
      0x00, 0x00, 0x01, 0x6d, 0x01, 0x74, 0x01, 0x70, 0x00, 0x01, 0x01,
      0x6d, 0x03, 0x6d, 0x65, 0x6d, 0x02, 0x00, 0x01, 0x01, 0x6d, 0x01,
      0x67, 0x03, 0x7e, 0x00, 0x07, 0x30, 0x09, 0x01, 0x66, 0x00, 0x00,
      0x01, 0x74, 0x01, 0x00, 0x03, 0x6d, 0x65, 0x6d, 0x02, 0x00, 0x01,
      0x67, 0x03, 0x00, 0x02, 0x66, 0x39, 0x00, 0x09, 0x02, 0x74, 0x39,
      0x01, 0x09, 0x04, 0x6d, 0x65, 0x6d, 0x39, 0x02, 0x09, 0x02, 0x67,
      0x39, 0x03, 0x09, 0x04, 0x74, 0x61, 0x67, 0x39, 0x04, 0x09};
  WasmEdge_ASTModuleDelete(Mod);
  Mod = nullptr;
  ASSERT_TRUE(WasmEdge_ResultOK(WasmEdge_LoaderParseFromBytes(
      Loader, &Mod,
      WasmEdge_BytesWrap(
          ReexportedImportsWasm.data(),
          static_cast<uint32_t>(ReexportedImportsWasm.size())))));
  EXPECT_NE(Mod, nullptr);
  ASSERT_EQ(WasmEdge_ASTModuleListExports(Mod, ExpTypes, 20), 9U);
  const WasmEdge_FunctionTypeContext *ImportedFuncType =
      WasmEdge_ExportTypeGetFunctionType(Mod, ExpTypes[0]);
  ASSERT_NE(ImportedFuncType, nullptr);
  EXPECT_EQ(WasmEdge_FunctionTypeGetParametersLength(ImportedFuncType), 1U);
  const WasmEdge_TableTypeContext *ImportedTableType =
      WasmEdge_ExportTypeGetTableType(Mod, ExpTypes[1]);
  ASSERT_NE(ImportedTableType, nullptr);
  EXPECT_TRUE(WasmEdge_ValTypeIsFuncRef(
      WasmEdge_TableTypeGetRefType(ImportedTableType)));
  const WasmEdge_MemoryTypeContext *ImportedMemoryType =
      WasmEdge_ExportTypeGetMemoryType(Mod, ExpTypes[2]);
  ASSERT_NE(ImportedMemoryType, nullptr);
  EXPECT_EQ(
      WasmEdge_LimitGetMin(WasmEdge_MemoryTypeGetLimit(ImportedMemoryType)),
      1U);
  const WasmEdge_GlobalTypeContext *ImportedGlobalType =
      WasmEdge_ExportTypeGetGlobalType(Mod, ExpTypes[3]);
  ASSERT_NE(ImportedGlobalType, nullptr);
  EXPECT_TRUE(
      WasmEdge_ValTypeIsI64(WasmEdge_GlobalTypeGetValType(ImportedGlobalType)));
  EXPECT_EQ(WasmEdge_ExportTypeGetFunctionType(Mod, ExpTypes[4]), nullptr);
  EXPECT_EQ(WasmEdge_ExportTypeGetTableType(Mod, ExpTypes[5]), nullptr);
  EXPECT_EQ(WasmEdge_ExportTypeGetMemoryType(Mod, ExpTypes[6]), nullptr);
  EXPECT_EQ(WasmEdge_ExportTypeGetGlobalType(Mod, ExpTypes[7]), nullptr);
  EXPECT_EQ(WasmEdge_ExportTypeGetTagType(Mod, ExpTypes[8]), nullptr);

  WasmEdge_LoaderDelete(Loader);
  WasmEdge_ASTModuleDelete(Mod);
}

#ifdef WASMEDGE_USE_LLVM
TEST(APIUnitTest, Compiler) {
  WasmEdge_ConfigureContext *Conf = WasmEdge_ConfigureCreate();
  std::ifstream OutFile;
  uint8_t Buf[4];
  uint8_t WASMMagic[] = {0x00, 0x61, 0x73, 0x6D};

  // Compiler creation and deletion
  WasmEdge_CompilerContext *Compiler = WasmEdge_CompilerCreate(nullptr);
  EXPECT_NE(Compiler, nullptr);
  WasmEdge_CompilerDelete(nullptr);
  EXPECT_TRUE(true);
  WasmEdge_CompilerDelete(Compiler);
  EXPECT_TRUE(true);
  Compiler = WasmEdge_CompilerCreate(Conf);

  // Prepare TPath.
  hexToFile(TestWasm, TPath);
  // Compile file for universal WASM output format
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_CompilerCompile(Compiler, TPath, "test_aot.wasm")));
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_CompilerCompile(
      Compiler, "../spec/testSuites/wasm-2.0/binary/binary.55.wasm",
      "success_aot.wasm")));
  // File not found
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_IllegalPath,
                         WasmEdge_CompilerCompile(Compiler, "not_exist.wasm",
                                                  "not_exist_aot.wasm")));
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_IllegalPath,
      WasmEdge_CompilerCompile(Compiler, nullptr, "not_exist_aot.wasm")));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_IllegalPath,
                         WasmEdge_CompilerCompile(Compiler, TPath, nullptr)));
  // "" must match nullptr behavior.
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_IllegalPath,
                 WasmEdge_CompilerCompile(Compiler, "", "not_exist_aot.wasm")));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_IllegalPath,
                         WasmEdge_CompilerCompile(Compiler, TPath, "")));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_IllegalPath,
                         WasmEdge_CompilerCompile(Compiler, nullptr, nullptr)));
  // Parse failed
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_UnexpectedEnd,
                         WasmEdge_CompilerCompile(
                             Compiler,
                             "../spec/testSuites/wasm-2.0/binary/binary.4.wasm",
                             "parse_error_aot.wasm")));
  WasmEdge_CompilerDelete(Compiler);
  // Both entry points check the compiler configuration before the input. A
  // missing file and empty bytes give the configuration error.
  {
    WasmEdge_ConfigureContext *AnnotConf = WasmEdge_ConfigureCreate();
    WasmEdge_ConfigureAddProposal(AnnotConf, WasmEdge_Proposal_Annotations);
    WasmEdge_CompilerContext *AnnotCompiler =
        WasmEdge_CompilerCreate(AnnotConf);
    EXPECT_TRUE(
        isErrMatch(WasmEdge_ErrCode_InvalidAOTConfigure,
                   WasmEdge_CompilerCompile(AnnotCompiler, "not_exist.wasm",
                                            "not_exist_aot.wasm")));
    EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_InvalidAOTConfigure,
                           WasmEdge_CompilerCompileFromBuffer(
                               AnnotCompiler, nullptr, 0, "empty_aot.wasm")));
    WasmEdge_CompilerDelete(AnnotCompiler);
    WasmEdge_ConfigureDelete(AnnotConf);
  }
  // Check the header of the output files.
  OutFile.open("test_aot.wasm", std::ios::binary);
  EXPECT_TRUE(OutFile.read(reinterpret_cast<char *>(Buf), 4));
  OutFile.close();
  EXPECT_TRUE(std::equal(WASMMagic, WASMMagic + 4, Buf));
  OutFile.open("success_aot.wasm", std::ios::binary);
  EXPECT_TRUE(OutFile.read(reinterpret_cast<char *>(Buf), 4));
  OutFile.close();
  EXPECT_TRUE(std::equal(WASMMagic, WASMMagic + 4, Buf));

  // Compile file for shared library output format
  WasmEdge_ConfigureCompilerSetOutputFormat(
      Conf, WasmEdge_CompilerOutputFormat_Native);
  Compiler = WasmEdge_CompilerCreate(Conf);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_CompilerCompile(
      Compiler, TPath, "test_aot" WASMEDGE_LIB_EXTENSION)));
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_CompilerCompile(
      Compiler, "../spec/testSuites/wasm-2.0/binary/binary.55.wasm",
      "success_aot" WASMEDGE_LIB_EXTENSION)));
  // Check the header of the output files.
  OutFile.open("test_aot" WASMEDGE_LIB_EXTENSION, std::ios::binary);
  EXPECT_TRUE(OutFile.read(reinterpret_cast<char *>(Buf), 4));
  OutFile.close();
  EXPECT_FALSE(std::equal(WASMMagic, WASMMagic + 4, Buf));
  OutFile.open("success_aot" WASMEDGE_LIB_EXTENSION, std::ios::binary);
  EXPECT_TRUE(OutFile.read(reinterpret_cast<char *>(Buf), 4));
  OutFile.close();
  EXPECT_FALSE(std::equal(WASMMagic, WASMMagic + 4, Buf));

  // Compile file for shared library output format from buffer
  std::error_code EC;
  auto TPathFS = WasmEdge::u8path(TPath);
  size_t FileSize = std::filesystem::file_size(TPathFS, EC);
  EXPECT_FALSE(EC);
  std::ifstream Fin(TPathFS, std::ios::in | std::ios::binary);
  EXPECT_TRUE(Fin);
  std::vector<uint8_t> Data(FileSize);
  size_t Index = 0;
  while (FileSize > 0) {
    const uint32_t BlockSize = static_cast<uint32_t>(
        std::min<size_t>(FileSize, std::numeric_limits<uint32_t>::max()));
    Fin.read(reinterpret_cast<char *>(Data.data()) + Index, BlockSize);
    const uint32_t ReadCount = static_cast<uint32_t>(Fin.gcount());
    EXPECT_TRUE(ReadCount == BlockSize);
    Index += static_cast<size_t>(BlockSize);
    FileSize -= static_cast<size_t>(BlockSize);
  }
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_CompilerCompileFromBuffer(
      Compiler, Data.data(), Data.size(), "test_aot" WASMEDGE_LIB_EXTENSION)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_IllegalPath,
                         WasmEdge_CompilerCompileFromBuffer(
                             Compiler, Data.data(), Data.size(), nullptr)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_IllegalPath,
                         WasmEdge_CompilerCompileFromBuffer(
                             Compiler, Data.data(), Data.size(), "")));
  // Check the header of the output files.
  OutFile.open("test_aot" WASMEDGE_LIB_EXTENSION, std::ios::binary);
  EXPECT_TRUE(OutFile.read(reinterpret_cast<char *>(Buf), 4));
  OutFile.close();
  EXPECT_FALSE(std::equal(WASMMagic, WASMMagic + 4, Buf));

  // Compile file for universal WASM output format repeatedly
  WasmEdge_CompilerDelete(Compiler);
  WasmEdge_ConfigureCompilerSetOptimizationLevel(
      Conf, WasmEdge_CompilerOptimizationLevel_O0);
  WasmEdge_ConfigureCompilerSetOutputFormat(Conf,
                                            WasmEdge_CompilerOutputFormat_Wasm);
  Compiler = WasmEdge_CompilerCreate(Conf);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_CompilerCompileFromBuffer(
      Compiler, FibonacciWasm.data(), FibonacciWasm.size(), "fib_aot1.wasm")));
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_CompilerCompile(Compiler, "fib_aot1.wasm", "fib_aot2.wasm")));
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_CompilerCompile(Compiler, "fib_aot2.wasm", "fib_aot3.wasm")));
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_CompilerCompile(Compiler, "fib_aot3.wasm", "fib_aot4.wasm")));
  // Test the output universal WASM
  WasmEdge_Value P[1], R[1];
  P[0] = WasmEdge_ValueGenI32(20);
  R[0] = WasmEdge_ValueGenI32(0);
  WasmEdge_String FuncName = WasmEdge_StringCreateByCString("fib");
  // Test the AOT mode of the universal WASM.
  WasmEdge_ConfigureSetRunMode(Conf, WasmEdge_RunMode_AOT);
  WasmEdge_VMContext *VM = WasmEdge_VMCreate(Conf, nullptr);
  EXPECT_NE(VM, nullptr);
  WasmEdge_VMRunWasmFromFile(VM, "fib_aot4.wasm", FuncName, P, 1, R, 1);
  WasmEdge_VMDelete(VM);
  EXPECT_EQ(WasmEdge_ValueGetI32(R[0]), 10946);
  // Test the force-interpreter mode of the universal WASM
  R[0] = WasmEdge_ValueGenI32(0);
  WasmEdge_ConfigureSetForceInterpreter(Conf, true);
  VM = WasmEdge_VMCreate(Conf, nullptr);
  EXPECT_NE(VM, nullptr);
  WasmEdge_VMRunWasmFromFile(VM, "fib_aot4.wasm", FuncName, P, 1, R, 1);
  WasmEdge_VMDelete(VM);
  EXPECT_EQ(WasmEdge_ValueGetI32(R[0]), 10946);
  WasmEdge_StringDelete(FuncName);

  WasmEdge_CompilerDelete(Compiler);
  WasmEdge_ConfigureDelete(Conf);
}

#ifdef WASMEDGE_BUILD_WAT
TEST(APIUnitTest, CompilerWat) {
  // The compiled output of WAT text must load with the configuration that
  // compiled it, also when that configuration has fewer proposals.
  struct Case {
    std::string_view Name;
    WasmEdge_Standard Std;
    std::string_view Source;
    int32_t Expected;
    bool NoRefTypes = false;
  };
  const Case Cases[] = {
      {"elem"sv, WasmEdge_Standard_WASM_1,
       "(module (table 1 funcref) (elem (i32.const 0) $f)\n"
       "  (func $f (result i32) (i32.const 7))\n"
       "  (func (export \"f\") (result i32)\n"
       "    (call_indirect (result i32) (i32.const 0))))"sv,
       7},
      {"data"sv, WasmEdge_Standard_WASM_1,
       "(module (memory 1) (data (i32.const 0) \"x\")\n"
       "  (func (export \"f\") (result i32)\n"
       "    (i32.load8_u (i32.const 0))))"sv,
       120},
      {"table-elem"sv, WasmEdge_Standard_WASM_1,
       "(module (table funcref (elem $f))\n"
       "  (func $f (result i32) (i32.const 7))\n"
       "  (func (export \"f\") (result i32)\n"
       "    (call_indirect (result i32) (i32.const 0))))"sv,
       7},
      {"table-elem-bulk-memory"sv, WasmEdge_Standard_WASM_2,
       "(module (table funcref (elem $f))\n"
       "  (func $f (result i32) (i32.const 7))\n"
       "  (func (export \"f\") (result i32)\n"
       "    (call_indirect (result i32) (i32.const 0))))"sv,
       7, true},
      {"passive-elem"sv, WasmEdge_Standard_WASM_2,
       "(module (table 1 funcref) (elem $e func $f)\n"
       "  (func $f (result i32) (i32.const 9))\n"
       "  (func (export \"f\") (result i32)\n"
       "    (table.init $e (i32.const 0) (i32.const 0) (i32.const 1))\n"
       "    (call_indirect (result i32) (i32.const 0))))"sv,
       9},
  };
  WasmEdge_String FuncName = WasmEdge_StringCreateByCString("f");
  for (const auto &C : Cases) {
    SCOPED_TRACE(C.Name);
    WasmEdge_ConfigureContext *Conf = WasmEdge_ConfigureCreate();
    WasmEdge_ConfigureSetWASMStandard(Conf, C.Std);
    if (C.NoRefTypes) {
      WasmEdge_ConfigureRemoveProposal(Conf, WasmEdge_Proposal_ReferenceTypes);
    }
    WasmEdge_ConfigureSetEnableWAT(Conf, true);
    WasmEdge_ConfigureCompilerSetOutputFormat(
        Conf, WasmEdge_CompilerOutputFormat_Wasm);
    WasmEdge_CompilerContext *Compiler = WasmEdge_CompilerCreate(Conf);
    const auto WatPath = fmt::format("compiler_wat_{}.wat"sv, C.Name);
    const auto OutPath = fmt::format("compiler_wat_{}_aot.wasm"sv, C.Name);
    const auto BufOutPath =
        fmt::format("compiler_wat_{}_buf_aot.wasm"sv, C.Name);
    {
      std::ofstream WatFile(WatPath, std::ios::binary);
      WatFile << C.Source;
    }
    EXPECT_TRUE(WasmEdge_ResultOK(
        WasmEdge_CompilerCompile(Compiler, WatPath.c_str(), OutPath.c_str())));
    EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_CompilerCompileFromBytes(
        Compiler,
        WasmEdge_BytesWrap(reinterpret_cast<const uint8_t *>(C.Source.data()),
                           static_cast<uint32_t>(C.Source.size())),
        BufOutPath.c_str())));
    WasmEdge_CompilerDelete(Compiler);

    WasmEdge_ConfigureSetEnableWAT(Conf, false);
    WasmEdge_ConfigureSetRunMode(Conf, WasmEdge_RunMode_AOT);
    for (const auto &Path : {OutPath, BufOutPath}) {
      SCOPED_TRACE(Path);
      WasmEdge_VMContext *VM = WasmEdge_VMCreate(Conf, nullptr);
      WasmEdge_Value R[1] = {WasmEdge_ValueGenI32(0)};
      EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMRunWasmFromFile(
          VM, Path.c_str(), FuncName, nullptr, 0, R, 1)));
      EXPECT_EQ(WasmEdge_ValueGetI32(R[0]), C.Expected);
      WasmEdge_VMDelete(VM);
    }
    WasmEdge_ConfigureDelete(Conf);
  }
  WasmEdge_StringDelete(FuncName);
}
#endif

// Disabled on riscv64: under qemu-riscv64-static the dlopen of the compiled
// library ignores the absolute path and cannot find it.
#ifndef __riscv
TEST(APIUnitTest, RunModes) {
  // Native libraries are rejected with MalformedMagic in Interpreter and JIT
  // modes and run in AOT mode; plain .wasm in AOT mode uses the interpreter.
  WasmEdge_ConfigureContext *Conf = WasmEdge_ConfigureCreate();
  WasmEdge_ConfigureCompilerSetOutputFormat(
      Conf, WasmEdge_CompilerOutputFormat_Native);
  WasmEdge_CompilerContext *Compiler = WasmEdge_CompilerCreate(Conf);
  EXPECT_NE(Compiler, nullptr);
  const char *SharedLibPath = "fib_runmode_aot" WASMEDGE_LIB_EXTENSION;
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_CompilerCompileFromBuffer(
      Compiler, FibonacciWasm.data(), FibonacciWasm.size(), SharedLibPath)));
  WasmEdge_CompilerDelete(Compiler);

  WasmEdge_String FuncName = WasmEdge_StringCreateByCString("fib");
  WasmEdge_Value P[1] = {WasmEdge_ValueGenI32(20)};
  WasmEdge_Value R[1] = {WasmEdge_ValueGenI32(0)};

  // Interpreter mode: native shared-library artifacts are rejected.
  WasmEdge_ConfigureSetRunMode(Conf, WasmEdge_RunMode_Interpreter);
  WasmEdge_VMContext *VM = WasmEdge_VMCreate(Conf, nullptr);
  EXPECT_NE(VM, nullptr);
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_MalformedMagic,
      WasmEdge_VMRunWasmFromFile(VM, SharedLibPath, FuncName, P, 1, R, 1)));
  WasmEdge_VMDelete(VM);

  // JIT mode: native shared-library artifacts are rejected.
  WasmEdge_ConfigureSetRunMode(Conf, WasmEdge_RunMode_JIT);
  VM = WasmEdge_VMCreate(Conf, nullptr);
  EXPECT_NE(VM, nullptr);
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_MalformedMagic,
      WasmEdge_VMRunWasmFromFile(VM, SharedLibPath, FuncName, P, 1, R, 1)));
  WasmEdge_VMDelete(VM);

  // AOT mode: keep library handle alive, run the embedded native code.
  R[0] = WasmEdge_ValueGenI32(0);
  WasmEdge_ConfigureSetRunMode(Conf, WasmEdge_RunMode_AOT);
  VM = WasmEdge_VMCreate(Conf, nullptr);
  EXPECT_NE(VM, nullptr);
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_VMRunWasmFromFile(VM, SharedLibPath, FuncName, P, 1, R, 1)));
  EXPECT_EQ(WasmEdge_ValueGetI32(R[0]), 10946);
  WasmEdge_VMDelete(VM);

  // AOT mode on a plain .wasm without an AOT section warns and falls back to
  // the interpreter.
  R[0] = WasmEdge_ValueGenI32(0);
  VM = WasmEdge_VMCreate(Conf, nullptr);
  EXPECT_NE(VM, nullptr);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMRunWasmFromBytes(
      VM,
      WasmEdge_BytesWrap(FibonacciWasm.data(),
                         static_cast<uint32_t>(FibonacciWasm.size())),
      FuncName, P, 1, R, 1)));
  EXPECT_EQ(WasmEdge_ValueGetI32(R[0]), 10946);
  WasmEdge_VMDelete(VM);

  WasmEdge_StringDelete(FuncName);
  WasmEdge_ConfigureDelete(Conf);
}
#endif // !__riscv
#endif // WASMEDGE_USE_LLVM

TEST(APIUnitTest, Loader) {
  WasmEdge_ConfigureContext *Conf = WasmEdge_ConfigureCreate();
  WasmEdge_ASTModuleContext *Mod = nullptr;
  WasmEdge_ASTModuleContext **ModPtr = &Mod;

  // Loader creation and deletion
  WasmEdge_LoaderContext *Loader = WasmEdge_LoaderCreate(nullptr);
  EXPECT_NE(Loader, nullptr);
  WasmEdge_LoaderDelete(nullptr);
  EXPECT_TRUE(true);
  WasmEdge_LoaderDelete(Loader);
  EXPECT_TRUE(true);
  Loader = WasmEdge_LoaderCreate(Conf);

  // Prepare TPath.
  hexToFile(TestWasm, TPath);
  // Parse from a file.
  Mod = nullptr;
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_LoaderParseFromFile(Loader, ModPtr, TPath)));
  EXPECT_NE(Mod, nullptr);
  WasmEdge_ASTModuleDelete(Mod);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                         WasmEdge_LoaderParseFromFile(nullptr, ModPtr, TPath)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                         WasmEdge_LoaderParseFromFile(Loader, nullptr, TPath)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_IllegalPath,
                         WasmEdge_LoaderParseFromFile(Loader, ModPtr, "file")));
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_IllegalPath,
                 WasmEdge_LoaderParseFromFile(Loader, ModPtr, nullptr)));
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                 WasmEdge_LoaderParseFromFile(nullptr, nullptr, TPath)));

  // Parse from buffer
  std::vector<uint8_t> Buf;
  EXPECT_TRUE(readToVector(TPath, Buf));
  Mod = nullptr;
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_LoaderParseFromBuffer(
      Loader, ModPtr, Buf.data(), static_cast<uint32_t>(Buf.size()))));
  EXPECT_NE(Mod, nullptr);
  WasmEdge_ASTModuleDelete(Mod);
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_WrongVMWorkflow,
      WasmEdge_LoaderParseFromBuffer(nullptr, ModPtr, Buf.data(),
                                     static_cast<uint32_t>(Buf.size()))));
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_WrongVMWorkflow,
      WasmEdge_LoaderParseFromBuffer(Loader, nullptr, Buf.data(),
                                     static_cast<uint32_t>(Buf.size()))));
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_UnexpectedEnd,
                 WasmEdge_LoaderParseFromBuffer(Loader, ModPtr, nullptr, 0)));
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_WrongVMWorkflow,
      WasmEdge_LoaderParseFromBuffer(nullptr, nullptr, Buf.data(),
                                     static_cast<uint32_t>(Buf.size()))));
#ifdef WASMEDGE_USE_LLVM
  // Failed case to parse from buffer with AOT compiled WASM
  EXPECT_TRUE(readToVector("test_aot" WASMEDGE_LIB_EXTENSION, Buf));
  Mod = nullptr;
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_MalformedMagic,
      WasmEdge_LoaderParseFromBuffer(Loader, ModPtr, Buf.data(),
                                     static_cast<uint32_t>(Buf.size()))));
#endif

  // Serialize the AST module and parse the result
  Mod = nullptr;
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_LoaderParseFromFile(Loader, ModPtr, TPath)));
  WasmEdge_Bytes Serialized = WasmEdge_BytesWrap(nullptr, 0);
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_LoaderSerializeASTModule(Loader, Mod, &Serialized)));
  EXPECT_GT(Serialized.Length, 0U);
  WasmEdge_ASTModuleContext *Reloaded = nullptr;
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_LoaderParseFromBuffer(
      Loader, &Reloaded, Serialized.Buf, Serialized.Length)));
  EXPECT_EQ(WasmEdge_ASTModuleListImportsLength(Reloaded),
            WasmEdge_ASTModuleListImportsLength(Mod));
  EXPECT_EQ(WasmEdge_ASTModuleListExportsLength(Reloaded),
            WasmEdge_ASTModuleListExportsLength(Mod));
  WasmEdge_ASTModuleDelete(Reloaded);
  WasmEdge_BytesDelete(Serialized);
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                 WasmEdge_LoaderSerializeASTModule(nullptr, Mod, &Serialized)));
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_WrongVMWorkflow,
      WasmEdge_LoaderSerializeASTModule(Loader, nullptr, &Serialized)));
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                 WasmEdge_LoaderSerializeASTModule(Loader, Mod, nullptr)));
  WasmEdge_ASTModuleDelete(Mod);

  // AST module deletion
  WasmEdge_ASTModuleDelete(nullptr);
  EXPECT_TRUE(true);

  WasmEdge_LoaderDelete(Loader);
  WasmEdge_ConfigureDelete(Conf);
}

TEST(APIUnitTest, Validator) {
  WasmEdge_ConfigureContext *Conf = WasmEdge_ConfigureCreate();

  // Validator creation and deletion
  WasmEdge_ValidatorContext *Validator = WasmEdge_ValidatorCreate(nullptr);
  EXPECT_NE(Validator, nullptr);
  WasmEdge_ValidatorDelete(nullptr);
  EXPECT_TRUE(true);
  WasmEdge_ValidatorDelete(Validator);
  EXPECT_TRUE(true);
  Validator = WasmEdge_ValidatorCreate(Conf);

  // Prepare TPath.
  hexToFile(TestWasm, TPath);
  // Load and parse file
  WasmEdge_LoaderContext *Loader = WasmEdge_LoaderCreate(Conf);
  WasmEdge_ASTModuleContext *Mod = nullptr;
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_LoaderParseFromFile(Loader, &Mod, TPath)));
  WasmEdge_LoaderDelete(Loader);
  EXPECT_NE(Mod, nullptr);

  // Validation
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_ValidatorValidate(Validator, Mod)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                         WasmEdge_ValidatorValidate(nullptr, Mod)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                         WasmEdge_ValidatorValidate(Validator, nullptr)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                         WasmEdge_ValidatorValidate(nullptr, nullptr)));

  WasmEdge_ASTModuleDelete(Mod);
  WasmEdge_ValidatorDelete(Validator);
  WasmEdge_ConfigureDelete(Conf);
}

TEST(APIUnitTest, ExecutorWithStatistics) {
  // Create contexts
  WasmEdge_ConfigureContext *Conf = WasmEdge_ConfigureCreate();
  WasmEdge_StoreContext *Store = WasmEdge_StoreCreate();

  // Enable Statistics
  WasmEdge_ConfigureStatisticsSetInstructionCounting(Conf, true);
  WasmEdge_ConfigureStatisticsSetCostMeasuring(Conf, true);
  WasmEdge_ConfigureStatisticsSetTimeMeasuring(Conf, true);

  // Prepare TPath.
  hexToFile(TestWasm, TPath);
  // Load and validate file
  WasmEdge_LoaderContext *Loader = WasmEdge_LoaderCreate(Conf);
  WasmEdge_ASTModuleContext *Mod = nullptr;
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_LoaderParseFromFile(Loader, &Mod, TPath)));
  WasmEdge_LoaderDelete(Loader);
  EXPECT_NE(Mod, nullptr);
  WasmEdge_ValidatorContext *Validator = WasmEdge_ValidatorCreate(Conf);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_ValidatorValidate(Validator, Mod)));
  WasmEdge_ValidatorDelete(Validator);

  // Statistics creation and deletion
  WasmEdge_StatisticsContext *Stat = WasmEdge_StatisticsCreate();
  EXPECT_NE(Stat, nullptr);
  WasmEdge_StatisticsDelete(Stat);
  EXPECT_TRUE(true);
  WasmEdge_StatisticsDelete(nullptr);
  EXPECT_TRUE(true);
  Stat = WasmEdge_StatisticsCreate();
  EXPECT_NE(Stat, nullptr);

  // Statistics set cost table
  std::vector<uint64_t> CostTable(512, 20ULL);
  WasmEdge_StatisticsSetCostTable(nullptr, &CostTable[0], 512);
  EXPECT_TRUE(true);
  WasmEdge_StatisticsSetCostTable(Stat, nullptr, 0);
  EXPECT_TRUE(true);
  WasmEdge_StatisticsSetCostTable(Stat, &CostTable[0], 512);
  EXPECT_TRUE(true);

  // Statistics set cost limit
  WasmEdge_StatisticsSetCostLimit(Stat, 100000000000000ULL);
  EXPECT_TRUE(true);
  WasmEdge_StatisticsSetCostLimit(nullptr, 1ULL);
  EXPECT_TRUE(true);

  // Executor creation and deletion
  WasmEdge_ExecutorContext *ExecCxt = WasmEdge_ExecutorCreate(nullptr, nullptr);
  EXPECT_NE(ExecCxt, nullptr);
  WasmEdge_ExecutorDelete(ExecCxt);
  EXPECT_TRUE(true);
  ExecCxt = WasmEdge_ExecutorCreate(Conf, nullptr);
  EXPECT_NE(ExecCxt, nullptr);
  WasmEdge_ExecutorDelete(ExecCxt);
  EXPECT_TRUE(true);
  ExecCxt = WasmEdge_ExecutorCreate(nullptr, Stat);
  EXPECT_NE(ExecCxt, nullptr);
  WasmEdge_ExecutorDelete(ExecCxt);
  EXPECT_TRUE(true);
  ExecCxt = WasmEdge_ExecutorCreate(Conf, Stat);
  EXPECT_NE(ExecCxt, nullptr);
  WasmEdge_ExecutorDelete(nullptr);
  EXPECT_TRUE(true);

  // Register module instance
  WasmEdge_ModuleInstanceContext *HostMod = createExternModule("extern");
  EXPECT_NE(HostMod, nullptr);
  WasmEdge_ModuleInstanceContext *HostModWrap =
      createExternModule("extern-wrap", true);
  EXPECT_NE(HostModWrap, nullptr);
  WasmEdge_ModuleInstanceContext *HostMod2 = createExternModule("extern");
  EXPECT_NE(HostMod2, nullptr);
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                 WasmEdge_ExecutorRegisterImport(nullptr, Store, HostMod)));
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                 WasmEdge_ExecutorRegisterImport(ExecCxt, nullptr, HostMod)));
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                 WasmEdge_ExecutorRegisterImport(ExecCxt, Store, nullptr)));
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_ExecutorRegisterImport(ExecCxt, Store, HostMod)));
  // Name conflict
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_ModuleNameConflict,
                 WasmEdge_ExecutorRegisterImport(ExecCxt, Store, HostMod2)));
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_ExecutorRegisterImport(ExecCxt, Store, HostModWrap)));
  WasmEdge_ModuleInstanceDelete(HostMod2);

  // Register module instance with alias name
  WasmEdge_ModuleInstanceContext *HostModAlias =
      createExternModule("extern-alias");
  EXPECT_NE(HostModAlias, nullptr);
  WasmEdge_String AliasName = WasmEdge_StringCreateByCString("alias-name");
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                         WasmEdge_ExecutorRegisterImportWithAlias(
                             nullptr, Store, HostModAlias, AliasName)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                         WasmEdge_ExecutorRegisterImportWithAlias(
                             ExecCxt, nullptr, HostModAlias, AliasName)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                         WasmEdge_ExecutorRegisterImportWithAlias(
                             ExecCxt, Store, nullptr, AliasName)));
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_ExecutorRegisterImportWithAlias(
      ExecCxt, Store, HostModAlias, AliasName)));
  // The module should be findable by alias name
  EXPECT_NE(WasmEdge_StoreFindModule(Store, AliasName), nullptr);
  // Name conflict with alias name
  WasmEdge_String AliasName2 = WasmEdge_StringCreateByCString("alias-name");
  WasmEdge_ModuleInstanceContext *HostModAlias2 =
      createExternModule("extern-alias2");
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_ModuleNameConflict,
                         WasmEdge_ExecutorRegisterImportWithAlias(
                             ExecCxt, Store, HostModAlias2, AliasName2)));
  WasmEdge_StringDelete(AliasName);
  WasmEdge_StringDelete(AliasName2);

  // Register wasm module
  WasmEdge_String ModName = WasmEdge_StringCreateByCString("module");
  WasmEdge_String ModName2 = WasmEdge_StringCreateByCString("extern");
  WasmEdge_ModuleInstanceContext *ModRegCxt = nullptr;
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_WrongVMWorkflow,
      WasmEdge_ExecutorRegister(nullptr, &ModRegCxt, Store, Mod, ModName)));
  EXPECT_EQ(ModRegCxt, nullptr);
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_WrongVMWorkflow,
      WasmEdge_ExecutorRegister(ExecCxt, nullptr, Store, Mod, ModName)));
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_WrongVMWorkflow,
      WasmEdge_ExecutorRegister(ExecCxt, &ModRegCxt, nullptr, Mod, ModName)));
  EXPECT_EQ(ModRegCxt, nullptr);
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_WrongVMWorkflow,
      WasmEdge_ExecutorRegister(ExecCxt, &ModRegCxt, Store, nullptr, ModName)));
  EXPECT_EQ(ModRegCxt, nullptr);
  // Name conflict
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_ModuleNameConflict,
      WasmEdge_ExecutorRegister(ExecCxt, &ModRegCxt, Store, Mod, ModName2)));
  EXPECT_EQ(ModRegCxt, nullptr);
  // Hasn't validated yet
  WasmEdge_LoaderContext *LoaderNotValid = WasmEdge_LoaderCreate(Conf);
  WasmEdge_ASTModuleContext *ModNotValid = nullptr;
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_LoaderParseFromFile(LoaderNotValid, &ModNotValid, TPath)));
  WasmEdge_LoaderDelete(LoaderNotValid);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_NotValidated,
                         WasmEdge_ExecutorRegister(ExecCxt, &ModRegCxt, Store,
                                                   ModNotValid, ModName)));
  EXPECT_EQ(ModRegCxt, nullptr);
  WasmEdge_ASTModuleDelete(ModNotValid);
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_ExecutorRegister(ExecCxt, &ModRegCxt, Store, Mod, ModName)));
  EXPECT_NE(ModRegCxt, nullptr);
  WasmEdge_StringDelete(ModName);
  WasmEdge_StringDelete(ModName2);

  // Instantiate wasm module
  WasmEdge_ModuleInstanceContext *ModCxt = nullptr;
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                 WasmEdge_ExecutorInstantiate(nullptr, &ModCxt, Store, Mod)));
  EXPECT_EQ(ModCxt, nullptr);
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                 WasmEdge_ExecutorInstantiate(ExecCxt, nullptr, Store, Mod)));
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                 WasmEdge_ExecutorInstantiate(ExecCxt, &ModCxt, nullptr, Mod)));
  EXPECT_EQ(ModCxt, nullptr);
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_WrongVMWorkflow,
      WasmEdge_ExecutorInstantiate(ExecCxt, &ModCxt, Store, nullptr)));
  EXPECT_EQ(ModCxt, nullptr);
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_ExecutorInstantiate(ExecCxt, &ModCxt, Store, Mod)));
  EXPECT_NE(ModCxt, nullptr);
  WasmEdge_ASTModuleDelete(Mod);

  // Invoke functions
  WasmEdge_String FuncName = WasmEdge_StringCreateByCString("func-mul-2");
  WasmEdge_FunctionInstanceContext *FuncCxt =
      WasmEdge_ModuleInstanceFindFunction(ModCxt, FuncName);
  EXPECT_NE(FuncCxt, nullptr);
  WasmEdge_StringDelete(FuncName);
  WasmEdge_Value P[2], R[2];
  P[0] = WasmEdge_ValueGenI32(123);
  P[1] = WasmEdge_ValueGenI32(456);
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_ExecutorInvoke(ExecCxt, FuncCxt, P, 2, R, 2)));
  EXPECT_EQ(246, WasmEdge_ValueGetI32(R[0]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
  EXPECT_EQ(912, WasmEdge_ValueGetI32(R[1]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[1].Type));
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                 WasmEdge_ExecutorInvoke(nullptr, FuncCxt, P, 2, R, 2)));
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                 WasmEdge_ExecutorInvoke(ExecCxt, nullptr, P, 2, R, 2)));
  // Function type mismatch
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                 WasmEdge_ExecutorInvoke(ExecCxt, FuncCxt, P, 1, R, 2)));
  // Function type mismatch
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                 WasmEdge_ExecutorInvoke(ExecCxt, FuncCxt, nullptr, 0, R, 2)));
  // Function type mismatch
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                 WasmEdge_ExecutorInvoke(ExecCxt, FuncCxt, nullptr, 2, R, 2)));
  // Function type mismatch
  P[0] = WasmEdge_ValueGenI64(123);
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                 WasmEdge_ExecutorInvoke(ExecCxt, FuncCxt, P, 2, R, 2)));
  // Function type mismatch with an unknown value type
  P[0] = WasmEdge_Value{};
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                 WasmEdge_ExecutorInvoke(ExecCxt, FuncCxt, P, 2, R, 2)));
  P[0] = WasmEdge_ValueGenI32(123);
  // Discard result.
  R[0] = WasmEdge_ValueGenI32(0);
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_ExecutorInvoke(ExecCxt, FuncCxt, P, 2, R, 1)));
  EXPECT_EQ(246, WasmEdge_ValueGetI32(R[0]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
  // Discard result.
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_ExecutorInvoke(ExecCxt, FuncCxt, P, 2, nullptr, 0)));
  // Discard result.
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_ExecutorInvoke(ExecCxt, FuncCxt, P, 2, nullptr, 1)));

  // Invoke functions call to host functions
  // Get table and set external reference
  uint32_t TestValue;
  WasmEdge_String TabName = WasmEdge_StringCreateByCString("tab-ext");
  WasmEdge_TableInstanceContext *TabCxt =
      WasmEdge_ModuleInstanceFindTable(ModCxt, TabName);
  EXPECT_NE(TabCxt, nullptr);
  WasmEdge_StringDelete(TabName);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_TableInstanceSetData(
      TabCxt, WasmEdge_ValueGenExternRef(&TestValue), 0)));
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_TableInstanceSetData(
      TabCxt, WasmEdge_ValueGenExternRef(&TestValue), 1)));
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_TableInstanceSetData(
      TabCxt, WasmEdge_ValueGenExternRef(&TestValue), 2)));
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_TableInstanceSetData(
      TabCxt, WasmEdge_ValueGenExternRef(&TestValue), 3)));
  // Call add: (777) + (223)
  FuncName = WasmEdge_StringCreateByCString("func-host-add");
  FuncCxt = WasmEdge_ModuleInstanceFindFunction(ModCxt, FuncName);
  EXPECT_NE(FuncCxt, nullptr);
  WasmEdge_StringDelete(FuncName);
  P[0] = WasmEdge_ValueGenI32(223);
  TestValue = 777;
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_ExecutorInvoke(ExecCxt, FuncCxt, P, 1, R, 1)));
  EXPECT_EQ(1000, WasmEdge_ValueGetI32(R[0]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));

  // The "extern" host module is now finalized (a host function was invoked), so
  // adding to it fails with WrongVMWorkflow and the caller keeps ownership.
  {
    WasmEdge_String FinName = WasmEdge_StringCreateByCString("func-finalized");
    WasmEdge_ValType FinParam[2] = {WasmEdge_ValTypeGenExternRef(),
                                    WasmEdge_ValTypeGenI32()},
                     FinResult[1] = {WasmEdge_ValTypeGenI32()};
    WasmEdge_FunctionTypeContext *FinFType =
        WasmEdge_FunctionTypeCreate(FinParam, 2, FinResult, 1);
    WasmEdge_FunctionInstanceContext *FinFunc =
        WasmEdge_FunctionInstanceCreate(FinFType, externAdd, nullptr, 0);
    EXPECT_TRUE(isErrMatch(
        WasmEdge_ErrCode_WrongVMWorkflow,
        WasmEdge_ModuleInstanceAddFunction(HostMod, FinName, FinFunc)));
    // Add failed: the caller still owns FinFunc and must destroy it.
    WasmEdge_FunctionInstanceDelete(FinFunc);
    WasmEdge_FunctionTypeDelete(FinFType);
    WasmEdge_StringDelete(FinName);
  }

  // Call sub: (123) - (456)
  FuncName = WasmEdge_StringCreateByCString("func-host-sub");
  FuncCxt = WasmEdge_ModuleInstanceFindFunction(ModCxt, FuncName);
  EXPECT_NE(FuncCxt, nullptr);
  WasmEdge_StringDelete(FuncName);
  P[0] = WasmEdge_ValueGenI32(456);
  TestValue = 123;
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_ExecutorInvoke(ExecCxt, FuncCxt, P, 1, R, 1)));
  EXPECT_EQ(-333, WasmEdge_ValueGetI32(R[0]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
  // Call mul: (-30) * (-66)
  FuncName = WasmEdge_StringCreateByCString("func-host-mul");
  FuncCxt = WasmEdge_ModuleInstanceFindFunction(ModCxt, FuncName);
  EXPECT_NE(FuncCxt, nullptr);
  WasmEdge_StringDelete(FuncName);
  P[0] = WasmEdge_ValueGenI32(-66);
  TestValue = static_cast<uint32_t>(-30);
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_ExecutorInvoke(ExecCxt, FuncCxt, P, 1, R, 1)));
  EXPECT_EQ(1980, WasmEdge_ValueGetI32(R[0]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
  // Call div: (-9999) / (1234)
  FuncName = WasmEdge_StringCreateByCString("func-host-div");
  FuncCxt = WasmEdge_ModuleInstanceFindFunction(ModCxt, FuncName);
  EXPECT_NE(FuncCxt, nullptr);
  WasmEdge_StringDelete(FuncName);
  P[0] = WasmEdge_ValueGenI32(1234);
  TestValue = static_cast<uint32_t>(-9999);
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_ExecutorInvoke(ExecCxt, FuncCxt, P, 1, R, 1)));
  EXPECT_EQ(-8, WasmEdge_ValueGetI32(R[0]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));

  // Invoke functions of registered module
  FuncName = WasmEdge_StringCreateByCString("func-add");
  FuncCxt = WasmEdge_ModuleInstanceFindFunction(HostMod, FuncName);
  EXPECT_NE(FuncCxt, nullptr);
  WasmEdge_StringDelete(FuncName);
  TestValue = 5000;
  P[0] = WasmEdge_ValueGenExternRef(&TestValue);
  P[1] = WasmEdge_ValueGenI32(1500);
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_ExecutorInvoke(ExecCxt, FuncCxt, P, 2, R, 1)));
  EXPECT_EQ(6500, WasmEdge_ValueGetI32(R[0]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));

  // Invoke host function to terminate or fail execution
  FuncName = WasmEdge_StringCreateByCString("func-term");
  FuncCxt = WasmEdge_ModuleInstanceFindFunction(HostMod, FuncName);
  EXPECT_NE(FuncCxt, nullptr);
  WasmEdge_StringDelete(FuncName);
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_ExecutorInvoke(ExecCxt, FuncCxt, nullptr, 0, R, 1)));
  FuncName = WasmEdge_StringCreateByCString("func-fail");
  FuncCxt = WasmEdge_ModuleInstanceFindFunction(HostMod, FuncName);
  EXPECT_NE(FuncCxt, nullptr);
  WasmEdge_StringDelete(FuncName);
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCategory_UserLevelError, 0x5678U,
                 WasmEdge_ExecutorInvoke(ExecCxt, FuncCxt, nullptr, 0, R, 1)));

  // Invoke host function with binding to functions
  FuncName = WasmEdge_StringCreateByCString("func-sub");
  FuncCxt = WasmEdge_ModuleInstanceFindFunction(HostModWrap, FuncName);
  EXPECT_NE(FuncCxt, nullptr);
  WasmEdge_StringDelete(FuncName);
  TestValue = 1234;
  P[0] = WasmEdge_ValueGenExternRef(&TestValue);
  P[1] = WasmEdge_ValueGenI32(1500);
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_ExecutorInvoke(ExecCxt, FuncCxt, P, 2, R, 1)));
  EXPECT_EQ(-266, WasmEdge_ValueGetI32(R[0]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
  FuncName = WasmEdge_StringCreateByCString("func-term");
  FuncCxt = WasmEdge_ModuleInstanceFindFunction(HostModWrap, FuncName);
  EXPECT_NE(FuncCxt, nullptr);
  WasmEdge_StringDelete(FuncName);
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_ExecutorInvoke(ExecCxt, FuncCxt, nullptr, 0, R, 1)));
  FuncName = WasmEdge_StringCreateByCString("func-fail");
  FuncCxt = WasmEdge_ModuleInstanceFindFunction(HostModWrap, FuncName);
  EXPECT_NE(FuncCxt, nullptr);
  WasmEdge_StringDelete(FuncName);
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCategory_UserLevelError, 0x5678U,
                 WasmEdge_ExecutorInvoke(ExecCxt, FuncCxt, nullptr, 0, R, 1)));

  // Invoke independent host functions
  // host function "func-add": {externref, i32} -> {i32}
  WasmEdge_ValType Result[1] = {WasmEdge_ValTypeGenI32()};
  WasmEdge_FunctionTypeContext *FuncType =
      WasmEdge_FunctionTypeCreate(nullptr, 0, Result, 1);
  FuncCxt = WasmEdge_FunctionInstanceCreate(FuncType, externTerm, nullptr, 0);
  WasmEdge_FunctionTypeDelete(FuncType);
  EXPECT_NE(FuncCxt, nullptr);
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_ExecutorInvoke(ExecCxt, FuncCxt, nullptr, 0, R, 1)));
  WasmEdge_FunctionInstanceDelete(FuncCxt);
  EXPECT_TRUE(true);

  // Statistics get instruction count
  EXPECT_GT(WasmEdge_StatisticsGetInstrCount(Stat), 0ULL);
  EXPECT_EQ(WasmEdge_StatisticsGetInstrCount(nullptr), 0ULL);

  // Statistics get instruction per second
  EXPECT_GT(WasmEdge_StatisticsGetInstrPerSecond(Stat), 0.0);
  EXPECT_EQ(WasmEdge_StatisticsGetInstrPerSecond(nullptr), 0.0);

  // Statistics get total cost
  EXPECT_GT(WasmEdge_StatisticsGetTotalCost(Stat), 0ULL);
  EXPECT_EQ(WasmEdge_StatisticsGetTotalCost(nullptr), 0ULL);

  // Statistics clear
  WasmEdge_StatisticsClear(Stat);
  EXPECT_TRUE(true);
  WasmEdge_StatisticsClear(nullptr);
  EXPECT_TRUE(true);

  WasmEdge_ConfigureDelete(Conf);
  WasmEdge_ExecutorDelete(ExecCxt);
  WasmEdge_StoreDelete(Store);
  WasmEdge_StatisticsDelete(Stat);
  WasmEdge_ModuleInstanceDelete(ModCxt);
  WasmEdge_ModuleInstanceDelete(ModRegCxt);
  WasmEdge_ModuleInstanceDelete(HostMod);
  WasmEdge_ModuleInstanceDelete(HostModWrap);
  WasmEdge_ModuleInstanceDelete(HostModAlias);
  WasmEdge_ModuleInstanceDelete(HostModAlias2);
}

TEST(APIUnitTest, HostFunctionCall) {
  // Test a host function that a module calls.
  //
  //   1.  The calling frame gives the executor, the module, and its memories.
  //   2.  The registered hooks run before and after the host function.

  // (module
  //   (import "host" "probe" (func))
  //   (memory (export "mem") 1)
  //   (func (export "run")
  //     (call 0)))
  std::array<uint8_t, 62> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01,
      0x60, 0x00, 0x00, 0x02, 0x0e, 0x01, 0x04, 0x68, 0x6f, 0x73, 0x74,
      0x05, 0x70, 0x72, 0x6f, 0x62, 0x65, 0x00, 0x00, 0x03, 0x02, 0x01,
      0x00, 0x05, 0x03, 0x01, 0x00, 0x01, 0x07, 0x0d, 0x02, 0x03, 0x6d,
      0x65, 0x6d, 0x02, 0x00, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x01, 0x0a,
      0x06, 0x01, 0x04, 0x00, 0x10, 0x00, 0x0b};

  struct ProbeData {
    WasmEdge_ExecutorContext *Executor = nullptr;
    const WasmEdge_ModuleInstanceContext *Module = nullptr;
    WasmEdge_MemoryInstanceContext *Memory0 = nullptr;
    WasmEdge_MemoryInstanceContext *Memory1 = nullptr;
    std::string Order;
  } Seen;
  auto Probe = [](void *Data, const WasmEdge_CallingFrameContext *Frame,
                  const WasmEdge_Value *, WasmEdge_Value *) -> WasmEdge_Result {
    auto *Out = static_cast<ProbeData *>(Data);
    Out->Executor = WasmEdge_CallingFrameGetExecutor(Frame);
    Out->Module = WasmEdge_CallingFrameGetModuleInstance(Frame);
    Out->Memory0 = WasmEdge_CallingFrameGetMemoryInstance(Frame, 0);
    Out->Memory1 = WasmEdge_CallingFrameGetMemoryInstance(Frame, 1);
    Out->Order += 'H';
    return WasmEdge_Result_Success;
  };

  WasmEdge_VMContext *VM = WasmEdge_VMCreate(nullptr, nullptr);
  WasmEdge_String Name = WasmEdge_StringCreateByCString("host");
  WasmEdge_ModuleInstanceContext *HostMod = WasmEdge_ModuleInstanceCreate(Name);
  WasmEdge_StringDelete(Name);
  WasmEdge_FunctionTypeContext *FType =
      WasmEdge_FunctionTypeCreate(nullptr, 0, nullptr, 0);
  WasmEdge_FunctionInstanceContext *Func =
      WasmEdge_FunctionInstanceCreate(FType, Probe, &Seen, 0);
  WasmEdge_FunctionTypeDelete(FType);
  Name = WasmEdge_StringCreateByCString("probe");
  WasmEdge_ModuleInstanceAddFunction(HostMod, Name, Func);
  WasmEdge_StringDelete(Name);
  ASSERT_TRUE(
      WasmEdge_ResultOK(WasmEdge_VMRegisterModuleFromImport(VM, HostMod)));
  ASSERT_TRUE(WasmEdge_ResultOK(WasmEdge_VMLoadWasmFromBytes(
      VM,
      WasmEdge_BytesWrap(Wasm.data(), static_cast<uint32_t>(Wasm.size())))));
  ASSERT_TRUE(WasmEdge_ResultOK(WasmEdge_VMValidate(VM)));
  ASSERT_TRUE(WasmEdge_ResultOK(WasmEdge_VMInstantiate(VM)));
  const WasmEdge_ModuleInstanceContext *ModCxt = WasmEdge_VMGetActiveModule(VM);
  WasmEdge_ExecutorContext *Executor = WasmEdge_VMGetExecutorContext(VM);
  WasmEdge_String RunName = WasmEdge_StringCreateByCString("run");

  // The calling frame gives the executor, the module, and its memories.
  ASSERT_TRUE(WasmEdge_ResultOK(
      WasmEdge_VMExecute(VM, RunName, nullptr, 0, nullptr, 0)));
  EXPECT_EQ(Seen.Executor, Executor);
  EXPECT_EQ(Seen.Module, ModCxt);
  Name = WasmEdge_StringCreateByCString("mem");
  EXPECT_NE(Seen.Memory0, nullptr);
  EXPECT_EQ(Seen.Memory0, WasmEdge_ModuleInstanceFindMemory(ModCxt, Name));
  WasmEdge_StringDelete(Name);
  EXPECT_EQ(Seen.Memory1, nullptr);
  EXPECT_EQ(WasmEdge_CallingFrameGetExecutor(nullptr), nullptr);
  EXPECT_EQ(WasmEdge_CallingFrameGetModuleInstance(nullptr), nullptr);
  EXPECT_EQ(WasmEdge_CallingFrameGetMemoryInstance(nullptr, 0), nullptr);

  // The registered hooks run before and after the host function.
  auto Before = [](void *Data) { *static_cast<std::string *>(Data) += '<'; };
  auto After = [](void *Data) { *static_cast<std::string *>(Data) += '>'; };
  WasmEdge_ExecutorExperimentalRegisterPreHostFunction(nullptr, &Seen.Order,
                                                       Before);
  WasmEdge_ExecutorExperimentalRegisterPostHostFunction(nullptr, &Seen.Order,
                                                        After);
  WasmEdge_ExecutorExperimentalRegisterPreHostFunction(Executor, &Seen.Order,
                                                       Before);
  WasmEdge_ExecutorExperimentalRegisterPostHostFunction(Executor, &Seen.Order,
                                                        After);
  Seen.Order.clear();
  ASSERT_TRUE(WasmEdge_ResultOK(
      WasmEdge_VMExecute(VM, RunName, nullptr, 0, nullptr, 0)));
  EXPECT_EQ(Seen.Order, "<H>");

  WasmEdge_StringDelete(RunName);
  WasmEdge_VMDelete(VM);
  WasmEdge_ModuleInstanceDelete(HostMod);
}

TEST(APIUnitTest, Store) {
  // Create contexts
  WasmEdge_ConfigureContext *Conf = WasmEdge_ConfigureCreate();
  WasmEdge_StoreContext *Store = WasmEdge_StoreCreate();
  WasmEdge_String Names[15], ErrName, ModName[3];
  ModName[0] = WasmEdge_StringCreateByCString("module");
  ModName[1] = WasmEdge_StringCreateByCString("extern");
  ModName[2] = WasmEdge_StringCreateByCString("no-such-module");
  ErrName = WasmEdge_StringCreateByCString("invalid-instance-name");

  // Store list module before instantiation
  EXPECT_EQ(WasmEdge_StoreListModuleLength(nullptr), 0U);
  EXPECT_EQ(WasmEdge_StoreListModuleLength(Store), 0U);
  EXPECT_EQ(WasmEdge_StoreListModule(nullptr, Names, 15), 0U);
  EXPECT_EQ(WasmEdge_StoreListModule(Store, nullptr, 15), 0U);
  EXPECT_EQ(WasmEdge_StoreListModule(Store, Names, 15), 0U);

  // Prepare TPath.
  hexToFile(TestWasm, TPath);
  // Register host module and instantiate wasm module
  WasmEdge_ModuleInstanceContext *HostMod = createExternModule("extern");
  EXPECT_NE(HostMod, nullptr);
  WasmEdge_ExecutorContext *ExecCxt = WasmEdge_ExecutorCreate(Conf, nullptr);
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_ExecutorRegisterImport(ExecCxt, Store, HostMod)));
  WasmEdge_LoaderContext *Loader = WasmEdge_LoaderCreate(Conf);
  WasmEdge_ASTModuleContext *Mod = nullptr;
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_LoaderParseFromFile(Loader, &Mod, TPath)));
  WasmEdge_LoaderDelete(Loader);
  EXPECT_NE(Mod, nullptr);
  WasmEdge_ValidatorContext *Validator = WasmEdge_ValidatorCreate(Conf);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_ValidatorValidate(Validator, Mod)));
  WasmEdge_ValidatorDelete(Validator);
  WasmEdge_ModuleInstanceContext *ModRegCxt = nullptr;
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_ExecutorRegister(ExecCxt, &ModRegCxt, Store, Mod, ModName[0])));
  EXPECT_NE(ModRegCxt, nullptr);
  WasmEdge_ModuleInstanceContext *ModCxt = nullptr;
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_ExecutorInstantiate(ExecCxt, &ModCxt, Store, Mod)));
  EXPECT_NE(ModCxt, nullptr);
  WasmEdge_ExecutorDelete(ExecCxt);
  WasmEdge_ASTModuleDelete(Mod);
  WasmEdge_ConfigureDelete(Conf);

  // Store find module
  EXPECT_EQ(WasmEdge_StoreFindModule(Store, ModName[0]), ModRegCxt);
  EXPECT_EQ(WasmEdge_StoreFindModule(Store, ModName[1]), HostMod);
  EXPECT_EQ(WasmEdge_StoreFindModule(nullptr, ModName[1]), nullptr);
  EXPECT_EQ(WasmEdge_StoreFindModule(Store, ModName[2]), nullptr);

  // Store list module
  EXPECT_EQ(WasmEdge_StoreListModuleLength(Store), 2U);
  EXPECT_EQ(WasmEdge_StoreListModuleLength(nullptr), 0U);
  EXPECT_EQ(WasmEdge_StoreListModule(nullptr, Names, 15), 0U);
  EXPECT_EQ(WasmEdge_StoreListModule(Store, nullptr, 15), 2U);
  std::memset(Names, 0, sizeof(WasmEdge_String) * 15);
  EXPECT_EQ(WasmEdge_StoreListModule(Store, Names, 1), 2U);
  EXPECT_EQ(std::string_view(Names[0].Buf, Names[0].Length), "extern"sv);
  std::memset(Names, 0, sizeof(WasmEdge_String) * 15);
  EXPECT_EQ(WasmEdge_StoreListModule(Store, Names, 15), 2U);
  EXPECT_EQ(std::string_view(Names[0].Buf, Names[0].Length), "extern"sv);
  EXPECT_EQ(std::string_view(Names[1].Buf, Names[1].Length), "module"sv);

  // Get the module name from a module instance.
  Names[0] = WasmEdge_ModuleInstanceGetModuleName(nullptr);
  EXPECT_EQ(std::string_view(Names[0].Buf, Names[0].Length), ""sv);
  Names[0] = WasmEdge_ModuleInstanceGetModuleName(ModCxt);
  EXPECT_EQ(std::string_view(Names[0].Buf, Names[0].Length), ""sv);
  Names[0] = WasmEdge_ModuleInstanceGetModuleName(ModRegCxt);
  EXPECT_EQ(std::string_view(Names[0].Buf, Names[0].Length), "module"sv);
  Names[0] = WasmEdge_ModuleInstanceGetModuleName(HostMod);
  EXPECT_EQ(std::string_view(Names[0].Buf, Names[0].Length), "extern"sv);

  // Module instance list function exports
  EXPECT_EQ(WasmEdge_ModuleInstanceListFunctionLength(ModCxt), 11U);
  EXPECT_EQ(WasmEdge_ModuleInstanceListFunctionLength(nullptr), 0U);
  EXPECT_EQ(WasmEdge_ModuleInstanceListFunction(nullptr, Names, 15), 0U);
  EXPECT_EQ(WasmEdge_ModuleInstanceListFunction(ModCxt, nullptr, 15), 11U);
  std::memset(Names, 0, sizeof(WasmEdge_String) * 15);
  EXPECT_EQ(WasmEdge_ModuleInstanceListFunction(ModCxt, Names, 4), 11U);
  EXPECT_EQ(std::string_view(Names[0].Buf, Names[0].Length), "func-1"sv);
  EXPECT_EQ(std::string_view(Names[1].Buf, Names[1].Length), "func-2"sv);
  EXPECT_EQ(std::string_view(Names[2].Buf, Names[2].Length), "func-3"sv);
  EXPECT_EQ(std::string_view(Names[3].Buf, Names[3].Length), "func-4"sv);
  std::memset(Names, 0, sizeof(WasmEdge_String) * 15);
  EXPECT_EQ(WasmEdge_ModuleInstanceListFunction(ModCxt, Names, 15), 11U);
  EXPECT_EQ(std::string_view(Names[0].Buf, Names[0].Length), "func-1"sv);
  EXPECT_EQ(std::string_view(Names[1].Buf, Names[1].Length), "func-2"sv);
  EXPECT_EQ(std::string_view(Names[2].Buf, Names[2].Length), "func-3"sv);
  EXPECT_EQ(std::string_view(Names[3].Buf, Names[3].Length), "func-4"sv);
  EXPECT_EQ(std::string_view(Names[4].Buf, Names[4].Length), "func-add"sv);
  EXPECT_EQ(std::string_view(Names[5].Buf, Names[5].Length),
            "func-call-indirect"sv);
  EXPECT_EQ(std::string_view(Names[6].Buf, Names[6].Length), "func-host-add"sv);
  EXPECT_EQ(std::string_view(Names[7].Buf, Names[7].Length), "func-host-div"sv);
  EXPECT_EQ(std::string_view(Names[8].Buf, Names[8].Length), "func-host-mul"sv);
  EXPECT_EQ(std::string_view(Names[9].Buf, Names[9].Length), "func-host-sub"sv);
  EXPECT_EQ(std::string_view(Names[10].Buf, Names[10].Length), "func-mul-2"sv);

  // Module instance find function
  EXPECT_NE(WasmEdge_ModuleInstanceFindFunction(ModCxt, Names[7]), nullptr);
  EXPECT_EQ(WasmEdge_ModuleInstanceFindFunction(nullptr, Names[7]), nullptr);
  EXPECT_EQ(WasmEdge_ModuleInstanceFindFunction(ModCxt, ErrName), nullptr);

  // Module instance list table exports
  EXPECT_EQ(WasmEdge_ModuleInstanceListTableLength(ModCxt), 2U);
  EXPECT_EQ(WasmEdge_ModuleInstanceListTableLength(nullptr), 0U);
  EXPECT_EQ(WasmEdge_ModuleInstanceListTable(nullptr, Names, 15), 0U);
  EXPECT_EQ(WasmEdge_ModuleInstanceListTable(ModCxt, nullptr, 15), 2U);
  std::memset(Names, 0, sizeof(WasmEdge_String) * 15);
  EXPECT_EQ(WasmEdge_ModuleInstanceListTable(ModCxt, Names, 1), 2U);
  EXPECT_EQ(std::string_view(Names[0].Buf, Names[0].Length), "tab-ext"sv);
  std::memset(Names, 0, sizeof(WasmEdge_String) * 15);
  EXPECT_EQ(WasmEdge_ModuleInstanceListTable(ModCxt, Names, 15), 2U);
  EXPECT_EQ(std::string_view(Names[0].Buf, Names[0].Length), "tab-ext"sv);
  EXPECT_EQ(std::string_view(Names[1].Buf, Names[1].Length), "tab-func"sv);

  // Module instance find table
  EXPECT_NE(WasmEdge_ModuleInstanceFindTable(ModCxt, Names[1]), nullptr);
  EXPECT_EQ(WasmEdge_ModuleInstanceFindTable(nullptr, Names[1]), nullptr);
  EXPECT_EQ(WasmEdge_ModuleInstanceFindTable(ModCxt, ErrName), nullptr);

  // Module instance list memory exports
  EXPECT_EQ(WasmEdge_ModuleInstanceListMemoryLength(ModCxt), 1U);
  EXPECT_EQ(WasmEdge_ModuleInstanceListMemoryLength(nullptr), 0U);
  EXPECT_EQ(WasmEdge_ModuleInstanceListMemory(nullptr, Names, 15), 0U);
  EXPECT_EQ(WasmEdge_ModuleInstanceListMemory(ModCxt, nullptr, 15), 1U);
  EXPECT_EQ(WasmEdge_ModuleInstanceListMemory(ModCxt, Names, 0), 1U);
  std::memset(Names, 0, sizeof(WasmEdge_String) * 15);
  EXPECT_EQ(WasmEdge_ModuleInstanceListMemory(ModCxt, Names, 15), 1U);
  EXPECT_EQ(std::string_view(Names[0].Buf, Names[0].Length), "mem"sv);

  // Module instance find memory
  EXPECT_NE(WasmEdge_ModuleInstanceFindMemory(ModCxt, Names[0]), nullptr);
  EXPECT_EQ(WasmEdge_ModuleInstanceFindMemory(nullptr, Names[0]), nullptr);
  EXPECT_EQ(WasmEdge_ModuleInstanceFindMemory(ModCxt, ErrName), nullptr);

  // Module instance list global exports
  EXPECT_EQ(WasmEdge_ModuleInstanceListGlobalLength(ModCxt), 2U);
  EXPECT_EQ(WasmEdge_ModuleInstanceListGlobalLength(nullptr), 0U);
  EXPECT_EQ(WasmEdge_ModuleInstanceListGlobal(nullptr, Names, 15), 0U);
  EXPECT_EQ(WasmEdge_ModuleInstanceListGlobal(ModCxt, nullptr, 15), 2U);
  std::memset(Names, 0, sizeof(WasmEdge_String) * 15);
  EXPECT_EQ(WasmEdge_ModuleInstanceListGlobal(ModCxt, Names, 1), 2U);
  EXPECT_EQ(std::string_view(Names[0].Buf, Names[0].Length),
            "glob-const-f32"sv);
  std::memset(Names, 0, sizeof(WasmEdge_String) * 15);
  EXPECT_EQ(WasmEdge_ModuleInstanceListGlobal(ModCxt, Names, 15), 2U);
  EXPECT_EQ(std::string_view(Names[0].Buf, Names[0].Length),
            "glob-const-f32"sv);
  EXPECT_EQ(std::string_view(Names[1].Buf, Names[1].Length), "glob-mut-i32"sv);

  // Module instance find global
  EXPECT_NE(WasmEdge_ModuleInstanceFindGlobal(ModCxt, Names[1]), nullptr);
  EXPECT_EQ(WasmEdge_ModuleInstanceFindGlobal(nullptr, Names[1]), nullptr);
  EXPECT_EQ(WasmEdge_ModuleInstanceFindGlobal(ModCxt, ErrName), nullptr);

  // Delete module
  WasmEdge_ModuleInstanceDelete(HostMod);
  WasmEdge_ModuleInstanceDelete(ModCxt);
  WasmEdge_ModuleInstanceDelete(ModRegCxt);

  // Test store after module deletion
  EXPECT_EQ(WasmEdge_StoreListModuleLength(Store), 0U);

  // Store deletion
  WasmEdge_StoreDelete(nullptr);
  EXPECT_TRUE(true);

  WasmEdge_StringDelete(ModName[0]);
  WasmEdge_StringDelete(ModName[1]);
  WasmEdge_StringDelete(ModName[2]);
  WasmEdge_StringDelete(ErrName);
  WasmEdge_StoreDelete(Store);
}

TEST(APIUnitTest, Instance) {
  WasmEdge_ValType VType;
  WasmEdge_Value Val, TmpVal;

  // WasmEdge_ModuleInstanceContext related APIs tested in `Store` and
  // `ModuleInstance` test case.

  // Function instance
  WasmEdge_FunctionInstanceContext *FuncCxt;
  WasmEdge_ValType Param[2], Result[1];
  Param[0] = WasmEdge_ValTypeGenExternRef();
  Param[1] = WasmEdge_ValTypeGenI32();
  Result[0] = WasmEdge_ValTypeGenI32();
  WasmEdge_FunctionTypeContext *FuncType =
      WasmEdge_FunctionTypeCreate(Param, 2, Result, 1);

  // Function instance creation
  // host function "func-add": {externref, i32} -> {i32}
  FuncCxt = WasmEdge_FunctionInstanceCreate(nullptr, externAdd, nullptr, 0);
  EXPECT_EQ(FuncCxt, nullptr);
  FuncCxt = WasmEdge_FunctionInstanceCreate(FuncType, nullptr, nullptr, 0);
  EXPECT_EQ(FuncCxt, nullptr);
  FuncCxt = WasmEdge_FunctionInstanceCreate(FuncType, externAdd, nullptr, 0);
  EXPECT_NE(FuncCxt, nullptr);
  WasmEdge_FunctionInstanceDelete(FuncCxt);
  EXPECT_TRUE(true);

  // Function instance create binding
  // host function for binding "func-add-binding": {externref, i32} -> {i32}
  FuncCxt = WasmEdge_FunctionInstanceCreateBinding(
      nullptr, externWrap, reinterpret_cast<void *>(externAdd), nullptr, 0);
  EXPECT_EQ(FuncCxt, nullptr);
  FuncCxt = WasmEdge_FunctionInstanceCreateBinding(
      FuncType, nullptr, reinterpret_cast<void *>(externAdd), nullptr, 0);
  EXPECT_EQ(FuncCxt, nullptr);
  FuncCxt = WasmEdge_FunctionInstanceCreateBinding(
      FuncType, externWrap, reinterpret_cast<void *>(externAdd), nullptr, 0);
  EXPECT_NE(FuncCxt, nullptr);
  WasmEdge_FunctionTypeDelete(FuncType);

  // Get the function type from a function instance.
  EXPECT_EQ(WasmEdge_FunctionTypeGetParametersLength(
                WasmEdge_FunctionInstanceGetFunctionType(FuncCxt)),
            2U);
  EXPECT_EQ(WasmEdge_FunctionTypeGetReturnsLength(
                WasmEdge_FunctionInstanceGetFunctionType(FuncCxt)),
            1U);
  EXPECT_NE(WasmEdge_FunctionInstanceGetFunctionType(FuncCxt), nullptr);
  EXPECT_EQ(WasmEdge_FunctionInstanceGetFunctionType(nullptr), nullptr);

  // Function instance deletion
  WasmEdge_FunctionInstanceDelete(nullptr);
  EXPECT_TRUE(true);
  WasmEdge_FunctionInstanceDelete(FuncCxt);
  EXPECT_TRUE(true);

  // Get the host function data from a function instance.
  uint32_t HostData = 0U;
  FuncType = WasmEdge_FunctionTypeCreate(Param, 2, Result, 1);
  FuncCxt = WasmEdge_FunctionInstanceCreate(FuncType, externAdd, &HostData, 0);
  EXPECT_NE(FuncCxt, nullptr);
  EXPECT_EQ(WasmEdge_FunctionInstanceGetData(FuncCxt), &HostData);
  WasmEdge_FunctionInstanceDelete(FuncCxt);
  FuncCxt = WasmEdge_FunctionInstanceCreateBinding(
      FuncType, externWrap, reinterpret_cast<void *>(externAdd), &HostData, 0);
  EXPECT_NE(FuncCxt, nullptr);
  EXPECT_EQ(WasmEdge_FunctionInstanceGetData(FuncCxt), &HostData);
  WasmEdge_FunctionInstanceDelete(FuncCxt);
  FuncCxt = WasmEdge_FunctionInstanceCreate(FuncType, externAdd, nullptr, 0);
  EXPECT_NE(FuncCxt, nullptr);
  EXPECT_EQ(WasmEdge_FunctionInstanceGetData(FuncCxt), nullptr);
  WasmEdge_FunctionInstanceDelete(FuncCxt);
  WasmEdge_FunctionTypeDelete(FuncType);
  EXPECT_EQ(WasmEdge_FunctionInstanceGetData(nullptr), nullptr);

  // Get the host function data from the function instances not created by
  // the C API.
  hexToFile(TestWasm, TPath);
  WasmEdge_ConfigureContext *Conf = WasmEdge_ConfigureCreate();
  WasmEdge_StoreContext *Store = WasmEdge_StoreCreate();
  WasmEdge_ModuleInstanceContext *HostMod = createExternModule("extern");
  EXPECT_NE(HostMod, nullptr);
  WasmEdge_ExecutorContext *ExecCxt = WasmEdge_ExecutorCreate(Conf, nullptr);
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_ExecutorRegisterImport(ExecCxt, Store, HostMod)));
  WasmEdge_LoaderContext *Loader = WasmEdge_LoaderCreate(Conf);
  WasmEdge_ASTModuleContext *Mod = nullptr;
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_LoaderParseFromFile(Loader, &Mod, TPath)));
  WasmEdge_LoaderDelete(Loader);
  EXPECT_NE(Mod, nullptr);
  WasmEdge_ValidatorContext *Validator = WasmEdge_ValidatorCreate(Conf);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_ValidatorValidate(Validator, Mod)));
  WasmEdge_ValidatorDelete(Validator);
  WasmEdge_ModuleInstanceContext *ModCxt = nullptr;
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_ExecutorInstantiate(ExecCxt, &ModCxt, Store, Mod)));
  EXPECT_NE(ModCxt, nullptr);
  WasmEdge_ExecutorDelete(ExecCxt);
  WasmEdge_ASTModuleDelete(Mod);
  WasmEdge_String WasmFuncName = WasmEdge_StringCreateByCString("func-mul-2");
  WasmEdge_FunctionInstanceContext *WasmFuncCxt =
      WasmEdge_ModuleInstanceFindFunction(ModCxt, WasmFuncName);
  WasmEdge_StringDelete(WasmFuncName);
  EXPECT_NE(WasmFuncCxt, nullptr);
  EXPECT_EQ(WasmEdge_FunctionInstanceGetData(WasmFuncCxt), nullptr);
  WasmEdge_ModuleInstanceContext *WasiMod =
      WasmEdge_ModuleInstanceCreateWASI(nullptr, 0, nullptr, 0, nullptr, 0);
  EXPECT_NE(WasiMod, nullptr);
  WasmEdge_String WasiFuncName = WasmEdge_StringCreateByCString("proc_exit");
  WasmEdge_FunctionInstanceContext *WasiFuncCxt =
      WasmEdge_ModuleInstanceFindFunction(WasiMod, WasiFuncName);
  WasmEdge_StringDelete(WasiFuncName);
  EXPECT_NE(WasiFuncCxt, nullptr);
  EXPECT_EQ(WasmEdge_FunctionInstanceGetData(WasiFuncCxt), nullptr);
  WasmEdge_ModuleInstanceDelete(ModCxt);
  WasmEdge_ModuleInstanceDelete(HostMod);
  WasmEdge_ModuleInstanceDelete(WasiMod);
  WasmEdge_StoreDelete(Store);
  WasmEdge_ConfigureDelete(Conf);

  // Table instance
  WasmEdge_LimitContext *TabLim;
  WasmEdge_TableInstanceContext *TabCxt;
  WasmEdge_TableTypeContext *TabType;

  // Table instance creation
  TabCxt = WasmEdge_TableInstanceCreate(nullptr);
  EXPECT_EQ(TabCxt, nullptr);
  TabLim = WasmEdge_LimitCreate(10, false);
  TabType = WasmEdge_TableTypeCreate(WasmEdge_ValTypeGenExternRef(), TabLim);
  TabCxt = WasmEdge_TableInstanceCreate(TabType);
  WasmEdge_LimitDelete(TabLim);
  WasmEdge_TableTypeDelete(TabType);
  EXPECT_NE(TabCxt, nullptr);
  WasmEdge_TableInstanceDelete(TabCxt);
  EXPECT_TRUE(true);
  TabLim = WasmEdge_LimitCreate(UINT64_C(1) << 62, true);
  TabType = WasmEdge_TableTypeCreate(WasmEdge_ValTypeGenExternRef(), TabLim);
  TabCxt = WasmEdge_TableInstanceCreate(TabType);
  WasmEdge_LimitDelete(TabLim);
  WasmEdge_TableTypeDelete(TabType);
  EXPECT_EQ(TabCxt, nullptr);
  TabCxt = WasmEdge_TableInstanceCreateWithSizeLimit(nullptr, 12);
  EXPECT_EQ(TabCxt, nullptr);
  TabLim = WasmEdge_LimitCreate(10, false);
  TabType = WasmEdge_TableTypeCreate(WasmEdge_ValTypeGenExternRef(), TabLim);
  TabCxt = WasmEdge_TableInstanceCreateWithSizeLimit(TabType, 12);
  EXPECT_NE(TabCxt, nullptr);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_TableInstanceGrow(TabCxt, 2)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_TableOutOfBounds,
                         WasmEdge_TableInstanceGrow(TabCxt, 1)));
  EXPECT_EQ(WasmEdge_TableInstanceGetSize(TabCxt), 12U);
  WasmEdge_TableInstanceDelete(TabCxt);
  TabCxt = WasmEdge_TableInstanceCreateWithSizeLimit(TabType, 4);
  WasmEdge_LimitDelete(TabLim);
  WasmEdge_TableTypeDelete(TabType);
  EXPECT_NE(TabCxt, nullptr);
  EXPECT_EQ(WasmEdge_TableInstanceGetSize(TabCxt), 4U);
  WasmEdge_TableInstanceDelete(TabCxt);
  TabLim = WasmEdge_LimitCreateWithMax(10, 20, false, false);
  TabType = WasmEdge_TableTypeCreate(WasmEdge_ValTypeGenExternRef(), TabLim);
  TabCxt = WasmEdge_TableInstanceCreate(TabType);
  WasmEdge_LimitDelete(TabLim);
  WasmEdge_TableTypeDelete(TabType);
  EXPECT_NE(TabCxt, nullptr);

  // Get the table type from a table instance.
  EXPECT_TRUE(WasmEdge_ValTypeIsExternRef(WasmEdge_TableTypeGetRefType(
      WasmEdge_TableInstanceGetTableType(TabCxt))));
  EXPECT_EQ(WasmEdge_TableInstanceGetTableType(nullptr), nullptr);

  // Table instance set data
  Val = WasmEdge_ValueGenExternRef(&TabCxt);
  TmpVal = WasmEdge_ValueGenFuncRef(nullptr);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_TableInstanceSetData(TabCxt, Val, 5)));
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_TableInstanceSetData(TabCxt, TmpVal, 6)));
  TmpVal = WasmEdge_ValueGenI32(0);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_RefTypeMismatch,
                         WasmEdge_TableInstanceSetData(TabCxt, TmpVal, 7)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                         WasmEdge_TableInstanceSetData(nullptr, Val, 5)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_TableOutOfBounds,
                         WasmEdge_TableInstanceSetData(TabCxt, Val, 15)));

  // Get data from a table instance.
  Val = WasmEdge_ValueGenI32(0);
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_TableInstanceGetData(TabCxt, &Val, 5)));
  EXPECT_EQ(reinterpret_cast<WasmEdge_TableInstanceContext **>(
                WasmEdge_ValueGetExternRef(Val)),
            &TabCxt);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                         WasmEdge_TableInstanceGetData(nullptr, &Val, 5)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_TableOutOfBounds,
                         WasmEdge_TableInstanceGetData(TabCxt, &Val, 15)));

  // Get the size of a table instance and grow it.
  EXPECT_EQ(WasmEdge_TableInstanceGetSize(TabCxt), 10U);
  EXPECT_EQ(WasmEdge_TableInstanceGetSize(nullptr), 0U);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                         WasmEdge_TableInstanceGrow(nullptr, 8)));
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_TableInstanceGrow(TabCxt, 8)));
  EXPECT_EQ(WasmEdge_TableInstanceGetSize(TabCxt), 18U);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_TableOutOfBounds,
                         WasmEdge_TableInstanceGrow(TabCxt, 8)));
  EXPECT_EQ(WasmEdge_TableInstanceGetSize(TabCxt), 18U);
  Val = WasmEdge_ValueGenExternRef(&TabCxt);
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_TableInstanceSetData(TabCxt, Val, 15)));
  Val = WasmEdge_ValueGenI32(0);
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_TableInstanceGetData(TabCxt, &Val, 15)));
  EXPECT_EQ(reinterpret_cast<WasmEdge_TableInstanceContext **>(
                WasmEdge_ValueGetExternRef(Val)),
            &TabCxt);

  // Table instance deletion
  WasmEdge_TableInstanceDelete(nullptr);
  EXPECT_TRUE(true);
  WasmEdge_TableInstanceDelete(TabCxt);
  EXPECT_TRUE(true);

  // Table instance create with init (nullable reference)
  TabLim = WasmEdge_LimitCreate(5, false);
  TabType = WasmEdge_TableTypeCreate(WasmEdge_ValTypeGenExternRef(), TabLim);
  WasmEdge_LimitDelete(TabLim);
  Val = WasmEdge_ValueGenI32(100);
  TabCxt = WasmEdge_TableInstanceCreateWithInit(TabType, Val);
  EXPECT_EQ(TabCxt, nullptr);
  Val = WasmEdge_ValueGenExternRef(nullptr);
  TabCxt = WasmEdge_TableInstanceCreateWithInit(TabType, Val);
  EXPECT_NE(TabCxt, nullptr);
  WasmEdge_TableInstanceDelete(TabCxt);
  TabCxt = WasmEdge_TableInstanceCreateWithInitAndSizeLimit(TabType, Val, 6);
  EXPECT_NE(TabCxt, nullptr);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_TableInstanceGrow(TabCxt, 1)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_TableOutOfBounds,
                         WasmEdge_TableInstanceGrow(TabCxt, 1)));
  WasmEdge_TableInstanceDelete(TabCxt);
  WasmEdge_TableTypeDelete(TabType);
  TabLim = WasmEdge_LimitCreate(UINT64_C(1) << 62, true);
  TabType = WasmEdge_TableTypeCreate(WasmEdge_ValTypeGenExternRef(), TabLim);
  WasmEdge_LimitDelete(TabLim);
  TabCxt = WasmEdge_TableInstanceCreateWithInit(TabType, Val);
  WasmEdge_TableTypeDelete(TabType);
  EXPECT_EQ(TabCxt, nullptr);

  // Table instance create with init (non-nullable reference)
  VType = WasmEdge_ValTypeGenExternRef();
  // TODO: Forcibly change to non-nullable. Refine this after providing the
  // corresponding API.
  VType.Data[2] = WasmEdge_TypeCode_Ref;
  TabLim = WasmEdge_LimitCreate(10, false);
  TabType = WasmEdge_TableTypeCreate(VType, TabLim);
  WasmEdge_LimitDelete(TabLim);
  TabCxt = WasmEdge_TableInstanceCreate(TabType);
  EXPECT_EQ(TabCxt, nullptr);
  Val = WasmEdge_ValueGenFuncRef(nullptr);
  TabCxt = WasmEdge_TableInstanceCreateWithInit(nullptr, Val);
  EXPECT_EQ(TabCxt, nullptr);
  TabCxt = WasmEdge_TableInstanceCreateWithInit(TabType, Val);
  EXPECT_EQ(TabCxt, nullptr);
  Val = WasmEdge_ValueGenExternRef(nullptr);
  TabCxt = WasmEdge_TableInstanceCreateWithInit(TabType, Val);
  EXPECT_EQ(TabCxt, nullptr);
#if !defined(_WIN64) &&                                                        \
    (defined(__x86_64__) || defined(__aarch64__) || defined(__s390x__) ||      \
     (defined(__riscv) && __riscv_xlen == 64))
  Val = WasmEdge_ValueGenV128((static_cast<int128_t>(1) << 64) + 1);
#else
  int128_t VTab = {/* Low */ 1, /* High */ 1};
  Val = WasmEdge_ValueGenV128(VTab);
#endif
  TabCxt = WasmEdge_TableInstanceCreateWithInit(TabType, Val);
  EXPECT_EQ(TabCxt, nullptr);
  Val = WasmEdge_ValueGenExternRef(&TabType);
  TabCxt = WasmEdge_TableInstanceCreateWithInit(TabType, Val);
  EXPECT_NE(TabCxt, nullptr);
  WasmEdge_TableTypeDelete(TabType);

  // Table instance set data with non-nullable reference
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_TableInstanceSetData(TabCxt, Val, 5)));
  Val = WasmEdge_ValueGenExternRef(nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_NonNullRequired,
                         WasmEdge_TableInstanceSetData(TabCxt, Val, 5)));
  WasmEdge_TableInstanceDelete(TabCxt);

  // Table instance create without init (reference of a defined type)
  VType = WasmEdge_ValTypeGenFuncRef();
  VType.Data[3] = WasmEdge_TypeCode_TypeIndex;
  TabLim = WasmEdge_LimitCreate(10, false);
  TabType = WasmEdge_TableTypeCreate(VType, TabLim);
  WasmEdge_LimitDelete(TabLim);
  TabCxt = WasmEdge_TableInstanceCreate(TabType);
  EXPECT_EQ(TabCxt, nullptr);
  WasmEdge_TableTypeDelete(TabType);

  // Memory instance
  WasmEdge_LimitContext *MemLim;
  WasmEdge_MemoryInstanceContext *MemCxt;
  WasmEdge_MemoryTypeContext *MemType;

  // Memory instance creation
  MemCxt = WasmEdge_MemoryInstanceCreate(nullptr);
  EXPECT_EQ(MemCxt, nullptr);
  MemLim = WasmEdge_LimitCreate(1, false);
  MemType = WasmEdge_MemoryTypeCreate(MemLim);
  MemCxt = WasmEdge_MemoryInstanceCreate(MemType);
  WasmEdge_LimitDelete(MemLim);
  WasmEdge_MemoryTypeDelete(MemType);
  EXPECT_NE(MemCxt, nullptr);
  WasmEdge_MemoryInstanceDelete(MemCxt);
  EXPECT_TRUE(true);
  MemLim = WasmEdge_LimitCreate(UINT64_C(1) << 40, true);
  MemType = WasmEdge_MemoryTypeCreate(MemLim);
  MemCxt = WasmEdge_MemoryInstanceCreate(MemType);
  WasmEdge_LimitDelete(MemLim);
  WasmEdge_MemoryTypeDelete(MemType);
  EXPECT_EQ(MemCxt, nullptr);
  MemCxt = WasmEdge_MemoryInstanceCreateWithPageLimit(nullptr, 2);
  EXPECT_EQ(MemCxt, nullptr);
  MemLim = WasmEdge_LimitCreate(1, false);
  MemType = WasmEdge_MemoryTypeCreate(MemLim);
  MemCxt = WasmEdge_MemoryInstanceCreateWithPageLimit(MemType, 2);
  WasmEdge_LimitDelete(MemLim);
  WasmEdge_MemoryTypeDelete(MemType);
  EXPECT_NE(MemCxt, nullptr);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_MemoryInstanceGrowPage(MemCxt, 1)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_MemoryOutOfBounds,
                         WasmEdge_MemoryInstanceGrowPage(MemCxt, 1)));
  EXPECT_EQ(WasmEdge_MemoryInstanceGetPageSize(MemCxt), 2U);
  WasmEdge_MemoryInstanceDelete(MemCxt);
  MemLim = WasmEdge_LimitCreateWithMax(1, 3, false, false);
  MemType = WasmEdge_MemoryTypeCreate(MemLim);
  MemCxt = WasmEdge_MemoryInstanceCreate(MemType);
  WasmEdge_LimitDelete(MemLim);
  WasmEdge_MemoryTypeDelete(MemType);
  EXPECT_NE(MemCxt, nullptr);

  // Get the memory type from a memory instance.
  EXPECT_NE(WasmEdge_MemoryInstanceGetMemoryType(MemCxt), nullptr);
  EXPECT_EQ(WasmEdge_MemoryInstanceGetMemoryType(nullptr), nullptr);

  // Memory instance set data
  std::vector<uint8_t> DataSet = {'t', 'e', 's', 't', ' ',
                                  'd', 'a', 't', 'a', '\n'};
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_MemoryInstanceSetData(MemCxt, DataSet.data(), 100, 10)));
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_WrongVMWorkflow,
      WasmEdge_MemoryInstanceSetData(nullptr, DataSet.data(), 100, 10)));
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                 WasmEdge_MemoryInstanceSetData(MemCxt, nullptr, 100, 0)));
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                 WasmEdge_MemoryInstanceSetData(nullptr, nullptr, 100, 0)));
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_MemoryInstanceSetData(MemCxt, DataSet.data(), 100, 0)));
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_MemoryOutOfBounds,
      WasmEdge_MemoryInstanceSetData(MemCxt, DataSet.data(), 65536, 10)));
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_MemoryOutOfBounds,
      WasmEdge_MemoryInstanceSetData(MemCxt, DataSet.data(), 65530, 10)));

  // Get data from a memory instance.
  std::vector<uint8_t> DataGet;
  DataGet.resize(10);
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_MemoryInstanceGetData(MemCxt, DataGet.data(), 100, 10)));
  EXPECT_EQ(DataGet, DataSet);
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_WrongVMWorkflow,
      WasmEdge_MemoryInstanceGetData(nullptr, DataGet.data(), 100, 10)));
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                 WasmEdge_MemoryInstanceGetData(MemCxt, nullptr, 100, 0)));
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                 WasmEdge_MemoryInstanceGetData(nullptr, nullptr, 100, 0)));
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_MemoryInstanceGetData(MemCxt, DataGet.data(), 100, 0)));
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_MemoryOutOfBounds,
      WasmEdge_MemoryInstanceGetData(MemCxt, DataGet.data(), 65536, 10)));
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_MemoryOutOfBounds,
      WasmEdge_MemoryInstanceGetData(MemCxt, DataGet.data(), 65530, 10)));

  // Get a pointer from a memory instance.
  EXPECT_EQ(nullptr, WasmEdge_MemoryInstanceGetPointer(nullptr, 100, 10));
  EXPECT_NE(nullptr, WasmEdge_MemoryInstanceGetPointer(MemCxt, 100, 10));
  EXPECT_EQ(nullptr, WasmEdge_MemoryInstanceGetPointer(MemCxt, 65536, 10));
  EXPECT_EQ(nullptr, WasmEdge_MemoryInstanceGetPointer(MemCxt, 65530, 10));
  EXPECT_EQ(nullptr, WasmEdge_MemoryInstanceGetPointerConst(nullptr, 100, 10));
  EXPECT_NE(nullptr, WasmEdge_MemoryInstanceGetPointerConst(MemCxt, 100, 10));
  EXPECT_EQ(nullptr, WasmEdge_MemoryInstanceGetPointerConst(MemCxt, 65536, 10));
  EXPECT_EQ(nullptr, WasmEdge_MemoryInstanceGetPointerConst(MemCxt, 65530, 10));
  EXPECT_TRUE(std::equal(DataSet.cbegin(), DataSet.cend(),
                         WasmEdge_MemoryInstanceGetPointer(MemCxt, 100, 10)));
  EXPECT_TRUE(
      std::equal(DataSet.cbegin(), DataSet.cend(),
                 WasmEdge_MemoryInstanceGetPointerConst(MemCxt, 100, 10)));

  // Get the size of a memory instance and grow it.
  EXPECT_EQ(WasmEdge_MemoryInstanceGetPageSize(MemCxt), 1U);
  EXPECT_EQ(WasmEdge_MemoryInstanceGetPageSize(nullptr), 0U);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                         WasmEdge_MemoryInstanceGrowPage(nullptr, 1)));
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_MemoryInstanceGrowPage(MemCxt, 1)));
  EXPECT_EQ(WasmEdge_MemoryInstanceGetPageSize(MemCxt), 2U);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_MemoryOutOfBounds,
                         WasmEdge_MemoryInstanceGrowPage(MemCxt, 2)));
  EXPECT_EQ(WasmEdge_MemoryInstanceGetPageSize(MemCxt), 2U);
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_MemoryInstanceSetData(MemCxt, DataSet.data(), 70000, 10)));
  DataGet.clear();
  DataGet.resize(10);
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_MemoryInstanceGetData(MemCxt, DataGet.data(), 70000, 10)));
  EXPECT_EQ(DataGet, DataSet);

  // Memory instance deletion
  WasmEdge_MemoryInstanceDelete(nullptr);
  EXPECT_TRUE(true);
  WasmEdge_MemoryInstanceDelete(MemCxt);
  EXPECT_TRUE(true);

  // Global instance
  WasmEdge_GlobalInstanceContext *GlobCCxt, *GlobVCxt;
  WasmEdge_GlobalTypeContext *GlobCType, *GlobVType;

  // Global instance creation
  GlobVCxt = WasmEdge_GlobalInstanceCreate(nullptr, WasmEdge_ValueGenI32(0));
  EXPECT_EQ(GlobVCxt, nullptr);
  GlobVType = WasmEdge_GlobalTypeCreate(WasmEdge_ValTypeGenF32(),
                                        WasmEdge_Mutability_Var);
  GlobVCxt = WasmEdge_GlobalInstanceCreate(GlobVType, WasmEdge_ValueGenI32(0));
  WasmEdge_GlobalTypeDelete(GlobVType);
  EXPECT_EQ(GlobVCxt, nullptr);
  GlobCType = WasmEdge_GlobalTypeCreate(WasmEdge_ValTypeGenI64(),
                                        WasmEdge_Mutability_Const);
  GlobVType = WasmEdge_GlobalTypeCreate(WasmEdge_ValTypeGenI64(),
                                        WasmEdge_Mutability_Var);
  GlobCCxt = WasmEdge_GlobalInstanceCreate(GlobCType,
                                           WasmEdge_ValueGenI64(55555555555LL));
  GlobVCxt = WasmEdge_GlobalInstanceCreate(GlobVType,
                                           WasmEdge_ValueGenI64(66666666666LL));
  WasmEdge_GlobalTypeDelete(GlobCType);
  WasmEdge_GlobalTypeDelete(GlobVType);
  EXPECT_NE(GlobCCxt, nullptr);
  EXPECT_NE(GlobVCxt, nullptr);

  // Get the global type from a global instance.
  EXPECT_TRUE(WasmEdge_ValTypeIsI64(WasmEdge_GlobalTypeGetValType(
      WasmEdge_GlobalInstanceGetGlobalType(GlobCCxt))));
  EXPECT_TRUE(WasmEdge_ValTypeIsI64(WasmEdge_GlobalTypeGetValType(
      WasmEdge_GlobalInstanceGetGlobalType(GlobVCxt))));
  EXPECT_EQ(WasmEdge_GlobalTypeGetMutability(
                WasmEdge_GlobalInstanceGetGlobalType(GlobCCxt)),
            WasmEdge_Mutability_Const);
  EXPECT_EQ(WasmEdge_GlobalTypeGetMutability(
                WasmEdge_GlobalInstanceGetGlobalType(GlobVCxt)),
            WasmEdge_Mutability_Var);
  EXPECT_EQ(WasmEdge_GlobalInstanceGetGlobalType(nullptr), nullptr);

  // Get a value from a global instance.
  Val = WasmEdge_GlobalInstanceGetValue(GlobCCxt);
  EXPECT_EQ(WasmEdge_ValueGetI64(Val), 55555555555LL);
  Val = WasmEdge_GlobalInstanceGetValue(GlobVCxt);
  EXPECT_EQ(WasmEdge_ValueGetI64(Val), 66666666666LL);
  Val = WasmEdge_GlobalInstanceGetValue(nullptr);
  EXPECT_EQ(WasmEdge_ValueGetI64(Val), 0LL);

  // Global instance set value
  Val = WasmEdge_ValueGenI64(77777777777LL);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_SetValueToConst,
                         WasmEdge_GlobalInstanceSetValue(GlobCCxt, Val)));
  Val = WasmEdge_GlobalInstanceGetValue(GlobCCxt);
  EXPECT_EQ(WasmEdge_ValueGetI64(Val), 55555555555LL);
  Val = WasmEdge_ValueGenI64(88888888888LL);
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_GlobalInstanceSetValue(GlobVCxt, Val)));
  Val = WasmEdge_GlobalInstanceGetValue(GlobVCxt);
  EXPECT_EQ(WasmEdge_ValueGetI64(Val), 88888888888LL);
  Val = WasmEdge_ValueGenF32(12.345f);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_SetValueTypeMismatch,
                         WasmEdge_GlobalInstanceSetValue(GlobVCxt, Val)));
  Val = WasmEdge_GlobalInstanceGetValue(GlobVCxt);
  EXPECT_EQ(WasmEdge_ValueGetI64(Val), 88888888888LL);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                         WasmEdge_GlobalInstanceSetValue(nullptr, Val)));

  // Global instance deletion
  WasmEdge_GlobalInstanceDelete(nullptr);
  EXPECT_TRUE(true);
  WasmEdge_GlobalInstanceDelete(GlobCCxt);
  EXPECT_TRUE(true);
  WasmEdge_GlobalInstanceDelete(GlobVCxt);
  EXPECT_TRUE(true);

  // Global instance with nullable reference
  GlobVType = WasmEdge_GlobalTypeCreate(WasmEdge_ValTypeGenExternRef(),
                                        WasmEdge_Mutability_Var);
  GlobVCxt =
      WasmEdge_GlobalInstanceCreate(GlobVType, WasmEdge_ValueGenI32(100));
  EXPECT_EQ(GlobVCxt, nullptr);
  Val = WasmEdge_ValueGenExternRef(nullptr);
  GlobVCxt = WasmEdge_GlobalInstanceCreate(GlobVType, Val);
  EXPECT_NE(GlobVCxt, nullptr);
  WasmEdge_GlobalInstanceDelete(GlobVCxt);
  WasmEdge_GlobalTypeDelete(GlobVType);

  // Global instance with non-nullable reference
  VType = WasmEdge_ValTypeGenExternRef();
  // TODO: Forcibly change to non-nullable. Refine this after providing the
  // corresponding API.
  VType.Data[2] = WasmEdge_TypeCode_Ref;
  GlobVType = WasmEdge_GlobalTypeCreate(VType, WasmEdge_Mutability_Var);
  Val = WasmEdge_ValueGenFuncRef(nullptr);
  GlobVCxt = WasmEdge_GlobalInstanceCreate(GlobVType, Val);
  EXPECT_EQ(GlobVCxt, nullptr);
  Val = WasmEdge_ValueGenExternRef(nullptr);
  GlobVCxt = WasmEdge_GlobalInstanceCreate(GlobVType, Val);
  EXPECT_EQ(GlobVCxt, nullptr);
#if !defined(_WIN64) &&                                                        \
    (defined(__x86_64__) || defined(__aarch64__) || defined(__s390x__) ||      \
     (defined(__riscv) && __riscv_xlen == 64))
  Val = WasmEdge_ValueGenV128((static_cast<int128_t>(1) << 64) + 1);
#else
  int128_t VGlob = {/* Low */ 1, /* High */ 1};
  Val = WasmEdge_ValueGenV128(VGlob);
#endif
  GlobVCxt = WasmEdge_GlobalInstanceCreate(GlobVType, Val);
  EXPECT_EQ(GlobVCxt, nullptr);
  Val = WasmEdge_ValueGenExternRef(&GlobVType);
  GlobVCxt = WasmEdge_GlobalInstanceCreate(GlobVType, Val);
  EXPECT_NE(GlobVCxt, nullptr);
  WasmEdge_GlobalTypeDelete(GlobVType);

  // Global instance set value with non-nullable reference
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_GlobalInstanceSetValue(GlobVCxt, Val)));
  Val = WasmEdge_ValueGenExternRef(nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_NonNullRequired,
                         WasmEdge_GlobalInstanceSetValue(GlobVCxt, Val)));
  Val = WasmEdge_ValueGenFuncRef(nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_NonNullRequired,
                         WasmEdge_GlobalInstanceSetValue(GlobVCxt, Val)));
  Val = WasmEdge_ValueGenI32(100);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_RefTypeMismatch,
                         WasmEdge_GlobalInstanceSetValue(GlobVCxt, Val)));
  WasmEdge_GlobalInstanceDelete(GlobVCxt);
}

TEST(APIUnitTest, TagInstance) {
  // (module
  //   (type (func (param i32 i64)))
  //   (tag (export "tag-1") (type 0))
  //   (tag (export "tag-2") (type 0)))
  std::array<uint8_t, 42> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06, 0x01,
      0x60, 0x02, 0x7f, 0x7e, 0x00, 0x0d, 0x05, 0x02, 0x00, 0x00, 0x00,
      0x00, 0x07, 0x11, 0x02, 0x05, 0x74, 0x61, 0x67, 0x2d, 0x31, 0x04,
      0x00, 0x05, 0x74, 0x61, 0x67, 0x2d, 0x32, 0x04, 0x01};

  WasmEdge_String Names[4];
  WasmEdge_VMContext *VM = WasmEdge_VMCreate(nullptr, nullptr);
  ASSERT_TRUE(WasmEdge_ResultOK(WasmEdge_VMLoadWasmFromBytes(
      VM,
      WasmEdge_BytesWrap(Wasm.data(), static_cast<uint32_t>(Wasm.size())))));
  ASSERT_TRUE(WasmEdge_ResultOK(WasmEdge_VMValidate(VM)));
  ASSERT_TRUE(WasmEdge_ResultOK(WasmEdge_VMInstantiate(VM)));
  const WasmEdge_ModuleInstanceContext *ModCxt = WasmEdge_VMGetActiveModule(VM);

  // Module instance list tag exports
  EXPECT_EQ(WasmEdge_ModuleInstanceListTagLength(ModCxt), 2U);
  EXPECT_EQ(WasmEdge_ModuleInstanceListTagLength(nullptr), 0U);
  EXPECT_EQ(WasmEdge_ModuleInstanceListTag(nullptr, Names, 4), 0U);
  EXPECT_EQ(WasmEdge_ModuleInstanceListTag(ModCxt, nullptr, 4), 2U);
  std::memset(Names, 0, sizeof(WasmEdge_String) * 4);
  EXPECT_EQ(WasmEdge_ModuleInstanceListTag(ModCxt, Names, 1), 2U);
  EXPECT_EQ(std::string_view(Names[0].Buf, Names[0].Length), "tag-1"sv);
  std::memset(Names, 0, sizeof(WasmEdge_String) * 4);
  EXPECT_EQ(WasmEdge_ModuleInstanceListTag(ModCxt, Names, 4), 2U);
  EXPECT_EQ(std::string_view(Names[0].Buf, Names[0].Length), "tag-1"sv);
  EXPECT_EQ(std::string_view(Names[1].Buf, Names[1].Length), "tag-2"sv);

  // Module instance find tag
  WasmEdge_String ErrName =
      WasmEdge_StringCreateByCString("invalid-instance-name");
  const WasmEdge_TagInstanceContext *TagCxt =
      WasmEdge_ModuleInstanceFindTag(ModCxt, Names[1]);
  EXPECT_NE(TagCxt, nullptr);
  EXPECT_EQ(WasmEdge_ModuleInstanceFindTag(nullptr, Names[1]), nullptr);
  EXPECT_EQ(WasmEdge_ModuleInstanceFindTag(ModCxt, ErrName), nullptr);
  WasmEdge_StringDelete(ErrName);

  // Tag instance get tag type
  const WasmEdge_FunctionTypeContext *FType =
      WasmEdge_TagTypeGetFunctionType(WasmEdge_TagInstanceGetTagType(TagCxt));
  ASSERT_NE(FType, nullptr);
  EXPECT_EQ(WasmEdge_FunctionTypeGetParametersLength(FType), 2U);
  EXPECT_EQ(WasmEdge_FunctionTypeGetReturnsLength(FType), 0U);
  EXPECT_EQ(WasmEdge_TagInstanceGetTagType(nullptr), nullptr);

  WasmEdge_VMDelete(VM);
}

TEST(APIUnitTest, TableGlobalWriteValueType) {
  // (module
  //   (type (struct (field i32)))
  //   (type (func (result i32)))
  //   (type (func (result (ref 0))))
  //   (table (export "tab_struct") 1 (ref null 0))
  //   (table (export "tab_func") 1 (ref null 1))
  //   (table (export "tab_any") 1 anyref)
  //   (global (export "glob_struct") (mut (ref null 0)) (ref.null 0))
  //   (func (export "one") (type 1)
  //     (i32.const 1))
  //   (func (export "new_struct") (type 2)
  //     (struct.new 0 (i32.const 7))))
  std::array<uint8_t, 138> RefValueWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0e, 0x03, 0x5f,
      0x01, 0x7f, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x60, 0x00, 0x01, 0x64, 0x00,
      0x03, 0x03, 0x02, 0x01, 0x02, 0x04, 0x0c, 0x03, 0x63, 0x00, 0x00, 0x01,
      0x63, 0x01, 0x00, 0x01, 0x6e, 0x00, 0x01, 0x06, 0x07, 0x01, 0x63, 0x00,
      0x01, 0xd0, 0x00, 0x0b, 0x07, 0x44, 0x06, 0x0a, 0x74, 0x61, 0x62, 0x5f,
      0x73, 0x74, 0x72, 0x75, 0x63, 0x74, 0x01, 0x00, 0x08, 0x74, 0x61, 0x62,
      0x5f, 0x66, 0x75, 0x6e, 0x63, 0x01, 0x01, 0x07, 0x74, 0x61, 0x62, 0x5f,
      0x61, 0x6e, 0x79, 0x01, 0x02, 0x0b, 0x67, 0x6c, 0x6f, 0x62, 0x5f, 0x73,
      0x74, 0x72, 0x75, 0x63, 0x74, 0x03, 0x00, 0x03, 0x6f, 0x6e, 0x65, 0x00,
      0x00, 0x0a, 0x6e, 0x65, 0x77, 0x5f, 0x73, 0x74, 0x72, 0x75, 0x63, 0x74,
      0x00, 0x01, 0x0a, 0x0e, 0x02, 0x04, 0x00, 0x41, 0x01, 0x0b, 0x07, 0x00,
      0x41, 0x07, 0xfb, 0x00, 0x00, 0x0b};

  WasmEdge_String Name;
  WasmEdge_Value Val, TmpVal;
  int Object = 0;

  WasmEdge_VMContext *VM = WasmEdge_VMCreate(nullptr, nullptr);
  ASSERT_TRUE(WasmEdge_ResultOK(WasmEdge_VMLoadWasmFromBytes(
      VM, WasmEdge_BytesWrap(RefValueWasm.data(),
                             static_cast<uint32_t>(RefValueWasm.size())))));
  ASSERT_TRUE(WasmEdge_ResultOK(WasmEdge_VMValidate(VM)));
  ASSERT_TRUE(WasmEdge_ResultOK(WasmEdge_VMInstantiate(VM)));
  const WasmEdge_ModuleInstanceContext *ModCxt = WasmEdge_VMGetActiveModule(VM);

  // Find the tables and the global of the module.
  Name = WasmEdge_StringCreateByCString("tab_struct");
  WasmEdge_TableInstanceContext *TabStruct =
      WasmEdge_ModuleInstanceFindTable(ModCxt, Name);
  WasmEdge_StringDelete(Name);
  ASSERT_NE(TabStruct, nullptr);
  Name = WasmEdge_StringCreateByCString("tab_func");
  WasmEdge_TableInstanceContext *TabFunc =
      WasmEdge_ModuleInstanceFindTable(ModCxt, Name);
  WasmEdge_StringDelete(Name);
  ASSERT_NE(TabFunc, nullptr);
  Name = WasmEdge_StringCreateByCString("tab_any");
  WasmEdge_TableInstanceContext *TabAny =
      WasmEdge_ModuleInstanceFindTable(ModCxt, Name);
  WasmEdge_StringDelete(Name);
  ASSERT_NE(TabAny, nullptr);
  Name = WasmEdge_StringCreateByCString("glob_struct");
  WasmEdge_GlobalInstanceContext *GlobStruct =
      WasmEdge_ModuleInstanceFindGlobal(ModCxt, Name);
  WasmEdge_StringDelete(Name);
  ASSERT_NE(GlobStruct, nullptr);

  // The references: a host object, two functions, and a struct.
  WasmEdge_Value Host = WasmEdge_ValueGenExternRef(&Object);
  Name = WasmEdge_StringCreateByCString("one");
  WasmEdge_Value One = WasmEdge_ValueGenFuncRef(
      WasmEdge_ModuleInstanceFindFunction(ModCxt, Name));
  WasmEdge_StringDelete(Name);
  Name = WasmEdge_StringCreateByCString("new_struct");
  WasmEdge_Value NewStruct = WasmEdge_ValueGenFuncRef(
      WasmEdge_ModuleInstanceFindFunction(ModCxt, Name));
  ASSERT_TRUE(
      WasmEdge_ResultOK(WasmEdge_VMExecute(VM, Name, nullptr, 0, &Val, 1)));
  WasmEdge_StringDelete(Name);

  // A value is written by its own type, not by the type it is passed with.
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_TableInstanceSetData(TabStruct, Val, 0)));
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_TableInstanceSetData(TabFunc, One, 0)));
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_GlobalInstanceSetValue(GlobStruct, Val)));
  ASSERT_TRUE(WasmEdge_ResultOK(WasmEdge_TableInstanceGetDataRetained(
      WasmEdge_VMGetExecutorContext(VM), TabStruct, &TmpVal, 0)));
  EXPECT_EQ(getRefWord(Val), getRefWord(TmpVal));

  // A value of another type than the declared one is refused.
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_RefTypeMismatch,
                         WasmEdge_TableInstanceSetData(TabStruct, One, 0)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_RefTypeMismatch,
                         WasmEdge_TableInstanceSetData(TabFunc, NewStruct, 0)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_RefTypeMismatch,
                         WasmEdge_TableInstanceSetData(TabFunc, TmpVal, 0)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_RefTypeMismatch,
                         WasmEdge_TableInstanceSetData(TabAny, Host, 0)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_RefTypeMismatch,
                         WasmEdge_GlobalInstanceSetValue(GlobStruct, One)));

  // A new table or global out of any module follows the same rule.
  WasmEdge_LimitContext *TabLim = WasmEdge_LimitCreate(1, false);
  WasmEdge_TableTypeContext *TabType =
      WasmEdge_TableTypeCreate(WasmEdge_ValTypeGenExternRef(), TabLim);
  WasmEdge_GlobalTypeContext *GlobType = WasmEdge_GlobalTypeCreate(
      WasmEdge_ValTypeGenExternRef(), WasmEdge_Mutability_Var);
  EXPECT_EQ(WasmEdge_TableInstanceCreateWithInit(TabType, Val), nullptr);
  EXPECT_EQ(WasmEdge_GlobalInstanceCreate(GlobType, Val), nullptr);
  WasmEdge_LimitDelete(TabLim);
  WasmEdge_TableTypeDelete(TabType);
  WasmEdge_GlobalTypeDelete(GlobType);
  EXPECT_TRUE(WasmEdge_VMReleaseRef(VM, TmpVal));
  EXPECT_TRUE(WasmEdge_VMReleaseRef(VM, Val));
  EXPECT_FALSE(WasmEdge_VMReleaseRef(VM, Val));
  WasmEdge_VMDelete(VM);
}

TEST(APIUnitTest, TableSizeDuringGrow) {
  // Test the size of a table on one thread while another thread grows it by 1,
  // 2000 times. Each size is between the old and the new size, and no size is
  // smaller than the size before it.
  WasmEdge_LimitContext *Lim =
      WasmEdge_LimitCreateWithMax(1, 3000, false, false);
  WasmEdge_TableTypeContext *TabType =
      WasmEdge_TableTypeCreate(WasmEdge_ValTypeGenFuncRef(), Lim);
  WasmEdge_LimitDelete(Lim);
  WasmEdge_TableInstanceContext *TabCxt = WasmEdge_TableInstanceCreate(TabType);
  WasmEdge_TableTypeDelete(TabType);
  ASSERT_NE(TabCxt, nullptr);
  std::atomic<bool> Done{false};
  std::thread Reader([&] {
    uint64_t Last = 1;
    while (!Done.load()) {
      const uint64_t Now = WasmEdge_TableInstanceGetSize(TabCxt);
      EXPECT_GE(Now, Last);
      EXPECT_LE(Now, 2001U);
      Last = Now;
    }
  });
  for (int I = 0; I < 2000; ++I) {
    EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_TableInstanceGrow(TabCxt, 1)));
  }
  Done.store(true);
  Reader.join();
  EXPECT_EQ(WasmEdge_TableInstanceGetSize(TabCxt), 2001U);
  WasmEdge_TableInstanceDelete(TabCxt);
}

TEST(APIUnitTest, FunctionInstanceInHeap) {
  auto *Heap = WasmEdge::Runtime::RefHeap::getGlobal();
  ASSERT_NE(Heap, nullptr);
  WasmEdge_FunctionTypeContext *FuncType =
      WasmEdge_FunctionTypeCreate(nullptr, 0, nullptr, 0);
  WasmEdge_FunctionInstanceContext *FuncCxt =
      WasmEdge_FunctionInstanceCreate(FuncType, externTerm, nullptr, 0);
  ASSERT_NE(FuncCxt, nullptr);
  EXPECT_NE(Heap->getOffset(FuncCxt), 0U);
  WasmEdge_FunctionInstanceDelete(FuncCxt);
  EXPECT_EQ(Heap->getOffset(FuncCxt), 0U);

  FuncCxt = WasmEdge_FunctionInstanceCreate(FuncType, externTerm, nullptr, 0);
  ASSERT_NE(FuncCxt, nullptr);
  WasmEdge_String Name = WasmEdge_StringCreateByCString("m");
  WasmEdge_ModuleInstanceContext *ModCxt = WasmEdge_ModuleInstanceCreate(Name);
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_ModuleInstanceAddFunction(ModCxt, Name, FuncCxt)));
  EXPECT_NE(Heap->getOffset(FuncCxt), 0U);

  // The parameter type (ref null 0) names the type itself out of a module, and
  // the type of the first function in the module. The caller keeps the
  // function.
  const auto RawType =
      WasmEdge::ValType(WasmEdge::TypeCode::RefNull, 0U).getRawData();
  WasmEdge_ValType RefType;
  std::copy(RawType.begin(), RawType.end(), RefType.Data);
  WasmEdge_FunctionTypeContext *TypedFuncType =
      WasmEdge_FunctionTypeCreate(&RefType, 1, nullptr, 0);
  ASSERT_NE(TypedFuncType, nullptr);
  WasmEdge_FunctionInstanceContext *TypedCxt =
      WasmEdge_FunctionInstanceCreate(TypedFuncType, externTerm, nullptr, 0);
  WasmEdge_FunctionTypeDelete(TypedFuncType);
  ASSERT_NE(TypedCxt, nullptr);
  const WasmEdge_String TypedName = WasmEdge_StringWrap("typed", 5);
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_TypeMismatch,
      WasmEdge_ModuleInstanceAddFunction(ModCxt, TypedName, TypedCxt)));
  EXPECT_EQ(WasmEdge_ModuleInstanceListFunctionLength(ModCxt), 1U);
  EXPECT_NE(Heap->getOffset(TypedCxt), 0U);
  WasmEdge_FunctionInstanceDelete(TypedCxt);
  EXPECT_EQ(Heap->getOffset(TypedCxt), 0U);

  WasmEdge_ModuleInstanceDelete(ModCxt);
  EXPECT_EQ(Heap->getOffset(FuncCxt), 0U);
  WasmEdge_StringDelete(Name);
  WasmEdge_FunctionTypeDelete(FuncType);
}

TEST(APIUnitTest, HostBoundaryEscapes) {
  // Test the references that the host passes to the runtime and reads from it.
  // The owner releases a module after each case. The module stays pending, and
  // its finalizer does not run, if a reference of its function left it.
  //
  //   1.  A function with no module gets the mark as an argument of a call or
  //       an async call, and from both setters. The module that adopts it later
  //       escapes. The value alone sets no mark.
  //   2.  Each getter marks the module of a function that a container of the
  //       same module holds. The store by the setter does not.
  WasmEdge::Subprocess::runWithPendingModules([] {
    const WasmEdge_String Name = WasmEdge_StringWrap("f", 1);
    const WasmEdge_ValType FuncRef = WasmEdge_ValTypeGenFuncRef();
    WasmEdge_ExecutorContext *const Exec =
        WasmEdge_ExecutorCreate(nullptr, nullptr);
    WasmEdge_FunctionTypeContext *const Nop =
        WasmEdge_FunctionTypeCreate(nullptr, 0, nullptr, 0);
    WasmEdge_FunctionTypeContext *const TakeType =
        WasmEdge_FunctionTypeCreate(&FuncRef, 1, nullptr, 0);
    const WasmEdge_HostFunc_t Body =
        [](void *, const WasmEdge_CallingFrameContext *, const WasmEdge_Value *,
           WasmEdge_Value *) { return WasmEdge_Result_Success; };
    WasmEdge_FunctionInstanceContext *const Take =
        WasmEdge_FunctionInstanceCreate(TakeType, Body, nullptr, 0);
    const auto MakeTable = [&FuncRef] {
      WasmEdge_LimitContext *const Limit = WasmEdge_LimitCreate(1, false);
      WasmEdge_TableTypeContext *const Type =
          WasmEdge_TableTypeCreate(FuncRef, Limit);
      WasmEdge_TableInstanceContext *const Table =
          WasmEdge_TableInstanceCreate(Type);
      WasmEdge_TableTypeDelete(Type);
      WasmEdge_LimitDelete(Limit);
      return Table;
    };
    const auto MakeGlobal = [&FuncRef] {
      WasmEdge_GlobalTypeContext *const Type =
          WasmEdge_GlobalTypeCreate(FuncRef, WasmEdge_Mutability_Var);
      WasmEdge_GlobalInstanceContext *const Global =
          WasmEdge_GlobalInstanceCreate(Type,
                                        WasmEdge_ValueGenFuncRef(nullptr));
      WasmEdge_GlobalTypeDelete(Type);
      return Global;
    };
    const auto MakeModule = [&Name](uint32_t &Ended) {
      return WasmEdge_ModuleInstanceCreateWithData(
          Name, &Ended, [](void *Data) { ++*static_cast<uint32_t *>(Data); });
    };

    // 1. A function with no module.
    WasmEdge_TableInstanceContext *const Table = MakeTable();
    WasmEdge_GlobalInstanceContext *const Global = MakeGlobal();
    struct Entry {
      const char *Name;
      bool Escaped;
      std::function<void(const WasmEdge_Value &)> Pass;
    };
    const std::array<Entry, 5> Entries{
        {{"value", false, [](const WasmEdge_Value &) {}},
         {"call", true,
          [&](const WasmEdge_Value &Val) {
            EXPECT_TRUE(WasmEdge_ResultOK(
                WasmEdge_ExecutorInvoke(Exec, Take, &Val, 1, nullptr, 0)));
          }},
         {"async call", true,
          [&](const WasmEdge_Value &Val) {
            WasmEdge_Async *const Call =
                WasmEdge_ExecutorAsyncInvoke(Exec, Take, &Val, 1);
            EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_AsyncGet(Call, nullptr, 0)));
            WasmEdge_AsyncDelete(Call);
          }},
         {"table setter", true,
          [&](const WasmEdge_Value &Val) {
            EXPECT_TRUE(WasmEdge_ResultOK(
                WasmEdge_TableInstanceSetData(Table, Val, 0)));
          }},
         {"global setter", true, [&](const WasmEdge_Value &Val) {
            EXPECT_TRUE(WasmEdge_ResultOK(
                WasmEdge_GlobalInstanceSetValue(Global, Val)));
          }}}};
    for (const auto &E : Entries) {
      SCOPED_TRACE(E.Name);
      WasmEdge_FunctionInstanceContext *const Func =
          WasmEdge_FunctionInstanceCreate(Nop, Body, nullptr, 0);
      E.Pass(WasmEdge_ValueGenFuncRef(Func));
      uint32_t Ended = 0;
      WasmEdge_ModuleInstanceContext *const Mod = MakeModule(Ended);
      EXPECT_TRUE(WasmEdge_ResultOK(
          WasmEdge_ModuleInstanceAddFunction(Mod, Name, Func)));
      WasmEdge_ModuleInstanceDelete(Mod);
      EXPECT_EQ(Ended, E.Escaped ? 0U : 1U);
    }

    // 2. The getters.
    using Getter = std::function<void(const WasmEdge_TableInstanceContext *,
                                      const WasmEdge_GlobalInstanceContext *,
                                      WasmEdge_Value &)>;
    const std::array<std::pair<const char *, Getter>, 5> Getters{
        {{"no getter", nullptr},
         {"table",
          [](const auto *Tab, const auto *, WasmEdge_Value &Val) {
            EXPECT_TRUE(
                WasmEdge_ResultOK(WasmEdge_TableInstanceGetData(Tab, &Val, 0)));
          }},
         {"global",
          [](const auto *, const auto *Glob, WasmEdge_Value &Val) {
            Val = WasmEdge_GlobalInstanceGetValue(Glob);
          }},
         {"retained table",
          [Exec](const auto *Tab, const auto *, WasmEdge_Value &Val) {
            EXPECT_TRUE(WasmEdge_ResultOK(
                WasmEdge_TableInstanceGetDataRetained(Exec, Tab, &Val, 0)));
          }},
         {"retained global",
          [Exec](const auto *, const auto *Glob, WasmEdge_Value &Val) {
            EXPECT_TRUE(WasmEdge_ResultOK(
                WasmEdge_GlobalInstanceGetValueRetained(Exec, Glob, &Val)));
          }}}};
    for (const auto &[What, Get] : Getters) {
      SCOPED_TRACE(What);
      uint32_t Ended = 0;
      WasmEdge_ModuleInstanceContext *const Mod = MakeModule(Ended);
      WasmEdge_FunctionInstanceContext *const Func =
          WasmEdge_FunctionInstanceCreate(Nop, Body, nullptr, 0);
      WasmEdge_TableInstanceContext *const Tab = MakeTable();
      WasmEdge_GlobalInstanceContext *const Glob = MakeGlobal();
      EXPECT_TRUE(WasmEdge_ResultOK(
          WasmEdge_ModuleInstanceAddFunction(Mod, Name, Func)));
      EXPECT_TRUE(
          WasmEdge_ResultOK(WasmEdge_ModuleInstanceAddTable(Mod, Name, Tab)));
      EXPECT_TRUE(
          WasmEdge_ResultOK(WasmEdge_ModuleInstanceAddGlobal(Mod, Name, Glob)));
      const WasmEdge_Value Ref = WasmEdge_ValueGenFuncRef(Func);
      EXPECT_TRUE(
          WasmEdge_ResultOK(WasmEdge_TableInstanceSetData(Tab, Ref, 0)));
      EXPECT_TRUE(
          WasmEdge_ResultOK(WasmEdge_GlobalInstanceSetValue(Glob, Ref)));
      if (Get) {
        WasmEdge_Value Val = WasmEdge_ValueGenI32(0);
        Get(Tab, Glob, Val);
        EXPECT_EQ(WasmEdge_ValueGetFuncRef(Val), Func);
      }
      WasmEdge_ModuleInstanceDelete(Mod);
      EXPECT_EQ(Ended, Get ? 0U : 1U);
    }

    WasmEdge_TableInstanceDelete(Table);
    WasmEdge_GlobalInstanceDelete(Global);
    WasmEdge_FunctionInstanceDelete(Take);
    WasmEdge_FunctionTypeDelete(TakeType);
    WasmEdge_FunctionTypeDelete(Nop);
    WasmEdge_ExecutorDelete(Exec);
  });
}

TEST(APIUnitTest, ModuleInstanceRecordsMissingFunction) {
  WasmEdge_String Name = WasmEdge_StringCreateByCString("plugin");
  WasmEdge_ModuleInstanceContext *Mod = WasmEdge_ModuleInstanceCreate(Name);
  WasmEdge_StringDelete(Name);
  ASSERT_NE(Mod, nullptr);
  const auto *Inst =
      reinterpret_cast<const WasmEdge::Runtime::Instance::ModuleInstance *>(
          Mod);
  EXPECT_FALSE(Inst->getHostAddError());
  Name = WasmEdge_StringCreateByCString("func");
  EXPECT_FALSE(WasmEdge_ResultOK(
      WasmEdge_ModuleInstanceAddFunction(Mod, Name, nullptr)));
  WasmEdge_StringDelete(Name);
  ASSERT_TRUE(Inst->getHostAddError());
  EXPECT_EQ(*Inst->getHostAddError(),
            WasmEdge::ErrCode::Value::WrongInstanceAddress);
  WasmEdge_ModuleInstanceDelete(Mod);
}

TEST(APIUnitTest, FinalizedModuleInstanceRecordsNothing) {
  WasmEdge_String Name = WasmEdge_StringCreateByCString("plugin");
  WasmEdge_ModuleInstanceContext *Mod = WasmEdge_ModuleInstanceCreate(Name);
  WasmEdge_StringDelete(Name);
  ASSERT_NE(Mod, nullptr);
  const auto *Inst =
      reinterpret_cast<const WasmEdge::Runtime::Instance::ModuleInstance *>(
          Mod);
  Inst->finalizeInstantiation();
  Name = WasmEdge_StringCreateByCString("func");
  EXPECT_FALSE(WasmEdge_ResultOK(
      WasmEdge_ModuleInstanceAddFunction(Mod, Name, nullptr)));
  WasmEdge_StringDelete(Name);
  EXPECT_FALSE(Inst->getHostAddError());
  WasmEdge_ModuleInstanceDelete(Mod);
}

TEST(APIUnitTest, AddAfterRegistrationIsRefused) {
  // Test the functions that add an export to a registered module instance.
  //
  //   1.  Each of the four gives WrongVMWorkflow and adds nothing.
  //   2.  The caller still owns the table, the memory, and the global.
  //   3.  A second module instance takes the function, and a call through that
  //       instance works.
  const WasmEdge_String Name = WasmEdge_StringWrap("x", 1);
  const WasmEdge_String OtherName = WasmEdge_StringWrap("other", 5);
  const WasmEdge_ValType I32 = WasmEdge_ValTypeGenI32();
  WasmEdge_VMContext *const VM = WasmEdge_VMCreate(nullptr, nullptr);
  ASSERT_NE(VM, nullptr);
  WasmEdge_ModuleInstanceContext *const Mod =
      WasmEdge_ModuleInstanceCreate(WasmEdge_StringWrap("host", 4));
  WasmEdge_ModuleInstanceContext *const Other =
      WasmEdge_ModuleInstanceCreate(OtherName);
  ASSERT_NE(Mod, nullptr);
  ASSERT_NE(Other, nullptr);
  ASSERT_TRUE(WasmEdge_ResultOK(WasmEdge_VMRegisterModuleFromImport(VM, Mod)));

  WasmEdge_FunctionTypeContext *const FuncType =
      WasmEdge_FunctionTypeCreate(nullptr, 0, &I32, 1);
  WasmEdge_FunctionInstanceContext *const Func =
      WasmEdge_FunctionInstanceCreate(
          FuncType,
          [](void *, const WasmEdge_CallingFrameContext *,
             const WasmEdge_Value *, WasmEdge_Value *Out) {
            Out[0] = WasmEdge_ValueGenI32(42);
            return WasmEdge_Result_Success;
          },
          nullptr, 0);
  WasmEdge_FunctionTypeDelete(FuncType);
  WasmEdge_LimitContext *const Limit =
      WasmEdge_LimitCreateWithMax(1, 2, false, false);
  WasmEdge_TableTypeContext *const TabType =
      WasmEdge_TableTypeCreate(WasmEdge_ValTypeGenFuncRef(), Limit);
  WasmEdge_TableInstanceContext *const Tab =
      WasmEdge_TableInstanceCreate(TabType);
  WasmEdge_TableTypeDelete(TabType);
  WasmEdge_MemoryTypeContext *const MemType = WasmEdge_MemoryTypeCreate(Limit);
  WasmEdge_MemoryInstanceContext *const Mem =
      WasmEdge_MemoryInstanceCreate(MemType);
  WasmEdge_MemoryTypeDelete(MemType);
  WasmEdge_LimitDelete(Limit);
  WasmEdge_GlobalTypeContext *const GlobType =
      WasmEdge_GlobalTypeCreate(I32, WasmEdge_Mutability_Const);
  WasmEdge_GlobalInstanceContext *const Glob =
      WasmEdge_GlobalInstanceCreate(GlobType, WasmEdge_ValueGenI32(666));
  WasmEdge_GlobalTypeDelete(GlobType);
  ASSERT_NE(Func, nullptr);
  ASSERT_NE(Tab, nullptr);
  ASSERT_NE(Mem, nullptr);
  ASSERT_NE(Glob, nullptr);

  // 1. Each of the four gives WrongVMWorkflow and adds nothing.
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                         WasmEdge_ModuleInstanceAddFunction(Mod, Name, Func)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                         WasmEdge_ModuleInstanceAddTable(Mod, Name, Tab)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                         WasmEdge_ModuleInstanceAddMemory(Mod, Name, Mem)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                         WasmEdge_ModuleInstanceAddGlobal(Mod, Name, Glob)));
  EXPECT_EQ(WasmEdge_ModuleInstanceListFunctionLength(Mod), 0U);
  EXPECT_EQ(WasmEdge_ModuleInstanceListTableLength(Mod), 0U);
  EXPECT_EQ(WasmEdge_ModuleInstanceListMemoryLength(Mod), 0U);
  EXPECT_EQ(WasmEdge_ModuleInstanceListGlobalLength(Mod), 0U);

  // 2. The caller still owns the table, the memory, and the global.
  EXPECT_EQ(WasmEdge_TableInstanceGetSize(Tab), 1U);
  EXPECT_EQ(WasmEdge_MemoryInstanceGetPageSize(Mem), 1U);
  EXPECT_EQ(WasmEdge_ValueGetI32(WasmEdge_GlobalInstanceGetValue(Glob)), 666);
  WasmEdge_TableInstanceDelete(Tab);
  WasmEdge_MemoryInstanceDelete(Mem);
  WasmEdge_GlobalInstanceDelete(Glob);

  // 3. A second module instance takes the function, and a call works.
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_ModuleInstanceAddFunction(Other, Name, Func)));
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_VMRegisterModuleFromImport(VM, Other)));
  WasmEdge_Value Ret = WasmEdge_ValueGenI32(0);
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_VMExecuteRegistered(VM, OtherName, Name, nullptr, 0, &Ret, 1)));
  EXPECT_EQ(WasmEdge_ValueGetI32(Ret), 42);
  WasmEdge_VMDelete(VM);
  WasmEdge_ModuleInstanceDelete(Other);
  WasmEdge_ModuleInstanceDelete(Mod);
}

#if defined(__ELF__) &&                                                        \
    (defined(__GLIBC__) || (defined(__ANDROID__) && __ANDROID_API__ >= 24))
TEST(APIUnitTest, VersionedAddRecordsMissingFunction) {
  using AddFunctionT =
      void (*)(WasmEdge_ModuleInstanceContext *, const WasmEdge_String,
               WasmEdge_FunctionInstanceContext *);
  auto AddFunction = reinterpret_cast<AddFunctionT>(dlvsym(
      RTLD_DEFAULT, "WasmEdge_ModuleInstanceAddFunction", "WASMEDGE_0.16"));
  ASSERT_NE(AddFunction, nullptr);
  WasmEdge_String Name = WasmEdge_StringCreateByCString("func");
  for (const bool Finalized : {false, true}) {
    WasmEdge_ModuleInstanceContext *Mod = WasmEdge_ModuleInstanceCreate(Name);
    ASSERT_NE(Mod, nullptr);
    const auto *Inst =
        reinterpret_cast<const WasmEdge::Runtime::Instance::ModuleInstance *>(
            Mod);
    if (Finalized) {
      Inst->finalizeInstantiation();
    }
    AddFunction(Mod, Name, nullptr);
    EXPECT_EQ(Inst->getHostAddError().has_value(), !Finalized) << Finalized;
    if (!Finalized && Inst->getHostAddError()) {
      EXPECT_EQ(*Inst->getHostAddError(),
                WasmEdge::ErrCode::Value::WrongInstanceAddress);
    }
    WasmEdge_ModuleInstanceDelete(Mod);
  }
  WasmEdge_StringDelete(Name);
}
#endif

TEST(APIUnitTest, ModuleInstance) {
  WasmEdge_String HostName;
  WasmEdge_ConfigureContext *Conf = nullptr;
  WasmEdge_VMContext *VM = nullptr;
  WasmEdge_ModuleInstanceContext *HostMod = nullptr;
  WasmEdge_FunctionTypeContext *HostFType = nullptr;
  WasmEdge_TableTypeContext *HostTType = nullptr;
  WasmEdge_MemoryTypeContext *HostMType = nullptr;
  WasmEdge_GlobalTypeContext *HostGType = nullptr;
  WasmEdge_FunctionInstanceContext *HostFunc = nullptr;
  WasmEdge_TableInstanceContext *HostTable = nullptr;
  WasmEdge_MemoryInstanceContext *HostMemory = nullptr;
  WasmEdge_GlobalInstanceContext *HostGlobal = nullptr;
  auto HostFinalizer = [](void *Data) {
    fmt::print("Data address: {}\n"sv, Data);
  };
  WasmEdge_ValType Param[2], Result[1];

  // Create module instance with name ""
  HostMod = WasmEdge_ModuleInstanceCreate({/* Length */ 0, /* Buf */ nullptr});
  EXPECT_NE(HostMod, nullptr);
  EXPECT_EQ(WasmEdge_ModuleInstanceGetHostData(HostMod), nullptr);
  EXPECT_EQ(WasmEdge_ModuleInstanceGetHostData(nullptr), nullptr);
  WasmEdge_ModuleInstanceDelete(HostMod);

  // Create module instance with empty host data and finalizer
  HostMod = WasmEdge_ModuleInstanceCreateWithData(
      {/* Length */ 0, /* Buf */ nullptr}, nullptr, nullptr);
  EXPECT_NE(HostMod, nullptr);
  EXPECT_EQ(WasmEdge_ModuleInstanceGetHostData(HostMod), nullptr);
  WasmEdge_ModuleInstanceDelete(HostMod);

  // Create module instance with host data and finalizer
  HostMod = WasmEdge_ModuleInstanceCreateWithData(
      {/* Length */ 0, /* Buf */ nullptr}, nullptr, HostFinalizer);
  EXPECT_NE(HostMod, nullptr);
  EXPECT_EQ(WasmEdge_ModuleInstanceGetHostData(HostMod), nullptr);
  WasmEdge_ModuleInstanceDelete(HostMod);
  HostMod = WasmEdge_ModuleInstanceCreateWithData(
      {/* Length */ 0, /* Buf */ nullptr}, &HostName, nullptr);
  EXPECT_NE(HostMod, nullptr);
  EXPECT_EQ(WasmEdge_ModuleInstanceGetHostData(HostMod), &HostName);
  WasmEdge_ModuleInstanceDelete(HostMod);
  HostMod = WasmEdge_ModuleInstanceCreateWithData(
      {/* Length */ 0, /* Buf */ nullptr}, &HostName, HostFinalizer);
  EXPECT_NE(HostMod, nullptr);
  EXPECT_EQ(WasmEdge_ModuleInstanceGetHostData(HostMod), &HostName);
  WasmEdge_ModuleInstanceDelete(HostMod);

  // Create module instance with name "extern"
  HostName = WasmEdge_StringCreateByCString("extern");
  HostMod = WasmEdge_ModuleInstanceCreate(HostName);
  EXPECT_NE(HostMod, nullptr);
  EXPECT_TRUE(WasmEdge_StringIsEqual(
      HostName, WasmEdge_ModuleInstanceGetModuleName(HostMod)));
  WasmEdge_StringDelete(HostName);

  // Add host function "func-add": {externref, i32} -> {i32}
  Param[0] = WasmEdge_ValTypeGenExternRef();
  Param[1] = WasmEdge_ValTypeGenI32();
  Result[0] = WasmEdge_ValTypeGenI32();
  HostFType = WasmEdge_FunctionTypeCreate(Param, 2, Result, 1);
  HostFunc = WasmEdge_FunctionInstanceCreate(HostFType, externAdd, nullptr, 0);
  EXPECT_NE(HostFunc, nullptr);
  HostName = WasmEdge_StringCreateByCString("func-add");
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_WrongVMWorkflow,
      WasmEdge_ModuleInstanceAddFunction(nullptr, HostName, HostFunc)));
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_WrongVMWorkflow,
      WasmEdge_ModuleInstanceAddFunction(HostMod, HostName, nullptr)));
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_ModuleInstanceAddFunction(HostMod, HostName, HostFunc)));
  WasmEdge_FunctionTypeDelete(HostFType);
  WasmEdge_StringDelete(HostName);

  // Add host table "table"
  WasmEdge_LimitContext *TabLimit =
      WasmEdge_LimitCreateWithMax(1, 3, false, false);
  HostTType = WasmEdge_TableTypeCreate(WasmEdge_ValTypeGenFuncRef(), TabLimit);
  WasmEdge_LimitDelete(TabLimit);
  HostTable = WasmEdge_TableInstanceCreate(HostTType);
  EXPECT_NE(HostTable, nullptr);
  HostName = WasmEdge_StringCreateByCString("table");
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_WrongVMWorkflow,
      WasmEdge_ModuleInstanceAddTable(nullptr, HostName, HostTable)));
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                 WasmEdge_ModuleInstanceAddTable(HostMod, HostName, nullptr)));
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_ModuleInstanceAddTable(HostMod, HostName, HostTable)));
  WasmEdge_TableTypeDelete(HostTType);
  WasmEdge_StringDelete(HostName);

  // Add host memory "memory"
  WasmEdge_LimitContext *MemLimit =
      WasmEdge_LimitCreateWithMax(1, 2, false, false);
  HostMType = WasmEdge_MemoryTypeCreate(MemLimit);
  WasmEdge_LimitDelete(MemLimit);
  HostMemory = WasmEdge_MemoryInstanceCreate(HostMType);
  EXPECT_NE(HostMemory, nullptr);
  HostName = WasmEdge_StringCreateByCString("memory");
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_WrongVMWorkflow,
      WasmEdge_ModuleInstanceAddMemory(nullptr, HostName, HostMemory)));
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                 WasmEdge_ModuleInstanceAddMemory(HostMod, HostName, nullptr)));
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_ModuleInstanceAddMemory(HostMod, HostName, HostMemory)));
  WasmEdge_MemoryTypeDelete(HostMType);
  WasmEdge_StringDelete(HostName);

  // Add host global "global_i32": const 666
  HostGType = WasmEdge_GlobalTypeCreate(WasmEdge_ValTypeGenI32(),
                                        WasmEdge_Mutability_Const);
  HostGlobal =
      WasmEdge_GlobalInstanceCreate(HostGType, WasmEdge_ValueGenI32(666));
  EXPECT_NE(HostGlobal, nullptr);
  HostName = WasmEdge_StringCreateByCString("global_i32");
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_WrongVMWorkflow,
      WasmEdge_ModuleInstanceAddGlobal(nullptr, HostName, HostGlobal)));
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                 WasmEdge_ModuleInstanceAddGlobal(HostMod, HostName, nullptr)));
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_ModuleInstanceAddGlobal(HostMod, HostName, HostGlobal)));
  WasmEdge_GlobalTypeDelete(HostGType);
  WasmEdge_StringDelete(HostName);

  // Delete module instance.
  WasmEdge_ModuleInstanceDelete(HostMod);

  // Create WASI.
  HostMod = WasmEdge_ModuleInstanceCreateWASI(Args, 2, Envs, 3, Preopens, 5);
  EXPECT_NE(HostMod, nullptr);
  WasmEdge_ModuleInstanceDelete(HostMod);
  HostMod =
      WasmEdge_ModuleInstanceCreateWASI(nullptr, 0, nullptr, 0, nullptr, 0);
  EXPECT_NE(HostMod, nullptr);
  WasmEdge_ModuleInstanceDelete(HostMod);
  HostMod = WasmEdge_ModuleInstanceCreateWASI(Args, 0, Envs, 3, Preopens, 5);
  EXPECT_NE(HostMod, nullptr);
  // Check the Native Handler
  {
    // STDIN
#if WASMEDGE_OS_WINDOWS
    const uint64_t StdIn = reinterpret_cast<uint64_t>(
        WasmEdge::winapi::GetStdHandle(WasmEdge::winapi::STD_INPUT_HANDLE_));
#else
    const uint64_t StdIn = STDIN_FILENO;
#endif
    uint64_t NativeHandler = 100;
    auto RetStatus =
        WasmEdge_ModuleInstanceWASIGetNativeHandler(HostMod, 0, &NativeHandler);
    EXPECT_EQ(RetStatus, 0);
    EXPECT_EQ(NativeHandler, StdIn);
  }
  {
    // STDOUT
#if WASMEDGE_OS_WINDOWS
    const uint64_t StdOut = reinterpret_cast<uint64_t>(
        WasmEdge::winapi::GetStdHandle(WasmEdge::winapi::STD_OUTPUT_HANDLE_));
#else
    const uint64_t StdOut = STDOUT_FILENO;
#endif
    uint64_t NativeHandler = 100;
    auto RetStatus =
        WasmEdge_ModuleInstanceWASIGetNativeHandler(HostMod, 1, &NativeHandler);
    EXPECT_EQ(RetStatus, 0);
    EXPECT_EQ(NativeHandler, StdOut);
  }
  {
    // STDERR
#if WASMEDGE_OS_WINDOWS
    const uint64_t StdErr = reinterpret_cast<uint64_t>(
        WasmEdge::winapi::GetStdHandle(WasmEdge::winapi::STD_ERROR_HANDLE_));
#else
    const uint64_t StdErr = STDERR_FILENO;
#endif
    uint64_t NativeHandler = 100;
    auto RetStatus =
        WasmEdge_ModuleInstanceWASIGetNativeHandler(HostMod, 2, &NativeHandler);
    EXPECT_EQ(RetStatus, 0);
    EXPECT_EQ(NativeHandler, StdErr);
  }
  {
    // non-existed fd
    uint64_t NativeHandler = 100;
    auto RetStatus = WasmEdge_ModuleInstanceWASIGetNativeHandler(
        HostMod, 9527, &NativeHandler);
    EXPECT_EQ(RetStatus, 2);
    EXPECT_EQ(NativeHandler, 100);
  }
  // Get WASI exit code.
  EXPECT_EQ(WasmEdge_ModuleInstanceWASIGetExitCode(HostMod), EXIT_SUCCESS);
  EXPECT_EQ(WasmEdge_ModuleInstanceWASIGetExitCode(nullptr), EXIT_FAILURE);
  WasmEdge_ModuleInstanceDelete(HostMod);

  // Create WASI with the file descriptors of STDOUT and STDERR swapped.
  HostMod = WasmEdge_ModuleInstanceCreateWASIWithFds(Args, 2, Envs, 3, Preopens,
                                                     5, 0, 2, 1);
  EXPECT_NE(HostMod, nullptr);
#if !WASMEDGE_OS_WINDOWS
  {
    uint64_t NativeHandler = 100;
    auto RetStatus =
        WasmEdge_ModuleInstanceWASIGetNativeHandler(HostMod, 1, &NativeHandler);
    EXPECT_EQ(RetStatus, 0);
    EXPECT_EQ(NativeHandler, static_cast<uint64_t>(STDERR_FILENO));
    RetStatus =
        WasmEdge_ModuleInstanceWASIGetNativeHandler(HostMod, 2, &NativeHandler);
    EXPECT_EQ(RetStatus, 0);
    EXPECT_EQ(NativeHandler, static_cast<uint64_t>(STDOUT_FILENO));
  }
#endif
  WasmEdge_ModuleInstanceDelete(HostMod);
  // Initializing a null module or a module other than WASI does nothing.
  WasmEdge_ModuleInstanceInitWASIWithFds(nullptr, Args, 2, Envs, 3, Preopens, 5,
                                         0, 1, 2);
  EXPECT_TRUE(true);
  HostName = WasmEdge_StringCreateByCString("extern");
  HostMod = WasmEdge_ModuleInstanceCreate(HostName);
  WasmEdge_StringDelete(HostName);
  WasmEdge_ModuleInstanceInitWASIWithFds(HostMod, Args, 2, Envs, 3, Preopens, 5,
                                         0, 1, 2);
  EXPECT_EQ(WasmEdge_ModuleInstanceWASIGetExitCode(HostMod), EXIT_FAILURE);
  WasmEdge_ModuleInstanceInitWASI(HostMod, Args, 2, Envs, 3, Preopens, 5);
  EXPECT_EQ(WasmEdge_ModuleInstanceWASIGetExitCode(HostMod), EXIT_FAILURE);
  // A null module and a module other than WASI have no native handler.
  uint64_t NoHandler = 100;
  EXPECT_EQ(WasmEdge_ModuleInstanceWASIGetNativeHandler(nullptr, 0, &NoHandler),
            1U);
  EXPECT_EQ(WasmEdge_ModuleInstanceWASIGetNativeHandler(HostMod, 0, &NoHandler),
            2U);
  EXPECT_EQ(NoHandler, 100U);
  WasmEdge_ModuleInstanceDelete(HostMod);

  // Initialize WASI in the VM.
  Conf = WasmEdge_ConfigureCreate();
  WasmEdge_ConfigureAddHostRegistration(Conf, WasmEdge_HostRegistration_Wasi);
  VM = WasmEdge_VMCreate(Conf, nullptr);
  WasmEdge_ConfigureDelete(Conf);
  HostMod =
      WasmEdge_VMGetImportModuleContext(VM, WasmEdge_HostRegistration_Wasi);
  EXPECT_NE(HostMod, nullptr);
  WasmEdge_ModuleInstanceInitWASI(nullptr, Args, 2, Envs, 3, Preopens, 5);
  EXPECT_TRUE(true);
  WasmEdge_ModuleInstanceInitWASI(HostMod, Args, 2, Envs, 3, Preopens, 5);
  EXPECT_TRUE(true);
  // Get WASI exit code.
  EXPECT_EQ(WasmEdge_ModuleInstanceWASIGetExitCode(HostMod), EXIT_SUCCESS);
  EXPECT_EQ(WasmEdge_ModuleInstanceWASIGetExitCode(nullptr), EXIT_FAILURE);
  WasmEdge_VMDelete(VM);
}

TEST(APIUnitTest, Async) {
  WasmEdge_VMContext *VM = WasmEdge_VMCreate(nullptr, nullptr);
  WasmEdge_StoreContext *Store = WasmEdge_StoreCreate();
  WasmEdge_ExecutorContext *Exec = WasmEdge_ExecutorCreate(nullptr, nullptr);
  WasmEdge_ModuleInstanceContext *HostMod = createExternModule("extern");
  WasmEdge_VMRegisterModuleFromImport(VM, HostMod);
  WasmEdge_String ModName, ModName2, FuncName, FuncName2;
  WasmEdge_Value P[10], R[10];
  WasmEdge_Async *Async = nullptr;

  ModName = WasmEdge_StringCreateByCString("reg-wasm-buffer");
  ModName2 = WasmEdge_StringCreateByCString("reg-wasm-error");
  FuncName = WasmEdge_StringCreateByCString("func-mul-2");
  FuncName2 = WasmEdge_StringCreateByCString("func-mul-3");
  P[0] = WasmEdge_ValueGenI32(123);
  P[1] = WasmEdge_ValueGenI32(456);

  // Prepare TPath.
  hexToFile(TestWasm, TPath);
  // WASM from a file.
  std::vector<uint8_t> Buf;
  EXPECT_TRUE(readToVector(TPath, Buf));

  // Load and validate to a Wasm AST.
  WasmEdge_LoaderContext *Loader = WasmEdge_LoaderCreate(nullptr);
  WasmEdge_ASTModuleContext *Mod = nullptr;
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_LoaderParseFromFile(Loader, &Mod, TPath)));
  WasmEdge_LoaderDelete(Loader);
  EXPECT_NE(Mod, nullptr);
  WasmEdge_ValidatorContext *Validator = WasmEdge_ValidatorCreate(nullptr);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_ValidatorValidate(Validator, Mod)));
  WasmEdge_ValidatorDelete(Validator);

  // Async deletion
  WasmEdge_AsyncDelete(nullptr);
  EXPECT_TRUE(true);

  // Async wait and waitfor
  WasmEdge_AsyncWait(nullptr);
  EXPECT_TRUE(true);
  EXPECT_FALSE(WasmEdge_AsyncWaitFor(nullptr, 1234));

  // Async cancel
  WasmEdge_AsyncCancel(nullptr);
  EXPECT_TRUE(true);

  // Async get returns length
  EXPECT_EQ(WasmEdge_AsyncGetReturnsLength(nullptr), 0);

  // Async run from a file.
  R[0] = WasmEdge_ValueGenI32(0);
  R[1] = WasmEdge_ValueGenI32(0);
  // Success case
  Async = WasmEdge_VMAsyncRunWasmFromFile(VM, TPath, FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  WasmEdge_AsyncWait(Async);
  EXPECT_EQ(WasmEdge_AsyncGetReturnsLength(Async), 2);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_AsyncGet(Async, R, 2)));
  EXPECT_EQ(246, WasmEdge_ValueGetI32(R[0]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
  EXPECT_EQ(912, WasmEdge_ValueGetI32(R[1]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[1].Type));
  WasmEdge_AsyncDelete(Async);
  // VM nullptr case
  Async = WasmEdge_VMAsyncRunWasmFromFile(nullptr, TPath, FuncName, P, 2);
  EXPECT_EQ(Async, nullptr);
  // File path nullptr case
  Async = WasmEdge_VMAsyncRunWasmFromFile(VM, nullptr, FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_IllegalPath, WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  // File path not found case
  Async = WasmEdge_VMAsyncRunWasmFromFile(VM, "no_file", FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_IllegalPath, WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  // Function type mismatch
  Async = WasmEdge_VMAsyncRunWasmFromFile(VM, TPath, FuncName, P, 1);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  // Function type mismatch
  Async = WasmEdge_VMAsyncRunWasmFromFile(VM, TPath, FuncName, nullptr, 0);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  // Function type mismatch
  Async = WasmEdge_VMAsyncRunWasmFromFile(VM, TPath, FuncName, nullptr, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  // Function type mismatch
  P[0] = WasmEdge_ValueGenI64(123);
  Async = WasmEdge_VMAsyncRunWasmFromFile(VM, TPath, FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  P[0] = WasmEdge_ValueGenI32(123);
  // Function not found
  Async = WasmEdge_VMAsyncRunWasmFromFile(VM, TPath, FuncName2, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncNotFound,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  // Discard result.
  R[0] = WasmEdge_ValueGenI32(0);
  R[1] = WasmEdge_ValueGenI32(0);
  Async = WasmEdge_VMAsyncRunWasmFromFile(VM, TPath, FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_AsyncGet(Async, R, 1)));
  WasmEdge_AsyncDelete(Async);
  EXPECT_EQ(246, WasmEdge_ValueGetI32(R[0]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
  EXPECT_EQ(0, WasmEdge_ValueGetI32(R[1]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[1].Type));
  // Discard result.
  Async = WasmEdge_VMAsyncRunWasmFromFile(VM, TPath, FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_AsyncGet(Async, nullptr, 0)));
  WasmEdge_AsyncDelete(Async);
  // Discard result.
  Async = WasmEdge_VMAsyncRunWasmFromFile(VM, TPath, FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_AsyncGet(Async, nullptr, 1)));
  WasmEdge_AsyncDelete(Async);

  // Async run from buffer
  R[0] = WasmEdge_ValueGenI32(0);
  R[1] = WasmEdge_ValueGenI32(0);
  // Success case
  Async = WasmEdge_VMAsyncRunWasmFromBuffer(
      VM, Buf.data(), static_cast<uint32_t>(Buf.size()), FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  WasmEdge_AsyncWait(Async);
  EXPECT_EQ(WasmEdge_AsyncGetReturnsLength(Async), 2);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_AsyncGet(Async, R, 2)));
  EXPECT_EQ(246, WasmEdge_ValueGetI32(R[0]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
  EXPECT_EQ(912, WasmEdge_ValueGetI32(R[1]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[1].Type));
  WasmEdge_AsyncDelete(Async);
  // VM nullptr case
  Async = WasmEdge_VMAsyncRunWasmFromBuffer(
      nullptr, Buf.data(), static_cast<uint32_t>(Buf.size()), FuncName, P, 2);
  EXPECT_EQ(Async, nullptr);
  // Buffer nullptr case
  Async = WasmEdge_VMAsyncRunWasmFromBuffer(VM, nullptr, 0, FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_UnexpectedEnd,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  // Function type mismatch
  Async = WasmEdge_VMAsyncRunWasmFromBuffer(
      VM, Buf.data(), static_cast<uint32_t>(Buf.size()), FuncName, P, 1);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  // Function type mismatch
  Async = WasmEdge_VMAsyncRunWasmFromBuffer(
      VM, Buf.data(), static_cast<uint32_t>(Buf.size()), FuncName, nullptr, 0);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  // Function type mismatch
  Async = WasmEdge_VMAsyncRunWasmFromBuffer(
      VM, Buf.data(), static_cast<uint32_t>(Buf.size()), FuncName, nullptr, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  // Function type mismatch
  P[0] = WasmEdge_ValueGenI64(123);
  Async = WasmEdge_VMAsyncRunWasmFromBuffer(
      VM, Buf.data(), static_cast<uint32_t>(Buf.size()), FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  P[0] = WasmEdge_ValueGenI32(123);
  // Function not found
  Async = WasmEdge_VMAsyncRunWasmFromBuffer(
      VM, Buf.data(), static_cast<uint32_t>(Buf.size()), FuncName2, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncNotFound,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  // Discard result.
  R[0] = WasmEdge_ValueGenI32(0);
  R[1] = WasmEdge_ValueGenI32(0);
  Async = WasmEdge_VMAsyncRunWasmFromBuffer(
      VM, Buf.data(), static_cast<uint32_t>(Buf.size()), FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_AsyncGet(Async, R, 1)));
  WasmEdge_AsyncDelete(Async);
  EXPECT_EQ(246, WasmEdge_ValueGetI32(R[0]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
  EXPECT_EQ(0, WasmEdge_ValueGetI32(R[1]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[1].Type));
  // Discard result.
  Async = WasmEdge_VMAsyncRunWasmFromBuffer(
      VM, Buf.data(), static_cast<uint32_t>(Buf.size()), FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_AsyncGet(Async, nullptr, 0)));
  WasmEdge_AsyncDelete(Async);
  // Discard result.
  Async = WasmEdge_VMAsyncRunWasmFromBuffer(
      VM, Buf.data(), static_cast<uint32_t>(Buf.size()), FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_AsyncGet(Async, nullptr, 1)));
  WasmEdge_AsyncDelete(Async);

  // Async run from AST module
  R[0] = WasmEdge_ValueGenI32(0);
  R[1] = WasmEdge_ValueGenI32(0);
  // Success case
  Async = WasmEdge_VMAsyncRunWasmFromASTModule(VM, Mod, FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  WasmEdge_AsyncWait(Async);
  EXPECT_EQ(WasmEdge_AsyncGetReturnsLength(Async), 2);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_AsyncGet(Async, R, 2)));
  EXPECT_EQ(246, WasmEdge_ValueGetI32(R[0]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
  EXPECT_EQ(912, WasmEdge_ValueGetI32(R[1]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[1].Type));
  WasmEdge_AsyncDelete(Async);
  // VM nullptr case
  Async = WasmEdge_VMAsyncRunWasmFromASTModule(nullptr, Mod, FuncName, P, 2);
  EXPECT_EQ(Async, nullptr);
  // AST module nullptr case
  Async = WasmEdge_VMAsyncRunWasmFromASTModule(VM, nullptr, FuncName, P, 2);
  EXPECT_EQ(Async, nullptr);
  // Function type mismatch
  Async = WasmEdge_VMAsyncRunWasmFromASTModule(VM, Mod, FuncName, P, 1);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  // Function type mismatch
  Async = WasmEdge_VMAsyncRunWasmFromASTModule(VM, Mod, FuncName, nullptr, 0);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  // Function type mismatch
  Async = WasmEdge_VMAsyncRunWasmFromASTModule(VM, Mod, FuncName, nullptr, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  // Function type mismatch
  P[0] = WasmEdge_ValueGenI64(123);
  Async = WasmEdge_VMAsyncRunWasmFromASTModule(VM, Mod, FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  P[0] = WasmEdge_ValueGenI32(123);
  // Function not found
  Async = WasmEdge_VMAsyncRunWasmFromASTModule(VM, Mod, FuncName2, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncNotFound,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  // Discard result.
  R[0] = WasmEdge_ValueGenI32(0);
  R[1] = WasmEdge_ValueGenI32(0);
  Async = WasmEdge_VMAsyncRunWasmFromASTModule(VM, Mod, FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_AsyncGet(Async, R, 1)));
  WasmEdge_AsyncDelete(Async);
  EXPECT_EQ(246, WasmEdge_ValueGetI32(R[0]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
  EXPECT_EQ(0, WasmEdge_ValueGetI32(R[1]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[1].Type));
  // Discard result.
  Async = WasmEdge_VMAsyncRunWasmFromASTModule(VM, Mod, FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_AsyncGet(Async, nullptr, 0)));
  WasmEdge_AsyncDelete(Async);
  // Discard result.
  Async = WasmEdge_VMAsyncRunWasmFromASTModule(VM, Mod, FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_AsyncGet(Async, nullptr, 1)));
  WasmEdge_AsyncDelete(Async);

  // Async VM execute
  R[0] = WasmEdge_ValueGenI32(0);
  R[1] = WasmEdge_ValueGenI32(0);
  WasmEdge_VMCleanup(VM);
  WasmEdge_VMRegisterModuleFromImport(VM, HostMod);
  // Inited phase
  Async = WasmEdge_VMAsyncExecute(VM, FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongInstanceAddress,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  // Loaded phase
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMLoadWasmFromASTModule(VM, Mod)));
  Async = WasmEdge_VMAsyncExecute(VM, FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongInstanceAddress,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  // Validated phase
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMValidate(VM)));
  Async = WasmEdge_VMAsyncExecute(VM, FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongInstanceAddress,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  // Instantiated phase
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMInstantiate(VM)));
  Async = WasmEdge_VMAsyncExecute(VM, FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  WasmEdge_AsyncWait(Async);
  EXPECT_EQ(WasmEdge_AsyncGetReturnsLength(Async), 2);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  EXPECT_EQ(246, WasmEdge_ValueGetI32(R[0]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
  EXPECT_EQ(912, WasmEdge_ValueGetI32(R[1]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[1].Type));
  // VM nullptr case
  Async = WasmEdge_VMAsyncExecute(nullptr, FuncName, P, 2);
  EXPECT_EQ(Async, nullptr);
  // Function type mismatch
  Async = WasmEdge_VMAsyncExecute(VM, FuncName, P, 1);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  // Function type mismatch
  Async = WasmEdge_VMAsyncExecute(VM, FuncName, nullptr, 0);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  // Function type mismatch
  Async = WasmEdge_VMAsyncExecute(VM, FuncName, nullptr, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  // Function type mismatch
  P[0] = WasmEdge_ValueGenI64(123);
  Async = WasmEdge_VMAsyncExecute(VM, FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  P[0] = WasmEdge_ValueGenI32(123);
  // Function not found
  Async = WasmEdge_VMAsyncExecute(VM, FuncName2, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncNotFound,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  // Discard result.
  R[0] = WasmEdge_ValueGenI32(0);
  R[1] = WasmEdge_ValueGenI32(0);
  Async = WasmEdge_VMAsyncExecute(VM, FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_AsyncGet(Async, R, 1)));
  WasmEdge_AsyncDelete(Async);
  EXPECT_EQ(246, WasmEdge_ValueGetI32(R[0]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
  EXPECT_EQ(0, WasmEdge_ValueGetI32(R[1]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[1].Type));
  // Discard result.
  Async = WasmEdge_VMAsyncExecute(VM, FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_AsyncGet(Async, nullptr, 0)));
  WasmEdge_AsyncDelete(Async);
  // Discard result.
  Async = WasmEdge_VMAsyncExecute(VM, FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_AsyncGet(Async, nullptr, 1)));
  WasmEdge_AsyncDelete(Async);

  // Async VM execute registered
  R[0] = WasmEdge_ValueGenI32(0);
  R[1] = WasmEdge_ValueGenI32(0);
  WasmEdge_VMCleanup(VM);
  WasmEdge_VMRegisterModuleFromImport(VM, HostMod);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMRegisterModuleFromBytes(
      VM, ModName,
      WasmEdge_BytesWrap(Buf.data(), static_cast<uint32_t>(Buf.size())))));
  // Success case
  Async = WasmEdge_VMAsyncExecuteRegistered(VM, ModName, FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  WasmEdge_AsyncWait(Async);
  EXPECT_EQ(WasmEdge_AsyncGetReturnsLength(Async), 2);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  EXPECT_EQ(246, WasmEdge_ValueGetI32(R[0]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
  EXPECT_EQ(912, WasmEdge_ValueGetI32(R[1]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[1].Type));
  // VM nullptr case
  Async = WasmEdge_VMAsyncExecuteRegistered(nullptr, ModName, FuncName, P, 2);
  EXPECT_EQ(Async, nullptr);
  // Function type mismatch
  Async = WasmEdge_VMAsyncExecuteRegistered(VM, ModName, FuncName, P, 1);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  // Function type mismatch
  Async = WasmEdge_VMAsyncExecuteRegistered(VM, ModName, FuncName, nullptr, 0);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  // Function type mismatch
  Async = WasmEdge_VMAsyncExecuteRegistered(VM, ModName, FuncName, nullptr, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  // Function type mismatch
  P[0] = WasmEdge_ValueGenI64(123);
  Async = WasmEdge_VMAsyncExecuteRegistered(VM, ModName, FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  P[0] = WasmEdge_ValueGenI32(123);
  // Module not found
  Async = WasmEdge_VMAsyncExecuteRegistered(VM, ModName2, FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongInstanceAddress,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  // Function not found
  Async = WasmEdge_VMAsyncExecuteRegistered(VM, ModName, FuncName2, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncNotFound,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  // Discard result.
  R[0] = WasmEdge_ValueGenI32(0);
  R[1] = WasmEdge_ValueGenI32(0);
  Async = WasmEdge_VMAsyncExecuteRegistered(VM, ModName, FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_AsyncGet(Async, R, 1)));
  WasmEdge_AsyncDelete(Async);
  EXPECT_EQ(246, WasmEdge_ValueGetI32(R[0]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
  EXPECT_EQ(0, WasmEdge_ValueGetI32(R[1]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[1].Type));
  // Discard result.
  Async = WasmEdge_VMAsyncExecuteRegistered(VM, ModName, FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_AsyncGet(Async, nullptr, 0)));
  WasmEdge_AsyncDelete(Async);
  // Discard result.
  Async = WasmEdge_VMAsyncExecuteRegistered(VM, ModName, FuncName, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_AsyncGet(Async, nullptr, 1)));
  WasmEdge_AsyncDelete(Async);

  // Async Executor invoke
  R[0] = WasmEdge_ValueGenI32(0);
  R[1] = WasmEdge_ValueGenI32(0);
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_ExecutorRegisterImport(Exec, Store, HostMod)));
  WasmEdge_ModuleInstanceContext *ModInst = nullptr;
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_ExecutorInstantiate(Exec, &ModInst, Store, Mod)));
  EXPECT_NE(ModInst, nullptr);
  WasmEdge_FunctionInstanceContext *FuncInst =
      WasmEdge_ModuleInstanceFindFunction(ModInst, FuncName);
  EXPECT_NE(FuncInst, nullptr);
  // Success case
  Async = WasmEdge_ExecutorAsyncInvoke(Exec, FuncInst, P, 2);
  EXPECT_NE(Async, nullptr);
  WasmEdge_AsyncWait(Async);
  EXPECT_EQ(WasmEdge_AsyncGetReturnsLength(Async), 2);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_AsyncGet(Async, R, 2)));
  EXPECT_EQ(246, WasmEdge_ValueGetI32(R[0]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
  EXPECT_EQ(912, WasmEdge_ValueGetI32(R[1]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[1].Type));
  WasmEdge_AsyncDelete(Async);
  // Executor nullptr case
  Async = WasmEdge_ExecutorAsyncInvoke(nullptr, FuncInst, P, 2);
  EXPECT_EQ(Async, nullptr);
  // Function instance nullptr case
  Async = WasmEdge_ExecutorAsyncInvoke(Exec, nullptr, P, 2);
  EXPECT_EQ(Async, nullptr);
  // Function type mismatch
  Async = WasmEdge_ExecutorAsyncInvoke(Exec, FuncInst, P, 1);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  // Function type mismatch
  Async = WasmEdge_ExecutorAsyncInvoke(Exec, FuncInst, nullptr, 0);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  // Function type mismatch
  Async = WasmEdge_ExecutorAsyncInvoke(Exec, FuncInst, nullptr, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  // Function type mismatch
  P[0] = WasmEdge_ValueGenI64(123);
  Async = WasmEdge_ExecutorAsyncInvoke(Exec, FuncInst, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_AsyncGet(Async, R, 2)));
  WasmEdge_AsyncDelete(Async);
  P[0] = WasmEdge_ValueGenI32(123);
  // Discard result.
  R[0] = WasmEdge_ValueGenI32(0);
  R[1] = WasmEdge_ValueGenI32(0);
  Async = WasmEdge_ExecutorAsyncInvoke(Exec, FuncInst, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_AsyncGet(Async, R, 1)));
  WasmEdge_AsyncDelete(Async);
  EXPECT_EQ(246, WasmEdge_ValueGetI32(R[0]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
  EXPECT_EQ(0, WasmEdge_ValueGetI32(R[1]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[1].Type));
  // Discard result.
  Async = WasmEdge_ExecutorAsyncInvoke(Exec, FuncInst, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_AsyncGet(Async, nullptr, 0)));
  WasmEdge_AsyncDelete(Async);
  // Discard result.
  Async = WasmEdge_ExecutorAsyncInvoke(Exec, FuncInst, P, 2);
  EXPECT_NE(Async, nullptr);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_AsyncGet(Async, nullptr, 1)));
  WasmEdge_AsyncDelete(Async);

  WasmEdge_StringDelete(FuncName);
  WasmEdge_StringDelete(FuncName2);
  WasmEdge_StringDelete(ModName);
  WasmEdge_StringDelete(ModName2);
  WasmEdge_ASTModuleDelete(Mod);
  WasmEdge_ModuleInstanceDelete(ModInst);
  WasmEdge_ModuleInstanceDelete(HostMod);
  WasmEdge_VMDelete(VM);
  WasmEdge_StoreDelete(Store);
  WasmEdge_ExecutorDelete(Exec);
}

TEST(APIUnitTest, VM) {
  WasmEdge_ConfigureContext *Conf = WasmEdge_ConfigureCreate();
  WasmEdge_ConfigureAddHostRegistration(Conf, WasmEdge_HostRegistration_Wasi);
  WasmEdge_StoreContext *Store = WasmEdge_StoreCreate();
  WasmEdge_ModuleInstanceContext *HostMod = createExternModule("extern");
  WasmEdge_String ModName, ModName2, FuncName, FuncName2, Names[20];
  WasmEdge_Value P[10], R[10];
  const WasmEdge_FunctionTypeContext *FuncTypes[15];

  // Prepare TPath.
  hexToFile(TestWasm, TPath);
  // WASM from a file.
  std::vector<uint8_t> Buf;
  EXPECT_TRUE(readToVector(TPath, Buf));

  // Load and validate to a Wasm AST.
  WasmEdge_LoaderContext *Loader = WasmEdge_LoaderCreate(Conf);
  WasmEdge_ASTModuleContext *Mod = nullptr;
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_LoaderParseFromFile(Loader, &Mod, TPath)));
  WasmEdge_LoaderDelete(Loader);
  EXPECT_NE(Mod, nullptr);
  WasmEdge_ValidatorContext *Validator = WasmEdge_ValidatorCreate(Conf);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_ValidatorValidate(Validator, Mod)));
  WasmEdge_ValidatorDelete(Validator);

  // VM creation and deletion
  WasmEdge_VMContext *VM = WasmEdge_VMCreate(nullptr, nullptr);
  EXPECT_NE(VM, nullptr);
  WasmEdge_VMDelete(VM);
  EXPECT_TRUE(true);
  WasmEdge_VMDelete(nullptr);
  EXPECT_TRUE(true);
  VM = WasmEdge_VMCreate(Conf, nullptr);
  EXPECT_NE(VM, nullptr);
  WasmEdge_VMDelete(VM);
  VM = WasmEdge_VMCreate(nullptr, Store);
  EXPECT_NE(VM, nullptr);
  WasmEdge_VMDelete(VM);
  VM = WasmEdge_VMCreate(Conf, Store);
  WasmEdge_ConfigureDelete(Conf);

  // VM register module from import
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                 WasmEdge_VMRegisterModuleFromImport(nullptr, HostMod)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                         WasmEdge_VMRegisterModuleFromImport(VM, nullptr)));
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_VMRegisterModuleFromImport(VM, HostMod)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_ModuleNameConflict,
                         WasmEdge_VMRegisterModuleFromImport(VM, HostMod)));

  // VM register module from import with alias name
  WasmEdge_ModuleInstanceContext *HostModAlias =
      createExternModule("vm-alias-src");
  EXPECT_NE(HostModAlias, nullptr);
  WasmEdge_String AliasName = WasmEdge_StringCreateByCString("vm-alias-name");
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                         WasmEdge_VMRegisterModuleFromImportWithAlias(
                             nullptr, AliasName, HostModAlias)));
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_WrongVMWorkflow,
      WasmEdge_VMRegisterModuleFromImportWithAlias(VM, AliasName, nullptr)));
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMRegisterModuleFromImportWithAlias(
      VM, AliasName, HostModAlias)));
  // The module should be findable by alias name
  WasmEdge_StoreContext *VMStore = WasmEdge_VMGetStoreContext(VM);
  EXPECT_NE(WasmEdge_StoreFindModule(VMStore, AliasName), nullptr);
  // Name conflict with alias name
  WasmEdge_ModuleInstanceContext *HostModAlias2 =
      createExternModule("vm-alias-src2");
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_ModuleNameConflict,
                         WasmEdge_VMRegisterModuleFromImportWithAlias(
                             VM, AliasName, HostModAlias2)));
  WasmEdge_StringDelete(AliasName);

  // Register a module in the VM from a file.
  ModName = WasmEdge_StringCreateByCString("reg-wasm-file");
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                 WasmEdge_VMRegisterModuleFromFile(nullptr, ModName, TPath)));
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_IllegalPath,
                 WasmEdge_VMRegisterModuleFromFile(VM, ModName, "no_file")));
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_IllegalPath,
                 WasmEdge_VMRegisterModuleFromFile(VM, ModName, nullptr)));
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_VMRegisterModuleFromFile(VM, ModName, TPath)));
  WasmEdge_StringDelete(ModName);

  // VM register module from buffer
  ModName = WasmEdge_StringCreateByCString("reg-wasm-buffer");
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_WrongVMWorkflow,
      WasmEdge_VMRegisterModuleFromBuffer(nullptr, ModName, Buf.data(),
                                          static_cast<uint32_t>(Buf.size()))));
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_UnexpectedEnd,
                 WasmEdge_VMRegisterModuleFromBuffer(VM, ModName, nullptr, 0)));
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMRegisterModuleFromBuffer(
      VM, ModName, Buf.data(), static_cast<uint32_t>(Buf.size()))));
  WasmEdge_StringDelete(ModName);

  // VM register module from AST module
  ModName = WasmEdge_StringCreateByCString("reg-wasm-ast");
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_WrongVMWorkflow,
      WasmEdge_VMRegisterModuleFromASTModule(nullptr, ModName, Mod)));
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                 WasmEdge_VMRegisterModuleFromASTModule(VM, ModName, nullptr)));
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_VMRegisterModuleFromASTModule(VM, ModName, Mod)));
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_ModuleNameConflict,
                 WasmEdge_VMRegisterModuleFromASTModule(VM, ModName, Mod)));
  WasmEdge_StringDelete(ModName);

  ModName = WasmEdge_StringCreateByCString("reg-wasm-buffer");
  ModName2 = WasmEdge_StringCreateByCString("reg-wasm-error");
  FuncName = WasmEdge_StringCreateByCString("func-mul-2");
  FuncName2 = WasmEdge_StringCreateByCString("func-mul-3");
  P[0] = WasmEdge_ValueGenI32(123);
  P[1] = WasmEdge_ValueGenI32(456);

  // Run Wasm in the VM from a file.
  R[0] = WasmEdge_ValueGenI32(0);
  R[1] = WasmEdge_ValueGenI32(0);
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_VMRunWasmFromFile(VM, TPath, FuncName, P, 2, R, 2)));
  EXPECT_EQ(246, WasmEdge_ValueGetI32(R[0]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
  EXPECT_EQ(912, WasmEdge_ValueGetI32(R[1]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[1].Type));
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_WrongVMWorkflow,
      WasmEdge_VMRunWasmFromFile(nullptr, TPath, FuncName, P, 2, R, 2)));
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_IllegalPath,
      WasmEdge_VMRunWasmFromFile(VM, "no_file", FuncName, P, 2, R, 2)));
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_IllegalPath,
      WasmEdge_VMRunWasmFromFile(VM, nullptr, FuncName, P, 2, R, 2)));
  // Function type mismatch
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                 WasmEdge_VMRunWasmFromFile(VM, TPath, FuncName, P, 1, R, 2)));
  // Function type mismatch
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_FuncSigMismatch,
      WasmEdge_VMRunWasmFromFile(VM, TPath, FuncName, nullptr, 0, R, 2)));
  // Function type mismatch
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_FuncSigMismatch,
      WasmEdge_VMRunWasmFromFile(VM, TPath, FuncName, nullptr, 2, R, 2)));
  // Function type mismatch
  P[0] = WasmEdge_ValueGenI64(123);
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                 WasmEdge_VMRunWasmFromFile(VM, TPath, FuncName, P, 2, R, 2)));
  P[0] = WasmEdge_ValueGenI32(123);
  // Function not found
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_FuncNotFound,
                 WasmEdge_VMRunWasmFromFile(VM, TPath, FuncName2, P, 2, R, 1)));
  // Discard result.
  R[0] = WasmEdge_ValueGenI32(0);
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_VMRunWasmFromFile(VM, TPath, FuncName, P, 2, R, 1)));
  EXPECT_EQ(246, WasmEdge_ValueGetI32(R[0]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
  // Discard result.
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_VMRunWasmFromFile(VM, TPath, FuncName, P, 2, nullptr, 0)));
  // Discard result.
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_VMRunWasmFromFile(VM, TPath, FuncName, P, 2, nullptr, 1)));

  // VM run wasm from buffer
  R[0] = WasmEdge_ValueGenI32(0);
  R[1] = WasmEdge_ValueGenI32(0);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMRunWasmFromBuffer(
      VM, Buf.data(), static_cast<uint32_t>(Buf.size()), FuncName, P, 2, R,
      2)));
  EXPECT_EQ(246, WasmEdge_ValueGetI32(R[0]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
  EXPECT_EQ(912, WasmEdge_ValueGetI32(R[1]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[1].Type));
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                 WasmEdge_VMRunWasmFromBuffer(nullptr, Buf.data(),
                                              static_cast<uint32_t>(Buf.size()),
                                              FuncName, P, 2, R, 2)));
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_UnexpectedEnd,
      WasmEdge_VMRunWasmFromBuffer(VM, nullptr, 0, FuncName, P, 2, R, 2)));
  // Function type mismatch
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_VMRunWasmFromBuffer(
                             VM, Buf.data(), static_cast<uint32_t>(Buf.size()),
                             FuncName, P, 1, R, 2)));
  // Function type mismatch
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_VMRunWasmFromBuffer(
                             VM, Buf.data(), static_cast<uint32_t>(Buf.size()),
                             FuncName, nullptr, 0, R, 2)));
  // Function type mismatch
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_VMRunWasmFromBuffer(
                             VM, Buf.data(), static_cast<uint32_t>(Buf.size()),
                             FuncName, nullptr, 2, R, 2)));
  // Function type mismatch
  P[0] = WasmEdge_ValueGenI64(123);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_VMRunWasmFromBuffer(
                             VM, Buf.data(), static_cast<uint32_t>(Buf.size()),
                             FuncName, P, 2, R, 2)));
  P[0] = WasmEdge_ValueGenI32(123);
  // Function not found
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncNotFound,
                         WasmEdge_VMRunWasmFromBuffer(
                             VM, Buf.data(), static_cast<uint32_t>(Buf.size()),
                             FuncName2, P, 2, R, 2)));
  // Discard result.
  R[0] = WasmEdge_ValueGenI32(0);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMRunWasmFromBuffer(
      VM, Buf.data(), static_cast<uint32_t>(Buf.size()), FuncName, P, 2, R,
      1)));
  EXPECT_EQ(246, WasmEdge_ValueGetI32(R[0]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
  // Discard result.
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMRunWasmFromBuffer(
      VM, Buf.data(), static_cast<uint32_t>(Buf.size()), FuncName, P, 2,
      nullptr, 0)));
  // Discard result.
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMRunWasmFromBuffer(
      VM, Buf.data(), static_cast<uint32_t>(Buf.size()), FuncName, P, 2,
      nullptr, 1)));

  // VM run wasm from AST module
  R[0] = WasmEdge_ValueGenI32(0);
  R[1] = WasmEdge_ValueGenI32(0);
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_VMRunWasmFromASTModule(VM, Mod, FuncName, P, 2, R, 2)));
  EXPECT_EQ(246, WasmEdge_ValueGetI32(R[0]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
  EXPECT_EQ(912, WasmEdge_ValueGetI32(R[1]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[1].Type));
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_WrongVMWorkflow,
      WasmEdge_VMRunWasmFromASTModule(nullptr, Mod, FuncName, P, 2, R, 2)));
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_WrongVMWorkflow,
      WasmEdge_VMRunWasmFromASTModule(VM, nullptr, FuncName, P, 2, R, 2)));
  // Function type mismatch
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_FuncSigMismatch,
      WasmEdge_VMRunWasmFromASTModule(VM, Mod, FuncName, P, 1, R, 2)));
  // Function type mismatch
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_FuncSigMismatch,
      WasmEdge_VMRunWasmFromASTModule(VM, Mod, FuncName, nullptr, 0, R, 2)));
  // Function type mismatch
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_FuncSigMismatch,
      WasmEdge_VMRunWasmFromASTModule(VM, Mod, FuncName, nullptr, 2, R, 2)));
  // Function type mismatch
  P[0] = WasmEdge_ValueGenI64(123);
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_FuncSigMismatch,
      WasmEdge_VMRunWasmFromASTModule(VM, Mod, FuncName, P, 2, R, 2)));
  P[0] = WasmEdge_ValueGenI32(123);
  // Function not found
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_FuncNotFound,
      WasmEdge_VMRunWasmFromASTModule(VM, Mod, FuncName2, P, 2, R, 2)));
  // Discard result.
  R[0] = WasmEdge_ValueGenI32(0);
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_VMRunWasmFromASTModule(VM, Mod, FuncName, P, 2, R, 1)));
  EXPECT_EQ(246, WasmEdge_ValueGetI32(R[0]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
  // Discard result.
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_VMRunWasmFromASTModule(VM, Mod, FuncName, P, 2, nullptr, 0)));
  // Discard result.
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_VMRunWasmFromASTModule(VM, Mod, FuncName, P, 2, nullptr, 1)));

  // Get a registered module from the VM.
  EXPECT_EQ(WasmEdge_VMListRegisteredModuleLength(VM), 6U);
  EXPECT_EQ(WasmEdge_VMListRegisteredModuleLength(nullptr), 0U);
  EXPECT_EQ(WasmEdge_VMListRegisteredModule(nullptr, Names, 20), 0U);
  EXPECT_EQ(WasmEdge_VMListRegisteredModule(VM, nullptr, 20), 6U);
  std::memset(Names, 0, sizeof(WasmEdge_String) * 20);
  EXPECT_EQ(WasmEdge_VMListRegisteredModule(VM, Names, 1), 6U);
  EXPECT_EQ(std::string_view(Names[0].Buf, Names[0].Length), "extern"sv);
  EXPECT_EQ(std::string_view(Names[1].Buf, Names[1].Length), ""sv);
  std::memset(Names, 0, sizeof(WasmEdge_String) * 20);
  EXPECT_EQ(WasmEdge_VMListRegisteredModule(VM, Names, 20), 6U);
  EXPECT_EQ(std::string_view(Names[0].Buf, Names[0].Length), "extern"sv);
  EXPECT_EQ(std::string_view(Names[1].Buf, Names[1].Length), "reg-wasm-ast"sv);
  EXPECT_EQ(std::string_view(Names[2].Buf, Names[2].Length),
            "reg-wasm-buffer"sv);
  EXPECT_EQ(std::string_view(Names[3].Buf, Names[3].Length), "reg-wasm-file"sv);

  // Load Wasm in the VM from a file.
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMLoadWasmFromFile(VM, TPath)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                         WasmEdge_VMLoadWasmFromFile(nullptr, TPath)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_IllegalPath,
                         WasmEdge_VMLoadWasmFromFile(VM, "file")));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_IllegalPath,
                         WasmEdge_VMLoadWasmFromFile(VM, nullptr)));

  // VM load wasm from buffer
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMLoadWasmFromBuffer(
      VM, Buf.data(), static_cast<uint32_t>(Buf.size()))));
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                 WasmEdge_VMLoadWasmFromBuffer(
                     nullptr, Buf.data(), static_cast<uint32_t>(Buf.size()))));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_UnexpectedEnd,
                         WasmEdge_VMLoadWasmFromBuffer(VM, nullptr, 0)));

  // VM load wasm from AST module
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMLoadWasmFromASTModule(VM, Mod)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                         WasmEdge_VMLoadWasmFromASTModule(nullptr, Mod)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                         WasmEdge_VMLoadWasmFromASTModule(VM, nullptr)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                         WasmEdge_VMLoadWasmFromASTModule(nullptr, nullptr)));

  // VM validate
  WasmEdge_VMCleanup(VM);
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow, WasmEdge_VMValidate(VM)));
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMLoadWasmFromASTModule(VM, Mod)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                         WasmEdge_VMValidate(nullptr)));
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMValidate(VM)));

  // VM instantiate
  WasmEdge_VMCleanup(VM);
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow, WasmEdge_VMInstantiate(VM)));
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMLoadWasmFromASTModule(VM, Mod)));
  EXPECT_TRUE(
      isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow, WasmEdge_VMInstantiate(VM)));
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMValidate(VM)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                         WasmEdge_VMInstantiate(nullptr)));
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_VMRegisterModuleFromImport(VM, HostMod)));
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMInstantiate(VM)));

  // VM execute
  R[0] = WasmEdge_ValueGenI32(0);
  R[1] = WasmEdge_ValueGenI32(0);
  WasmEdge_VMCleanup(VM);
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_VMRegisterModuleFromImport(VM, HostMod)));
  // Inited phase
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongInstanceAddress,
                         WasmEdge_VMExecute(VM, FuncName, P, 2, R, 2)));
  // Loaded phase
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMLoadWasmFromASTModule(VM, Mod)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongInstanceAddress,
                         WasmEdge_VMExecute(VM, FuncName, P, 2, R, 2)));
  // Validated phase
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMValidate(VM)));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongInstanceAddress,
                         WasmEdge_VMExecute(VM, FuncName, P, 2, R, 2)));
  // Instantiated phase
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMInstantiate(VM)));
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMExecute(VM, FuncName, P, 2, R, 2)));
  EXPECT_EQ(246, WasmEdge_ValueGetI32(R[0]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
  EXPECT_EQ(912, WasmEdge_ValueGetI32(R[1]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[1].Type));
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_WrongVMWorkflow,
                         WasmEdge_VMExecute(nullptr, FuncName, P, 2, R, 2)));
  // Function type mismatch
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_VMExecute(VM, FuncName, P, 1, R, 2)));
  // Function type mismatch
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_VMExecute(VM, FuncName, nullptr, 0, R, 2)));
  // Function type mismatch
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_VMExecute(VM, FuncName, nullptr, 2, R, 2)));
  // Function type mismatch
  P[0] = WasmEdge_ValueGenI64(123);
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_VMExecute(VM, FuncName, P, 2, R, 2)));
  // Function type mismatch with an unknown value type
  P[0] = WasmEdge_Value{};
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncSigMismatch,
                         WasmEdge_VMExecute(VM, FuncName, P, 2, R, 2)));
  P[0] = WasmEdge_ValueGenI32(123);
  // Function not found
  EXPECT_TRUE(isErrMatch(WasmEdge_ErrCode_FuncNotFound,
                         WasmEdge_VMExecute(VM, FuncName2, P, 2, R, 2)));
  // Discard result.
  R[0] = WasmEdge_ValueGenI32(0);
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMExecute(VM, FuncName, P, 2, R, 1)));
  EXPECT_EQ(246, WasmEdge_ValueGetI32(R[0]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
  // Discard result.
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_VMExecute(VM, FuncName, P, 2, nullptr, 0)));
  // Discard result.
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_VMExecute(VM, FuncName, P, 2, nullptr, 1)));

  // VM execute registered
  R[0] = WasmEdge_ValueGenI32(0);
  R[1] = WasmEdge_ValueGenI32(0);
  WasmEdge_VMCleanup(VM);
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_VMRegisterModuleFromImport(VM, HostMod)));
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMRegisterModuleFromBytes(
      VM, ModName,
      WasmEdge_BytesWrap(Buf.data(), static_cast<uint32_t>(Buf.size())))));
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_VMExecuteRegistered(VM, ModName, FuncName, P, 2, R, 2)));
  EXPECT_EQ(246, WasmEdge_ValueGetI32(R[0]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
  EXPECT_EQ(912, WasmEdge_ValueGetI32(R[1]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[1].Type));
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_WrongVMWorkflow,
      WasmEdge_VMExecuteRegistered(nullptr, ModName, FuncName, P, 2, R, 2)));
  // Function type mismatch
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_FuncSigMismatch,
      WasmEdge_VMExecuteRegistered(VM, ModName, FuncName, P, 1, R, 2)));
  // Function type mismatch
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_FuncSigMismatch,
      WasmEdge_VMExecuteRegistered(VM, ModName, FuncName, nullptr, 0, R, 2)));
  // Function type mismatch
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_FuncSigMismatch,
      WasmEdge_VMExecuteRegistered(VM, ModName, FuncName, nullptr, 2, R, 2)));
  // Function type mismatch
  P[0] = WasmEdge_ValueGenI64(123);
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_FuncSigMismatch,
      WasmEdge_VMExecuteRegistered(VM, ModName, FuncName, P, 2, R, 2)));
  P[0] = WasmEdge_ValueGenI32(123);
  // Module not found
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_WrongInstanceAddress,
      WasmEdge_VMExecuteRegistered(VM, ModName2, FuncName, P, 2, R, 2)));
  // Function not found
  EXPECT_TRUE(isErrMatch(
      WasmEdge_ErrCode_FuncNotFound,
      WasmEdge_VMExecuteRegistered(VM, ModName, FuncName2, P, 2, R, 2)));
  // Discard result.
  R[0] = WasmEdge_ValueGenI32(0);
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_VMExecuteRegistered(VM, ModName, FuncName, P, 2, R, 1)));
  EXPECT_EQ(246, WasmEdge_ValueGetI32(R[0]));
  EXPECT_TRUE(WasmEdge_ValTypeIsI32(R[0].Type));
  // Discard result.
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_VMExecuteRegistered(VM, ModName, FuncName, P, 2, nullptr, 0)));
  // Discard result.
  EXPECT_TRUE(WasmEdge_ResultOK(
      WasmEdge_VMExecuteRegistered(VM, ModName, FuncName, P, 2, nullptr, 1)));

  // Get the function type from the VM.
  WasmEdge_VMCleanup(VM);
  EXPECT_TRUE(
      WasmEdge_ResultOK(WasmEdge_VMRegisterModuleFromImport(VM, HostMod)));
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMLoadWasmFromASTModule(VM, Mod)));
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMValidate(VM)));
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMInstantiate(VM)));
  EXPECT_NE(WasmEdge_VMGetFunctionType(VM, FuncName), nullptr);
  EXPECT_EQ(WasmEdge_VMGetFunctionType(nullptr, FuncName), nullptr);
  EXPECT_EQ(WasmEdge_VMGetFunctionType(VM, FuncName2), nullptr);

  // Get the function type of a registered function from the VM.
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMRegisterModuleFromBytes(
      VM, ModName,
      WasmEdge_BytesWrap(Buf.data(), static_cast<uint32_t>(Buf.size())))));
  EXPECT_NE(WasmEdge_VMGetFunctionTypeRegistered(VM, ModName, FuncName),
            nullptr);
  EXPECT_EQ(WasmEdge_VMGetFunctionTypeRegistered(nullptr, ModName, FuncName),
            nullptr);
  EXPECT_EQ(WasmEdge_VMGetFunctionTypeRegistered(VM, ModName2, FuncName),
            nullptr);
  EXPECT_EQ(WasmEdge_VMGetFunctionTypeRegistered(VM, ModName, FuncName2),
            nullptr);

  WasmEdge_StringDelete(FuncName);
  WasmEdge_StringDelete(FuncName2);
  WasmEdge_StringDelete(ModName);
  WasmEdge_StringDelete(ModName2);

  // Get the function list from the VM.
  EXPECT_EQ(WasmEdge_VMGetFunctionListLength(VM), 11U);
  EXPECT_EQ(WasmEdge_VMGetFunctionListLength(nullptr), 0U);
  EXPECT_EQ(WasmEdge_VMGetFunctionList(nullptr, Names, FuncTypes, 15), 0U);
  EXPECT_EQ(WasmEdge_VMGetFunctionList(VM, nullptr, FuncTypes, 15), 11U);

  std::memset(Names, 0, sizeof(WasmEdge_String) * 15);
  EXPECT_EQ(WasmEdge_VMGetFunctionList(VM, Names, nullptr, 15), 11U);
  EXPECT_EQ(std::string_view(Names[0].Buf, Names[0].Length), "func-1"sv);
  EXPECT_EQ(std::string_view(Names[1].Buf, Names[1].Length), "func-2"sv);
  EXPECT_EQ(std::string_view(Names[2].Buf, Names[2].Length), "func-3"sv);
  EXPECT_EQ(std::string_view(Names[3].Buf, Names[3].Length), "func-4"sv);
  EXPECT_EQ(std::string_view(Names[4].Buf, Names[4].Length), "func-add"sv);
  EXPECT_EQ(std::string_view(Names[5].Buf, Names[5].Length),
            "func-call-indirect"sv);
  EXPECT_EQ(std::string_view(Names[6].Buf, Names[6].Length), "func-host-add"sv);
  EXPECT_EQ(std::string_view(Names[7].Buf, Names[7].Length), "func-host-div"sv);
  EXPECT_EQ(std::string_view(Names[8].Buf, Names[8].Length), "func-host-mul"sv);
  EXPECT_EQ(std::string_view(Names[9].Buf, Names[9].Length), "func-host-sub"sv);
  EXPECT_EQ(std::string_view(Names[10].Buf, Names[10].Length), "func-mul-2"sv);

  EXPECT_EQ(WasmEdge_VMGetFunctionList(VM, nullptr, nullptr, 15), 11U);

  std::memset(Names, 0, sizeof(WasmEdge_String) * 15);
  EXPECT_EQ(WasmEdge_VMGetFunctionList(VM, Names, FuncTypes, 4), 11U);
  EXPECT_EQ(std::string_view(Names[0].Buf, Names[0].Length), "func-1"sv);
  EXPECT_EQ(std::string_view(Names[1].Buf, Names[1].Length), "func-2"sv);
  EXPECT_EQ(std::string_view(Names[2].Buf, Names[2].Length), "func-3"sv);
  EXPECT_EQ(std::string_view(Names[3].Buf, Names[3].Length), "func-4"sv);

  std::memset(Names, 0, sizeof(WasmEdge_String) * 15);
  EXPECT_EQ(WasmEdge_VMGetFunctionList(VM, Names, FuncTypes, 15), 11U);
  EXPECT_EQ(std::string_view(Names[0].Buf, Names[0].Length), "func-1"sv);
  EXPECT_EQ(std::string_view(Names[1].Buf, Names[1].Length), "func-2"sv);
  EXPECT_EQ(std::string_view(Names[2].Buf, Names[2].Length), "func-3"sv);
  EXPECT_EQ(std::string_view(Names[3].Buf, Names[3].Length), "func-4"sv);
  EXPECT_EQ(std::string_view(Names[4].Buf, Names[4].Length), "func-add"sv);
  EXPECT_EQ(std::string_view(Names[5].Buf, Names[5].Length),
            "func-call-indirect"sv);
  EXPECT_EQ(std::string_view(Names[6].Buf, Names[6].Length), "func-host-add"sv);
  EXPECT_EQ(std::string_view(Names[7].Buf, Names[7].Length), "func-host-div"sv);
  EXPECT_EQ(std::string_view(Names[8].Buf, Names[8].Length), "func-host-mul"sv);
  EXPECT_EQ(std::string_view(Names[9].Buf, Names[9].Length), "func-host-sub"sv);
  EXPECT_EQ(std::string_view(Names[10].Buf, Names[10].Length), "func-mul-2"sv);

  // Get the active module from the VM.
  EXPECT_NE(WasmEdge_VMGetActiveModule(VM), nullptr);
  EXPECT_EQ(
      WasmEdge_ModuleInstanceListFunctionLength(WasmEdge_VMGetActiveModule(VM)),
      11U);
  EXPECT_EQ(WasmEdge_VMGetActiveModule(nullptr), nullptr);
  EXPECT_EQ(WasmEdge_ModuleInstanceListFunctionLength(
                WasmEdge_VMGetActiveModule(nullptr)),
            0U);
  WasmEdge_VMCleanup(VM);
  EXPECT_EQ(WasmEdge_VMGetActiveModule(VM), nullptr);

  // VM cleanup
  WasmEdge_VMCleanup(VM);
  EXPECT_TRUE(true);
  WasmEdge_VMCleanup(nullptr);
  EXPECT_TRUE(true);

  // Get the pre-registered WASI module from the VM.
  EXPECT_NE(
      WasmEdge_VMGetImportModuleContext(VM, WasmEdge_HostRegistration_Wasi),
      nullptr);
  EXPECT_EQ(WasmEdge_VMGetImportModuleContext(nullptr,
                                              WasmEdge_HostRegistration_Wasi),
            nullptr);
  EXPECT_EQ(WasmEdge_VMGetImportModuleContext(
                VM, static_cast<WasmEdge_HostRegistration>(0x100U)),
            nullptr);

  // Get a registered module from the VM.
  ModName = WasmEdge_StringCreateByCString("wasi_snapshot_preview1");
  EXPECT_NE(WasmEdge_VMGetRegisteredModule(VM, ModName), nullptr);
  EXPECT_EQ(WasmEdge_VMGetRegisteredModule(nullptr, ModName), nullptr);
  WasmEdge_StringDelete(ModName);
  ModName = WasmEdge_StringCreateByCString("no-such-module");
  EXPECT_EQ(WasmEdge_VMGetRegisteredModule(VM, ModName), nullptr);
  WasmEdge_StringDelete(ModName);

  // Get the store from the VM.
  EXPECT_EQ(WasmEdge_VMGetStoreContext(VM), Store);
  EXPECT_EQ(WasmEdge_VMGetStoreContext(nullptr), nullptr);

  // Get the loader from the VM.
  EXPECT_NE(WasmEdge_VMGetLoaderContext(VM), nullptr);
  EXPECT_EQ(WasmEdge_VMGetLoaderContext(nullptr), nullptr);

  // Get the validator from the VM.
  EXPECT_NE(WasmEdge_VMGetValidatorContext(VM), nullptr);
  EXPECT_EQ(WasmEdge_VMGetValidatorContext(nullptr), nullptr);

  // Get the executor from the VM.
  EXPECT_NE(WasmEdge_VMGetExecutorContext(VM), nullptr);
  EXPECT_EQ(WasmEdge_VMGetExecutorContext(nullptr), nullptr);

  // Get statistics from the VM.
  EXPECT_NE(WasmEdge_VMGetStatisticsContext(VM), nullptr);
  EXPECT_EQ(WasmEdge_VMGetStatisticsContext(nullptr), nullptr);

  WasmEdge_ASTModuleDelete(Mod);
  WasmEdge_ModuleInstanceDelete(HostMod);
  WasmEdge_ModuleInstanceDelete(HostModAlias);
  WasmEdge_ModuleInstanceDelete(HostModAlias2);
  WasmEdge_StoreDelete(Store);
  WasmEdge_VMDelete(VM);
}

/**
 * Test: VMDeleteModuleInUse
 * Focus: Module lifecycle management triggered by VM-level APIs
 * Cases:
 * 1.  Delete a provider module that has active consumer dependencies.
 * 2.  Delete a provider module with anonymous consumer dependencies.
 * 3.  Delete a provider module in share store VM with cross-VM consumer.
 * 4.  Delete a provider module in a shared store through a VM that did not
 * register it.
 * 5.  Unregister a host-owned provider module from a borrower VM
 * 6.  Unregister a host-owned provider from a shared store VM. Only the VM that
 * registered it can do this.
 * 7.  Owner VM deletion with cross-VM dependencies in a shared store.
 * 8.  Delete a borrower VM instance while sharing a host-owned module across
 * multiple VMs.
 * 9.  Delete a shared store while active module dependencies exist.
 * 10. Release host ownership of a module shared across multiple independent
 * VMs.
 * 11. Release host ownership of a provider module within a shared store VM.
 */
TEST(APIUnitTest, VMDeleteModuleInUse) {
  WasmEdge_ExecutorContext *Exec = WasmEdge_ExecutorCreate(nullptr, nullptr);

  WasmEdge_Result Res;
  uint32_t OriginalCount = 0;

  WasmEdge_String PName = WasmEdge_StringCreateByCString("provider");
  WasmEdge_String CName1 = WasmEdge_StringCreateByCString("consumer_1");
  WasmEdge_String CName2 = WasmEdge_StringCreateByCString("consumer_2");
  WasmEdge_String FuncName = WasmEdge_StringCreateByCString("call_add");
  WasmEdge_String PFuncName = WasmEdge_StringCreateByCString("add_func");

  WasmEdge_Value Params[2] = {WasmEdge_ValueGenI32(10),
                              WasmEdge_ValueGenI32(20)};
  WasmEdge_Value Returns[1];

  WasmEdge_ValType ParamTypes[2] = {WasmEdge_ValTypeGenI32(),
                                    WasmEdge_ValTypeGenI32()};
  WasmEdge_ValType RetTypes[1] = {WasmEdge_ValTypeGenI32()};
  WasmEdge_FunctionTypeContext *FType =
      WasmEdge_FunctionTypeCreate(ParamTypes, 2, RetTypes, 1);

  auto DummyAdd = [](void *, const WasmEdge_CallingFrameContext *,
                     const WasmEdge_Value *In,
                     WasmEdge_Value *Out) -> WasmEdge_Result {
    Out[0] = WasmEdge_ValueGenI32(WasmEdge_ValueGetI32(In[0]) +
                                  WasmEdge_ValueGetI32(In[1]));
    return WasmEdge_Result_Success;
  };

  {
    // Case 1: a deleted provider with registered consumers stays executable for
    // them; a new provider under the same name links to new consumers.
    WasmEdge_VMContext *VMCxt = WasmEdge_VMCreate(nullptr, nullptr);
    WasmEdge_StoreContext *StoreCxt = WasmEdge_VMGetStoreContext(VMCxt);

    // Register Provider 1
    Res = WasmEdge_VMRegisterModuleFromBuffer(
        VMCxt, PName, Provider1Wasm.data(),
        static_cast<uint32_t>(Provider1Wasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    // Register Consumer 1 Linked to Provider 1
    Res = WasmEdge_VMRegisterModuleFromBuffer(
        VMCxt, CName1, ConsumerWasm.data(),
        static_cast<uint32_t>(ConsumerWasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    OriginalCount = WasmEdge_VMListRegisteredModuleLength(VMCxt);

    // Delete Provider 1 (It Becomes Zombie)
    WasmEdge_VMDeleteRegisteredModule(VMCxt, PName);
    EXPECT_EQ(WasmEdge_StoreFindModule(StoreCxt, PName), nullptr);
    EXPECT_EQ(WasmEdge_VMListRegisteredModuleLength(VMCxt), OriginalCount - 1);

    // Test Consumer 1 still works (Calling Zombie Provider 1)
    Res = WasmEdge_VMExecuteRegistered(VMCxt, CName1, FuncName, Params, 2,
                                       Returns, 1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    EXPECT_EQ(WasmEdge_ValueGetI32(Returns[0]), 30);

    // Register Provider 2 with the same name
    Res = WasmEdge_VMRegisterModuleFromBuffer(
        VMCxt, PName, Provider2Wasm.data(),
        static_cast<uint32_t>(Provider2Wasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    EXPECT_EQ(WasmEdge_VMListRegisteredModuleLength(VMCxt), OriginalCount);

    // Register Consumer 2 Linked to Provider 2
    WasmEdge_VMRegisterModuleFromBuffer(
        VMCxt, CName2, ConsumerWasm.data(),
        static_cast<uint32_t>(ConsumerWasm.size()));

    // Unregister Provider 2
    WasmEdge_VMDeleteRegisteredModule(VMCxt, PName);
    EXPECT_EQ(WasmEdge_VMListRegisteredModuleLength(VMCxt), OriginalCount);

    // Test Consumer 2 uses Provider 2 (Result 130)
    Res = WasmEdge_VMExecuteRegistered(VMCxt, CName2, FuncName, Params, 2,
                                       Returns, 1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    EXPECT_EQ(WasmEdge_ValueGetI32(Returns[0]), 130);

    // Cleanup
    WasmEdge_VMDelete(VMCxt);
  }

  {
    // Case 2: a deleted provider stays alive for anonymous consumers; new
    // instantiations link to the latest registered provider.
    WasmEdge_VMContext *VMCxt = WasmEdge_VMCreate(nullptr, nullptr);
    WasmEdge_StoreContext *StoreCxt = WasmEdge_VMGetStoreContext(VMCxt);

    // Register Provider 1
    Res = WasmEdge_VMRegisterModuleFromBuffer(
        VMCxt, PName, Provider1Wasm.data(),
        static_cast<uint32_t>(Provider1Wasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    // Instantiate Anonymous Consumer 1 Links to Provider 1
    Res = WasmEdge_VMLoadWasmFromBuffer(
        VMCxt, ConsumerWasm.data(), static_cast<uint32_t>(ConsumerWasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_VMValidate(VMCxt);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_VMInstantiate(VMCxt);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    OriginalCount = WasmEdge_VMListRegisteredModuleLength(VMCxt);

    // Unregister Provider 1 (It becomes Zombie)
    WasmEdge_VMDeleteRegisteredModule(VMCxt, PName);
    EXPECT_EQ(WasmEdge_StoreFindModule(StoreCxt, PName), nullptr);
    EXPECT_EQ(WasmEdge_VMListRegisteredModuleLength(VMCxt), OriginalCount - 1);

    // Consumer 1 should still work (Result 30)
    Res = WasmEdge_VMExecute(VMCxt, FuncName, Params, 2, Returns, 1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    EXPECT_EQ(WasmEdge_ValueGetI32(Returns[0]), 30);

    // Register Provider 2 with the same name
    Res = WasmEdge_VMRegisterModuleFromBuffer(
        VMCxt, PName, Provider2Wasm.data(),
        static_cast<uint32_t>(Provider2Wasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    EXPECT_EQ(WasmEdge_VMListRegisteredModuleLength(VMCxt), OriginalCount);

    // Instantiate Anonymous Consumer 2
    // This replaces Consumer 1 as the "Active Module" and links to Provider 2
    Res = WasmEdge_VMLoadWasmFromBuffer(
        VMCxt, ConsumerWasm.data(), static_cast<uint32_t>(ConsumerWasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_VMValidate(VMCxt);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_VMInstantiate(VMCxt);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    // Unregister Provider 2 (It becomes Zombie)
    WasmEdge_VMDeleteRegisteredModule(VMCxt, PName);
    EXPECT_EQ(WasmEdge_StoreFindModule(StoreCxt, PName), nullptr);
    EXPECT_EQ(WasmEdge_VMListRegisteredModuleLength(VMCxt), OriginalCount - 1);

    // Consumer 2 should still work (Result 130)
    Res = WasmEdge_VMExecute(VMCxt, FuncName, Params, 2, Returns, 1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    EXPECT_EQ(WasmEdge_ValueGetI32(Returns[0]), 130);

    // Cleanup
    WasmEdge_VMDelete(VMCxt);
  }

  {
    // Case 3: in a shared store, a provider deleted via one VM stays executable
    // for consumers in other VMs.
    WasmEdge_StoreContext *SharedStore = WasmEdge_StoreCreate();
    WasmEdge_VMContext *VM1 = WasmEdge_VMCreate(nullptr, SharedStore);
    WasmEdge_VMContext *VM2 = WasmEdge_VMCreate(nullptr, SharedStore);

    // Register Provider 1
    Res = WasmEdge_VMRegisterModuleFromBuffer(
        VM1, PName, Provider1Wasm.data(),
        static_cast<uint32_t>(Provider1Wasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    // Register Consumer 1 Linked to Provider 1
    Res = WasmEdge_VMRegisterModuleFromBuffer(
        VM2, CName1, ConsumerWasm.data(),
        static_cast<uint32_t>(ConsumerWasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    // Unregister Provider 1 (It become Zombie)
    WasmEdge_VMDeleteRegisteredModule(VM1, PName);
    EXPECT_EQ(WasmEdge_StoreFindModule(SharedStore, PName), nullptr);

    // We can still call the zombie provider from Consumer 1 (Result 30)
    Res = WasmEdge_VMExecuteRegistered(VM2, CName1, FuncName, Params, 2,
                                       Returns, 1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    EXPECT_EQ(WasmEdge_ValueGetI32(Returns[0]), 30);

    // Cleanup
    WasmEdge_VMDelete(VM1);
    WasmEdge_VMDelete(VM2);
    WasmEdge_StoreDelete(SharedStore);
  }

  {
    // Case 4: deleting via a VM that did not register the module changes
    // nothing. The VM that registered it removes it from the shared store.
    WasmEdge_StoreContext *SharedStore = WasmEdge_StoreCreate();
    WasmEdge_VMContext *VM1 = WasmEdge_VMCreate(nullptr, SharedStore);
    WasmEdge_VMContext *VM2 = WasmEdge_VMCreate(nullptr, SharedStore);

    OriginalCount = WasmEdge_VMListRegisteredModuleLength(VM1);

    // Register module to the shared store via VM1
    Res = WasmEdge_VMRegisterModuleFromBuffer(
        VM1, PName, Provider1Wasm.data(),
        static_cast<uint32_t>(Provider1Wasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    EXPECT_EQ(WasmEdge_VMListRegisteredModuleLength(VM1), OriginalCount + 1);
    EXPECT_EQ(WasmEdge_VMListRegisteredModuleLength(VM2), OriginalCount + 1);

    // Get the module instance from VM1 and find the function
    const WasmEdge_ModuleInstanceContext *ModInst =
        WasmEdge_VMGetRegisteredModule(VM1, PName);
    EXPECT_NE(ModInst, nullptr);
    const WasmEdge_FunctionInstanceContext *FuncInst =
        WasmEdge_ModuleInstanceFindFunction(ModInst, PFuncName);
    EXPECT_NE(FuncInst, nullptr);

    // Deleting the module from VM2
    WasmEdge_VMDeleteRegisteredModule(VM2, PName);

    // The module is still in the store
    EXPECT_EQ(WasmEdge_StoreFindModule(SharedStore, PName), ModInst);
    EXPECT_EQ(WasmEdge_VMListRegisteredModuleLength(VM1), OriginalCount + 1);
    EXPECT_EQ(WasmEdge_VMListRegisteredModuleLength(VM2), OriginalCount + 1);

    // We still can execute functions from the module in VM1
    Res = WasmEdge_ExecutorInvoke(Exec, FuncInst, Params, 2, Returns, 1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    EXPECT_EQ(WasmEdge_ValueGetI32(Returns[0]), 30);

    // Deleting the module from VM1
    WasmEdge_VMDeleteRegisteredModule(VM1, PName);
    EXPECT_EQ(WasmEdge_StoreFindModule(SharedStore, PName), nullptr);
    EXPECT_EQ(WasmEdge_VMListRegisteredModuleLength(VM1), OriginalCount);
    EXPECT_EQ(WasmEdge_VMListRegisteredModuleLength(VM2), OriginalCount);

    // Cleanup
    WasmEdge_VMDelete(VM1);
    WasmEdge_VMDelete(VM2);
    WasmEdge_StoreDelete(SharedStore);
  }

  {
    // Case 5: unregistering a host-owned provider from one borrower VM keeps it
    // alive for existing consumers and for other VMs.
    WasmEdge_VMContext *VM1 = WasmEdge_VMCreate(nullptr, nullptr);
    WasmEdge_VMContext *VM2 = WasmEdge_VMCreate(nullptr, nullptr);
    WasmEdge_StoreContext *Store1 = WasmEdge_VMGetStoreContext(VM1);
    WasmEdge_StoreContext *Store2 = WasmEdge_VMGetStoreContext(VM2);

    // Create a own host provider module
    WasmEdge_ModuleInstanceContext *HostModP1 =
        WasmEdge_ModuleInstanceCreate(PName);
    WasmEdge_ModuleInstanceAddFunction(
        HostModP1, PFuncName,
        WasmEdge_FunctionInstanceCreate(FType, DummyAdd, nullptr, 0));

    // Register the same host provider module in two VM
    Res = WasmEdge_VMRegisterModuleFromImport(VM1, HostModP1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_VMRegisterModuleFromImport(VM2, HostModP1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    // Register consumer modules linked to the host provider module in two VM
    Res = WasmEdge_VMRegisterModuleFromBuffer(
        VM1, CName1, ConsumerWasm.data(),
        static_cast<uint32_t>(ConsumerWasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_VMRegisterModuleFromBuffer(
        VM2, CName2, ConsumerWasm.data(),
        static_cast<uint32_t>(ConsumerWasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    // Only delete the record of the host provider module in VM1, the module
    // instance should still be alive
    WasmEdge_VMDeleteRegisteredModule(VM1, PName);
    // We can't find the module in VM1
    EXPECT_EQ(WasmEdge_StoreFindModule(Store1, PName), nullptr);
    // We still can find module in VM2
    EXPECT_NE(WasmEdge_StoreFindModule(Store2, PName), nullptr);

    // We still can execute functions from the host provider module in VM1
    Res = WasmEdge_VMExecuteRegistered(VM1, CName1, FuncName, Params, 2,
                                       Returns, 1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    EXPECT_EQ(WasmEdge_ValueGetI32(Returns[0]), 30);

    // Cleanup
    WasmEdge_VMDelete(VM1);
    WasmEdge_VMDelete(VM2);
    WasmEdge_ModuleInstanceDelete(HostModP1);
  }

  {
    // Case 6: unregistering a host-owned provider from a shared store keeps it
    // functional for consumers in every VM sharing that store.
    WasmEdge_StoreContext *SharedStore = WasmEdge_StoreCreate();
    WasmEdge_VMContext *VM1 = WasmEdge_VMCreate(nullptr, SharedStore);
    WasmEdge_VMContext *VM2 = WasmEdge_VMCreate(nullptr, SharedStore);

    // Create a own host provider module
    WasmEdge_ModuleInstanceContext *HostModP1 =
        WasmEdge_ModuleInstanceCreate(PName);
    WasmEdge_ModuleInstanceAddFunction(
        HostModP1, PFuncName,
        WasmEdge_FunctionInstanceCreate(FType, DummyAdd, nullptr, 0));

    // Both VMs share the store, so registering once is enough.
    Res = WasmEdge_VMRegisterModuleFromImport(VM1, HostModP1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    // Register consumer modules in both VMs, they will all link to the same
    // provider in SharedStore
    Res = WasmEdge_VMRegisterModuleFromBuffer(
        VM1, CName1, ConsumerWasm.data(),
        static_cast<uint32_t>(ConsumerWasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_VMRegisterModuleFromBuffer(
        VM2, CName2, ConsumerWasm.data(),
        static_cast<uint32_t>(ConsumerWasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    // VM2 did not register the host provider, so it changes nothing.
    WasmEdge_VMDeleteRegisteredModule(VM2, PName);
    EXPECT_EQ(WasmEdge_StoreFindModule(SharedStore, PName), HostModP1);

    // Delete the host provider via VM1.
    WasmEdge_VMDeleteRegisteredModule(VM1, PName);
    // The record should be gone from the shared store
    EXPECT_EQ(WasmEdge_StoreFindModule(SharedStore, PName), nullptr);

    // Existing links in consumers should remain valid
    Res = WasmEdge_VMExecuteRegistered(VM1, CName1, FuncName, Params, 2,
                                       Returns, 1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    EXPECT_EQ(WasmEdge_ValueGetI32(Returns[0]), 30);

    // Execution in VM2 via consumer_2 should also still work
    Res = WasmEdge_VMExecuteRegistered(VM2, CName2, FuncName, Params, 2,
                                       Returns, 1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    EXPECT_EQ(WasmEdge_ValueGetI32(Returns[0]), 30);

    // Cleanup
    WasmEdge_VMDelete(VM1);
    WasmEdge_VMDelete(VM2);
    WasmEdge_StoreDelete(SharedStore);
    WasmEdge_ModuleInstanceDelete(HostModP1);
  }

  {
    // Case 7: providers survive deletion of their owner VM while other VMs in
    // the shared store still link to them.
    WasmEdge_StoreContext *SharedStore = WasmEdge_StoreCreate();
    WasmEdge_VMContext *VM1 = WasmEdge_VMCreate(nullptr, SharedStore);
    WasmEdge_VMContext *VM2 = WasmEdge_VMCreate(nullptr, SharedStore);

    Res = WasmEdge_VMRegisterModuleFromBuffer(
        VM1, PName, Provider1Wasm.data(),
        static_cast<uint32_t>(Provider1Wasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    Res = WasmEdge_VMRegisterModuleFromBuffer(
        VM2, CName1, ConsumerWasm.data(),
        static_cast<uint32_t>(ConsumerWasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    // Delete VM1 which owns the provider module
    WasmEdge_VMDelete(VM1);
    // The provider module can't be find in StoreManager but still alive
    EXPECT_EQ(WasmEdge_StoreFindModule(SharedStore, PName), nullptr);

    // We still can execute the consumer module in VM2 which links to the zombie
    // provider module (Result 30)
    Res = WasmEdge_VMExecuteRegistered(VM2, CName1, FuncName, Params, 2,
                                       Returns, 1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    EXPECT_EQ(WasmEdge_ValueGetI32(Returns[0]), 30);

    // Cleanup
    WasmEdge_VMDelete(VM2);
    WasmEdge_StoreDelete(SharedStore);
  }

  {
    // Case 8: deleting one borrower VM of a shared host module keeps the module
    // available in the other VMs.
    WasmEdge_VMContext *VM1 = WasmEdge_VMCreate(nullptr, nullptr);
    WasmEdge_VMContext *VM2 = WasmEdge_VMCreate(nullptr, nullptr);
    WasmEdge_StoreContext *Store2 = WasmEdge_VMGetStoreContext(VM2);

    // Create a own host provider module
    WasmEdge_ModuleInstanceContext *HostModP1 =
        WasmEdge_ModuleInstanceCreate(PName);
    WasmEdge_ModuleInstanceAddFunction(
        HostModP1, PFuncName,
        WasmEdge_FunctionInstanceCreate(FType, DummyAdd, nullptr, 0));

    // Register the same host provider module in two VM
    Res = WasmEdge_VMRegisterModuleFromImport(VM1, HostModP1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_VMRegisterModuleFromImport(VM2, HostModP1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    // Register consumer modules linked to the host provider module in two VM
    Res = WasmEdge_VMRegisterModuleFromBuffer(
        VM1, CName1, ConsumerWasm.data(),
        static_cast<uint32_t>(ConsumerWasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_VMRegisterModuleFromBuffer(
        VM2, CName2, ConsumerWasm.data(),
        static_cast<uint32_t>(ConsumerWasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    // Delete VM1 entirely. It will destroy Store2 and consumer_1, decrementing
    // provider's In-Degree.
    WasmEdge_VMDelete(VM1);

    // We still can find the host provider module in VM2's store
    EXPECT_NE(WasmEdge_StoreFindModule(Store2, PName), nullptr);

    // We still can execute functions from the host provider module via VM2
    Res = WasmEdge_VMExecuteRegistered(VM2, CName2, FuncName, Params, 2,
                                       Returns, 1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    EXPECT_EQ(WasmEdge_ValueGetI32(Returns[0]), 30);

    // Cleanup
    WasmEdge_VMDelete(VM2);
    WasmEdge_ModuleInstanceDelete(HostModP1);
  }

  {
    // Case 9: deleting a shared store unlinks all modules, but previously
    // obtained function handles stay executable.
    WasmEdge_StoreContext *SharedStore = WasmEdge_StoreCreate();
    WasmEdge_VMContext *VM1 = WasmEdge_VMCreate(nullptr, SharedStore);
    WasmEdge_VMContext *VM2 = WasmEdge_VMCreate(nullptr, SharedStore);

    Res = WasmEdge_VMRegisterModuleFromBuffer(
        VM1, PName, Provider1Wasm.data(),
        static_cast<uint32_t>(Provider1Wasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    Res = WasmEdge_VMRegisterModuleFromBuffer(
        VM2, CName1, ConsumerWasm.data(),
        static_cast<uint32_t>(ConsumerWasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    // Get the module instance from VM2 and find the function
    const WasmEdge_ModuleInstanceContext *ModInst =
        WasmEdge_VMGetRegisteredModule(VM2, CName1);
    const WasmEdge_FunctionInstanceContext *FuncInst =
        WasmEdge_ModuleInstanceFindFunction(ModInst, FuncName);
    ASSERT_NE(FuncInst, nullptr);

    // Delete the StoreManager
    WasmEdge_StoreDelete(SharedStore);

    // We still can execute functions from the module directly
    Res = WasmEdge_ExecutorInvoke(Exec, FuncInst, Params, 2, Returns, 1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    EXPECT_EQ(WasmEdge_ValueGetI32(Returns[0]), 30);

    // Cleanup
    WasmEdge_VMDelete(VM1);
    WasmEdge_VMDelete(VM2);
  }

  {
    // Case 10: WasmEdge_ModuleInstanceDelete on a module shared by several VMs
    // unlinks it everywhere; it stays executable while consumers remain.
    WasmEdge_VMContext *VM1 = WasmEdge_VMCreate(nullptr, nullptr);
    WasmEdge_VMContext *VM2 = WasmEdge_VMCreate(nullptr, nullptr);
    WasmEdge_StoreContext *Store1 = WasmEdge_VMGetStoreContext(VM1);
    WasmEdge_StoreContext *Store2 = WasmEdge_VMGetStoreContext(VM2);

    // Create a own host provider module
    WasmEdge_ModuleInstanceContext *HostModP1 =
        WasmEdge_ModuleInstanceCreate(PName);
    WasmEdge_ModuleInstanceAddFunction(
        HostModP1, PFuncName,
        WasmEdge_FunctionInstanceCreate(FType, DummyAdd, nullptr, 0));

    // Register the same host provider module in two VM
    Res = WasmEdge_VMRegisterModuleFromImport(VM1, HostModP1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_VMRegisterModuleFromImport(VM2, HostModP1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    // Register consumer modules linked to the host provider module in two VM
    Res = WasmEdge_VMRegisterModuleFromBuffer(
        VM1, CName1, ConsumerWasm.data(),
        static_cast<uint32_t>(ConsumerWasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_VMRegisterModuleFromBuffer(
        VM2, CName2, ConsumerWasm.data(),
        static_cast<uint32_t>(ConsumerWasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    // Host releases the ownership of the provider module
    WasmEdge_ModuleInstanceDelete(HostModP1);

    // Module should be unlinked from both stores
    EXPECT_EQ(WasmEdge_StoreFindModule(Store1, PName), nullptr);
    EXPECT_EQ(WasmEdge_StoreFindModule(Store2, PName), nullptr);

    // Consumers should still work via deferred deletion
    // Test execution in VM1
    Res = WasmEdge_VMExecuteRegistered(VM1, CName1, FuncName, Params, 2,
                                       Returns, 1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    EXPECT_EQ(WasmEdge_ValueGetI32(Returns[0]), 30);

    // Test execution in VM2
    Res = WasmEdge_VMExecuteRegistered(VM2, CName2, FuncName, Params, 2,
                                       Returns, 1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    EXPECT_EQ(WasmEdge_ValueGetI32(Returns[0]), 30);

    // Cleanup
    WasmEdge_VMDelete(VM1);
    WasmEdge_VMDelete(VM2);
  }

  {
    // Case 11: WasmEdge_ModuleInstanceDelete on a provider in a shared store
    // unlinks it but keeps it alive for consumers in all VMs.
    WasmEdge_StoreContext *SharedStore = WasmEdge_StoreCreate();
    WasmEdge_VMContext *VM1 = WasmEdge_VMCreate(nullptr, SharedStore);
    WasmEdge_VMContext *VM2 = WasmEdge_VMCreate(nullptr, SharedStore);

    // Create a own host provider module
    WasmEdge_ModuleInstanceContext *HostModP1 =
        WasmEdge_ModuleInstanceCreate(PName);
    WasmEdge_ModuleInstanceAddFunction(
        HostModP1, PFuncName,
        WasmEdge_FunctionInstanceCreate(FType, DummyAdd, nullptr, 0));

    // Register the provider into the shared store
    Res = WasmEdge_VMRegisterModuleFromImport(VM1, HostModP1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    // Register consumers in different VMs, both linking to the same provider
    Res = WasmEdge_VMRegisterModuleFromBuffer(
        VM1, CName1, ConsumerWasm.data(),
        static_cast<uint32_t>(ConsumerWasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_VMRegisterModuleFromBuffer(
        VM2, CName2, ConsumerWasm.data(),
        static_cast<uint32_t>(ConsumerWasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    // Host releases ownership
    WasmEdge_ModuleInstanceDelete(HostModP1);

    // The name "provider" must be gone from the shared store
    EXPECT_EQ(WasmEdge_StoreFindModule(SharedStore, PName), nullptr);

    // Existing links in both consumers should remain valid
    Res = WasmEdge_VMExecuteRegistered(VM1, CName1, FuncName, Params, 2,
                                       Returns, 1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    EXPECT_EQ(WasmEdge_ValueGetI32(Returns[0]), 30);

    // Consumer 2 in VM2 should also still be able to call the same provider
    Res = WasmEdge_VMExecuteRegistered(VM2, CName2, FuncName, Params, 2,
                                       Returns, 1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    EXPECT_EQ(WasmEdge_ValueGetI32(Returns[0]), 30);

    // Cleanup
    WasmEdge_VMDelete(VM1);
    WasmEdge_VMDelete(VM2);
    WasmEdge_StoreDelete(SharedStore);
  }

  // Cleanup
  WasmEdge_StringDelete(PFuncName);
  WasmEdge_StringDelete(FuncName);
  WasmEdge_StringDelete(CName2);
  WasmEdge_StringDelete(CName1);
  WasmEdge_StringDelete(PName);
  WasmEdge_FunctionTypeDelete(FType);
  WasmEdge_ExecutorDelete(Exec);
}

/**
 * Test: ModuleInstanceDeleteInUse
 * Focus: Module lifecycle management triggered by direct module deletion APIs
 * Cases:
 * 1. Delete a host provider module and re-register a new one under the same
 * name.
 * 2. Delete a WASM provider module and re-register a new one under the same
 * name.
 * 3. Delete the store manager while leaving instantiated modules active.
 * 4. Delete a shared provider module and destroy one of its associated stores.
 */
TEST(APIUnitTest, ModuleInstanceDeleteInUse) {
  WasmEdge_ExecutorContext *Exec = WasmEdge_ExecutorCreate(nullptr, nullptr);
  WasmEdge_LoaderContext *Loader = WasmEdge_LoaderCreate(nullptr);
  WasmEdge_ValidatorContext *Validator = WasmEdge_ValidatorCreate(nullptr);
  WasmEdge_Result Res;

  WasmEdge_String PName = WasmEdge_StringCreateByCString("provider");
  WasmEdge_String CName1 = WasmEdge_StringCreateByCString("consumer_1");
  WasmEdge_String CName2 = WasmEdge_StringCreateByCString("consumer_2");
  WasmEdge_String FuncName = WasmEdge_StringCreateByCString("call_add");
  WasmEdge_String PFuncName = WasmEdge_StringCreateByCString("add_func");

  WasmEdge_Value Params[2] = {WasmEdge_ValueGenI32(10),
                              WasmEdge_ValueGenI32(20)};
  WasmEdge_Value Returns[1];

  WasmEdge_ValType ParamTypes[2] = {WasmEdge_ValTypeGenI32(),
                                    WasmEdge_ValTypeGenI32()};
  WasmEdge_ValType RetTypes[1] = {WasmEdge_ValTypeGenI32()};
  WasmEdge_FunctionTypeContext *FType =
      WasmEdge_FunctionTypeCreate(ParamTypes, 2, RetTypes, 1);

  auto DummyAdd = [](void *, const WasmEdge_CallingFrameContext *,
                     const WasmEdge_Value *In,
                     WasmEdge_Value *Out) -> WasmEdge_Result {
    Out[0] = WasmEdge_ValueGenI32(WasmEdge_ValueGetI32(In[0]) +
                                  WasmEdge_ValueGetI32(In[1]));
    return WasmEdge_Result_Success;
  };
  auto DummyAddWithOffset = [](void *, const WasmEdge_CallingFrameContext *,
                               const WasmEdge_Value *In,
                               WasmEdge_Value *Out) -> WasmEdge_Result {
    Out[0] = WasmEdge_ValueGenI32(WasmEdge_ValueGetI32(In[0]) +
                                  WasmEdge_ValueGetI32(In[1]) + 100);
    return WasmEdge_Result_Success;
  };

  {
    // Case 1: re-registering a host module under the name of a deleted one
    // that consumers keep alive does not corrupt the existing links.
    WasmEdge_StoreContext *Store = WasmEdge_StoreCreate();
    WasmEdge_ASTModuleContext *ConsumerAST1 = nullptr;
    WasmEdge_ASTModuleContext *ConsumerAST2 = nullptr;
    WasmEdge_ModuleInstanceContext *ProviderInst1 = nullptr;
    WasmEdge_ModuleInstanceContext *ProviderInst2 = nullptr;
    WasmEdge_ModuleInstanceContext *ConsumerInst1 = nullptr;
    WasmEdge_ModuleInstanceContext *ConsumerInst2 = nullptr;

    // Parse, validate, and register host provider 1 WASM
    ProviderInst1 = WasmEdge_ModuleInstanceCreate(PName);
    WasmEdge_ModuleInstanceAddFunction(
        ProviderInst1, PFuncName,
        WasmEdge_FunctionInstanceCreate(FType, DummyAdd, nullptr, 0));
    Res = WasmEdge_ExecutorRegisterImport(Exec, Store, ProviderInst1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    // Parse, validate, and register Consumer 1
    Res = WasmEdge_LoaderParseFromBuffer(
        Loader, &ConsumerAST1, ConsumerWasm.data(),
        static_cast<uint32_t>(ConsumerWasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_ValidatorValidate(Validator, ConsumerAST1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_ExecutorRegister(Exec, &ConsumerInst1, Store, ConsumerAST1,
                                    CName1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    // Release host ownership of the provider 1
    WasmEdge_ModuleInstanceDelete(ProviderInst1);
    EXPECT_EQ(WasmEdge_StoreFindModule(Store, PName), nullptr);

    // Verify physical survival of the dependency chain for Consumer 1
    const WasmEdge_FunctionInstanceContext *FuncInst1 =
        WasmEdge_ModuleInstanceFindFunction(ConsumerInst1, FuncName);
    EXPECT_NE(FuncInst1, nullptr);
    Res = WasmEdge_ExecutorInvoke(Exec, FuncInst1, Params, 2, Returns, 1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    EXPECT_EQ(WasmEdge_ValueGetI32(Returns[0]), 30);

    // Create and register Host Provider 2 with the same name "provider"
    ProviderInst2 = WasmEdge_ModuleInstanceCreate(PName);
    WasmEdge_ModuleInstanceAddFunction(
        ProviderInst2, PFuncName,
        WasmEdge_FunctionInstanceCreate(FType, DummyAddWithOffset, nullptr, 0));
    Res = WasmEdge_ExecutorRegisterImport(Exec, Store, ProviderInst2);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    // Instantiate Consumer 2
    Res = WasmEdge_LoaderParseFromBuffer(
        Loader, &ConsumerAST2, ConsumerWasm.data(),
        static_cast<uint32_t>(ConsumerWasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_ValidatorValidate(Validator, ConsumerAST2);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_ExecutorRegister(Exec, &ConsumerInst2, Store, ConsumerAST2,
                                    CName2);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    // Delete Provider 2 and Verify Results
    WasmEdge_ModuleInstanceDelete(ProviderInst2);
    EXPECT_EQ(WasmEdge_StoreFindModule(Store, PName), nullptr);

    // Verify Consumer 2 successfully invokes Host Provider 2
    const WasmEdge_FunctionInstanceContext *FuncInst2 =
        WasmEdge_ModuleInstanceFindFunction(ConsumerInst2, FuncName);
    EXPECT_NE(FuncInst2, nullptr);
    Res = WasmEdge_ExecutorInvoke(Exec, FuncInst2, Params, 2, Returns, 1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    EXPECT_EQ(WasmEdge_ValueGetI32(Returns[0]), 130);

    // Cleanup
    WasmEdge_ASTModuleDelete(ConsumerAST1);
    WasmEdge_ASTModuleDelete(ConsumerAST2);
    WasmEdge_ModuleInstanceDelete(ConsumerInst1);
    WasmEdge_ModuleInstanceDelete(ConsumerInst2);
    WasmEdge_StoreDelete(Store);
  }

  {
    // Case 2: a new wasm module shadows the registered name without breaking
    // the deferred deletion of the original instance.
    WasmEdge_StoreContext *Store = WasmEdge_StoreCreate();
    WasmEdge_ASTModuleContext *ProviderAST1 = nullptr;
    WasmEdge_ASTModuleContext *ProviderAST2 = nullptr;
    WasmEdge_ASTModuleContext *ConsumerAST1 = nullptr;
    WasmEdge_ASTModuleContext *ConsumerAST2 = nullptr;
    WasmEdge_ModuleInstanceContext *ProviderInst1 = nullptr;
    WasmEdge_ModuleInstanceContext *ProviderInst2 = nullptr;
    WasmEdge_ModuleInstanceContext *ConsumerInst1 = nullptr;
    WasmEdge_ModuleInstanceContext *ConsumerInst2 = nullptr;

    // Parse, validate, and register provider 1 WASM
    Res = WasmEdge_LoaderParseFromBuffer(
        Loader, &ProviderAST1, Provider1Wasm.data(),
        static_cast<uint32_t>(Provider1Wasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_ValidatorValidate(Validator, ProviderAST1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_ExecutorRegister(Exec, &ProviderInst1, Store, ProviderAST1,
                                    PName);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    // Parse, validate, and register consumer 1 WASM
    Res = WasmEdge_LoaderParseFromBuffer(
        Loader, &ConsumerAST1, ConsumerWasm.data(),
        static_cast<uint32_t>(ConsumerWasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_ValidatorValidate(Validator, ConsumerAST1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_ExecutorRegister(Exec, &ConsumerInst1, Store, ConsumerAST1,
                                    CName1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    // Release host ownership of the provider
    WasmEdge_ModuleInstanceDelete(ProviderInst1);
    EXPECT_EQ(WasmEdge_StoreFindModule(Store, PName), nullptr);

    // Verify physical survival of the dependency chain
    const WasmEdge_FunctionInstanceContext *FuncInst1 =
        WasmEdge_ModuleInstanceFindFunction(ConsumerInst1, FuncName);
    EXPECT_NE(FuncInst1, nullptr);
    Res = WasmEdge_ExecutorInvoke(Exec, FuncInst1, Params, 2, Returns, 1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    EXPECT_EQ(WasmEdge_ValueGetI32(Returns[0]), 30);

    // Parse, validate, and register provider 2 WASM with same name "provider"
    Res = WasmEdge_LoaderParseFromBuffer(
        Loader, &ProviderAST2, Provider2Wasm.data(),
        static_cast<uint32_t>(Provider2Wasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_ValidatorValidate(Validator, ProviderAST2);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    // Reusing PName for the new Provider 2 instance
    Res = WasmEdge_ExecutorRegister(Exec, &ProviderInst2, Store, ProviderAST2,
                                    PName);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    // Instantiate Consumer 2, which should now resolve and link to Provider 2
    Res = WasmEdge_LoaderParseFromBuffer(
        Loader, &ConsumerAST2, ConsumerWasm.data(),
        static_cast<uint32_t>(ConsumerWasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_ValidatorValidate(Validator, ConsumerAST2);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_ExecutorRegister(Exec, &ConsumerInst2, Store, ConsumerAST2,
                                    CName2);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    // Release host ownership of the provider
    WasmEdge_ModuleInstanceDelete(ProviderInst2);
    EXPECT_EQ(WasmEdge_StoreFindModule(Store, PName), nullptr);

    // Verify Consumer 2 successfully invokes the newly registered Provider 2
    const WasmEdge_FunctionInstanceContext *FuncInst2 =
        WasmEdge_ModuleInstanceFindFunction(ConsumerInst2, FuncName);
    EXPECT_NE(FuncInst2, nullptr);
    Res = WasmEdge_ExecutorInvoke(Exec, FuncInst2, Params, 2, Returns, 1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    EXPECT_EQ(WasmEdge_ValueGetI32(Returns[0]), 130);

    // Cleanup
    WasmEdge_ASTModuleDelete(ProviderAST1);
    WasmEdge_ASTModuleDelete(ProviderAST2);
    WasmEdge_ASTModuleDelete(ConsumerAST1);
    WasmEdge_ASTModuleDelete(ConsumerAST2);
    WasmEdge_ModuleInstanceDelete(ConsumerInst1);
    WasmEdge_ModuleInstanceDelete(ConsumerInst2);
    WasmEdge_StoreDelete(Store);
  }

  {
    // Case 3: linked modules keep working after the store is destroyed, since
    // calls use direct bindings rather than store lookups.
    WasmEdge_StoreContext *Store = WasmEdge_StoreCreate();
    WasmEdge_ASTModuleContext *ProviderAST = nullptr;
    WasmEdge_ASTModuleContext *ConsumerAST = nullptr;
    WasmEdge_ModuleInstanceContext *ProviderInst = nullptr;
    WasmEdge_ModuleInstanceContext *ConsumerInst = nullptr;

    // Parse, validate, and register provider WASM
    Res = WasmEdge_LoaderParseFromBuffer(
        Loader, &ProviderAST, Provider1Wasm.data(),
        static_cast<uint32_t>(Provider1Wasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_ValidatorValidate(Validator, ProviderAST);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_ExecutorRegister(Exec, &ProviderInst, Store, ProviderAST,
                                    PName);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    // Parse, validate, and register consumer WASM
    Res = WasmEdge_LoaderParseFromBuffer(
        Loader, &ConsumerAST, ConsumerWasm.data(),
        static_cast<uint32_t>(ConsumerWasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_ValidatorValidate(Validator, ConsumerAST);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_ExecutorRegister(Exec, &ConsumerInst, Store, ConsumerAST,
                                    CName1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    // Prematurely destroy the Store manager
    WasmEdge_StoreDelete(Store);

    // The consumer module must still run successfully
    const WasmEdge_FunctionInstanceContext *FuncInst =
        WasmEdge_ModuleInstanceFindFunction(ConsumerInst, FuncName);
    EXPECT_NE(FuncInst, nullptr);
    Res = WasmEdge_ExecutorInvoke(Exec, FuncInst, Params, 2, Returns, 1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    EXPECT_EQ(WasmEdge_ValueGetI32(Returns[0]), 30);

    // Cleanup
    WasmEdge_ASTModuleDelete(ProviderAST);
    WasmEdge_ASTModuleDelete(ConsumerAST);
    WasmEdge_ModuleInstanceDelete(ProviderInst);
    WasmEdge_ModuleInstanceDelete(ConsumerInst);
  }

  {
    // Case 4: a host provider shared by two stores survives destroying one
    // store and stays functional for the other store's consumer.
    WasmEdge_StoreContext *Store1 = WasmEdge_StoreCreate();
    WasmEdge_StoreContext *Store2 = WasmEdge_StoreCreate();
    WasmEdge_ASTModuleContext *ConsumerAST1 = nullptr;
    WasmEdge_ASTModuleContext *ConsumerAST2 = nullptr;
    WasmEdge_ModuleInstanceContext *ProviderInst = nullptr;
    WasmEdge_ModuleInstanceContext *ConsumerInst1 = nullptr;
    WasmEdge_ModuleInstanceContext *ConsumerInst2 = nullptr;

    // Create a host provider module instance
    ProviderInst = WasmEdge_ModuleInstanceCreate(PName);
    WasmEdge_ModuleInstanceAddFunction(
        ProviderInst, PFuncName,
        WasmEdge_FunctionInstanceCreate(FType, DummyAdd, nullptr, 0));

    // Register host provider module into both stores
    Res = WasmEdge_ExecutorRegisterImport(Exec, Store1, ProviderInst);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_ExecutorRegisterImport(Exec, Store2, ProviderInst);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    // Parse, validate, and register consumer 1 WASM into store 1
    Res = WasmEdge_LoaderParseFromBuffer(
        Loader, &ConsumerAST1, ConsumerWasm.data(),
        static_cast<uint32_t>(ConsumerWasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_ValidatorValidate(Validator, ConsumerAST1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_ExecutorRegister(Exec, &ConsumerInst1, Store1, ConsumerAST1,
                                    CName1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    // Parse, validate, and register consumer 2 WASM into store 2
    Res = WasmEdge_LoaderParseFromBuffer(
        Loader, &ConsumerAST2, ConsumerWasm.data(),
        static_cast<uint32_t>(ConsumerWasm.size()));
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_ValidatorValidate(Validator, ConsumerAST2);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    Res = WasmEdge_ExecutorRegister(Exec, &ConsumerInst2, Store2, ConsumerAST2,
                                    CName2);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));

    // Release host ownership of the provider
    WasmEdge_ModuleInstanceDelete(ProviderInst);

    // Verify logical deletion from both stores
    EXPECT_EQ(WasmEdge_StoreFindModule(Store1, PName), nullptr);
    EXPECT_EQ(WasmEdge_StoreFindModule(Store2, PName), nullptr);

    // Prematurely destroy store 1 manager
    WasmEdge_StoreDelete(Store1);

    // Verify consumer 1 successfully invokes the provider even after
    // store 1 is destroyed
    const WasmEdge_FunctionInstanceContext *FuncInst1 =
        WasmEdge_ModuleInstanceFindFunction(ConsumerInst1, FuncName);
    EXPECT_NE(FuncInst1, nullptr);
    Res = WasmEdge_ExecutorInvoke(Exec, FuncInst1, Params, 2, Returns, 1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    EXPECT_EQ(WasmEdge_ValueGetI32(Returns[0]), 30);

    // Verify consumer 2 successfully invokes the provider
    const WasmEdge_FunctionInstanceContext *FuncInst2 =
        WasmEdge_ModuleInstanceFindFunction(ConsumerInst2, FuncName);
    EXPECT_NE(FuncInst2, nullptr);
    Res = WasmEdge_ExecutorInvoke(Exec, FuncInst2, Params, 2, Returns, 1);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    EXPECT_EQ(WasmEdge_ValueGetI32(Returns[0]), 30);

    // Cleanup remaining resources
    WasmEdge_ASTModuleDelete(ConsumerAST1);
    WasmEdge_ASTModuleDelete(ConsumerAST2);
    WasmEdge_ModuleInstanceDelete(ConsumerInst1);
    WasmEdge_ModuleInstanceDelete(ConsumerInst2);
    WasmEdge_StoreDelete(Store2);
  }

  // Cleanup
  WasmEdge_StringDelete(PFuncName);
  WasmEdge_StringDelete(FuncName);
  WasmEdge_StringDelete(CName2);
  WasmEdge_StringDelete(CName1);
  WasmEdge_StringDelete(PName);
  WasmEdge_FunctionTypeDelete(FType);
  WasmEdge_ValidatorDelete(Validator);
  WasmEdge_LoaderDelete(Loader);
  WasmEdge_ExecutorDelete(Exec);
}

#if defined(WASMEDGE_BUILD_PLUGINS)
TEST(APIUnitTest, Plugin) {
  WasmEdge_String Names[15];

  // Load from the specific path
  EXPECT_EQ(WasmEdge_PluginListPluginsLength(), 0U);
  WasmEdge_PluginLoadFromPath(nullptr);
  EXPECT_EQ(WasmEdge_PluginListPluginsLength(), 0U);
  WasmEdge_PluginLoadFromPath(
      "../plugins/unittest/" WASMEDGE_LIB_PREFIX
      "wasmedgePluginTestModuleCPP" WASMEDGE_LIB_EXTENSION);
  EXPECT_EQ(WasmEdge_PluginListPluginsLength(), 1U);

  // Get the loaded plugin length
  std::memset(Names, 0, sizeof(WasmEdge_String) * 15);
  EXPECT_EQ(WasmEdge_PluginListPlugins(nullptr, 0), 1U);
  EXPECT_EQ(WasmEdge_PluginListPlugins(Names, 0), 1U);
  EXPECT_EQ(WasmEdge_PluginListPlugins(Names, 15), 1U);
  EXPECT_EQ(std::string_view(Names[0].Buf, Names[0].Length),
            "wasmedge_plugintest_cpp"sv);

  // Find the plugin context
  const WasmEdge_PluginContext *PluginCxt =
      WasmEdge_PluginFind(WasmEdge_StringWrap("no-such-plugin-name", 19));
  EXPECT_EQ(PluginCxt, nullptr);
  PluginCxt = WasmEdge_PluginFind(Names[0]);
  EXPECT_NE(PluginCxt, nullptr);

  // Get plugin name
  Names[0] = WasmEdge_PluginGetPluginName(PluginCxt);
  EXPECT_EQ(std::string_view(Names[0].Buf, Names[0].Length),
            "wasmedge_plugintest_cpp"sv);
  Names[0] = WasmEdge_PluginGetPluginName(nullptr);
  EXPECT_EQ(std::string_view(Names[0].Buf, Names[0].Length), ""sv);

  // List modules in the plugin
  EXPECT_EQ(WasmEdge_PluginListModuleLength(nullptr), 0U);
  EXPECT_EQ(WasmEdge_PluginListModuleLength(PluginCxt), 1U);
  std::memset(Names, 0, sizeof(WasmEdge_String) * 15);
  EXPECT_EQ(WasmEdge_PluginListModule(nullptr, Names, 15), 0U);
  EXPECT_EQ(WasmEdge_PluginListModule(nullptr, nullptr, 0), 0U);
  EXPECT_EQ(WasmEdge_PluginListModule(PluginCxt, nullptr, 0), 1U);
  EXPECT_EQ(WasmEdge_PluginListModule(PluginCxt, Names, 0), 1U);
  EXPECT_EQ(std::string_view(Names[0].Buf, Names[0].Length), ""sv);
  EXPECT_EQ(WasmEdge_PluginListModule(PluginCxt, Names, 15), 1U);
  EXPECT_EQ(std::string_view(Names[0].Buf, Names[0].Length),
            "wasmedge_plugintest_cpp_module"sv);

  // Create the module
  WasmEdge_ModuleInstanceContext *ModCxt =
      WasmEdge_PluginCreateModule(nullptr, Names[0]);
  EXPECT_EQ(ModCxt, nullptr);
  ModCxt = WasmEdge_PluginCreateModule(
      PluginCxt, WasmEdge_StringWrap("no-such-plugin-name", 19));
  EXPECT_EQ(ModCxt, nullptr);
  ModCxt = WasmEdge_PluginCreateModule(PluginCxt, Names[0]);
  EXPECT_NE(ModCxt, nullptr);
  EXPECT_EQ(WasmEdge_ModuleInstanceListFunction(ModCxt, Names, 15), 5U);
  WasmEdge_ModuleInstanceDelete(ModCxt);

  // Setting the options of plug-ins that are not loaded does nothing.
  EXPECT_EQ(WasmEdge_PluginFind(WasmEdge_StringWrap("wasi_nn", 7)), nullptr);
  WasmEdge_PluginInitWASINN(nullptr, 0);
  EXPECT_EQ(WasmEdge_PluginFind(WasmEdge_StringWrap("wasmedge_process", 16)),
            nullptr);
  WasmEdge_ModuleInstanceInitWasmEdgeProcess(nullptr, 0, false);
  EXPECT_EQ(WasmEdge_PluginListPluginsLength(), 1U);
}
#endif
TEST(APIUnitTest, VMDeleteRegisteredModule) {
  // Test deleting a registered module from the VM.
  //
  //   1.  A registered module.
  //   2.  A name that is not registered.
  //   3.  Invalid input.
  //   4.  The deprecated name of the function.
  //   5.  A finalizer registers a new module under the same name.

  // A registered module.
  {
    WasmEdge_ConfigureContext *Conf = WasmEdge_ConfigureCreate();
    WasmEdge_VMContext *VMCxt = WasmEdge_VMCreate(Conf, nullptr);

    uint32_t originalCount = WasmEdge_VMListRegisteredModuleLength(VMCxt);

    WasmEdge_String ModuleName = WasmEdge_StringCreateByCString("test_module");
    WasmEdge_ModuleInstanceContext *ModInst =
        WasmEdge_ModuleInstanceCreate(ModuleName);

    WasmEdge_Result Res = WasmEdge_VMRegisterModuleFromImport(VMCxt, ModInst);
    EXPECT_TRUE(WasmEdge_ResultOK(Res));
    EXPECT_EQ(WasmEdge_VMListRegisteredModuleLength(VMCxt), originalCount + 1);

    WasmEdge_VMDeleteRegisteredModule(VMCxt, ModuleName);
    EXPECT_EQ(WasmEdge_VMListRegisteredModuleLength(VMCxt), originalCount);

    // Added check to ensure module is no longer accessible
    WasmEdge_StoreContext *StoreCxt = WasmEdge_VMGetStoreContext(VMCxt);
    const WasmEdge_ModuleInstanceContext *FindResult =
        WasmEdge_StoreFindModule(StoreCxt, ModuleName);
    EXPECT_EQ(FindResult, nullptr);

    // Cleanup
    WasmEdge_StringDelete(ModuleName);
    WasmEdge_VMDelete(VMCxt);
    WasmEdge_ConfigureDelete(Conf);
  }

  // A name that is not registered.
  {
    WasmEdge_ConfigureContext *Conf = WasmEdge_ConfigureCreate();
    WasmEdge_VMContext *VMCxt = WasmEdge_VMCreate(Conf, nullptr);
    uint32_t originalCount = WasmEdge_VMListRegisteredModuleLength(VMCxt);
    WasmEdge_String ModuleName =
        WasmEdge_StringCreateByCString("nonexistent_module");

    // Try deleting a module that doesn’t exist — should not crash
    WasmEdge_VMDeleteRegisteredModule(VMCxt, ModuleName);
    EXPECT_EQ(WasmEdge_VMListRegisteredModuleLength(VMCxt),
              originalCount); // No change

    // Cleanup
    WasmEdge_StringDelete(ModuleName);
    WasmEdge_VMDelete(VMCxt);
    WasmEdge_ConfigureDelete(Conf);
  }

  // Invalid input.
  {
    WasmEdge_ConfigureContext *Conf = WasmEdge_ConfigureCreate();
    WasmEdge_VMContext *VMCxt = WasmEdge_VMCreate(Conf, nullptr);
    WasmEdge_String ModuleName = WasmEdge_StringCreateByCString("test_module");
    WasmEdge_String EmptyName = WasmEdge_StringCreateByCString("");

    // Test null VM context, should not crash
    WasmEdge_VMDeleteRegisteredModule(nullptr, ModuleName);
    // Test empty module name, should not crash
    WasmEdge_VMDeleteRegisteredModule(VMCxt, EmptyName);
    uint32_t originalCount = WasmEdge_VMListRegisteredModuleLength(VMCxt);
    EXPECT_EQ(WasmEdge_VMListRegisteredModuleLength(VMCxt), originalCount);

    // Cleanup
    WasmEdge_StringDelete(ModuleName);
    WasmEdge_StringDelete(EmptyName);
    WasmEdge_VMDelete(VMCxt);
    WasmEdge_ConfigureDelete(Conf);
  }

  // The deprecated name of the function.
  {
    WasmEdge_ConfigureContext *Conf = WasmEdge_ConfigureCreate();
    WasmEdge_VMContext *VMCxt = WasmEdge_VMCreate(Conf, nullptr);
    uint32_t originalCount = WasmEdge_VMListRegisteredModuleLength(VMCxt);
    WasmEdge_String ModuleName = WasmEdge_StringCreateByCString("test_module");
    WasmEdge_ModuleInstanceContext *ModInst =
        WasmEdge_ModuleInstanceCreate(ModuleName);
    EXPECT_TRUE(
        WasmEdge_ResultOK(WasmEdge_VMRegisterModuleFromImport(VMCxt, ModInst)));
    EXPECT_EQ(WasmEdge_VMListRegisteredModuleLength(VMCxt), originalCount + 1);

    WasmEdge_VMForceDeleteRegisteredModule(VMCxt, ModuleName);
    EXPECT_EQ(WasmEdge_VMListRegisteredModuleLength(VMCxt), originalCount);

    // Cleanup
    WasmEdge_StringDelete(ModuleName);
    WasmEdge_VMDelete(VMCxt);
    WasmEdge_ConfigureDelete(Conf);
  }

  // A finalizer registers a new module under the same name.
  {
    WasmEdge_StoreContext *Store = WasmEdge_StoreCreate();
    WasmEdge_VMContext *VMCxt = WasmEdge_VMCreate(nullptr, Store);
    WasmEdge_VMContext *Peer = WasmEdge_VMCreate(nullptr, Store);
    const WasmEdge_String ModuleName = WasmEdge_StringWrap("m", 1);
    const WasmEdge_String HostName = WasmEdge_StringWrap("provider", 8);
    const WasmEdge_String FuncName = WasmEdge_StringWrap("add_func", 8);
    const auto Finalize = [](void *Data) {
      EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMRegisterModuleFromBuffer(
          static_cast<WasmEdge_VMContext *>(Data), WasmEdge_StringWrap("m", 1),
          Provider1Wasm.data(), static_cast<uint32_t>(Provider1Wasm.size()))));
    };
    const auto Add = [](void *, const WasmEdge_CallingFrameContext *,
                        const WasmEdge_Value *,
                        WasmEdge_Value *) -> WasmEdge_Result {
      return WasmEdge_Result_Success;
    };
    WasmEdge_ModuleInstanceContext *Host =
        WasmEdge_ModuleInstanceCreateWithData(HostName, Peer, Finalize);
    const WasmEdge_ValType Types[2] = {WasmEdge_ValTypeGenI32(),
                                       WasmEdge_ValTypeGenI32()};
    WasmEdge_FunctionTypeContext *FType =
        WasmEdge_FunctionTypeCreate(Types, 2, Types, 1);
    WasmEdge_ModuleInstanceAddFunction(
        Host, FuncName,
        WasmEdge_FunctionInstanceCreate(FType, Add, nullptr, 0));
    WasmEdge_FunctionTypeDelete(FType);
    EXPECT_TRUE(
        WasmEdge_ResultOK(WasmEdge_VMRegisterModuleFromImport(VMCxt, Host)));
    EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_VMRegisterModuleFromBuffer(
        VMCxt, ModuleName, ConsumerWasm.data(),
        static_cast<uint32_t>(ConsumerWasm.size()))));
    // The importer keeps the host module, so both end together.
    WasmEdge_ModuleInstanceDelete(Host);
    const WasmEdge_ModuleInstanceContext *Old =
        WasmEdge_StoreFindModule(Store, ModuleName);
    EXPECT_EQ(WasmEdge_ModuleInstanceFindFunction(Old, FuncName), nullptr);

    WasmEdge_VMDeleteRegisteredModule(VMCxt, ModuleName);
    // Only the new module exports this function.
    const WasmEdge_ModuleInstanceContext *New =
        WasmEdge_StoreFindModule(Store, ModuleName);
    EXPECT_NE(New, nullptr);
    EXPECT_NE(WasmEdge_ModuleInstanceFindFunction(New, FuncName), nullptr);
    WasmEdge_VMDeleteRegisteredModule(VMCxt, ModuleName);
    EXPECT_EQ(WasmEdge_StoreFindModule(Store, ModuleName), New);

    // Cleanup
    WasmEdge_VMDelete(Peer);
    WasmEdge_VMDelete(VMCxt);
    WasmEdge_StoreDelete(Store);
  }
}

TEST(APIUnitTest, NamedQueryRacesRelease) {
  // Test queries of a function type by name while another VM with the same
  // store deletes the module. The result is null or a type. The test does not
  // read the type, because the module can be gone then. Best-effort race.
  WasmEdge_StoreContext *Store = WasmEdge_StoreCreate();
  WasmEdge_VMContext *Reader = WasmEdge_VMCreate(nullptr, Store);
  WasmEdge_VMContext *Owner = WasmEdge_VMCreate(nullptr, Store);
  const WasmEdge_String ModName = WasmEdge_StringWrap("m", 1);
  const WasmEdge_String FuncName = WasmEdge_StringWrap("add_func", 8);
  const auto Register = [&] {
    return WasmEdge_ResultOK(WasmEdge_VMRegisterModuleFromBuffer(
        Owner, ModName, Provider1Wasm.data(),
        static_cast<uint32_t>(Provider1Wasm.size())));
  };
  const auto Query = [&] {
    return WasmEdge_VMGetFunctionTypeRegistered(Reader, ModName, FuncName) !=
           nullptr;
  };

  EXPECT_FALSE(Query());
  std::atomic<bool> Started{false};
  std::atomic<bool> Stop{false};
  std::thread Thread([&] {
    while (!Stop) {
      static_cast<void>(Query());
      Started = true;
    }
  });
  while (!Started) {
    std::this_thread::yield();
  }
  for (int Round = 0; Round < 500; ++Round) {
    EXPECT_TRUE(Register());
    WasmEdge_VMDeleteRegisteredModule(Owner, ModName);
  }
  Stop = true;
  Thread.join();

  EXPECT_FALSE(Query());
  EXPECT_TRUE(Register());
  EXPECT_TRUE(Query());
  WasmEdge_VMDelete(Owner);
  EXPECT_FALSE(Query());
  WasmEdge_VMDelete(Reader);
  WasmEdge_StoreDelete(Store);
}

TEST(APIUnitTest, TypedHostContainerIsRefused) {
  // Test that a host table and a host global take no reference of a defined
  // type, because its index needs a module. The same calls take the abstract
  // type.
  const WasmEdge_Value Null = WasmEdge_ValueGenFuncRef(nullptr);
  for (const bool Typed : {true, false}) {
    WasmEdge_ValType Type = WasmEdge_ValTypeGenFuncRef();
    if (Typed) {
      Type.Data[3] = WasmEdge_TypeCode_TypeIndex;
    }
    WasmEdge_LimitContext *Limit = WasmEdge_LimitCreate(1, false);
    WasmEdge_TableTypeContext *TabType = WasmEdge_TableTypeCreate(Type, Limit);
    WasmEdge_GlobalTypeContext *GlobType =
        WasmEdge_GlobalTypeCreate(Type, WasmEdge_Mutability_Var);
    WasmEdge_TableInstanceContext *const Tables[] = {
        WasmEdge_TableInstanceCreateWithInit(TabType, Null),
        WasmEdge_TableInstanceCreateWithInitAndSizeLimit(TabType, Null, 2)};
    for (auto *Tab : Tables) {
      EXPECT_EQ(Tab == nullptr, Typed);
      WasmEdge_TableInstanceDelete(Tab);
    }
    WasmEdge_GlobalInstanceContext *Glob =
        WasmEdge_GlobalInstanceCreate(GlobType, Null);
    EXPECT_EQ(Glob == nullptr, Typed);
    WasmEdge_GlobalInstanceDelete(Glob);
    WasmEdge_GlobalTypeDelete(GlobType);
    WasmEdge_TableTypeDelete(TabType);
    WasmEdge_LimitDelete(Limit);
  }
}

/// Call each function that gives a new table, global, memory, function, module,
/// or executor, and check whether all of them fail.
[[maybe_unused]] void createEachInstance(bool Fails) {
  const auto Check = [Fails](const char *Name, auto *Cxt, auto &&Delete) {
    EXPECT_EQ(Cxt == nullptr, Fails) << Name;
    Delete(Cxt);
  };
  WasmEdge_LimitContext *Limit = WasmEdge_LimitCreate(1, false);
  WasmEdge_TableTypeContext *TabType =
      WasmEdge_TableTypeCreate(WasmEdge_ValTypeGenFuncRef(), Limit);
  WasmEdge_MemoryTypeContext *MemType = WasmEdge_MemoryTypeCreate(Limit);
  WasmEdge_GlobalTypeContext *GlobType = WasmEdge_GlobalTypeCreate(
      WasmEdge_ValTypeGenI32(), WasmEdge_Mutability_Const);
  WasmEdge_FunctionTypeContext *FuncType =
      WasmEdge_FunctionTypeCreate(nullptr, 0, nullptr, 0);
  const WasmEdge_Value Null = WasmEdge_ValueGenFuncRef(nullptr);
  const WasmEdge_String Name = WasmEdge_StringWrap("m", 1);
  const WasmEdge_HostFunc_t HostFunc =
      [](void *, const WasmEdge_CallingFrameContext *, const WasmEdge_Value *,
         WasmEdge_Value *) { return WasmEdge_Result_Success; };
  const WasmEdge_WrapFunc_t WrapFunc =
      [](void *, void *, const WasmEdge_CallingFrameContext *,
         const WasmEdge_Value *, const uint32_t, WasmEdge_Value *,
         const uint32_t) { return WasmEdge_Result_Success; };

  Check("ExecutorCreate", WasmEdge_ExecutorCreate(nullptr, nullptr),
        WasmEdge_ExecutorDelete);
  Check("VMCreate", WasmEdge_VMCreate(nullptr, nullptr), WasmEdge_VMDelete);
  Check("ModuleInstanceCreate", WasmEdge_ModuleInstanceCreate(Name),
        WasmEdge_ModuleInstanceDelete);
  int Finalized = 0;
  Check("ModuleInstanceCreateWithData",
        WasmEdge_ModuleInstanceCreateWithData(
            Name, &Finalized, [](void *Data) { ++*static_cast<int *>(Data); }),
        WasmEdge_ModuleInstanceDelete);
  EXPECT_EQ(Finalized, Fails ? 0 : 1);
  Check("ModuleInstanceCreateWASI",
        WasmEdge_ModuleInstanceCreateWASI(nullptr, 0, nullptr, 0, nullptr, 0),
        WasmEdge_ModuleInstanceDelete);
  Check("ModuleInstanceCreateWASIWithFds",
        WasmEdge_ModuleInstanceCreateWASIWithFds(nullptr, 0, nullptr, 0,
                                                 nullptr, 0, 0, 1, 2),
        WasmEdge_ModuleInstanceDelete);
  Check("FunctionInstanceCreate",
        WasmEdge_FunctionInstanceCreate(FuncType, HostFunc, nullptr, 0),
        WasmEdge_FunctionInstanceDelete);
  Check("FunctionInstanceCreateBinding",
        WasmEdge_FunctionInstanceCreateBinding(FuncType, WrapFunc, nullptr,
                                               nullptr, 0),
        WasmEdge_FunctionInstanceDelete);
  Check("TableInstanceCreate", WasmEdge_TableInstanceCreate(TabType),
        WasmEdge_TableInstanceDelete);
  Check("TableInstanceCreateWithInit",
        WasmEdge_TableInstanceCreateWithInit(TabType, Null),
        WasmEdge_TableInstanceDelete);
  Check("TableInstanceCreateWithSizeLimit",
        WasmEdge_TableInstanceCreateWithSizeLimit(TabType, 2),
        WasmEdge_TableInstanceDelete);
  Check("TableInstanceCreateWithInitAndSizeLimit",
        WasmEdge_TableInstanceCreateWithInitAndSizeLimit(TabType, Null, 2),
        WasmEdge_TableInstanceDelete);
  Check("MemoryInstanceCreate", WasmEdge_MemoryInstanceCreate(MemType),
        WasmEdge_MemoryInstanceDelete);
  Check("MemoryInstanceCreateWithPageLimit",
        WasmEdge_MemoryInstanceCreateWithPageLimit(MemType, 2),
        WasmEdge_MemoryInstanceDelete);
  Check("GlobalInstanceCreate",
        WasmEdge_GlobalInstanceCreate(GlobType, WasmEdge_ValueGenI32(1)),
        WasmEdge_GlobalInstanceDelete);

  WasmEdge_PluginLoadWithDefaultPaths();
  const WasmEdge_PluginContext *Plugin =
      WasmEdge_PluginFind(WasmEdge_StringWrap("wasi_logging", 12));
  ASSERT_NE(Plugin, nullptr);
  Check("PluginCreateModule",
        WasmEdge_PluginCreateModule(
            Plugin, WasmEdge_StringWrap("wasi:logging/logging", 20)),
        WasmEdge_ModuleInstanceDelete);

  // An engine of the WebAssembly C API has an executor, and the other instances
  // need an engine.
  Check("wasm_engine_new", wasm_engine_new(), wasm_engine_delete);
  Check("wasm_engine_new_with_config",
        wasm_engine_new_with_config(wasm_config_new()), wasm_engine_delete);

  WasmEdge_FunctionTypeDelete(FuncType);
  WasmEdge_GlobalTypeDelete(GlobType);
  WasmEdge_MemoryTypeDelete(MemType);
  WasmEdge_TableTypeDelete(TabType);
  WasmEdge_LimitDelete(Limit);
}

TEST(APIUnitTest, NullHandleGivesError) {
  // Test the functions of a handle that a failed launch did not give.
  WasmEdge_Value Val = WasmEdge_ValueGenI32(3);
  const WasmEdge_Result Res = WasmEdge_AsyncGet(nullptr, &Val, 1);
  EXPECT_FALSE(WasmEdge_ResultOK(Res));
  EXPECT_EQ(WasmEdge_ResultGetCode(Res), WasmEdge_ErrCode_WrongVMWorkflow);
  EXPECT_EQ(WasmEdge_ValueGetI32(Val), 3);
  EXPECT_FALSE(WasmEdge_ResultOK(WasmEdge_AsyncGet(nullptr, nullptr, 0)));
  WasmEdge_AsyncDelete(nullptr);
}

TEST(APIUnitTest, HandleReadsRepeat) {
  // Test the results of an async call.
  //
  //   1.  Each read gives the same reference, also a partial one, and also
  //   after
  //       the deletion of the VM.
  //   2.  The handle is deleted before a read.
  //   3.  Each allocation of the launch fails. The launch gives no handle, or
  //       one with the error.

  // (module
  //   (type $s (struct (field i32)))
  //   (func (export "make") (param i32) (result anyref i32)
  //     (struct.new $s (local.get 0))
  //     (local.get 0)))
  std::array<WasmEdge::Byte, 48> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0b, 0x02, 0x5f,
      0x01, 0x7f, 0x00, 0x60, 0x01, 0x7f, 0x02, 0x6e, 0x7f, 0x03, 0x02, 0x01,
      0x01, 0x07, 0x08, 0x01, 0x04, 0x6d, 0x61, 0x6b, 0x65, 0x00, 0x00, 0x0a,
      0x0b, 0x01, 0x09, 0x00, 0x20, 0x00, 0xfb, 0x00, 0x00, 0x20, 0x00, 0x0b};
  WasmEdge_VMContext *VM = WasmEdge_VMCreate(nullptr, nullptr);
  ASSERT_TRUE(WasmEdge_ResultOK(WasmEdge_VMLoadWasmFromBytes(
      VM,
      WasmEdge_BytesWrap(Wasm.data(), static_cast<uint32_t>(Wasm.size())))));
  ASSERT_TRUE(WasmEdge_ResultOK(WasmEdge_VMValidate(VM)));
  ASSERT_TRUE(WasmEdge_ResultOK(WasmEdge_VMInstantiate(VM)));
  const WasmEdge_String Name = WasmEdge_StringWrap("make", 4);
  const WasmEdge_Value Param = WasmEdge_ValueGenI32(5);

  // 2.
  WasmEdge_Async *const Unread = WasmEdge_VMAsyncExecute(VM, Name, &Param, 1);
  ASSERT_NE(Unread, nullptr);
  WasmEdge_AsyncWait(Unread);
  WasmEdge_AsyncDelete(Unread);

  // 3.
  // On Windows, the library does not use the `operator new` of this binary.
#if WASMEDGE_TEST_HAS_ALLOC_FAIL && !WASMEDGE_OS_WINDOWS
  bool Failed = true;
  for (int64_t I = 0; Failed && I < 100; ++I) {
    SCOPED_TRACE(I);
    WasmEdge::AllocFail::Allowed = I;
    WasmEdge_Async *const Call = WasmEdge_VMAsyncExecute(VM, Name, &Param, 1);
    Failed = WasmEdge::AllocFail::Allowed < 0;
    WasmEdge::AllocFail::Allowed = -1;
    if (I == 0) {
      EXPECT_EQ(Call, nullptr);
    }
    if (Call != nullptr) {
      const WasmEdge_Result Res = WasmEdge_AsyncGet(Call, nullptr, 0);
      EXPECT_EQ(WasmEdge_ResultOK(Res), !Failed);
      if (Failed) {
        EXPECT_EQ(WasmEdge_ResultGetCode(Res),
                  WasmEdge_ErrCode_AllocationFailed);
      }
    }
    WasmEdge_AsyncDelete(Call);
  }
  EXPECT_FALSE(Failed);
#endif

  // 1.
  WasmEdge_Async *Call = WasmEdge_VMAsyncExecute(VM, Name, &Param, 1);
  ASSERT_NE(Call, nullptr);
  WasmEdge_Value First[2] = {WasmEdge_ValueGenI32(0), WasmEdge_ValueGenI32(0)};
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_AsyncGet(Call, First, 1)));
  EXPECT_FALSE(WasmEdge_ValueIsNullRef(First[0]));
  EXPECT_EQ(WasmEdge_ValueGetI32(First[1]), 0);
  WasmEdge_VMDelete(VM);
  for (int I = 0; I < 2; ++I) {
    EXPECT_EQ(WasmEdge_AsyncGetReturnsLength(Call), 2U);
    WasmEdge_Value Vals[2] = {WasmEdge_ValueGenI32(0), WasmEdge_ValueGenI32(0)};
    EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_AsyncGet(Call, Vals, 2)));
    EXPECT_TRUE(WasmEdge_ValTypeIsEqual(Vals[0].Type, First[0].Type));
    EXPECT_EQ(getRefWord(Vals[0]), getRefWord(First[0]));
    EXPECT_EQ(WasmEdge_ValueGetI32(Vals[1]), 5);
  }
  WasmEdge_AsyncDelete(Call);
}

TEST(APIUnitTest, UnsupportedDelete) {
  // Test the calls that would wait for the calling thread. They do nothing, and
  // the context stays valid. A debug build asserts.
  //
  //   1.  The reset or the deletion of a VM in a host function that it runs.
  //   2.  The deletion of an executor in a host function that it runs.
  //   3.  The same calls in the finalizer of a module instance.
  struct Contexts {
    WasmEdge_VMContext *VM = WasmEdge_VMCreate(nullptr, nullptr);
    WasmEdge_ExecutorContext *Ex = WasmEdge_ExecutorCreate(nullptr, nullptr);
    void (*Call)(Contexts &) = nullptr;
    uint32_t Runs = 0;
  };
  const auto Run = [](void (*Call)(Contexts &), bool InFinalizer, bool OnVM) {
    const WasmEdge_String HostName = WasmEdge_StringWrap("host", 4);
    const WasmEdge_String FuncName = WasmEdge_StringWrap("run", 3);
    Contexts Cxts;
    Cxts.Call = Call;
    WasmEdge_FunctionTypeContext *const Type =
        WasmEdge_FunctionTypeCreate(nullptr, 0, nullptr, 0);
    WasmEdge_FunctionInstanceContext *const Func =
        WasmEdge_FunctionInstanceCreate(
            Type,
            [](void *Data, const WasmEdge_CallingFrameContext *,
               const WasmEdge_Value *, WasmEdge_Value *) {
              auto &On = *static_cast<Contexts *>(Data);
              On.Call(On);
              ++On.Runs;
              return WasmEdge_Result_Success;
            },
            &Cxts, 0);
    WasmEdge_FunctionTypeDelete(Type);
    WasmEdge_ModuleInstanceContext *const Host =
        WasmEdge_ModuleInstanceCreate(HostName);
    WasmEdge_ModuleInstanceAddFunction(Host, FuncName, Func);
    const auto Invoke = [&]() {
      return WasmEdge_ResultOK(
          OnVM
              ? WasmEdge_VMExecuteRegistered(Cxts.VM, HostName, FuncName,
                                             nullptr, 0, nullptr, 0)
              : WasmEdge_ExecutorInvoke(Cxts.Ex, Func, nullptr, 0, nullptr, 0));
    };
    EXPECT_TRUE(
        WasmEdge_ResultOK(WasmEdge_VMRegisterModuleFromImport(Cxts.VM, Host)));
    if (InFinalizer) {
      WasmEdge_ModuleInstanceDelete(WasmEdge_ModuleInstanceCreateWithData(
          FuncName, &Cxts, [](void *Data) {
            auto &On = *static_cast<Contexts *>(Data);
            On.Call(On);
          }));
      Cxts.Call = [](Contexts &) {};
    }
    EXPECT_TRUE(Invoke());
    Cxts.Call = [](Contexts &) {};
    EXPECT_TRUE(Invoke());
    EXPECT_EQ(Cxts.Runs, 2U);
    WasmEdge_VMDelete(Cxts.VM);
    WasmEdge_ExecutorDelete(Cxts.Ex);
    WasmEdge_ModuleInstanceDelete(Host);
  };
  const auto Expect = [&]([[maybe_unused]] void (*Call)(Contexts &),
                          [[maybe_unused]] bool InFinalizer,
                          [[maybe_unused]] bool OnVM) {
#ifdef NDEBUG
    Run(Call, InFinalizer, OnVM);
#elif !WASMEDGE_OS_WINDOWS
    const auto Res = WasmEdge::Subprocess::runChild(
        [&] {
          Run(Call, InFinalizer, OnVM);
          return 0;
        },
        std::chrono::seconds(60));
    EXPECT_FALSE(Res.TimedOut);
    EXPECT_EQ(Res.ExitCode, -SIGABRT) << Res.Output;
    const std::string_view Message = "cannot wait for the async calls";
    EXPECT_NE(Res.Output.find(Message), std::string::npos) << Res.Output;
#else
    static_cast<void>(Run);
#endif
  };
  const auto Cleanup = [](Contexts &On) { WasmEdge_VMCleanup(On.VM); };
  const auto DeleteVM = [](Contexts &On) { WasmEdge_VMDelete(On.VM); };
  const auto DeleteEx = [](Contexts &On) { WasmEdge_ExecutorDelete(On.Ex); };

  // 1.
  Expect(Cleanup, false, true);
  Expect(DeleteVM, false, true);

  // 2.
  Expect(DeleteEx, false, false);

  // 3.
  Expect(Cleanup, true, true);
  Expect(DeleteVM, true, true);
  Expect(DeleteEx, true, false);
}

TEST(APIUnitTest, HeapFailureGivesNull) {
  // Test the calls that need the reference heap when it cannot be created.
#if WASMEDGE_OS_LINUX
  if (!WasmEdge::Subprocess::hasAddressSpaceLimit()) {
    GTEST_SKIP() << "the address space limit does not work here";
  }
  // No heap mode fits.
  WasmEdge::Subprocess::ChildLimits Limits;
  Limits.AddressSpace = 64 << 10;
  const auto Res = WasmEdge::Subprocess::runChild(
      [] {
        int Host = 0;
        EXPECT_TRUE(WasmEdge_ValueIsNullRef(WasmEdge_ValueGenExternRef(&Host)));
        createEachInstance(true);

        EXPECT_TRUE(WasmEdge::Subprocess::raiseLimit(RLIMIT_AS));
        const WasmEdge_Value Val = WasmEdge_ValueGenExternRef(&Host);
        EXPECT_FALSE(WasmEdge_ValueIsNullRef(Val));
        EXPECT_EQ(WasmEdge_ValueGetExternRef(Val), &Host);
        createEachInstance(false);
        return 0;
      },
      std::chrono::seconds(60), Limits);
  EXPECT_FALSE(Res.TimedOut);
  EXPECT_EQ(Res.ExitCode, 0) << Res.Output;
#else
  GTEST_SKIP() << "the address space limit needs Linux";
#endif
}

TEST(APIUnitTest, TableGrowGivesItsError) {
  // Test a table grow whose buffer cannot be allocated. It fails with
  // AllocationFailed, and the size stays.
#if WASMEDGE_OS_LINUX
  if (!WasmEdge::Subprocess::hasAddressSpaceLimit()) {
    GTEST_SKIP() << "the address space limit does not work here";
  }
  WasmEdge::Subprocess::ChildLimits Limits;
  Limits.AddressSpace = 256 << 20;
  const auto Res = WasmEdge::Subprocess::runChild(
      [] {
        WasmEdge_LimitContext *Lim = WasmEdge_LimitCreate(1, false);
        WasmEdge_TableTypeContext *Type =
            WasmEdge_TableTypeCreate(WasmEdge_ValTypeGenExternRef(), Lim);
        WasmEdge_TableInstanceContext *Tab = WasmEdge_TableInstanceCreate(Type);
        EXPECT_NE(Tab, nullptr);
        EXPECT_EQ(WasmEdge_ResultGetCode(
                      WasmEdge_TableInstanceGrow(Tab, UINT64_C(1) << 30)),
                  WasmEdge_ErrCode_AllocationFailed);
        EXPECT_EQ(WasmEdge_TableInstanceGetSize(Tab), 1U);
        WasmEdge_TableInstanceDelete(Tab);
        WasmEdge_TableTypeDelete(Type);
        WasmEdge_LimitDelete(Lim);
        return 0;
      },
      std::chrono::seconds(60), Limits);
  EXPECT_FALSE(Res.TimedOut);
  EXPECT_EQ(Res.ExitCode, 0) << Res.Output;
#else
  GTEST_SKIP() << "the address space limit needs Linux";
#endif
}

#if !WASMEDGE_OS_WINDOWS
/// Exit code of a child whose limit does not stop a thread start.
constexpr int kNoLimit = 77;

/// Run `Body` in a child that cannot start a thread. Returns false if the host
/// has no such limit.
bool runUnderThreadLimit(const std::function<int()> &Body) {
  WasmEdge::Subprocess::ChildLimits Limits;
  Limits.Threads = 1;
  const auto Res = WasmEdge::Subprocess::runChild(
      [&Body] {
        try {
          std::thread([] {}).join();
        } catch (const std::system_error &) {
          return Body();
        }
        return kNoLimit;
      },
      60s, Limits);
  if (Res.ExitCode == kNoLimit) {
    return false;
  }
  EXPECT_FALSE(Res.TimedOut);
  EXPECT_EQ(Res.ExitCode, 0) << Res.Output;
  return true;
}

void expectCode(WasmEdge_Result Res, WasmEdge_ErrCode Code) {
  EXPECT_EQ(WasmEdge_ResultGetCode(Res), static_cast<uint32_t>(Code));
}
#endif

TEST(APIUnitTest, StartCollectorIsFirstCall) {
  // Test a start of the collector before any other call of the runtime.
  //
  //   1.  It succeeds, and a second call too.
  //   2.  After the exit began, it fails.
#if !WASMEDGE_OS_WINDOWS
  const auto Res = WasmEdge::Subprocess::runChild(
      [] {
        // It exists before the runtime, so it ends after the shutdown.
        static const struct AtEnd {
          ~AtEnd() {
            if (WasmEdge_ResultGetCode(WasmEdge_RuntimeStartCollector()) !=
                WasmEdge_ErrCode_RuntimeInitFailed) {
              _exit(3);
            }
          }
        } Last;
        EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_RuntimeStartCollector()));
        EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_RuntimeStartCollector()));
        return 0;
      },
      60s);
  EXPECT_FALSE(Res.TimedOut);
  EXPECT_EQ(Res.ExitCode, 0) << Res.Output;
#else
  GTEST_SKIP() << "the child process needs a POSIX host";
#endif
}

TEST(APIUnitTest, StartCollectorAfterTypes) {
  // Test a start of the collector that fails, after the registration of a type
  // and the first use of the heap.
  //
  //   1.  The type and the heap are still valid.
  //   2.  A start succeeds when the limit is gone.
#if !WASMEDGE_OS_WINDOWS
  const bool HasLimit = runUnderThreadLimit([] {
    auto *Type = WasmEdge_FunctionTypeCreate(nullptr, 0, nullptr, 0);
    int Calls = 0;
    auto *Func = WasmEdge_FunctionInstanceCreate(
        Type,
        [](void *Data, const WasmEdge_CallingFrameContext *,
           const WasmEdge_Value *, WasmEdge_Value *) {
          ++*static_cast<int *>(Data);
          return WasmEdge_Result_Success;
        },
        &Calls, 0);
    EXPECT_NE(Func, nullptr);
    int Host = 0;
    const WasmEdge_Value Ref = WasmEdge_ValueGenExternRef(&Host);
    EXPECT_FALSE(WasmEdge_ValueIsNullRef(Ref));

    expectCode(WasmEdge_RuntimeStartCollector(),
               WasmEdge_ErrCode_RuntimeInitFailed);
    EXPECT_EQ(WasmEdge_ValueGetExternRef(Ref), &Host);
    auto *Exec = WasmEdge_ExecutorCreate(nullptr, nullptr);
    expectCode(WasmEdge_ExecutorInvoke(Exec, Func, nullptr, 0, nullptr, 0),
               WasmEdge_ErrCode_Success);
    EXPECT_EQ(Calls, 1);

    EXPECT_TRUE(WasmEdge::Subprocess::raiseLimit(RLIMIT_NPROC));
    expectCode(WasmEdge_RuntimeStartCollector(), WasmEdge_ErrCode_Success);
    WasmEdge_ExecutorDelete(Exec);
    WasmEdge_FunctionInstanceDelete(Func);
    WasmEdge_FunctionTypeDelete(Type);
    return 0;
  });
  if (!HasLimit) {
    GTEST_SKIP() << "this host or user has no thread limit for a process";
  }
#else
  GTEST_SKIP() << "the child process needs a POSIX host";
#endif
}

#if !WASMEDGE_OS_WINDOWS
/// Start the collector from a host function of a VM, which holds the lock of
/// the VM. Returns the code that the host function gets.
uint32_t startCollectorInCallback() {
  auto *VM = WasmEdge_VMCreate(nullptr, nullptr);
  const auto HostName = WasmEdge_StringCreateByCString("host");
  const auto FuncName = WasmEdge_StringCreateByCString("func");
  auto *Type = WasmEdge_FunctionTypeCreate(nullptr, 0, nullptr, 0);
  auto *Host = WasmEdge_ModuleInstanceCreate(HostName);
  uint32_t Code = UINT32_MAX;
  WasmEdge_ModuleInstanceAddFunction(
      Host, FuncName,
      WasmEdge_FunctionInstanceCreate(
          Type,
          [](void *Data, const WasmEdge_CallingFrameContext *,
             const WasmEdge_Value *, WasmEdge_Value *) {
            EXPECT_TRUE(WasmEdge::Subprocess::raiseLimit(RLIMIT_NPROC));
            *static_cast<uint32_t *>(Data) =
                WasmEdge_ResultGetCode(WasmEdge_RuntimeStartCollector());
            return WasmEdge_Result_Success;
          },
          &Code, 0));
  expectCode(WasmEdge_VMRegisterModuleFromImport(VM, Host),
             WasmEdge_ErrCode_Success);
  expectCode(WasmEdge_VMExecuteRegistered(VM, HostName, FuncName, nullptr, 0,
                                          nullptr, 0),
             WasmEdge_ErrCode_Success);
  WasmEdge_VMDelete(VM);
  WasmEdge_ModuleInstanceDelete(Host);
  WasmEdge_FunctionTypeDelete(Type);
  WasmEdge_StringDelete(HostName);
  WasmEdge_StringDelete(FuncName);
  return Code;
}
#endif

TEST(APIUnitTest, StartCollectorInCallback) {
  // Test a start of the collector from a host function of a VM.
  //
  //   1.  With threads, it succeeds.
  //   2.  With no threads, it fails, also after the limit is gone. The thread
  //       start of the VM call failed because of the limit.
#if !WASMEDGE_OS_WINDOWS
  const auto Res = WasmEdge::Subprocess::runChild(
      [] {
        expectCode(WasmEdge_RuntimeStartCollector(), WasmEdge_ErrCode_Success);
        EXPECT_EQ(startCollectorInCallback(),
                  static_cast<uint32_t>(WasmEdge_ErrCode_Success));
        return 0;
      },
      60s);
  EXPECT_FALSE(Res.TimedOut);
  EXPECT_EQ(Res.ExitCode, 0) << Res.Output;

  const bool HasLimit = runUnderThreadLimit([] {
    EXPECT_EQ(startCollectorInCallback(),
              static_cast<uint32_t>(WasmEdge_ErrCode_WrongVMWorkflow));
    expectCode(WasmEdge_RuntimeStartCollector(), WasmEdge_ErrCode_Success);
    return 0;
  });
  if (!HasLimit) {
    GTEST_SKIP() << "this host or user has no thread limit for a process";
  }
#else
  GTEST_SKIP() << "the child process needs a POSIX host";
#endif
}

TEST(APIUnitTest, DriverTool) {
  const char *ToolArgs[] = {"wasmedge", "--version"};
  EXPECT_EQ(WasmEdge_Driver_Tool(2, ToolArgs), EXIT_SUCCESS);
}

} // namespace

GTEST_API_ int main(int argc, char **argv) {
  WasmEdge_LogSetErrorLevel();
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
