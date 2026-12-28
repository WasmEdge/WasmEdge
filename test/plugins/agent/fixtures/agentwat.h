// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include <string_view>

namespace WasmEdge {
namespace Agent {
namespace AgentTest {

constexpr std::string_view AgentWat = R"wat(
;; The fixture agent of the cosmonic:agent tests: one core module for both
;; lines. @VERSION@ and the @EFFORT_...@ layout values are those of the line,
;; see fixtures.cpp.
;;
;; The memory map, with the Canonical ABI layouts of the values:
;;   16..192  string constants
;;   192..368 the tool behavior: the prefix tool: at 192, the call id at
;;            200, the case names of dispatch-error in 20-byte slots from
;;            208, their lengths at 352, and the dispatch-error case of each
;;            outcome-error case at 360
;;   368..608 more string constants
;;   1024     run-event (80 bytes): case u8 at 0, payload at 8
;;   1152     new-entry (16 bytes) of a commit
;;   1280     return area of a host call (128 bytes); for tools.call the
;;            result<tool-response, call-error>: case u8 at 0, the output
;;            list at 4, the call-error case at 4 and its own case at 8
;;   1408     event of waitable-set.wait: handle, then code
;;   1536     result<run-outcome, run-error> (108 bytes): case u8 at 0,
;;            payload at 8; the finish case is at 76, a run-error payload
;;            at 16
;;   2048     parameters of chat: model, messages, messages-done, then the
;;            chat-options at 2064, with room for both lines; tools is at
;;            2180
;;   2816     tool-def (56 bytes) of the freeform tool: input case at 28
;;   3072     return area of chat: case u8 at 0, payload at 8; a
;;            request-error is 32 bytes
;;   3136     message: user(user-message) at 4
;;   3168     result<_, string> of messages-done: ok
;;   3200     chunk (176 bytes): the chunk-delta text case at 0, string at 4;
;;            the tool-call case at 0, its arguments-delta at 32
;;   3584     result<completion, generation-error>: case u8 at 0, payload
;;            at 4; a generation-error is 28 bytes
;;   4096     entry (40 bytes): kind at 24, data at 32
;;   5000     the messages of replay and resume (24 bytes each), then their
;;            tool-result (20 bytes) at 5104, the stored strings (8 bytes
;;            each) at 5136, two assistant-parts (56 bytes each) at 5200, a
;;            user-part at 5320 and a tool-output at 5360
;;   8192     the heap of cabi_realloc
;;
;; The parameters of run: user-message at 0, run-options at 24, with run-id
;; at 24 and option<effort> at @EFFORT_OPT@.
(module
  ;; Imported only so that the link checks the shapes of the host.
  (import "cosmonic:agent/inference-types@@VERSION@" "[method]model.describe"
    (func (param i32 i32)))
  (import "cosmonic:agent/tools@@VERSION@" "list"
    (func $tools-list (param i32)))
  (import "cosmonic:agent/tools@@VERSION@" "call"
    (func $tools-call (param i32 i32 i32 i32 i32 i32 i32 i32)))
  (import "cosmonic:agent/session@@VERSION@" "current" (func (param i32)))
  (import "cosmonic:agent/session@@VERSION@" "read"
    (func $entries-get (param i64 i32 i32)))
  (import "cosmonic:agent/inference-types@@VERSION@" "[resource-drop]model"
    (func $model-drop (param i32)))
  (import "cosmonic:agent/models@@VERSION@" "open"
    (func $open (param i32 i32 i32)))
  (import "cosmonic:agent/models@@VERSION@" "describe"
    (func $describe (param i32 i32 i32)))
  (import "cosmonic:agent/chat@@VERSION@" "[async-lower]chat"
    (func $chat (param i32 i32) (result i32)))
  (import "cosmonic:agent/chat@@VERSION@" "[stream-new-0]chat"
    (func $msgs-new (result i64)))
  (import "cosmonic:agent/chat@@VERSION@"
    "[async-lower][stream-write-0]chat"
    (func $msgs-write (param i32 i32 i32) (result i32)))
  (import "cosmonic:agent/chat@@VERSION@" "[stream-drop-writable-0]chat"
    (func $msgs-drop (param i32)))
  (import "cosmonic:agent/chat@@VERSION@" "[future-new-1]chat"
    (func $done-new (result i64)))
  (import "cosmonic:agent/chat@@VERSION@"
    "[async-lower][future-write-1]chat"
    (func $done-write (param i32 i32) (result i32)))
  (import "cosmonic:agent/chat@@VERSION@" "[future-drop-writable-1]chat"
    (func $done-drop (param i32)))
  (import "cosmonic:agent/chat@@VERSION@" "[stream-read-2]chat"
    (func $chunks-read (param i32 i32 i32) (result i32)))
  (import "cosmonic:agent/chat@@VERSION@" "[stream-drop-readable-2]chat"
    (func $chunks-drop (param i32)))
  (import "cosmonic:agent/chat@@VERSION@" "[future-read-3]chat"
    (func $completion-read (param i32 i32) (result i32)))
  (import "cosmonic:agent/chat@@VERSION@" "[future-drop-readable-3]chat"
    (func $completion-drop (param i32)))
  (import "cosmonic:agent/session@@VERSION@" "commit"
    (func $commit (param i32 i32 i32 i32 i32 i32 i32 i32 i32 i32 i32 i64 i32
      i32 i32 i32)))
  (import "cosmonic:agent/session@@VERSION@" "follow"
    (func $follow (param i64 i32)))
  (import "cosmonic:agent/session@@VERSION@" "[stream-read-0]follow"
    (func $entries-read (param i32 i32 i32) (result i32)))
  (import "cosmonic:agent/session@@VERSION@" "[stream-drop-readable-0]follow"
    (func $entries-drop (param i32)))
  (import "cosmonic:agent/session@@VERSION@" "clear"
    (func $clear (param i32)))
  (import "$root" "[thread-yield]" (func $yield (result i32)))
  (import "$root" "[waitable-set-new]" (func $set-new (result i32)))
  (import "$root" "[waitable-set-wait]"
    (func $set-wait (param i32 i32) (result i32)))
  (import "$root" "[waitable-set-drop]" (func $set-drop (param i32)))
  (import "$root" "[waitable-join]" (func $join (param i32 i32)))
  (import "$root" "[subtask-drop]" (func $subtask-drop (param i32)))
  (import "[export]cosmonic:agent/run@@VERSION@" "[task-return]run"
    (func $run-return (param i32 i32 i32 i32)))
  (import "[export]cosmonic:agent/run@@VERSION@" "[stream-new-0]run"
    (func $run-events-new (result i64)))
  (import "[export]cosmonic:agent/run@@VERSION@" "[stream-write-0]run"
    (func $run-events-write (param i32 i32 i32) (result i32)))
  (import "[export]cosmonic:agent/run@@VERSION@"
    "[stream-drop-writable-0]run"
    (func $run-events-drop (param i32)))
  (import "[export]cosmonic:agent/run@@VERSION@" "[future-new-1]run"
    (func $run-outcome-new (result i64)))
  (import "[export]cosmonic:agent/run@@VERSION@" "[future-write-1]run"
    (func $run-outcome-write (param i32 i32) (result i32)))
  (import "[export]cosmonic:agent/run@@VERSION@"
    "[future-drop-writable-1]run"
    (func $run-outcome-drop (param i32)))
  (import "[export]cosmonic:agent/compact@@VERSION@" "[task-return]compact"
    (func $compact-return (param i32 i32 i32 i32)))
  (import "[export]cosmonic:agent/compact@@VERSION@" "[stream-new-0]compact"
    (func $compact-events-new (result i64)))
  (import "[export]cosmonic:agent/compact@@VERSION@"
    "[stream-drop-writable-0]compact"
    (func $compact-events-drop (param i32)))
  (import "[export]cosmonic:agent/compact@@VERSION@" "[future-new-1]compact"
    (func $compact-outcome-new (result i64)))
  (import "[export]cosmonic:agent/compact@@VERSION@"
    "[future-write-1]compact"
    (func $compact-outcome-write (param i32 i32) (result i32)))
  (import "[export]cosmonic:agent/compact@@VERSION@"
    "[future-drop-writable-1]compact"
    (func $compact-outcome-drop (param i32)))

  (memory (export "memory") 1)
  (global $heap (mut i32) (i32.const 8192))
  ;; The writable ends of the events and the outcome of the current run.
  (global $events (mut i32) (i32.const 0))
  (global $outcome (mut i32) (i32.const 0))
  ;; The number of messages at 5000 for a chat of mode 4.
  (global $count (mut i32) (i32.const 0))

  (data (i32.const 16) "fixture.run")
  (data (i32.const 32) "fixture.compact")
  (data (i32.const 48) "cleared")
  (data (i32.const 56) "ended")
  (data (i32.const 64) "unsupported")
  (data (i32.const 80) "known")
  (data (i32.const 88) "none")
  (data (i32.const 96) "default")
  (data (i32.const 104) "missing")
  (data (i32.const 112) "follow")
  (data (i32.const 120) "clear")
  (data (i32.const 128) "followclear")
  (data (i32.const 144) "effort")
  (data (i32.const 152) "describe")
  (data (i32.const 160) "nomodel")
  (data (i32.const 168) "trap")
  (data (i32.const 176) "too-large")
  (data (i32.const 188) "leak")
  (data (i32.const 192) "tool:")
  (data (i32.const 200) "c1")
  (data (i32.const 208) "unknown-tool")
  (data (i32.const 228) "invalid-arguments")
  (data (i32.const 248) "upstream")
  (data (i32.const 268) "denied")
  (data (i32.const 288) "cancelled")
  (data (i32.const 308) "timed-out")
  (data (i32.const 328) "other")
  (data (i32.const 352) "\0c\11\08\06\09\09\05")
  (data (i32.const 360) "\02\04\05\06")
  (data (i32.const 368) "wind")
  (data (i32.const 376) "wound")
  (data (i32.const 384) "freeform")
  (data (i32.const 400) "apply_patch")
  (data (i32.const 416) "incomplete")
  (data (i32.const 432) "cut")
  (data (i32.const 440) "unknown")
  (data (i32.const 448) "opened")
  (data (i32.const 456) "replay")
  (data (i32.const 464) "resume")
  (data (i32.const 472) "fixture.part")
  (data (i32.const 484) "refuse-busy")
  (data (i32.const 496) "refuse-again")
  (data (i32.const 508) "refuse-input")
  (data (i32.const 520) "refuse-later")
  (data (i32.const 532) "early-spin")
  (data (i32.const 544) "early-wait")
  (data (i32.const 556) "late-spin")
  (data (i32.const 568) "linger")
  (data (i32.const 576) "late-wait")
  (data (i32.const 588) "unwind")
  (data (i32.const 596) "after-spin")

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

  ;; The length of the first word of a text.
  (func $word (param $p i32) (param $l i32) (result i32)
    (local $i i32)
    (block $out
      (loop $next
        (br_if $out (i32.eq (local.get $i) (local.get $l)))
        (br_if $out (i32.eq (i32.load8_u (i32.add (local.get $p)
          (local.get $i))) (i32.const 32)))
        (local.set $i (i32.add (local.get $i) (i32.const 1)))
        (br $next)))
    (local.get $i))

  ;; Write text-delta(text); true when the reader dropped the events.
  (func $emit (param $p i32) (param $l i32) (result i32)
    (memory.fill (i32.const 1024) (i32.const 0) (i32.const 80))
    (i32.store (i32.const 1032) (local.get $p))
    (i32.store (i32.const 1036) (local.get $l))
    (i32.eq (i32.and (call $run-events-write (global.get $events)
      (i32.const 1024) (i32.const 1)) (i32.const 0xf)) (i32.const 1)))

  ;; Write counts with zero counters, which a driver prints as a status line.
  (func $emit-counts
    (memory.fill (i32.const 1024) (i32.const 0) (i32.const 80))
    (i32.store8 (i32.const 1024) (i32.const 3))
    (drop (call $run-events-write (global.get $events) (i32.const 1024)
      (i32.const 1))))

  ;; The outcome ok(run-outcome) with the finish case Finish.
  (func $ok (param $finish i32)
    (memory.fill (i32.const 1536) (i32.const 0) (i32.const 108))
    (i32.store8 (i32.const 1612) (local.get $finish)))

  ;; The outcome err(run-error) of case Case, with no payload yet.
  (func $err (param $case i32)
    (memory.fill (i32.const 1536) (i32.const 0) (i32.const 108))
    (i32.store8 (i32.const 1536) (i32.const 1))
    (i32.store8 (i32.const 1544) (local.get $case)))

  ;; The outcome err(run-error) of case Case with a string payload.
  (func $err-text (param $case i32) (param $p i32) (param $l i32)
    (call $err (local.get $case))
    (i32.store (i32.const 1552) (local.get $p))
    (i32.store (i32.const 1556) (local.get $l)))

  ;; err(no-model(text)) from the open-error at Ptr.
  (func $no-model (param $ptr i32)
    (if (i32.eq (i32.load8_u (local.get $ptr)) (i32.const 3))
      (then (call $err-text (i32.const 1) (i32.const 176) (i32.const 9)))
      (else (call $err-text (i32.const 1)
        (i32.load (i32.add (local.get $ptr) (i32.const 8)))
        (i32.load (i32.add (local.get $ptr) (i32.const 12)))))))

  ;; Commit one entry, with commit-id Id when IdLen is not -1.
  (func $commit-one (param $kp i32) (param $kl i32) (param $dp i32)
    (param $dl i32) (param $idp i32) (param $idl i32)
    (i32.store (i32.const 1152) (local.get $kp))
    (i32.store (i32.const 1156) (local.get $kl))
    (i32.store (i32.const 1160) (local.get $dp))
    (i32.store (i32.const 1164) (local.get $dl))
    (call $commit (i32.const 1152) (i32.const 1)
      (i32.const 0) (i32.const 0) (i32.const 0)
      (i32.const 0) (i32.const 0) (i32.const 0) (i32.const 0)
      (i32.const 0) (i32.const 0) (i64.const 0)
      (i32.ne (local.get $idl) (i32.const -1)) (local.get $idp)
      (select (i32.const 0) (local.get $idl)
        (i32.eq (local.get $idl) (i32.const -1)))
      (i32.const 1280)))

  ;; Open Alias; the handle, or -1 with the open-error at 1288.
  (func $open-model (param $p i32) (param $l i32) (result i32)
    (call $open (local.get $p) (local.get $l) (i32.const 1280))
    (if (i32.load8_u (i32.const 1280)) (then (return (i32.const -1))))
    (i32.load (i32.const 1288)))

  ;; session.follow(Start); the readable end, or 0 on an error.
  (func $follow-from (param $start i64) (result i32)
    (call $follow (local.get $start) (i32.const 1280))
    (if (i32.load8_u (i32.const 1280)) (then (return (i32.const 0))))
    (i32.load (i32.const 1288)))

  ;; Wait until chat returns, dropping the writers of the message and of
  ;; messages-done once their writes complete; WM and WD are the write
  ;; statuses, Status that of the async call.
  (func $settle-chat (param $msgs i32) (param $wm i32) (param $done i32)
    (param $wd i32) (param $status i32)
    (local $set i32) (local $left i32) (local $task i32) (local $event i32)
    (local $handle i32)
    (local.set $set (call $set-new))
    (if (i32.eq (local.get $wm) (i32.const -1))
      (then
        (call $join (local.get $msgs) (local.get $set))
        (local.set $left (i32.or (local.get $left) (i32.const 1))))
      (else (call $msgs-drop (local.get $msgs))))
    (if (i32.eq (local.get $wd) (i32.const -1))
      (then
        (call $join (local.get $done) (local.get $set))
        (local.set $left (i32.or (local.get $left) (i32.const 2))))
      (else (call $done-drop (local.get $done))))
    (if (i32.ne (i32.and (local.get $status) (i32.const 0xf)) (i32.const 2))
      (then
        (local.set $task (i32.shr_u (local.get $status) (i32.const 4)))
        (call $join (local.get $task) (local.get $set))
        (local.set $left (i32.or (local.get $left) (i32.const 4)))))
    (block $settled
      (loop $next
        (br_if $settled (i32.eqz (local.get $left)))
        (local.set $event (call $set-wait (local.get $set) (i32.const 1408)))
        (local.set $handle (i32.load (i32.const 1408)))
        ;; stream write: the message was read.
        (if (i32.and (i32.eq (local.get $event) (i32.const 3))
              (i32.eq (local.get $handle) (local.get $msgs)))
          (then
            (call $join (local.get $msgs) (i32.const 0))
            (call $msgs-drop (local.get $msgs))
            (local.set $left (i32.and (local.get $left) (i32.const 6)))))
        ;; future write: messages-done was read.
        (if (i32.and (i32.eq (local.get $event) (i32.const 5))
              (i32.eq (local.get $handle) (local.get $done)))
          (then
            (call $join (local.get $done) (i32.const 0))
            (call $done-drop (local.get $done))
            (local.set $left (i32.and (local.get $left) (i32.const 5)))))
        ;; subtask: chat returned.
        (if (i32.and (i32.eq (local.get $event) (i32.const 1))
              (i32.and (i32.eq (local.get $handle) (local.get $task))
                (i32.eq (i32.load (i32.const 1412)) (i32.const 2))))
          (then
            (call $join (local.get $task) (i32.const 0))
            (call $subtask-drop (local.get $task))
            (local.set $left (i32.and (local.get $left) (i32.const 3)))))
        (br $next)))
    (call $set-drop (local.get $set)))

  ;; tool:NAME:JSON lists the tools, sends counts, then calls NAME with JSON
  ;; as the arguments; sends the first text part, or the case name of the
  ;; error.
  ;; Leaves err(cancelled) when the reader dropped the events.
  (func $use-tool (param $p i32) (param $l i32)
    (local $i i32) (local $json i32) (local $parts i32) (local $n i32)
    (local $k i32) (local $case i32)
    (local.set $i (i32.const 5))
    (block $out
      (loop $next
        (br_if $out (i32.ge_u (local.get $i) (local.get $l)))
        (br_if $out (i32.eq (i32.load8_u (i32.add (local.get $p)
          (local.get $i))) (i32.const 58)))
        (local.set $i (i32.add (local.get $i) (i32.const 1)))
        (br $next)))
    (if (i32.lt_u (local.get $i) (local.get $l))
      (then (local.set $json (i32.sub (local.get $l)
        (i32.add (local.get $i) (i32.const 1))))))
    (call $tools-list (i32.const 1280))
    (call $emit-counts)
    (call $tools-call (i32.const 200) (i32.const 2)
      (i32.add (local.get $p) (i32.const 5))
      (i32.sub (local.get $i) (i32.const 5))
      (i32.const 0)
      (i32.add (i32.add (local.get $p) (local.get $i)) (i32.const 1))
      (local.get $json)
      (i32.const 1280))
    (if (i32.load8_u (i32.const 1280))
      (then
        (local.set $case (i32.load8_u (i32.const 1288)))
        (if (i32.load8_u (i32.const 1284))
          (then (local.set $case (i32.load8_u (i32.add (i32.const 360)
            (local.get $case))))))
        (if (call $emit
              (i32.add (i32.const 208) (i32.mul (local.get $case)
                (i32.const 20)))
              (i32.load8_u (i32.add (i32.const 352) (local.get $case))))
          (then (call $err (i32.const 0))))
        (return)))
    (local.set $parts (i32.load (i32.const 1284)))
    (local.set $n (i32.load (i32.const 1288)))
    (block $found
      (loop $next
        (br_if $found (i32.eq (local.get $k) (local.get $n)))
        (if (i32.eqz (i32.load8_u (i32.add (local.get $parts)
              (i32.mul (local.get $k) (i32.const 36)))))
          (then
            (if (call $emit
                  (i32.load offset=4 (i32.add (local.get $parts)
                    (i32.mul (local.get $k) (i32.const 36))))
                  (i32.load offset=8 (i32.add (local.get $parts)
                    (i32.mul (local.get $k) (i32.const 36)))))
              (then (call $err (i32.const 0))))
            (br $found)))
        (local.set $k (i32.add (local.get $k) (i32.const 1)))
        (br $next))))

  ;; Call chat with the message of the run at Msg, and stream its text and
  ;; the arguments of its tool calls. Leaves the outcome; Finish is the
  ;; finish case on success. Mode 1 offers the freeform tool apply_patch,
  ;; mode 2 ends the messages with err("cut"), mode 3 sends opened once the
  ;; model is open, and mode 4 sends the messages at 5000 in place of Msg.
  (func $converse (param $msg i32) (param $finish i32) (param $mode i32)
    (local $model i32) (local $ends i64) (local $msgs i32) (local $done i32)
    (local $wm i32) (local $wd i32) (local $chunks i32) (local $completion i32)
    (local $r i32) (local $go i32) (local $tp i32) (local $tl i32)
    (local.set $model (call $open-model (i32.const 96) (i32.const 7)))
    (if (i32.eq (local.get $model) (i32.const -1))
      (then (call $no-model (i32.const 1288)) (return)))
    (if (i32.eq (local.get $mode) (i32.const 3))
      (then (drop (call $emit (i32.const 448) (i32.const 6)))))
    (memory.fill (i32.const 2816) (i32.const 0) (i32.const 56))
    (i32.store (i32.const 2816) (i32.const 400))
    (i32.store (i32.const 2820) (i32.const 11))
    (i32.store8 (i32.const 2844) (i32.const 2))
    (i32.store (i32.const 2180) (select (i32.const 2816) (i32.const 0)
      (i32.eq (local.get $mode) (i32.const 1))))
    (i32.store (i32.const 2184) (i32.eq (local.get $mode) (i32.const 1)))
    (local.set $ends (call $msgs-new))
    (local.set $msgs (i32.wrap_i64 (i64.shr_u (local.get $ends) (i64.const 32))))
    (i32.store (i32.const 2052) (i32.wrap_i64 (local.get $ends)))
    (local.set $ends (call $done-new))
    (local.set $done (i32.wrap_i64 (i64.shr_u (local.get $ends) (i64.const 32))))
    (i32.store (i32.const 2056) (i32.wrap_i64 (local.get $ends)))
    (i32.store (i32.const 2048) (local.get $model))
    (memory.fill (i32.const 3136) (i32.const 0) (i32.const 24))
    (i32.store8 (i32.const 3136) (i32.const 1))
    (memory.copy (i32.const 3140) (local.get $msg) (i32.const 20))
    (memory.fill (i32.const 3168) (i32.const 0) (i32.const 12))
    (if (i32.eq (local.get $mode) (i32.const 2))
      (then
        (i32.store8 (i32.const 3168) (i32.const 1))
        (i32.store (i32.const 3172) (i32.const 432))
        (i32.store (i32.const 3176) (i32.const 3))))
    (local.set $wm (call $msgs-write (local.get $msgs)
      (select (i32.const 5000) (i32.const 3136)
        (i32.eq (local.get $mode) (i32.const 4)))
      (select (global.get $count) (i32.const 1)
        (i32.eq (local.get $mode) (i32.const 4)))))
    (local.set $wd (call $done-write (local.get $done) (i32.const 3168)))
    (call $settle-chat (local.get $msgs) (local.get $wm) (local.get $done)
      (local.get $wd) (call $chat (i32.const 2048) (i32.const 3072)))
    (block $finished
      ;; A request-error: cancelled, or model-refused.
      (if (i32.load8_u (i32.const 3072))
        (then
          (if (i32.eqz (i32.load8_u (i32.const 3080)))
            (then (call $err (i32.const 0)))
            (else
              (call $err (i32.const 2))
              (memory.copy (i32.const 1552) (i32.const 3080) (i32.const 32))))
          (br $finished)))
      (local.set $chunks (i32.load (i32.const 3080)))
      (local.set $completion (i32.load (i32.const 3084)))
      (block $drained
        (loop $next
          (local.set $r (call $chunks-read (local.get $chunks) (i32.const 3200)
            (i32.const 1)))
          (local.set $go (i32.const 0))
          (if (i32.ge_u (local.get $r) (i32.const 0x10))
            (then
              (if (i32.eqz (i32.load8_u (i32.const 3200)))
                (then
                  (local.set $go (i32.const 1))
                  (local.set $tp (i32.load (i32.const 3204)))
                  (local.set $tl (i32.load (i32.const 3208)))))
              (if (i32.and (i32.eq (i32.load8_u (i32.const 3200)) (i32.const 2))
                    (i32.ne (i32.load (i32.const 3236)) (i32.const 0)))
                (then
                  (local.set $go (i32.const 1))
                  (local.set $tp (i32.load (i32.const 3232)))
                  (local.set $tl (i32.load (i32.const 3236)))))))
          (if (local.get $go)
            (then
              (if (call $emit (local.get $tp) (local.get $tl))
                (then
                  (call $chunks-drop (local.get $chunks))
                  (call $completion-drop (local.get $completion))
                  (call $err (i32.const 0))
                  (br $finished)))))
          (br_if $drained (i32.eq (i32.and (local.get $r) (i32.const 0xf))
            (i32.const 1)))
          (br $next)))
      (call $chunks-drop (local.get $chunks))
      (local.set $r (call $completion-read (local.get $completion)
        (i32.const 3584)))
      (call $completion-drop (local.get $completion))
      (call $ok (local.get $finish))
      ;; A generation-error: cancelled, or model-failed.
      (if (i32.and (i32.eqz (i32.and (local.get $r) (i32.const 0xf)))
            (i32.eq (i32.load8_u (i32.const 3584)) (i32.const 1)))
        (then
          (if (i32.eqz (i32.load8_u (i32.const 3588)))
            (then (call $err (i32.const 0)))
            (else
              (call $err (i32.const 3))
              (memory.copy (i32.const 1552) (i32.const 3588)
                (i32.const 28)))))))
    (call $model-drop (local.get $model)))

  ;; Make message I of 5000 a user message with the user-message at Msg.
  (func $put-user (param $i i32) (param $msg i32)
    (local $p i32)
    (local.set $p (i32.add (i32.const 5000)
      (i32.mul (local.get $i) (i32.const 24))))
    (memory.fill (local.get $p) (i32.const 0) (i32.const 24))
    (i32.store8 (local.get $p) (i32.const 1))
    (memory.copy (i32.add (local.get $p) (i32.const 4)) (local.get $msg)
      (i32.const 20)))

  ;; Make message 1 of 5000 the assistant message with N parts at Parts, and
  ;; message 2 the result of the call Id with the N2 tool-outputs at Out.
  (func $put-turn (param $parts i32) (param $n i32) (param $id i32)
    (param $idl i32) (param $out i32) (param $n2 i32)
    (memory.fill (i32.const 5024) (i32.const 0) (i32.const 48))
    (i32.store8 (i32.const 5024) (i32.const 2))
    (i32.store (i32.const 5028) (local.get $parts))
    (i32.store (i32.const 5032) (local.get $n))
    (memory.fill (i32.const 5104) (i32.const 0) (i32.const 20))
    (i32.store (i32.const 5104) (local.get $id))
    (i32.store (i32.const 5108) (local.get $idl))
    (i32.store (i32.const 5112) (local.get $out))
    (i32.store (i32.const 5116) (local.get $n2))
    (i32.store8 (i32.const 5048) (i32.const 3))
    (i32.store (i32.const 5052) (i32.const 5104))
    (i32.store (i32.const 5056) (i32.const 1)))

  ;; Commit one fixture.part entry with the string at Ptr.
  (func $keep (param $p i32) (param $l i32)
    (call $commit-one (i32.const 472) (i32.const 12) (local.get $p)
      (local.get $l) (i32.const 0) (i32.const -1)))

  ;; replay chats, calls the tool of a reply that has a reasoning part and a
  ;; tool call, sends both with the result, and keeps the turn in the session:
  ;; the text, the opaque value, the id, the name, the arguments and the first
  ;; output text.
  (func $replay (param $msg i32) (param $finish i32)
    (local $parts i32) (local $call i32) (local $out i32) (local $n i32)
    (local $text i32)
    (call $put-user (i32.const 0) (local.get $msg))
    (global.set $count (i32.const 1))
    (call $converse (local.get $msg) (local.get $finish) (i32.const 4))
    (if (i32.load8_u (i32.const 1536)) (then (return)))
    (if (i32.ne (i32.load (i32.const 3644)) (i32.const 2)) (then (return)))
    (local.set $parts (i32.load (i32.const 3640)))
    (local.set $call (i32.add (local.get $parts) (i32.const 56)))
    (call $tools-call
      (i32.load offset=4 (local.get $call))
      (i32.load offset=8 (local.get $call))
      (i32.load offset=12 (local.get $call))
      (i32.load offset=16 (local.get $call))
      (i32.load8_u offset=20 (local.get $call))
      (i32.load offset=24 (local.get $call))
      (i32.load offset=28 (local.get $call))
      (i32.const 1280))
    (if (i32.load8_u (i32.const 1280)) (then (call $err (i32.const 0)) (return)))
    (local.set $out (i32.load (i32.const 1284)))
    (local.set $n (i32.load (i32.const 1288)))
    (call $put-turn (local.get $parts) (i32.const 2)
      (i32.load offset=4 (local.get $call))
      (i32.load offset=8 (local.get $call))
      (local.get $out) (local.get $n))
    (local.set $text (i32.load (local.get $msg)))
    (call $keep (i32.load offset=4 (local.get $text))
      (i32.load offset=8 (local.get $text)))
    (call $keep (i32.load offset=40 (local.get $parts))
      (i32.load offset=44 (local.get $parts)))
    (call $keep (i32.load offset=4 (local.get $call))
      (i32.load offset=8 (local.get $call)))
    (call $keep (i32.load offset=12 (local.get $call))
      (i32.load offset=16 (local.get $call)))
    (call $keep (i32.load offset=24 (local.get $call))
      (i32.load offset=28 (local.get $call)))
    (call $keep (i32.load offset=4 (local.get $out))
      (i32.load offset=8 (local.get $out)))
    (global.set $count (i32.const 3))
    (call $converse (local.get $msg) (local.get $finish) (i32.const 4)))

  ;; resume rebuilds the turn that replay kept, adds the message of the run
  ;; and chats.
  (func $resume (param $msg i32) (param $finish i32)
    (local $e i32) (local $n i32) (local $k i32)
    (call $entries-get (i64.const 0) (i32.const 64) (i32.const 1280))
    (if (i32.load8_u (i32.const 1280)) (then (call $err (i32.const 0)) (return)))
    (local.set $e (i32.load (i32.const 1288)))
    (local.set $n (i32.load (i32.const 1292)))
    (block $out
      (loop $next
        (br_if $out (i32.eqz (local.get $n)))
        (if (i32.and (i32.lt_u (local.get $k) (i32.const 6))
              (call $streq (i32.load offset=24 (local.get $e))
                (i32.load offset=28 (local.get $e)) (i32.const 472)
                (i32.const 12)))
          (then
            (memory.copy (i32.add (i32.const 5136)
              (i32.mul (local.get $k) (i32.const 8)))
              (i32.add (local.get $e) (i32.const 32)) (i32.const 8))
            (local.set $k (i32.add (local.get $k) (i32.const 1)))))
        (local.set $e (i32.add (local.get $e) (i32.const 40)))
        (local.set $n (i32.sub (local.get $n) (i32.const 1)))
        (br $next)))
    (if (i32.ne (local.get $k) (i32.const 6))
      (then (call $err (i32.const 0)) (return)))
    ;; The first user message: one text part.
    (memory.fill (i32.const 5320) (i32.const 0) (i32.const 36))
    (memory.copy (i32.const 5324) (i32.const 5136) (i32.const 8))
    (memory.fill (i32.const 5000) (i32.const 0) (i32.const 24))
    (i32.store8 (i32.const 5000) (i32.const 1))
    (i32.store (i32.const 5004) (i32.const 5320))
    (i32.store (i32.const 5008) (i32.const 1))
    ;; The reasoning part and the tool-use part.
    (memory.fill (i32.const 5200) (i32.const 0) (i32.const 112))
    (i32.store8 (i32.const 5200) (i32.const 1))
    (i32.store8 (i32.const 5236) (i32.const 1))
    (memory.copy (i32.const 5240) (i32.const 5144) (i32.const 8))
    (i32.store8 (i32.const 5256) (i32.const 2))
    (memory.copy (i32.const 5260) (i32.const 5152) (i32.const 16))
    (memory.copy (i32.const 5280) (i32.const 5168) (i32.const 8))
    (memory.fill (i32.const 5360) (i32.const 0) (i32.const 36))
    (memory.copy (i32.const 5364) (i32.const 5176) (i32.const 8))
    (call $put-turn (i32.const 5200) (i32.const 2)
      (i32.load (i32.const 5152)) (i32.load (i32.const 5156))
      (i32.const 5360) (i32.const 1))
    (call $put-user (i32.const 3) (local.get $msg))
    (global.set $count (i32.const 4))
    (call $converse (local.get $msg) (local.get $finish) (i32.const 4)))

  ;; Return the start-error that the word names, with the word as its text;
  ;; false for another word.
  (func $refuse (param $p i32) (param $l i32) (result i32)
    (local $case i32)
    (block $known
      (br_if $known (call $streq (local.get $p) (local.get $l)
        (i32.const 484) (i32.const 11)))
      (local.set $case (i32.const 1))
      (br_if $known (call $streq (local.get $p) (local.get $l)
        (i32.const 496) (i32.const 12)))
      (local.set $case (i32.const 2))
      (br_if $known (call $streq (local.get $p) (local.get $l)
        (i32.const 508) (i32.const 12)))
      (local.set $case (i32.const 3))
      (br_if $known (call $streq (local.get $p) (local.get $l)
        (i32.const 520) (i32.const 12)))
      (return (i32.const 0)))
    (call $run-return (i32.const 1) (local.get $case) (local.get $p)
      (local.get $l))
    (i32.const 1))

  ;; Before the run is accepted: early-spin loops, and early-wait waits for a
  ;; session entry that never comes.
  (func $delay (param $p i32) (param $l i32)
    (if (call $streq (local.get $p) (local.get $l) (i32.const 532)
          (i32.const 10))
      (then (loop $forever (br $forever))))
    (if (call $streq (local.get $p) (local.get $l) (i32.const 544)
          (i32.const 10))
      (then (drop (call $entries-read
        (call $follow-from (i64.const 0x4000000000000000)) (i32.const 4096)
        (i32.const 1))))))

  (func (export "[async-lift-stackful]cosmonic:agent/run@@VERSION@#run")
    (param $p i32)
    (local $ends i64) (local $events i64) (local $text i32) (local $len i32)
    (local $parts i32) (local $n i32) (local $i i32) (local $word i32)
    (local $finish i32) (local $s i32) (local $model i32)
    ;; The first text part of the message.
    (local.set $parts (i32.load (local.get $p)))
    (local.set $n (i32.load offset=4 (local.get $p)))
    (block $found
      (loop $next
        (br_if $found (i32.eq (local.get $i) (local.get $n)))
        (if (i32.eqz (i32.load8_u (i32.add (local.get $parts)
              (i32.mul (local.get $i) (i32.const 36)))))
          (then
            (local.set $text (i32.load offset=4 (i32.add (local.get $parts)
              (i32.mul (local.get $i) (i32.const 36)))))
            (local.set $len (i32.load offset=8 (i32.add (local.get $parts)
              (i32.mul (local.get $i) (i32.const 36)))))
            (br $found)))
        (local.set $i (i32.add (local.get $i) (i32.const 1)))
        (br $next)))
    (local.set $word (call $word (local.get $text) (local.get $len)))
    (if (call $refuse (local.get $text) (local.get $word)) (then (return)))
    (call $delay (local.get $text) (local.get $word))
    (local.set $events (call $run-events-new))
    (local.set $ends (call $run-outcome-new))
    (global.set $events (i32.wrap_i64 (i64.shr_u (local.get $events)
      (i64.const 32))))
    (global.set $outcome (i32.wrap_i64 (i64.shr_u (local.get $ends)
      (i64.const 32))))
    (call $run-return (i32.const 0) (i32.wrap_i64 (local.get $events))
      (i32.wrap_i64 (local.get $ends)) (i32.const 0))
    (call $commit-one (i32.const 16) (i32.const 11)
      (i32.load offset=24 (local.get $p)) (i32.load offset=28 (local.get $p))
      (i32.load offset=24 (local.get $p)) (i32.load offset=28 (local.get $p)))
    (if (local.get $len)
      (then (local.set $finish (i32.eq (i32.load8_u (i32.sub (i32.add
        (local.get $text) (local.get $len)) (i32.const 1))) (i32.const 63)))))
    (call $ok (local.get $finish))
    (block $acted
      (if (call $streq (local.get $text) (local.get $word) (i32.const 112)
            (i32.const 6))
        (then
          (local.set $s (call $follow-from (i64.const 0)))
          (if (local.get $s)
            (then
              (if (i32.ge_u (call $entries-read (local.get $s) (i32.const 4096)
                    (i32.const 1)) (i32.const 0x10))
                (then (drop (call $emit (i32.load (i32.const 4120))
                  (i32.load (i32.const 4124))))))
              (call $entries-drop (local.get $s))))
          (br $acted)))
      (if (call $streq (local.get $text) (local.get $word) (i32.const 120)
            (i32.const 5))
        (then
          (call $clear (i32.const 1280))
          (drop (call $emit (i32.const 48) (i32.const 7)))
          (br $acted)))
      (if (call $streq (local.get $text) (local.get $word) (i32.const 128)
            (i32.const 11))
        (then
          (local.set $s (call $follow-from (i64.const 0x4000000000000000)))
          (call $clear (i32.const 1280))
          (if (local.get $s)
            (then
              (block $ended
                (loop $read
                  (br_if $ended (i32.eq (i32.and (call $entries-read
                    (local.get $s) (i32.const 4096) (i32.const 1))
                    (i32.const 0xf)) (i32.const 1)))
                  (br $read)))
              (call $entries-drop (local.get $s))
              (drop (call $emit (i32.const 56) (i32.const 5)))))
          (br $acted)))
      (if (call $streq (local.get $text) (local.get $word) (i32.const 144)
            (i32.const 6))
        (then
          (if (i32.eqz (i32.const @EFFORT_VARIANT@))
            (then (drop (call $emit (i32.const 64) (i32.const 11))))
            (else
              (if (i32.eqz (i32.load8_u offset=@EFFORT_OPT@ (local.get $p)))
                (then (drop (call $emit (i32.const 88) (i32.const 4))))
                (else
                  (if (i32.eq (i32.load8_u offset=@EFFORT_CASE@ (local.get $p))
                        (i32.const 6))
                    (then (drop (call $emit
                      (i32.load offset=@EFFORT_TEXT@ (local.get $p))
                      (i32.load offset=@EFFORT_TEXT_LEN@ (local.get $p)))))
                    (else (drop (call $emit (i32.const 80)
                      (i32.const 5)))))))))
          (br $acted)))
      (if (call $streq (local.get $text) (local.get $word) (i32.const 152)
            (i32.const 8))
        (then
          (call $describe (i32.const 96) (i32.const 7) (i32.const 1280))
          (if (i32.load8_u (i32.const 1280))
            (then (call $no-model (i32.const 1288)))
            (else
              (if (i32.load8_u (i32.const 1288))
                (then (drop (call $emit (i32.load (i32.const 1292))
                  (i32.load (i32.const 1296)))))
                (else (drop (call $emit (i32.const 88) (i32.const 4)))))))
          (br $acted)))
      (if (call $streq (local.get $text) (local.get $word) (i32.const 160)
            (i32.const 7))
        (then
          (local.set $model (call $open-model (i32.const 104) (i32.const 7)))
          (if (i32.eq (local.get $model) (i32.const -1))
            (then (call $no-model (i32.const 1288)))
            (else (call $model-drop (local.get $model))))
          (br $acted)))
      ;; wind follows the session and sends wind; then it commits wound and
      ;; finishes done if the follow stream gives it, else cancelled.
      (if (call $streq (local.get $text) (local.get $word) (i32.const 368)
            (i32.const 4))
        (then
          (call $err (i32.const 0))
          (local.set $s (call $follow-from (i64.const 0)))
          (if (local.get $s)
            (then
              (drop (call $entries-read (local.get $s) (i32.const 4096)
                (i32.const 1)))
              (drop (call $emit (i32.const 368) (i32.const 4)))
              (call $commit-one (i32.const 376) (i32.const 5) (i32.const 0)
                (i32.const 0) (i32.const 0) (i32.const -1))
              (if (i32.ge_u (call $entries-read (local.get $s) (i32.const 4096)
                    (i32.const 1)) (i32.const 0x10))
                (then
                  (if (call $streq (i32.load (i32.const 4120))
                        (i32.load (i32.const 4124)) (i32.const 376)
                        (i32.const 5))
                    (then (call $ok (i32.const 0))))))
              (call $entries-drop (local.get $s))))
          (br $acted)))
      ;; leak keeps an unread session.follow stream open past the outcome.
      (if (call $streq (local.get $text) (local.get $word) (i32.const 188)
            (i32.const 4))
        (then (drop (call $follow-from (i64.const 0))) (br $acted)))
      (if (i32.ge_u (local.get $len) (i32.const 5))
        (then
          (if (call $streq (local.get $text) (i32.const 5) (i32.const 192)
                (i32.const 5))
            (then
              (call $use-tool (local.get $text) (local.get $len))
              (br $acted)))))
      (if (call $streq (local.get $text) (local.get $word) (i32.const 168)
            (i32.const 4))
        (then (drop (call $yield)) unreachable))
      (if (call $streq (local.get $text) (local.get $word) (i32.const 556)
            (i32.const 9))
        (then (drop (call $yield)) (loop $forever (br $forever))))
      ;; late-wait waits for a session entry that never comes.
      (if (call $streq (local.get $text) (local.get $word) (i32.const 576)
            (i32.const 9))
        (then
          (drop (call $entries-read
            (call $follow-from (i64.const 0x4000000000000000))
            (i32.const 4096) (i32.const 1)))
          (br $acted)))
      ;; linger and after-spin send no text and work on after their outcome.
      (if (i32.or
            (call $streq (local.get $text) (local.get $word) (i32.const 568)
              (i32.const 6))
            (call $streq (local.get $text) (local.get $word) (i32.const 596)
              (i32.const 10)))
        (then (br $acted)))
      ;; unwind chats, and ends with model-failed(cancelled) after an error.
      (if (call $streq (local.get $text) (local.get $word) (i32.const 588)
            (i32.const 6))
        (then
          (call $converse (local.get $p) (local.get $finish) (i32.const 0))
          (if (i32.load8_u (i32.const 1536))
            (then (call $err (i32.const 3))))
          (br $acted)))
      (if (call $streq (local.get $text) (local.get $word) (i32.const 384)
            (i32.const 8))
        (then
          (call $converse (local.get $p) (local.get $finish) (i32.const 1))
          (br $acted)))
      (if (call $streq (local.get $text) (local.get $word) (i32.const 416)
            (i32.const 10))
        (then
          (call $converse (local.get $p) (local.get $finish) (i32.const 2))
          (br $acted)))
      (if (call $streq (local.get $text) (local.get $word) (i32.const 440)
            (i32.const 7))
        (then
          (call $converse (local.get $p) (local.get $finish) (i32.const 3))
          (br $acted)))
      (if (call $streq (local.get $text) (local.get $word) (i32.const 456)
            (i32.const 6))
        (then
          (call $replay (local.get $p) (local.get $finish))
          (br $acted)))
      (if (call $streq (local.get $text) (local.get $word) (i32.const 464)
            (i32.const 6))
        (then
          (call $resume (local.get $p) (local.get $finish))
          (br $acted)))
      (call $converse (local.get $p) (local.get $finish) (i32.const 0)))
    (call $run-events-drop (global.get $events))
    (drop (call $run-outcome-write (global.get $outcome) (i32.const 1536)))
    (call $run-outcome-drop (global.get $outcome))
    (if (call $streq (local.get $text) (local.get $word) (i32.const 568)
          (i32.const 6))
      (then (call $commit-one (i32.const 376) (i32.const 5) (i32.const 0)
        (i32.const 0) (i32.const 0) (i32.const -1))))
    (if (call $streq (local.get $text) (local.get $word) (i32.const 596)
          (i32.const 10))
      (then (loop $forever (br $forever)))))

  (func (export "[async-lift-stackful]cosmonic:agent/compact@@VERSION@#compact")
    (param $p i32)
    (local $events i64) (local $ends i64)
    (local.set $events (call $compact-events-new))
    (local.set $ends (call $compact-outcome-new))
    (call $commit-one (i32.const 32) (i32.const 15) (i32.const 0)
      (i32.const 0) (i32.const 0) (i32.const -1))
    (call $compact-return (i32.const 0) (i32.wrap_i64 (local.get $events))
      (i32.wrap_i64 (local.get $ends)) (i32.const 0))
    (call $compact-events-drop (i32.wrap_i64 (i64.shr_u (local.get $events)
      (i64.const 32))))
    (call $ok (i32.const 0))
    (drop (call $compact-outcome-write (i32.wrap_i64 (i64.shr_u
      (local.get $ends) (i64.const 32))) (i32.const 1536)))
    (call $compact-outcome-drop (i32.wrap_i64 (i64.shr_u (local.get $ends)
      (i64.const 32))))))
)wat";

} // namespace AgentTest
} // namespace Agent
} // namespace WasmEdge
