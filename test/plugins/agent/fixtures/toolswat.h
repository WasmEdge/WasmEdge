// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include <string_view>

namespace WasmEdge {
namespace Agent {
namespace AgentTest {

constexpr std::string_view ToolsWat = R"wat(
;; The fixture tools of AgentToolsTest: the core module of tools.wit.
;;
;; The memory map, with the Canonical ABI layouts of the values:
;;   16..85     string constants
;;   1024       return area of an export (32 bytes)
;;   1088       return area of resolve-addresses and get-directories
;;   1120       result<option<ip-address>, error-code>: case u8 at 0, the
;;              option case or the error-code at 2; also the results of open-at
;;              (payload at 4) and write (payload at 8)
;;   2048       digits of a number, written from 2112 down
;;   4096       error-code names, 32 bytes each: the length, then the text;
;;              21 of wasi:sockets, then 37 of wasi:filesystem from 4768
;;   8192       the heap of cabi_realloc
(module
  (import "wasi:sockets/instance-network@0.2.12" "instance-network"
    (func $instance-network (result i32)))
  (import "wasi:sockets/network@0.2.12" "[resource-drop]network"
    (func $network-drop (param i32)))
  (import "wasi:sockets/ip-name-lookup@0.2.12" "resolve-addresses"
    (func $resolve (param i32 i32 i32 i32)))
  (import "wasi:sockets/ip-name-lookup@0.2.12"
    "[method]resolve-address-stream.resolve-next-address"
    (func $resolve-next (param i32 i32)))
  (import "wasi:sockets/ip-name-lookup@0.2.12"
    "[resource-drop]resolve-address-stream"
    (func $resolve-drop (param i32)))
  (import "wasi:filesystem/types@0.2.12" "[resource-drop]descriptor"
    (func $descriptor-drop (param i32)))
  (import "wasi:filesystem/types@0.2.12" "[method]descriptor.open-at"
    (func $open-at (param i32 i32 i32 i32 i32 i32 i32)))
  (import "wasi:filesystem/types@0.2.12" "[method]descriptor.write"
    (func $write (param i32 i32 i32 i64 i32)))
  (import "wasi:filesystem/preopens@0.2.12" "get-directories"
    (func $get-directories (param i32)))
  (import "wasi:clocks/monotonic-clock@0.2.12" "subscribe-duration"
    (func $subscribe-duration (param i64) (result i32)))
  (import "wasi:io/poll@0.2.12" "[method]pollable.block"
    (func $pollable-block (param i32)))
  (import "wasi:io/poll@0.2.12" "[resource-drop]pollable"
    (func $pollable-drop (param i32)))

  (memory (export "memory") 1)
  (global $heap (mut i32) (i32.const 8192))

  (data (i32.const 16) "kit")
  (data (i32.const 24) "more")
  (data (i32.const 32) "found")
  (data (i32.const 48) " below absolute zero")
  (data (i32.const 72) "placed")
  (data (i32.const 80) "saved")

  (data (i32.const 4096) "\07unknown")
  (data (i32.const 4128) "\0daccess-denied")
  (data (i32.const 4160) "\0dnot-supported")
  (data (i32.const 4192) "\10invalid-argument")
  (data (i32.const 4224) "\0dout-of-memory")
  (data (i32.const 4256) "\07timeout")
  (data (i32.const 4288) "\14concurrency-conflict")
  (data (i32.const 4320) "\0fnot-in-progress")
  (data (i32.const 4352) "\0bwould-block")
  (data (i32.const 4384) "\0dinvalid-state")
  (data (i32.const 4416) "\10new-socket-limit")
  (data (i32.const 4448) "\14address-not-bindable")
  (data (i32.const 4480) "\0eaddress-in-use")
  (data (i32.const 4512) "\12remote-unreachable")
  (data (i32.const 4544) "\12connection-refused")
  (data (i32.const 4576) "\10connection-reset")
  (data (i32.const 4608) "\12connection-aborted")
  (data (i32.const 4640) "\12datagram-too-large")
  (data (i32.const 4672) "\11name-unresolvable")
  (data (i32.const 4704) "\1atemporary-resolver-failure")
  (data (i32.const 4736) "\1apermanent-resolver-failure")

  (data (i32.const 4768) "\06access")
  (data (i32.const 4800) "\0bwould-block")
  (data (i32.const 4832) "\07already")
  (data (i32.const 4864) "\0ebad-descriptor")
  (data (i32.const 4896) "\04busy")
  (data (i32.const 4928) "\08deadlock")
  (data (i32.const 4960) "\05quota")
  (data (i32.const 4992) "\05exist")
  (data (i32.const 5024) "\0efile-too-large")
  (data (i32.const 5056) "\15illegal-byte-sequence")
  (data (i32.const 5088) "\0bin-progress")
  (data (i32.const 5120) "\0binterrupted")
  (data (i32.const 5152) "\07invalid")
  (data (i32.const 5184) "\02io")
  (data (i32.const 5216) "\0cis-directory")
  (data (i32.const 5248) "\04loop")
  (data (i32.const 5280) "\0etoo-many-links")
  (data (i32.const 5312) "\0cmessage-size")
  (data (i32.const 5344) "\0dname-too-long")
  (data (i32.const 5376) "\09no-device")
  (data (i32.const 5408) "\08no-entry")
  (data (i32.const 5440) "\07no-lock")
  (data (i32.const 5472) "\13insufficient-memory")
  (data (i32.const 5504) "\12insufficient-space")
  (data (i32.const 5536) "\0dnot-directory")
  (data (i32.const 5568) "\09not-empty")
  (data (i32.const 5600) "\0fnot-recoverable")
  (data (i32.const 5632) "\0bunsupported")
  (data (i32.const 5664) "\06no-tty")
  (data (i32.const 5696) "\0eno-such-device")
  (data (i32.const 5728) "\08overflow")
  (data (i32.const 5760) "\0dnot-permitted")
  (data (i32.const 5792) "\04pipe")
  (data (i32.const 5824) "\09read-only")
  (data (i32.const 5856) "\0cinvalid-seek")
  (data (i32.const 5888) "\0etext-file-busy")
  (data (i32.const 5920) "\0ccross-device")

  ;; A bump allocator that never frees.
  (func $realloc (export "cabi_realloc")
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

  ;; The string at Ptr, Len in the return area.
  (func $text (param $ptr i32) (param $len i32) (result i32)
    (i32.store (i32.const 1024) (local.get $ptr))
    (i32.store (i32.const 1028) (local.get $len))
    (i32.const 1024))

  ;; err(name of the error-code Code) as a result<string, string>.
  (func $code-err (param $code i32) (result i32)
    (local $slot i32)
    (local.set $slot (i32.add (i32.const 4096)
      (i32.shl (local.get $code) (i32.const 5))))
    (i32.store (i32.const 1024) (i32.const 1))
    (i32.store (i32.const 1028) (i32.add (local.get $slot) (i32.const 1)))
    (i32.store (i32.const 1032) (i32.load8_u (local.get $slot)))
    (i32.const 1024))

  (func $to-kelvin (param $v f64) (param $scale i32) (result f64)
    (if (i32.eqz (local.get $scale))
      (then (return (f64.add (local.get $v) (f64.const 273.15)))))
    (if (i32.eq (local.get $scale) (i32.const 1))
      (then (return (f64.add (f64.div (f64.mul
        (f64.sub (local.get $v) (f64.const 32)) (f64.const 5)) (f64.const 9))
        (f64.const 273.15)))))
    (local.get $v))

  (func $from-kelvin (param $k f64) (param $scale i32) (result f64)
    (if (i32.eqz (local.get $scale))
      (then (return (f64.sub (local.get $k) (f64.const 273.15)))))
    (if (i32.eq (local.get $scale) (i32.const 1))
      (then (return (f64.add (f64.div (f64.mul
        (f64.sub (local.get $k) (f64.const 273.15)) (f64.const 9))
        (f64.const 5)) (f64.const 32)))))
    (local.get $k))

  ;; convert: result<convert-result, error> with its case at 0 and the
  ;; payload at 8; the error case at 8 and its string at 12.
  (func (export "test:tools/kit@0.1.0#convert")
    (param $v f64) (param $from i32) (param $to i32) (result i32)
    (local $k f64) (local $cents i64) (local $p i32) (local $len i32)
    (local $out i32)
    (local.set $k (call $to-kelvin (local.get $v) (local.get $from)))
    (if (f64.lt (local.get $k) (f64.const 0))
      (then
        (local.set $cents (i64.trunc_sat_f64_u (f64.nearest
          (f64.mul (f64.neg (local.get $k)) (f64.const 100)))))
        (local.set $p (i32.const 2112))
        (local.set $p (i32.sub (local.get $p) (i32.const 1)))
        (i32.store8 (local.get $p) (i32.wrap_i64 (i64.add (i64.const 48)
          (i64.rem_u (local.get $cents) (i64.const 10)))))
        (local.set $cents (i64.div_u (local.get $cents) (i64.const 10)))
        (local.set $p (i32.sub (local.get $p) (i32.const 1)))
        (i32.store8 (local.get $p) (i32.wrap_i64 (i64.add (i64.const 48)
          (i64.rem_u (local.get $cents) (i64.const 10)))))
        (local.set $cents (i64.div_u (local.get $cents) (i64.const 10)))
        (local.set $p (i32.sub (local.get $p) (i32.const 1)))
        (i32.store8 (local.get $p) (i32.const 46))
        (loop $digit
          (local.set $p (i32.sub (local.get $p) (i32.const 1)))
          (i32.store8 (local.get $p) (i32.wrap_i64 (i64.add (i64.const 48)
            (i64.rem_u (local.get $cents) (i64.const 10)))))
          (local.set $cents (i64.div_u (local.get $cents) (i64.const 10)))
          (br_if $digit (i64.ne (local.get $cents) (i64.const 0))))
        (local.set $len (i32.sub (i32.const 2112) (local.get $p)))
        (local.set $out (call $realloc (i32.const 0) (i32.const 0)
          (i32.const 1) (i32.add (local.get $len) (i32.const 20))))
        (memory.copy (local.get $out) (local.get $p) (local.get $len))
        (memory.copy (i32.add (local.get $out) (local.get $len))
          (i32.const 48) (i32.const 20))
        (i32.store8 (i32.const 1024) (i32.const 1))
        (i32.store8 (i32.const 1032) (i32.const 0))
        (i32.store (i32.const 1036) (local.get $out))
        (i32.store (i32.const 1040) (i32.add (local.get $len) (i32.const 20)))
        (return (i32.const 1024))))
    (i32.store8 (i32.const 1024) (i32.const 0))
    (f64.store (i32.const 1032) (f64.div (f64.nearest (f64.mul
      (call $from-kelvin (local.get $k) (local.get $to)) (f64.const 100)))
      (f64.const 100)))
    (i32.const 1024))

  ;; echo: the parameters and the result have the same layout.
  (func (export "test:tools/kit@0.1.0#echo") (param $p i32) (result i32)
    (local.get $p))

  (func (export "test:tools/kit@0.1.0#shout")
    (param $p i32) (param $l i32) (result i32)
    (local $i i32) (local $b i32)
    (block $done
      (loop $next
        (br_if $done (i32.eq (local.get $i) (local.get $l)))
        (local.set $b (i32.load8_u (i32.add (local.get $p) (local.get $i))))
        (if (i32.and (i32.ge_u (local.get $b) (i32.const 97))
              (i32.le_u (local.get $b) (i32.const 122)))
          (then (i32.store8 (i32.add (local.get $p) (local.get $i))
            (i32.sub (local.get $b) (i32.const 32)))))
        (local.set $i (i32.add (local.get $i) (i32.const 1)))
        (br $next)))
    (call $text (local.get $p) (local.get $l)))

  (func (export "test:tools/kit@0.1.0#spin")
    (loop $forever (br $forever)))

  (func (export "test:tools/kit@0.1.0#crash")
    unreachable)

  (func $big (export "test:tools/kit@0.1.0#big") (param $n i32) (result i32)
    (local $p i32) (local $i i32) (local $q i32)
    (local.set $p (call $realloc (i32.const 0) (i32.const 0) (i32.const 1)
      (i32.mul (local.get $n) (i32.const 3))))
    (block $done
      (loop $next
        (br_if $done (i32.eq (local.get $i) (local.get $n)))
        (local.set $q (i32.add (local.get $p)
          (i32.mul (local.get $i) (i32.const 3))))
        (i32.store8 (local.get $q) (i32.const 0xe2))
        (i32.store8 offset=1 (local.get $q) (i32.const 0x82))
        (i32.store8 offset=2 (local.get $q) (i32.const 0xac))
        (local.set $i (i32.add (local.get $i) (i32.const 1)))
        (br $next)))
    (call $text (local.get $p) (i32.mul (local.get $n) (i32.const 3))))

  ;; big-error: err(big(n)) as a result<string, string>, the string at 4.
  (func (export "test:tools/kit@0.1.0#big-error") (param $n i32) (result i32)
    (local $ptr i32) (local $len i32)
    (drop (call $big (local.get $n)))
    (local.set $ptr (i32.load (i32.const 1024)))
    (local.set $len (i32.load (i32.const 1028)))
    (i32.store (i32.const 1024) (i32.const 1))
    (i32.store (i32.const 1028) (local.get $ptr))
    (i32.store (i32.const 1032) (local.get $len))
    (i32.const 1024))

  (func (export "test:tools/kit@0.1.0#nap") (param $ms i64)
    (local $pollable i32)
    (local.set $pollable (call $subscribe-duration
      (i64.mul (local.get $ms) (i64.const 1000000))))
    (call $pollable-block (local.get $pollable))
    (call $pollable-drop (local.get $pollable)))

  ;; lookup: result<string, string> with its case at 0 and the string at 4.
  (func (export "test:tools/kit@0.1.0#lookup")
    (param $p i32) (param $l i32) (result i32)
    (local $net i32) (local $stream i32) (local $out i32)
    (local.set $net (call $instance-network))
    (call $resolve (local.get $net) (local.get $p) (local.get $l)
      (i32.const 1088))
    (if (i32.load8_u (i32.const 1088))
      (then
        (call $network-drop (local.get $net))
        (return (call $code-err (i32.load8_u (i32.const 1092))))))
    (local.set $stream (i32.load (i32.const 1092)))
    (call $resolve-next (local.get $stream) (i32.const 1120))
    (if (i32.load8_u (i32.const 1120))
      (then (local.set $out (call $code-err (i32.load8_u (i32.const 1122)))))
      (else
        (if (i32.load8_u (i32.const 1122))
          (then
            (i32.store (i32.const 1024) (i32.const 0))
            (i32.store (i32.const 1028) (i32.const 32))
            (i32.store (i32.const 1032) (i32.const 5))
            (local.set $out (i32.const 1024)))
          (else (local.set $out (call $code-err (i32.const 18)))))))
    (call $resolve-drop (local.get $stream))
    (call $network-drop (local.get $net))
    (local.get $out))

  ;; dirs: each list<tuple<descriptor, string>> element is 12 bytes, the
  ;; descriptor at 0 and the string at 4.
  (func (export "test:tools/kit@0.1.0#dirs") (result i32)
    (local $list i32) (local $n i32) (local $out i32) (local $i i32)
    (local $e i32)
    (call $get-directories (i32.const 1088))
    (local.set $list (i32.load (i32.const 1088)))
    (local.set $n (i32.load (i32.const 1092)))
    (local.set $out (call $realloc (i32.const 0) (i32.const 0) (i32.const 4)
      (i32.shl (local.get $n) (i32.const 3))))
    (block $done
      (loop $next
        (br_if $done (i32.eq (local.get $i) (local.get $n)))
        (local.set $e (i32.add (local.get $list)
          (i32.mul (local.get $i) (i32.const 12))))
        (call $descriptor-drop (i32.load (local.get $e)))
        (i64.store (i32.add (local.get $out)
          (i32.shl (local.get $i) (i32.const 3)))
          (i64.load offset=4 (local.get $e)))
        (local.set $i (i32.add (local.get $i) (i32.const 1)))
        (br $next)))
    (call $text (local.get $out) (local.get $n)))

  ;; save: result<string, string> with its case at 0 and the string at 4. It
  ;; opens the file with create and write, and writes the text at offset 0.
  (func (export "test:tools/kit@0.1.0#save")
    (param $p i32) (param $l i32) (param $text i32) (param $size i32)
    (result i32)
    (local $dir i32) (local $file i32) (local $out i32)
    (call $get-directories (i32.const 1088))
    (if (i32.eqz (i32.load (i32.const 1092)))
      (then unreachable))
    (local.set $dir (i32.load (i32.load (i32.const 1088))))
    (call $open-at (local.get $dir) (i32.const 0) (local.get $p) (local.get $l)
      (i32.const 1) (i32.const 2) (i32.const 1120))
    (if (i32.load8_u (i32.const 1120))
      (then (local.set $out (call $code-err (i32.add (i32.const 21)
        (i32.load8_u (i32.const 1124))))))
      (else
        (local.set $file (i32.load (i32.const 1124)))
        (call $write (local.get $file) (local.get $text) (local.get $size)
          (i64.const 0) (i32.const 1120))
        (if (i32.load8_u (i32.const 1120))
          (then (local.set $out (call $code-err (i32.add (i32.const 21)
            (i32.load8_u (i32.const 1128))))))
          (else
            (i32.store (i32.const 1024) (i32.const 0))
            (i32.store (i32.const 1028) (i32.const 80))
            (i32.store (i32.const 1032) (i32.const 5))
            (local.set $out (i32.const 1024))))
        (call $descriptor-drop (local.get $file))))
    (call $descriptor-drop (local.get $dir))
    (local.get $out))

  (func (export "test:tools/kit@0.1.0#list") (result i32)
    (call $text (i32.const 16) (i32.const 3)))

  (func (export "test:tools/kit@0.1.0#hold") (param i32))

  (func (export "test:tools/more@0.1.0#list") (result i32)
    (call $text (i32.const 24) (i32.const 4)))

  (func (export "test:tools/more@0.1.0#place") (param f64 f64) (result i32)
    (call $text (i32.const 72) (i32.const 6))))
)wat";

} // namespace AgentTest
} // namespace Agent
} // namespace WasmEdge
