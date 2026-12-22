# Design change: 64-bit references with a generation

Status: approved and folded into the four documents (see "The documents"). It
stays only as the record of the change.

- Overview: `2026-12-01-process-wide-gc-on-ref-heap-design.md`
- S1: `2026-12-01-gc-stage1-collector-design.md`
- S2: `2026-12-01-gc-stage2-module-lifetime-design.md`
- Decisions: `2026-12-01-gc-ref-heap-decisions.md`

## 1. Why

The design uses the base `d6e2c4ae5`, where a reference is a 32-bit heap
offset. `feat/ref-heap` was rebased on a newer `master`, and its head is now
`e4284a28a`. It has these new commits:

| Commit | Change |
|---|---|
| `ca71f6b03` | Struct and array access also compares the canonical type id of the object, and traps on another type |
| `3a1748d82` | A reference is a 64-bit word: the slot offset in the low half, a generation in the high half |
| `e4284a28a` | The delete of the last handle of a Wasm C API object releases its externref box |

The Wasm C API store of the new base also keeps no reference alive, and members
of `RefHeap` and `Part` that lookups read are on other cache lines than the
mutexes and the members they guard.

Each object gets a new generation, and a lookup compares it. So the reference
of a freed object no longer finds a later object in the same slot. The
collector must use the same word.

### Goals

- S1 runs on `e4284a28a` with its 64-bit word, its slot limits, and its
  generation check.
- A long-running process loses no struct or array space to the generation.
- The object header stays 32 bytes, with room for the fields of S2.

### Non-goals

- No simpler S2. Generations may allow one, but it needs its own discussion.
- No change to the collector protocol: handshakes, phases, barriers, locks,
  and lifetimes stay as they are.

### Anti-goals

- A slot function, a barrier, or compiled code that splits a reference into
  two 32-bit accesses.
- A collector that keeps only the offset where a stale word can occur.

## 2. Approaches

The open point was the counter of a data block. Upstream gives each 64 KiB
block of structs and arrays one counter, which rises with each allocation that
starts in the block. When the counter reaches its maximum, upstream never uses
the block again. Without a collector this is harmless. With one, short-lived
objects use the same blocks again and again. A calculation, not a measurement:
at 10 million allocations per second, a process loses about 200 blocks a day,
and the whole 4 GiB data region in about 11 months.

- A, chosen by the user: the counter of a data block wraps. No space is lost.
  A stale copy in host code can match a new object only at the same slot, and
  only after an exact multiple of 2^32 - 1 allocations in that block.
- B: keep the upstream rule. No difference from upstream, but a long-running
  process loses heap space.
- C: no generation for structs and arrays. A stale host copy matches the next
  object in the slot, and plain integers can look like references.

Functions, exceptions, and extern boxes have a counter per slot. They keep the
upstream rule in every approach: a slot whose counter reaches the maximum is
not used again.

## 3. The word and the header

### The word

- A reference is one `uint64_t` (`RefVariant::Word`). Null is 0. An i31 value
  is odd, with a zero high half.
- The low half is the tagged slot offset, and the high half is the generation,
  which is never 0 for an object. `RefHeap::getSlotOffset`, `getGeneration`,
  and `makeWord` convert between them.
- In this document, "word" means the 64-bit value, and "slot offset" means its
  low half.

### The header

The header keeps its size. Only these fields change against S1 §2 and S2 §1:

| Bytes | Field | Use |
|---|---|---|
| 0 | `Kind` | As upstream |
| 1 | Reserved | Was `Live`, which upstream removed |
| 2 to 3 | `State` | The 16-bit state word of S1 §2, in the bytes that upstream reserves |
| 12 to 15 | `Length` | Array length. In an object slot, its last generation, also while the slot is free, reserved, or a tombstone |
| 20 to 23 | `AllNext` | Slot offset of the next object of the all-object list. (S2) In a function slot, the link of the deferred-free or the tombstone list |
| 24 to 27 | `GrayNext` | Slot offset of the next gray object. (S2) In a function slot, the node index, or the birth of a tombstone |
| 28 to 31 | `Generation` | Was `Reserved1`. The generation of the live object, or 0 |

