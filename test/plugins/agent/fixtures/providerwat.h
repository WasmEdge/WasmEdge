// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include <string_view>

namespace WasmEdge {
namespace Agent {
namespace AgentTest {

constexpr std::string_view ProviderWat = R"wat(
;; The fixture tool provider of AgentToolsTest: one core module for both
;; lines. @VERSION@ is the version of the line, see fixtures.cpp.
;;
;; The memory map, with the Canonical ABI layouts of the values:
;;   16..96   string constants
;;   1024     two tool-defs (128 bytes each): name at 0, title at 8,
;;            description at 20, input at 28 with its json-schema text at
;;            32, output-schema at 44, annotations at 56, version at 64
;;   1280     tool-output (36 bytes): case u8 at 0, text at 4
;;   8192     the heap of cabi_realloc
(module
  (import "[export]cosmonic:agent/tools@@VERSION@" "[task-return]list"
    (func $list-return (param i32 i32 i32 i32)))
  (import "[export]cosmonic:agent/tools@@VERSION@" "[task-return]call"
    (func $call-return (param i32 i32 i32 i32 i32 i32 i32)))

  (memory (export "memory") 1)
  (global $heap (mut i32) (i32.const 8192))

  (data (i32.const 16) "provider_echo")
  (data (i32.const 32) "provider_slow")
  (data (i32.const 48) "{\22type\22:\22object\22}")
  (data (i32.const 72) "Echo the arguments.")

  ;; A bump allocator that never frees.
  (func (export "cabi_realloc")
    (param $old i32) (param $old-size i32) (param $align i32)
    (param $size i32) (result i32)
    (local $ptr i32) (local $end i32)
    (local.set $ptr (i32.and
      (i32.add (global.get $heap) (i32.sub (local.get $align) (i32.const 1)))
      (i32.sub (i32.const 0) (local.get $align))))
    (local.set $end (i32.add (local.get $ptr) (local.get $size)))
    (if (i32.gt_u (local.get $end)
          (i32.shl (memory.size) (i32.const 16)))
      (then
        (if (i32.lt_s (memory.grow (i32.add (i32.shr_u
              (i32.sub (local.get $end) (i32.shl (memory.size) (i32.const 16)))
              (i32.const 16)) (i32.const 1))) (i32.const 0))
          (then unreachable))))
    (global.set $heap (local.get $end))
    (if (local.get $old)
      (then (memory.copy (local.get $ptr) (local.get $old)
        (select (local.get $old-size) (local.get $size)
          (i32.lt_u (local.get $old-size) (local.get $size))))))
    (local.get $ptr))

  (func $streq (param $a i32) (param $al i32) (param $b i32) (param $bl i32)
    (result i32)
    (local $i i32)
    (if (i32.ne (local.get $al) (local.get $bl)) (then (return (i32.const 0))))
    (block $out
      (loop $next
        (br_if $out (i32.eq (local.get $i) (local.get $al)))
        (if (i32.ne (i32.load8_u (i32.add (local.get $a) (local.get $i)))
              (i32.load8_u (i32.add (local.get $b) (local.get $i))))
          (then (return (i32.const 0))))
        (local.set $i (i32.add (local.get $i) (i32.const 1)))
        (br $next)))
    (i32.const 1))

  ;; The tool-def at Ptr named by the string at Name, read-only: some(true).
  (func $tool-def (param $ptr i32) (param $name i32)
    (memory.fill (local.get $ptr) (i32.const 0) (i32.const 128))
    (i32.store (local.get $ptr) (local.get $name))
    (i32.store offset=4 (local.get $ptr) (i32.const 13))
    (i32.store offset=20 (local.get $ptr) (i32.const 72))
    (i32.store offset=24 (local.get $ptr) (i32.const 19))
    (i32.store offset=32 (local.get $ptr) (i32.const 48))
    (i32.store offset=36 (local.get $ptr) (i32.const 17))
    (i32.store8 offset=56 (local.get $ptr) (i32.const 1))
    (i32.store8 offset=57 (local.get $ptr) (i32.const 1)))

  ;; ok([provider_echo, provider_slow]).
  (func (export "[async-lift-stackful]cosmonic:agent/tools@@VERSION@#list")
    (call $tool-def (i32.const 1024) (i32.const 16))
    (call $tool-def (i32.const 1152) (i32.const 32))
    (call $list-return (i32.const 0) (i32.const 1024) (i32.const 2)
      (i32.const 0)))

  ;; ok(tool-response) with the argument text as its one text part.
  (func (export "[async-lift-stackful]cosmonic:agent/tools@@VERSION@#call")
    (param $id i32) (param $id-len i32) (param $name i32) (param $name-len i32)
    (param $args-case i32) (param $args i32) (param $args-len i32)
    (if (call $streq (local.get $name) (local.get $name-len) (i32.const 32)
          (i32.const 13))
      (then (loop $forever (br $forever))))
    (memory.fill (i32.const 1280) (i32.const 0) (i32.const 36))
    (i32.store (i32.const 1284) (local.get $args))
    (i32.store (i32.const 1288) (local.get $args-len))
    (call $call-return (i32.const 0) (i32.const 1280) (i32.const 1)
      (i32.const 0) (i32.const 0) (i32.const 0) (i32.const 0))))
)wat";

} // namespace AgentTest
} // namespace Agent
} // namespace WasmEdge