The S2 uses of `AllNext` and `GrayNext` are free, because a function slot is
never on the all-object list or the gray list. A deferred slot and a tombstone
take different delete paths, so one slot is never on both of their lists.

(S2) A late destructor must take its own slot out of the middle of a list. So
the slots in the state `Retiring` get their own list with links in both
directions. The step that ends a cycle walks the deferred-free list. It frees
each slot whose destructor returned, and moves each other slot to the retiring
list. There the node index is no longer needed, and `GrayNext` holds the
backward link. `Generation` is 0 by then, so the check of S2 §1 already
ignores the field. Both lists belong to the phase gate. The two completion bits
and `CountedDeferred` keep their rules.

S2 makes `GrayNext` a `std::atomic<uint32_t>`, with the access orders that it
gives `Reserved1` today. S1 keeps it plain, under the phase gate. An exception
uses both links as a struct does. It needs no field for a node, because the
object holds the full node id (S2 §1).

## 4. Allocation and publication (S1 §2)

### Data slots

- The bitmap bit stays the one point of publication.
- A reservation raises `Block::Generation` under `DataMutex` and writes the
  result to the header with release order. The counter goes from `UINT32_MAX`
  to 1 and skips 0. A slot that spans blocks uses the counter of its first
  block.
- A rollback does not lower the counter. That generation is simply not used.
- Nothing resets the counter: not the return of a block to the free runs, a
  new size class, or a page reset. It is part of the block metadata.
- The two upstream rules that retire a data block go: the early exit of
  `releaseData` and the generation test that takes a block off its partial
  list in `allocateData`.
- A free clears the bitmap bit, and then `retireData` ends the header.

The wrap is safe inside the runtime. The sweep frees a slot only after marking
proves that no root, frame, or container holds its word. So only a copy that
the collector does not know can be stale. That is a `WasmEdge_Value` in host
memory with no root, and its use is already a caller error (S1 §8).

### Object slots

- `Generation` replaces `Live` as the one point of publication. Where S1 or S2
  says that `Live` is set, read "`Generation` is not 0". To clear `Live` is to
  store 0 in `Generation`. The release and acquire orders stay.
- A reservation raises `Length` under the partition mutex, leaves `Generation`
  at 0, and sets the `Reserved` state. The commit stores `Generation` last,
  from `Length`, with release order.
- A rollback or a free sets `Generation` to 0 and keeps `Length`. If `Length`
  is `UINT32_MAX`, the slot does not go back on the free list.
- A reused slot keeps `Length`. Only the first carve sets it to 0.

A reservation gives its whole word before publication, because a
`FunctionInstance` stores its own word (`HeapOffset`, now 64 bits).

### Limits

The upstream limits apply: 16,777,216 functions, 33,554,432 extern boxes, and
an object offset that counts units of 2 bytes. The partition code of the
collector branch follows `getSlotStride` and `getPartSize`.

## 5. Roots, marking, and sweeping (S1 §3 to §5)

- Every place that holds a reference holds the word: roots, producer bags,
  async results, the pending exception, edges, shade calls, and shade batches.
- The two intrusive lists hold slot offsets. They contain only allocated slots,
  so an internal accessor gives the header for a slot offset with no
  generation check. No other code may use it. The sweep frees by slot offset
  through `sweepFree`, which only the sweeper calls, and calls `finishSweep`
  once at its end, as the branch does today.
- The candidate lookup gets one more step. After it finds a set bitmap bit, it
  loads `Generation` with acquire order and rejects the candidate if the high
  half of the word differs. This step also runs under the phase gate.
- The rooted lookup makes the same comparison, as upstream does.
- A value stack slot passes the candidate rule if bytes 8 to 15 are zero and
  bytes 0 to 7 hold an accepted word. A reference write zero-fills bytes 8 to
  15, and `RefVariant` has a write width of 8 bytes.

A 32-bit number on the value stack can no longer pass, because its high half is
0. Only a 64-bit value that equals the whole word of a live object can. S1
still accepts that rare false root.

(S2) A lookup of a function slot by a marker first compares `Generation`. If
that is 0, it reads `State` with acquire order. Only for `Deferred` or
`Tombstone` does it then compare the high half with `Length`. Such a slot
cannot be reserved while the marker holds the gate, so the plain read of
`Length` has no race. The rooted type lookup `getFuncTypeId` stays without a
gate and without this test.

## 6. Slot access and layout (S1 §4 and §5)

- A coherent slot is one 64-bit word with 8-byte alignment. The slot functions
  of `include/runtime/refslot.h` take `uint64_t *`. The orders and the rules on
  storage and object lifetime stay.
- GCC and Clang use the same `__atomic` builtins on 64 bits. MSVC uses
  `_InterlockedExchange64` and `__iso_volatile_load64`.
- The `static_assert` on `std::atomic<uint64_t>::is_always_lock_free` covers the
  slots too. New ones check that `RefVariant` has size 8 and alignment 8.
- A table entry, an element entry, a reference field, and a reference array
  element take 8 bytes. `std::malloc` and `makeFieldLayout` already give the
  alignment.
- In a global, an exception payload, and a proxy buffer, the word is bytes 0 to
  7 of the 16-byte cell.

## 7. Compiled code (S1 §6)

- `RefTy` is `i64`. A compiled load of a reference slot is `load atomic i64`
  with acquire order and alignment 8. Stores stay in `kCoherentRefStore`.
- `RefTy` is now the same LLVM type as an `i64` number, as it was the same as an
  `i32` number before. The compiler already tracks the Wasm type of each
  operand, so it still spills only references.
- A shadow slot takes 8 bytes with 8-byte alignment, and `ShadowFrame::Slots` is
  a `uint64_t *`. The frame header does not change.
- A reference crosses an intrinsic as `uint64_t` (`i64`). The reference buffer
  of `kCatchPop` and (S2) of the transfer intrinsic is a `uint64_t *`. Other
  parameters keep their wire types.
- The inline decode of `call_indirect` is the upstream one. It compares the
  generation and refuses 0.
- Struct and array proxies keep the type check of `ca71f6b03`.
- S1 still raises `kBinaryVersion` from 4 to 5. Upstream did not raise it for
  the 64-bit word.

Checked with `llc` 18 and 21: the `i64` load, store, and exchange compile
inline for armv7, and with `llc` 18 also for a plain `arm` target with the v7
feature. Without that feature, LLVM calls a helper function, but it does the
same for `i32`. The compiler passes the features of the host, so no new
requirement appears. The armv7 CI job must confirm it with the "no library
call" test of S1 §13.

## 8. C API and dumps (S1 §8 and §9)

- A release by value compares the whole word. So a stale value does not release
  the root of a later object in the same slot, except after a wrap (§4). The
  other rules of "Release by value" stay.
- In S1 the Wasm C API store has no `retained` set, and its references are no
  host roots. S1 frees only structs and arrays, and a Wasm C API reference
  names a function or an extern box. A stale function reference traps or reads
  as null. (S2) S2 §11 introduces its `retained` set as a new root registry. It
  no longer replaces an existing map.
- The box of an externref holds a raw pointer to the `wasm_ref_t` of the caller.
  The delete of the last handle releases the box (`RefHeap::unboxExtern`). If a
  guest table or global still holds the externref after that, it reads as null,
  because the generation of the box ended. The pointer in a box is read under the
  mutex of the boxes, so a read never races the release.
- To decide before S2 §11 is planned: when the finalizer of a host object runs.
  At `e4284a28a` it runs when the last handle is deleted. In S2 an extern
  record keeps the host info until the store closes, so a long-running store
  grows again. This does not affect S1.
- A coredump finds a function by the whole word. A stale word gives the
  "missing" entry, never a wrong function.
- The layout digest covers the new fields of `HeapHeader`, `Block`, and `Part`,
  and `RefVariant` through its size.

## 9. The release gate (S1 §12)

The gate stays, and both stages still merge together. Its reason changes. S1
gave it because a stale function or exception reference could silently reach
another live object. Now it traps or reads as null.

The remaining reasons are that S1 alone does not fix the module-lifetime bug,
and that a release between the stages would publish an AOT version and a shared
layout that S2 replaces at once. The build guard, the workflow check, and the
version suffix do not change.

## 10. The base

- Every mention of the base `d6e2c4ae5` becomes `e4284a28a`: the comparison
  build, the supported artifacts of S1 commit 3, and the benchmarks.
- The benchmark numbers that the user accepted compare with the old base. They
  are measured again, and the user approves the new ones. Table and field
  copies move twice the bytes, so a different result is possible.
- The upstream rebase changed the commit ids that Overview §6 names for the
  fixtures. The new producers, all with version 4:

| Fixture | Old producer | New producer |
|---|---|---|
| Wide reference | `523e0afb6` | `ee0d934ac` |
| Old proxy | `4123515ba` | `b30ccb206` |
| 32-bit reference (new) | none | `c7b162b78` |
| Pointer reference | `0.19.0-alpha.2` | `0.19.0-alpha.2` |

The new fixture is needed because the old base also wrote version 4, with
32-bit references. It joins the tests that parse or refuse the other three.

## 11. Tests

The tests of S1 §13 stay, with 8-byte sizes and `i64` in place of 4-byte sizes
and `i32`. These change or are new:

- `RefHeapTest.Generation`: the last-generation case stays for functions,
  exceptions, and extern boxes. For a struct and an array, the next allocation
  uses the same block, gets generation 1, and the old word finds nothing.
- The counter of a data block survives a return to the free runs and a new size
  class.
- A rolled-back data or object reservation uses up its generation, and its word
  never finds an object.
- An `i32` on the value stack that equals the slot offset of an unreachable
  struct does not keep it. An `i64` that equals the whole word does.
- A 128-bit value with the whole word in bytes 0 to 7 and a nonzero byte above
  them does not keep the struct.
- A release of a stale value, after another object took the slot, returns
  `false` and keeps the root of the new object.
- A function reference in a struct that outlives its module traps on a call in
  S1, in the interpreter, AOT, and JIT modes. The disabled gap tests stay for
  S2, where the call must work.
- The other upstream tests of the three commits keep their checks. In S1,
  `FieldAccessChecksType` writes a global through `getValue()`, which returns a
  copy on the branch, so it changes to `setValue`. In S2, a table keeps a
  function slot, so these tests get the S2 result: `StaleReference`,
  `ReleasedFuncLeavesTable`, and `ReleasedInstanceLeavesTable`.
  `GlobalKeepsReleasedRef` changes too, because S2 refuses a global wrapper as
  an externref. `PassedRefIsFinalized` waits for the decision of §8.
- Tests that build a false root from a number use an `i64` with the whole word
  (S2 §14 included). In S2 §12, a stale funcref field of an object that a false
  root keeps now names no slot, also after the slot is reused.

## 12. The documents

After approval, the first step of the plan folds this text into the four older
documents, before any code changes. This document then stays only as the record
of the change. The main places:

| Document | Places |
|---|---|
| S1 | §1 "What `RefHeap` replaces", §2, §3 "The root locations" to "Compiled code locations" and "The publication cut", §4 "Alignment", §5 "Candidates and validation" to "The slot primitives", §6 "Compiled stores, loads, and polls" to "Alignment at native and generated boundaries", §8 "Release by value", §12, §13 |
| S2 | §1 "Where the marker finds a node", §2 "Standalone functions and adoption", §4 "Function slots and the deferred free", §8 "The compiled catch", §9, §10 "Tombstones", §11 "References in wrappers", §12 "The closed flag", §14 |
| Overview | §1, §2, §3 "Layout and access", §6 |
| Decisions | Each entry that names `Live`, `Reserved0`, a 32-bit word, a 4-byte slot, or the old base |

S2 keeps its tombstones. They still keep the type of a deleted function for
`ref.test` and `ref.cast`, which a generation cannot do.

## 13. Left to the builder

- The name of the internal header accessor for a slot offset.
- How to split the rebase and the change into commits, within the commit plan
  of S1 §12. Each commit still builds and passes its matrix.
- How the test sets the counter of a block, through the existing
  `RefHeapTestAccess`. No test hook goes into production code.
