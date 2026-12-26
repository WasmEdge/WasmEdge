# Design: a process-wide garbage collector and module lifetime on the reference heap

Date: 2026-12-01
Branch: `beststeve/gc-ref-heap`, started from `origin/feat/ref-heap`
(`e4284a28a`).
Source of the collector: `beststeve/gc-impl` (`92c22d530`, the commit
"feat(gc): add runtime garbage collector for the GC proposal").

This document is the overview. It gives the intent, the goals, the
constraints, the approaches, the model, and the delivery rules that apply
to both stages. §7 lists the other documents and the order to read them.

## 1. Intent

### The bug

WasmEdge frees memory one module instance at a time. A module pins only the
modules that it imports from. So a module can be freed while another module
still refers to one of its functions. The reference can sit in a table, a
global, a struct, an array, or an exception payload. Two cases cause it:

1. A failed instantiation. Module F writes its functions into a table of a
   provider P through an active element segment or the start function,
   then fails. `fix/module-instance-lifetime` keeps F in the store that
   instantiated it. But P can live in several stores, and failed modules
   pile up in the store. A store is the wrong unit of lifetime.
2. An embedder delete. Module M succeeds and writes its function into the
   table of P. Then the embedder calls `WasmEdge_ModuleInstanceDelete(M)`.

On `feat/ref-heap`, every reference names a slot of one process-wide heap
(`RefHeap`), which reuses a freed slot at once. A reference also holds a
generation, which a lookup compares. So a stale funcref traps or reads as null,
and never reaches a different function. But the function that the container
still names is gone, so a correct program fails.

### Decisions

- The garbage collector decides the moment of the death of a module.
- One collector serves all executors and VMs of every runtime copy that
  shares the heap (see §2 and S1 §10).
- The collector is always on. The bug needs only funcrefs, so it hits
  embedders that never use the GC proposal.
- S1 moves the collector from `gc-impl` onto `feat/ref-heap`, with structs
  and arrays under it. S2 is the module-lifetime fix. Each stage is
  reviewed, built, and tested on its own. Only the combined branch lands
  (see S1 §12).

## 2. Goals, non-goals, and anti-goals

If an anti-goal happens, the change fails, even if it works.

### Goals

S1 goals:

- The collector owns structs and arrays, not the module that created them,
  and frees each one that marking does not reach.
- One `GC::Controller` serves each shared heap, next to
  `RefHeap::getGlobal()`, for every runtime copy that attaches to it. A
  copy that does not attach keeps independent state (see S1 §10).
- The port keeps the concurrency protocol of `gc-impl`:
  - mutator registration and the two stop-the-world handshakes
  - safepoints in the interpreter and in compiled code, and `NativeScope`
  - coherent slot access and the barriers, on a 64-bit reference word
  - the shadow stack of compiled code
- The port removes what exists only because `gc-impl` has one collector per
  executor.
- The port removes the two test hooks of `gc-impl` outside
  `Allocator::Hooks`: `Executor::setPreHostCallHook` and `GC::PhaseObserver`
  (see S1 §1). The ported tests use the seams of §6.
- The interpreter, AOT, and JIT modes stay correct, in flat and chunk heap
  modes, on the 64-bit and 32-bit hosts that `feat/ref-heap` supports.
- The generation in a reference costs no struct or array space, also in a
  long-running process: the generation counter of a data block wraps (see S1
  §2).
- The object header stays 32 bytes, with room for the fields of S2.

S2 goals:

- A container that the runtime wrote never holds a reference to a freed
  module that the owner release managed (see S2 §3). A container is a
  table, a global, a struct, an array, an element instance, or an exception
  payload. The owner release covers the C API, the VM, and `terminate()`.
  The host follows the rules of "What the host must guarantee" in §5. The
  documentation states an order rule for two cases outside the owner release:
  - A module that a plain C++ destructor deletes (see invariant 4 in §5 and S2
    §10). Its function slots become tombstones that trap. Only a module
    collection frees a tombstone. So no slot is reused while a container or a
    root holds a copy.
  - A standalone function that the C API created and did not adopt into a
    module. The caller deletes it, and no call of it can then run. A reference
    that a container or a root still holds traps (see S2 §2).
- One rule covers the failed instantiation and the embedder delete.
- If no reference to a module ever left it, its release needs no tracing, as
  today. Invariant 4 in §5 gives the exact conditions.
- Cycles of released modules and unreached exceptions become eligible, and a
  later collection frees them. A cycle keeps what was reachable at its first
  handshake. A 64-bit numeric stack value that equals the whole word of a live
  object can also keep its slot (see S1 §3).
- The store retention of failed modules goes:
  - On the baseline: `StoreManager::FailedMod` and `recycleModule()` (see
    S2 §1).
  - If `fix/module-instance-lifetime` lands first, also its
    `StoreManager::FailedMods`, `FailedModuleSlot`, `retainFailedModule()`,
    the slot parameter of `Executor::initTable()`, and the start-function
    import checks in `Executor::instantiate()`. If not, S2 replaces it.

### Non-goals

- Moving or compacting objects. Raw `FunctionInstance *` and `DataView`
  pointers make moving impractical.
- Generational collection, and tuning beyond the triggers of `gc-impl`.
- S2: Moving function slots out of their module. A module still frees its
  functions. The collector only decides when.
- Freeing extern boxes in a collection. Only the delete of the last handle of a
  Wasm C API object frees its box, as on `feat/ref-heap`.
- S2: References that the runtime cannot see, such as a
  `WasmEdge_FunctionInstanceContext` pointer that the embedder keeps, or a
  reference in host function state. The C API documentation states the
  rule for them.
- A handshake for a release that breaks the embedder rule (see S2 §2).
- S2: A new lifetime model for the component layer. S2 §12 keeps
  `RefLifetime` and changes its lifetime model in three places.
- S2: A simpler module lifetime that relies on the generations. It needs its own
  discussion.
- The ten commits of `gc-impl` below the GC commit: the AOT intrinsics
  slot, undefined symbols in AOT sections, RISC-V atomics, TSan for JIT,
  and the CI, validator, LLVM, and WASI cleanups. They go to master as
  their own pull requests. Only the stack manager refactor comes along.

### Anti-goals

- The collector frees a slot that a reference can still reach. The generation of
  that reference turns the wrong free into a trap or a null, which still breaks
  a correct program. And it does not protect a pointer that a lookup already
  resolved.
- A slot function, a barrier, or compiled code splits a reference into two
  32-bit accesses.
- The collector keeps only the slot offset at a place where a stale reference
  can occur.
- Code other than the collector frees a struct, an array, or (S2) an
  exception slot.
- S2: A function slot of a module that the owner release manages is freed
  while a reference to it can still be read.
- Test hooks go into production code beyond `Allocator::Hooks` of
  `gc-impl`.
- S2: Memory grows in the common C API pattern: the embedder registers WASI
  once, then instantiates and deletes many modules that store WASI
  functions in their own tables. Each deleted module must be freed without
  a collection, or by a collection that frees it.
- S2: These paths get slower: numeric `global.set`, memory instructions,
  calls inside one module, and calls between modules without a reference
  parameter or result. The only exceptions:
  - A tail call between modules pays one flag check (S2 §2).
  - An indirect or `call_ref` call site writes one callee id into the
    shadow frame of its call. A site with no live reference pushes a
    frame with no slot for it on its path to a resolved symbol (S2 §9).
  - A direct local call to a function that can tail-call another module
    pushes a shadow frame, even with no live reference (S2 §9).
  - A tail call between modules also checks the kept list, if the caller's
    module has a return call that is not `musttail` (S2 §9).
  - In a module whose functions can tail-call another module, the inline
    fast path of `call_indirect` pushes a shadow frame (S2 §9).
  - Every entry from the executor into compiled code pushes an entry
    shadow frame (S2 §9).
  - An unwind that leaves a module runs the transfer check (S2 §2).

  §6 gives the checks for these paths.
- S2: A collection with no released module pending and no tombstone reads
  funcref tables.

## 3. Constraints

### Layout and access

- `HeapHeader` is 32 bytes. Compiled code reads `Generation` and the
  `FunctionInstance` after the header at fixed positions. The collector can use
  `AllNext`, `GrayNext`, and the reserved bytes 1 to 3, and must not move any
  other field.
- A reference is one 64-bit word (`RefVariant` in `include/common/types.h`).
  Null is 0. For an object, the low half is the tagged slot offset, and the high
  half is the generation of the object, which is never 0. An i31 value is odd,
  with a zero high half. In the documents, "word" means the 64-bit value, and
  "slot offset" means its low half.
- A table entry and a reference field of a struct or an array take 8 bytes. A
  value of the operand stack stays 16 bytes, because it can also hold a `v128`
  value. The word holds no type. A non-null reference gets its type from its
  slot offset (`Matcher::getHeapTypeCode` in `include/runtime/matcher.h`), and a
  null reference from where it is used. Compiled code carries a reference as an
  `i64`. So 64-bit atomic operations make slot access coherent on every
  supported target, which is one where the lock-free and alignment checks of S1
  §4 and S1 §5 pass at compile time. And the 128-bit and striped paths of
  `gc-impl` (`include/gc/coherent_slot.h`) do not carry over (S1 §5).
- `RefHeap` lookups are lock-free and do not pin a slot. They compare the
  generation only when they run. A sweep must not free a slot that a mutator
  resolved and still uses.
- On the baseline, runtime copies share one heap through `attachGlobal()`
  and `wasmedge_refheap_attach()`, and C++ plugins receive it through
  `wasmedge_plugin_refheap_attach`. S1 §10 gives the new contract. A process
  can hold more than one controller: each copy that does not attach has its own.
- Any change to the AOT binary layout or to the intrinsic table bumps
  `AOT::kBinaryVersion`.

### Facts of the baseline that shape S2

- The canonical type table is process-wide, append-only, and never
  destroyed (`include/runtime/typetable.h`). A struct or an array finds its
  type through `TypeId`. So the handoff concern about
  `CompositeBase::ModInst` does not apply.
- A function is a slot in the object region, owned by its module
  (`OwnedFuncInsts`). A Wasm function points to its module (`ModInst`).
- An exception is a slot in the object region, owned by the module of the
  frame that caught it (`OwnedExceptionInsts`, `lib/executor/helper.cpp`).
  It points to a `TagInstance`, which the module that defines the tag owns.
  That can be another module. A module keeps every
  exception that it caught until it dies, so a `catch_ref` loop grows
  without a bound.
- `RefHeap` keeps function slots in their own partition of the object
  region (`lib/system/refheap.cpp`).

## 4. Approaches

### How to split the work

1. Staged port (chosen). S1 moves the `gc-impl` protocol, the hardest
   part. S2 adds module lifetime and exceptions. Each stage reviews one
   concern.
2. One big port. It has fewer intermediate states, but it is larger than
   the current 18,000-line GC commit, hard to review and to bisect.
3. A rewrite with `gc-impl` only as a reference. It throws away tested
   concurrency code.

### How to decide module lifetime

1. The collector marks modules (chosen). Marking follows funcrefs to their
   module, and a marked module to its containers and import pins. The
   collector frees a released module that marking does not reach. This
   reuses the roots, barriers, and handshakes of S1, frees cycles with no
   extra code, and needs no count per slot.
2. Reference edges between modules, plus a trial-deletion cycle collector.
   It needs no mutator coordination. But an edge stays until the holder
   dies, and it is a second lifetime mechanism.
3. The store as the unit of lifetime. Rejected, because the C API lets a
   module live in several stores and lets the embedder delete modules one
   by one.

## 5. The model

### The collector

One `GC::Controller` and one `GC::Allocator` serve each shared heap (see
§2). Every executor takes part, whatever its configuration (see S1 §1).

Marking is concurrent and snapshot-at-the-beginning (SATB): it keeps every
object that was reachable at the start of the cycle. A deletion barrier on
every reference store keeps that snapshot (see S1 §6). The store is a
coherent exchange that writes the new value and returns the old one. The
barrier shades the old value, with no safepoint between.

The mutators stop at two kinds of handshake. The first fixes the snapshot.
The second ends marking if no marking work and no unregistration is left.
Otherwise the mutators resume, the coordinator waits for that work, and a
later handshake checks again (see S1 §4 and S1 §5). So a cycle has at least
two stops. The sweep runs after the mutators resume (see S1 §5).

### Objects and owners

In S2 each managed core module gets a node that the collector marks, and a
component unit gets one node for all of its modules (see S2 §1, S2 §12).

| Object | Who frees it | Stage |
|---|---|---|
| Struct or array data slot | The collector, in the sweep (S1 §2, S1 §5) | S1 |
| Exception slot | In S1, the module whose frame caught it, and its payload is a root (S1 §3). In S2, the collector, which destroys the payload first (S2 §8) | S1, S2 |
| Function slot | Its module, as part of the module delete. The C API, for a standalone function. After a plain delete, or the delete of a published standalone function, a module collection frees its tombstone. A tombstone keeps the slot and its type, but no body, standalone function, or module | |
| Tag instance | The module that defines it, not the one that catches. In S2 an exception marks that module through a node id (S2 §1) | |
| Extern box | The Wasm C API, at the delete of the last handle of the object. A box of `WasmEdge_ValueGenExternRef` is never freed | |
| Module instance | Its owner on release. The collector, for a module that escaped or is pending | S2 |
| Module node | The collector, after its module died, once no marker or waiter can read it (see S2 §1) | S2 |
| Table, global, element instance | Its module. The embedder, for one with no module | |

### The life of a module (S2)

1. The module is created with its node, before any of its code runs (see
   S2 §1).
2. A reference to one of its functions or tags leaves its own code, which
   sets `Escaped` (see S2 §2).
3. Its owner releases it. It is deleted at once under invariant 4 (see
   S2 §3). Otherwise it becomes `Pending`, a candidate for collection.
4. A module collection takes the pending modules at its first handshake as
   its cohort, and marks from every other module (see S2 §3 and S2 §4).
   Only cohort members can be condemned in that cycle.
5. The cohort members that marking did not reach are condemned as one
   group. Retirement, at the end of the sweep, detaches the group and hands
   it to finalization (see S2 §5).
6. A mutator thread finalizes the group: it deletes the members, which runs
   their destructors and host finalizers (see S2 §6). The nodes become
   `Done`.

### What the host must guarantee

The guarantees of §2 hold if the host follows this table. A raw context is a
pointer that the C or C++ API returns, such as a function or table context.

| The host has | It can release or use it when | What the value keeps alive |
|---|---|---|
| The owner of a module, as a C API handle or a VM | No call that the host started on it runs, and no call that passes its reference in is starting (S2 §2) | The module and its imports. The release consumes the handle. After it, a pin, a container, or a root that reaches the module prevents its reclamation. S2 §6 and S2 §7 state when an eligible module is destroyed. Its module and container contexts become invalid. A function context stays valid only under another authority, such as a retained funcref of that function (S1 §8) |
| A module that a plain C++ destructor deletes | No store links it, it has no pin, and no call, dispatch, or tag use of it is in progress (S2 §10) | The module and its imports. After the delete, its functions are tombstones that trap |
| A standalone function | No call, dispatch, or use of its function context is in progress, and no call that passes its reference in is starting (S2 §2) | The function. After the delete, a copy in a container or a root is a tombstone that traps |
| A raw context | The caller has an authority for it. For a function context, that is the owner, an import pin, an exporter pin, or a retained funcref of that function (S1 §8). For a module or container context, it is the owner, an import, or a `wasm.h` view of its module (S1 §4). A name in a store is no authority (S2 §10). After the owner release, a new function context comes only from a retained funcref or from an exporter that the caller holds. A tombstone gives none (S2 §10) | Nothing |
| A retained value or an async result | At any time, through the release calls or the handle (S1 §7, S1 §8) | The object, or the module that defines a funcref. Not another module that exports it, a standalone function, or a component unit |
| A core handle or reference of a component unit (C++) | The caller keeps the unit owner alive, releases the reference first, and never passes it out of the unit (S2 §12) | Nothing |
| A plain copy of a `WasmEdge_Value` | Only while one of the rows above keeps its target (S1 §8) | Nothing. The collector does not see it |

### Locks and threads

The locks form one order, from the store locks down to the phase gate, the
gray-list mutex. A registered thread waits for a long lock, such as a VM
mutex, only in a `NativeScope` (see S1 §11). The collector never takes a
VM mutex. So a mutator that holds a VM mutex and no collector lock can
still run a cycle (see S1 §1). Finalization never runs while the thread
holds a VM mutex, with one exception: the inline finalizer of a failed
host-info set (see S2 §6 and S2 §11).

- Collector workers, once started, mark and sweep. They run no finalizer and
  no host callback. Without workers, a mutator runs the cycle (see S1 §1).
- A mutator with no runtime lock finalizes condemned groups (see S2 §6). No
  background thread does it. An embedder that runs all of its code on async
  workers must make the public collect call from time to time (see S2 §7).
- Async workers run invocations for a VM or an executor, and finalize no
  condemned group (see S1 §7). Two exceptions run other destruction on them:
  that inline finalizer, and the delete of a component unit whose last owner
  hold the worker drops (see S2 §6 and S2 §12).
- A normal process exit can block without a time bound. It waits for a claimed
  finalizer on another thread and for an admitted exclusive operation, such as
  a `table.grow`. Attached copies share this wait. For an orderly
  and prompt exit, the embedder first ends its guest and host code. `_exit`
  ends the process with no cleanup. S1 §10
  "Shutdown" states the full contract.

### Terms

- Mutator: a thread that runs Wasm code or touches references, registered
  with the controller.
- Escaped (S2): a reference to one of the functions or tags of the module
  left the own code of the module. The flag never clears (see S2 §2).
- Object collection: a cycle that marks structs, arrays, and exceptions.
- Module collection (S2): a cycle that also marks modules. A cycle whose
  cut finds a non-empty pending list or a tombstone count above zero is
  one, unless its reservation fails or a rule of S2 §5 makes it an object
  collection. Its cohort can be empty.
- Pending, cohort, condemned group, retirement, and finalization (S2):
  see "The life of a module".

### Invariants

1. Only the sweep frees a struct or array slot. The one other way is to
   return a reservation that no lookup ever saw.
2. A slot that a lookup can see has all of its fields set. For a function
   slot, a header lookup, such as a type read, sees a live slot or a
   tombstone. A body lookup sees only a live slot. A tombstone keeps only
   its header (S2 §10).
3. A mutator holds a resolved pointer into a slot only while the reference stays
   in a root (see S1 §3).
4. S2: Four conditions must all hold before a module is deleted at once:
   - its owner released it
   - it has no pin
   - `Escaped` is clear
   - no module collection is active

   "At once" means with no tracing. The destructor can still run after the
   release returns: at a lock depth above zero, in a running finalizer, or on
   a worker, the delete waits in a queue (see S2 §3). The last pin release of
   an async worker never deletes at once.

   A host module on the stack and a module owned through
   `std::unique_ptr` are never released through their owner. Their plain
   C++ destructor deletes them (see S2 §10). An unmanaged module has no
   node. A plain delete, `terminate()`, or the C module-delete call deletes
   it (see S1 §1). In every other case, only finalization deletes a module.
5. S2: A condemned group has no pin into it from outside the group, and no
   pin left from an earlier group.
6. S2: The marker never reads a `ModuleInstance`, a `FunctionInstance`, or a
   `TagInstance`. It reads module nodes, registered containers, and the
   headers of function slots, each protected for the whole cycle.
7. S2: A thread that is finalizing a group never waits for another group.

## 6. Stages and delivery

The commit plans are in S1 §12 and S2 §13, and the tests in S1 §13 and
S2 §14.

### Commit rules

- Each item of a commit plan names the sections that hold its rules.
- Three test matrices hold, and the release evidence uses their names:
  - Per commit: the branch workflow of S1 §12 builds the commit and runs the
    full suite on x86-64 Linux with one compiler, LLVM on, in the
    interpreter, AOT, and JIT modes. It skips only the tests that the
    behavior matrix of the commit marks deferred or disabled.
  - Stage head: the S1 head and the S2 head also run every configuration
    of "Test environment and merge evidence".
  - Merge: the jobs of that section run on the last commit.
- A commit that adds a mechanism keeps it inactive until the commit that
  converts its last user.
- The S1 build guard (see S1 §12) covers the trees from S1 commit 2 to S2
  commit 8. A default configure of such a tree fails, so no release job can
  build it. A developer can still opt in and build a binary. The guard marks
  that binary and gives it no install or package target. It does not stop a
  copy of the file.

### The behavior matrix

Each commit message carries a behavior matrix. It says, for each row below,
whether the commit has the old or the new behavior. It also says which
tests of the full suite are active, deferred, or disabled. "Code only" means
that only unit tests reach the code. "Gate closed" means that the code is in
place and one switch keeps it off. "On" means active.

| Commit | Compiled ABI | Barriers and polls | Snapshot, restore, and dumps | Collection | Async and stop | Fast deletes | Exception owner | Teardown gate |
|---|---|---|---|---|---|---|---|---|
| S1 1 | Old | None | Old | None | Old | Old | Module | Old |
| S1 2 | Old | Code only | Old. Windows as code only | Gate closed | Old | Old | Module | Old |
| S1 3 | Old | Code only | Old. A trap during a legacy compiled loop dumps with no wait | Gate closed | New in the interpreter. Compiled code keeps the baseline stop, which stops one invocation | Old | Module | Old |
| S1 4 | New | On | New | Object collections | New everywhere | Old | Module, rooted | Old |
| S2 1 | New | On, with escape checks | New | Object only | New | S1, plus pins and `Escaped` | Module, rooted | Old |
| S2 2 | New, with transfer checks | On | New | Object only | New | As S2 1 | Module, rooted | Old |
| S2 3 | New | On | New | Object only | New | As S2 1 | Collector | Old |
| S2 4 to 7 | New | On | New | Object only | New | Each converted owner path | Collector | New on each converted path |
| S2 8 | New | On | New | Object and module | New | All paths | Collector | New |
| S2 9 | New | On | New | Object and module | New | All paths | Collector | New, guard removed |

### Async stop in S1 commit 3

In S1 commit 3, the stop of an async invocation and the readiness of a handle
are new. The interpreter follows the new per-invocation rule. Compiled code
keeps the weaker baseline guarantee. It checks the shared `StopToken` of its
execution context, and commit 3 still writes that token at every stop. So a
running compiled loop stops as today, also in an artifact that the baseline
`e4284a28a` compiled. Commit 3 does not change the compiled ABI, so its own
artifacts match the baseline. The baseline writes binary version 4, the same
base version as `master` and the 0.19.0 pre-releases, whose artifacts keep
pointer references. Version 4 also covers older, incompatible variants of
`feat/ref-heap`. CI builds one fixture of each variant:

| Fixture | Producer | Variant |
|---|---|---|
| Wide reference | `ee0d934ac`, the parent of `b30ccb206` | Artifacts from before `b30ccb206` use references wider than one word |
| Old proxy | `b30ccb206`, the parent of `faa6d5038` | Artifacts from before `faa6d5038` use the old scalar proxy signatures. The fixture has 32-bit references |
| 32-bit reference | `c7b162b78`, the parent of `ac0a0244a` | Artifacts from before `ac0a0244a` use 32-bit references with no generation. The fixture has the proxy signatures of the baseline, except for the width of a reference |
| Pointer reference | The tag `0.19.0-alpha.2` | Artifacts of `master` and the 0.19.0 pre-releases use pointer references |

All four write version 4, so a filename cannot show the producer. The base also
includes `master` `db2c2a76a`: a compiled function with more than one result
returns them through a buffer of the caller. Upstream kept version 4 for this
change, so a version 4 artifact with such a function from before `db2c2a76a` has
another ABI than the base too. The version 5 of commit 4 refuses every version 4
native library. CI makes each fixture in its own build tree and writes a
manifest entry for it: the producer commit, the target, the heap mode, the
format (universal Wasm file or native library), and a SHA-256 of the file. The
version word (`include/aot/version.h`) and the loader checks
(`lib/loader/loader.cpp`, `lib/loader/ast/section.cpp`) cannot tell these
variants apart. So commit 3 supports only artifacts of the baseline. The loader
of S1 commits 1 to 3 accepts each variant, and to run an older one there is
undefined. The rule is a precondition of the test harness: it runs only
artifacts that the same tree or a build of `e4284a28a` made. Before it loads a
stored artifact, the harness checks its manifest entry. It refuses a file with
no entry, a different hash, or another producer, target, heap mode, or format
than the test expects. An artifact that the test compiles in the same run needs
no entry. The test writes it to a new directory of that run, so a file of an
earlier tree never stands in for it. The same check holds on every later tree,
for stored artifacts of any version, also the S1 fixture of S2 commit 2. The
workflow of S1 §12 allows only checkout and toolchain setup actions, so CI
restores no compiled artifact. The 0.18 releases have version 3, and the loader
refuses their artifacts. `master` and the 0.19.0 pre-releases have version 4,
and the final 0.19.0 release will have it too if `master` does not raise it
first. So their artifacts share the problem. Commit 3 supports none of them.

From commit 4, the version bump refuses every version 4 variant, and so
also the artifacts of `master`, the 0.19.0 pre-releases, and a final 0.19.0
release with version 4. If `master` raises the version before the merge, the
bump of each stage takes a value that no release or `master` used. A refused
universal Wasm file runs in the interpreter with a warning, and a refused native
shared library fails to load (S1 §6). The bump of S2 gives S1 artifacts the same
two results.

In commit 3, the first compiled check of any invocation of
that executor takes the token with an exchange to zero. Only that invocation
stops, and it can be one that started after the stop.

The commit 3 test runs two concurrent compiled invocations of one executor. Each
spins in a guest loop with no host call, so its next poll is the legacy
shared-bit exchange. The words are in a shared memory. On loop entry each loop
writes its own readiness word with `i32.atomic.store`. The test thread reads
both words with sequentially consistent atomic loads, and raises the stop only
after both are set. Which one takes the token is a race, so the test checks only
that exactly one stops. Then the test writes the exit word of the other loop
with a sequentially consistent atomic store. Each loop reads its exit word with
`i32.atomic.load` in every iteration, so that invocation ends without the shared
stop bit. Only commit 4 tests the exact outcomes of the new compiled check: the
two earlier invocations stop, and a later one runs to its end.

### Exceptions in S2 commits 2 and 3

The transfer check lands in S2 commit 2, while modules still own
exceptions. Commit 3 moves them to the collector. So no intermediate tree
has a collector-owned exception without the check. The build guard keeps
this span out of any release. The gap tests stay disabled until S2 commit 8.

### What users see

The change notes are built from this table. The sections hold the rules.

| Surface | Change | Stage | Rules |
|---|---|---|---|
| C and C++ | A plain getter returns null for a struct, an array, or (S2) an exception. The `*Retained` getter returns the value | S1, S2 | S1 §8 |
| C and C++ | A struct, array, or (S2) exception or funcref result is retained until the caller releases it, or the producer ends. A single release returns `true` if it matched a root, the array release returns the number that it consumed, and the release of all roots returns nothing. A release matches by value, so a duplicate release can consume another live root with the same bits | S1, S2 | S1 §8, S2 §10 |
| C and C++ | `WasmEdge_GlobalInstanceCreate`, `WasmEdge_TableInstanceCreateWithInit`, and `WasmEdge_TableInstanceCreateWithInitAndSizeLimit` refuse a concrete heap type | S1 | S1 §4 |
| C and C++ | `VM::stop` and `Executor::stop` stop each invocation of their producer that started before the call. The invocation sees the stop at its next poll. A host function and a nested invocation of another producer run until they return | S1 | S1 §7 |
| C and C++ | An async handle is ready when its results are stored, and its worker can still hold its pin after that | S1 | S1 §7 |
| C and C++ | Normal exit can wait for host code. On Windows, an exit from a DLL build waits for nothing and abandons a running cycle, because `ExitProcess` ends the other threads first | S1 | S1 §10 |
| C and C++ | A deleted module can live on while the runtime references it | S2 | S2 §3, S2 §10 |
| C and C++ | A pending module can run a synchronous call through a retained funcref. An import of it fails, and so does an async launch on its function context. A named launch through a live module that exports it works | S2 | S1 §8 |
| C and C++ | An async launch binds its target at the launch. A one-shot run and a component call still bind on their worker | S2 | S1 §7, S2 §3 |
| C and C++ | A registered host module accepts no new exports. A name is deleted only by the VM that registered it | S2 | S2 §3 |
| C and C++ | In a finalizer, a VM cleanup, a VM delete, or an async wait is refused. A C++ `~VM` or `~Executor` there aborts | S2 | S2 §6 |
| C and C++ | From the first compiled call, the runtime owns the fault signals and never gives them back. Install your own handlers before it, or chain to the runtime. A retry after a failed install is an install too. Some flags of an earlier handler are not kept | S1 | S1 §6 |
| C and C++ | With automatic coredumps on, native code must not write, grow, or shrink a non-shared memory while another thread runs an invocation of a module that has it in its index space. This covers imported instances in every VM that shares them. The `--enable-coredump` and `--coredump-for-wasmgdb` options turn this contract on too | S1 | S1 §9 |
| C and C++ | With automatic coredumps on, native code must not write a numeric global in the same scope | S1 | S1 §9 |
| C and C++ | A coredump omits the bytes of each shared memory and lists it in a custom section | S1 | S1 §9 |
| C and C++ | A replaced global `operator new` or `operator delete`, or an installed `new_handler`, must call no WasmEdge API. It must not wait for another thread that is in a WasmEdge call, or for an event that such a call must reach first | S1 | S1 §11 |
| C++ | Every embedder and plugin must be rebuilt. Some accessors change or go | S1, S2 | S1 §8, S1 §10 |
| C++ | `StoreManager::registerDefinition` takes a `std::shared_ptr` to a const component definition. The store and each unit that binds the definition hold a share. A registered definition must not change | S2 | S2 §12 |
| Plugins and other runtime copies | The two old attach hooks stay exported but always fail, also for a binary that still links. The new attach must come before the copy uses the heap or the type table. A late attach fails. A refused library stays loaded until exit, so the embedder bounds the number of distinct images that it loads. With the MSVC runtime, a replacement `operator new` in one image is not detected and not supported | S1 | S1 §10 |
| Plugins and other runtime copies | An independent copy fails to load a native AOT library that another copy already admitted | S1 | S1 §10 |
| `wasm.h` | `wasm_store_delete` never waits. From its return, a new top-level call to a host function of the store traps. No other thread can be about to use a wrapper of the store | S2 | S2 §11 |
| `wasm.h` | If a call runs in the store, the close takes the store object. The end of the last such call makes the close ready, and the close can run later on another thread. The engine must outlive each operation on the store, but not the close | S2 | S2 §11 |
| `wasm.h` | A callback environment lives until its finalizer runs, which can come after the close | S2 | S2 §11 |
| `wasm.h` | Host callbacks and wrapper calls can run on one store from several threads. The embedder orders each numeric global write and each memory grow with every other access to that item. Loading, validation, and instantiation stay one thread per store | S2 | S2 §11 |
| `wasm.h` | A non-null wrapper that is not a `wasm_foreign_t` fails a conversion to `externref`, by the failure rule of each call. It never becomes null. `wasm_global_set` has no error result, so it only leaves the value. Only a `wasm_foreign_t` goes through a guest and comes back. In the other direction, a guest struct or array held as `externref`, a box from the WasmEdge C API, and a box whose last host handle is gone come to the host as null, as a guest null does | S2 | S2 §11 |
| `wasm.h` | Every `*_copy` call returns a new wrapper that compares equal to its source, or null on a failure. An immortal trap returns itself | S2 | S2 §11 |
| `wasm.h` | A copy of a reference holds its own root. A copy of an exported view shares the pin of its source, a copy of an instance shares its owner, and a copy of a module shares its AST. The delete of the source leaves the copy valid | S2 | S2 §11 |
| `wasm.h` | Host info set through a copy does not show through its source. For a `wasm_foreign_t` it shows through every wrapper of the object, as before | S2 | S2 §11 |
| `wasm.h` | A host object lives while a wrapper in any store, or a global wrapper that set it, holds it. After that its finalizer runs, and an `externref` that a guest still holds reads as null. A host object that a callback returned lives until the store of the callback closes, for C and C++. Copies of a `wasm_global_t` no longer share the object that a set keeps. The wrapper that made the set keeps it, and so does each copy made from that wrapper after the set. A copy made before the set does not | S2 | S2 §11 |
| `wasm.h` | The runtime deletes the result wrappers of a C callback. A callback that returns a wrapper that it keeps must return a copy | S2 | S2 §11 |
| `wasm.h` | In C++, an `own<T>` or a `Val` that holds a wrapper of a closed store is given up with `release()` or `release_ref().release()` and never destroyed, as before. An owner is dead from the start of the store delete, also when the close runs later on another thread. The runtime gives up only the owners of that store in the result entries of a top-level `Func::call` | S2 | S2 §11 |
| Components | A host capture must be inert. After an aborted wait, a host body must free its data and return. A component name is deleted only by the VM that registered it | S2 | S2 §12 |
| AOT files | Compile again. An old universal file runs in the interpreter, and an old native library fails to load | S1, S2 | S1 §6 |

Tests of the old contract change in the same commit as the rule. They are the
plain-getter tests of `feat/ref-heap` (S1 §8), the two failed-instantiation
tests of `wasm.h` (S2 §13), the `wasm.h` test of a function wrapper in an
`externref` table (S2 §13), the `wasm.h` test that boxes a wrapper address (S2
§13), and the direct heap-attach tests (S1 §10). Any other
test change needs a reason in the commit message.

The change notes name, for each row, the commit that brings it. They also name
at least one test of the new behavior, from S1 §13 or S2 §14. They name one test
of a refusal or of the kept old behavior too. If such a test needs a later
commit, the behavior matrix of each earlier commit marks it deferred.

### Test environment and merge evidence

The full suite runs with LLVM on, in the interpreter, AOT, and JIT modes,
and also in chunk mode, as the CI of `feat/ref-heap` does. Module tests
use a heap-allocated provider module with a finalizer that sets a flag, as
`test/vm/VMTest.cpp` on `fix/module-instance-lifetime` does. A test that
does not need the GC proposal runs with the proposal on and off in
`Configure`.

The merge evidence of each stage also includes:

- An interpreter-only build (`WASMEDGE_USE_LLVM=OFF`), the armv7 job of
  `feat/ref-heap` as a 32-bit host, and both heap modes on x86-64. A 32-bit host
  has only chunk mode. The armv7 job skips `wasmedgeVMTests` and filters some
  targets. So each focused test is in a target that
  `.github/scripts/run-armv7-tests.sh` runs, and a compiled one joins its
  filter. Each of these runs the focused tests: the unregistration protocol, the
  slot exchange races, and a collection that one executor starts while another
  executor with the GC proposal off holds a struct. S2 adds the last-pin release
  races.
- Compiled-path tests where LLVM is available.
- Combined configurations, each running the slot race and attach tests
  together:
  - x86-64 in AOT and JIT, with a separately linked attached copy in the
    same mode, and nested host calls through that copy. The attached copy
    uses the signal handler of the host, and an independent copy installs
    its own.
  - AArch64 in AOT and JIT.
  - armv7, interpreter.

These jobs must pass before the merge. The names are those of
`.github/workflows` at `e4284a28a`:

| Job | What it shows |
|---|---|
| `ubuntu-24.04`, Debug and Release, GCC and Clang | The full suite in every compiler mode. The Debug jobs run the debug assertions |
| `ubuntu-24.04-refheap-chunk` | The full suite in chunk mode |
| `ubuntu-20.04` on aarch64, and macOS on arm64 | The weak memory order, and AOT and JIT on AArch64 |
| `build_for_armv7.yml` | A 32-bit host |
| macOS and both Windows jobs | The fault handlers, the library pins, and the layout digest of each toolchain (S1 §6, S1 §10). The MSVC job also proves the condition of the MSVC rule of the allocation-domain check (S1 §10) |
| New: `WASMEDGE_USE_LLVM=OFF` | The interpreter-only build |
| New: ASan with LSan, x86-64 Linux, Clang | Every test that names ASan or LSan, with LLVM on |
| New: TSan, x86-64 Linux, Clang, LLVM off | Every test that names TSan, and the GC, executor, and component tests. The full suite is optional, and JIT under TSan is a non-goal (§2) |

The jobs run on the last commit, which has no build guard. At the S1 head, a
guarded tree, the branch workflow of S1 §12 runs the same configurations itself.

A flat heap can fall back to chunk mode (S1 §1). So a test asserts
`RefHeap::getGlobalMode()` on x86-64 Linux: chunk in the chunk job, and flat in
every other job.

A platform with no job here builds as today, but the change claims no test
evidence for it.

### Performance acceptance

- Identical IR, per opcode. The compiler tests compare the IR fragment of
  the opcode, bounded by markers, with the baseline. This covers only a
  numeric `global.set`, a memory instruction, and a numeric direct local
  call to a function that cannot tail-call another module. Polls and stop
  checks elsewhere in the function go into the budget.
- A structural check, per opcode, for the inline fast path of `call_indirect`.
  The baseline uses a plain `i64` load of the entry
  (`lib/llvm/compiler/function_compiler.cpp`). The new path reads it with
  `load atomic i64` and acquire order. In a module without a cross-module tail
  call, the tests check for no shadow frame push and no new call. Its cost goes
  into the budget.
- A structural check for calls between modules. For a numeric function type, a
  plain `call` of an import has the same IR as the baseline on its normal
  return edge. The test reads the optimized IR.
- A check that an object collection reads no funcref table: the predicate test
  and the debug assertion of S1 §13 ("§4 Containers").
- A measured budget, per invocation, for the other exceptions in the
  anti-goals of §2, which include the `tail` fallback path. The budget also
  covers the polls at function entry and at loop back edges, the stop
  check of S1 §7, and any workers that start.

A fixed benchmark set measures the budget in the interpreter, AOT, and
JIT, with no GC proposal in use:

- a numeric loop with a back edge in every iteration
- a memory loop
- direct local calls
- calls between modules with no reference
- a same-module `call_indirect`
- the `tail` fallback path
- the time from process start to the first finished `execute`, which is the only
  benchmark that includes the worker start. It runs cold, once with a
  successful worker start and once with a failed one

A tail-chain series measures the kept list of S2 §9 in AOT and JIT. One entry
tail-calls once through N distinct modules, with N of 10, 100, 1,000, and
10,000. The functions alternate between two fixed types, `(i32 i64) -> i64` and
`(i64 i32) -> i64`. So each call uses the `tail` hint, and every argument fits a
register. Before it times a series, the benchmark checks the lowering of each
site as in S2 §14. A series with a declined hint is reported as declined. For
each N, the report gives the time per transfer and the peak capacity of the kept
list in bytes. It also gives the peak count of its live entries. A run that
traps, such as on stack exhaustion, gives no time. The report marks that sample
as unavailable and names the trap. It also gives the time of the collection
after the return that frees the N modules. The search cost grows with the square
of N by design. So the 3 percent tolerance does not apply. The series reports
absolute costs and `e4284a28a` side by side, and the merge needs the approval of
the owner.

An interpreter loop of reference operators and
numeric pushes measures the zero-filled stack writes of S1 §3. Two VMs on
two threads take and release retained roots in a loop, to measure the
contention of the shared root registries and the controller.

The collector reserves a group record sized by the pending count before the
mutators stop, and the end step writes one sample per node per request. The
merge evidence reports both as separate timings, with a cohort of 10,000
released modules and 100 overlapping requests. Each try of a cut makes at most
one reservation, and each request allocates one sample array. A resize abort
frees its reservation before the retry (S2 §5). So the evidence also reports the
number of tries, the total time of a cut with its retries, and the peak bytes of
the reservations and samples.

Retirement and the sample writes hold the release lock. Their cost is
separate from the stop of the mutators. So the evidence times each section of
the S2 §5 end step under that lock. They are retirement (end step 1), the node
frees and the samples (end step 3), and the completions (end step 4.2). It runs
the cohort twice. In the sparse run, each module has one import edge and
one table. In the dense run, each module imports from 16 other cohort
modules and owns 16 tables and 16 globals. The requests race the cut. So
for each end step the report gives the number of requests that it
completed and the samples that it wrote.

The collector stops every executor, so the merge evidence also reports these
values for that cohort, as the median, the 99th percentile, and the maximum:

- each stop of the mutators, and the number of stops in a cycle
- the time that the release lock is held
- the latency of an `execute` in a VM that releases nothing
- the time from a request to its return
- the time from the end of a cycle to the last finalizer of its groups

One set of values is from 100 cycles with that cohort. A second set is from a
small workload. For ten seconds, one VM calls `execute` again and again on a
numeric loop of about one millisecond. A second VM keeps 100 structs and makes
the public collect call every ten milliseconds. Each stop, each `execute`, and
each collect call gives one sample. This workload releases no module, so the
report marks the release lock time and the finalizer time as not applicable.
Each version runs the same workload with the same counts, and only the collect
step differs. On `e4284a28a` it does nothing at the same times. On the S1 head
it is the collection request of the controller, and on the S2 head the public
collect call (S2 §6). The report compares the `execute` latency of the three
builds. The baseline has no cycle, so the stop and collect times are absolute
costs with no tolerance. The merge needs the approval of the owner for both
sets.

The tolerance and the noise policy:

- The median of each benchmark must stay within 3 percent of its baseline,
  and the start-up time within 5 milliseconds.
- Each result names its compiler mode.
- The benchmark runs on one dedicated runner, pinned to fixed cores, with
  frequency scaling off where the runner allows it.
- The three builds of "Baselines" alternate, ten runs each. If a median is
  outside its tolerance, the set runs again once with thirty runs each, and
  that result counts.

### Baselines

- The baseline accesses reference slots with plain 64-bit loads and stores. So
  every result compares with a build of `e4284a28a` on the same runner. The
  owner approves only results that were measured against this base.
- Compatibility, the change notes, and the API tests use `feat/ref-heap` at
  `e4284a28a`. That tree already refuses a standalone table with a concrete heap
  type only in the calls with no initial value
  (`WasmEdge_TableInstanceCreateWithSizeLimit` in `lib/api/wasmedge.cpp`). So
  the change notes for the rule of S1 §4 list the global and the two table calls
  with an initial value.
- A benchmark of an API that the port adds, such as the retained-root
  benchmark, has no baseline. It reports an absolute cost, with its API,
  its graph shape, and its compiler mode named.
- The performance report has three builds: `e4284a28a`, the S1 head, and the S2
  head. The tolerance applies to each head against `e4284a28a`, so small losses
  of the two stages cannot add up past it. The report also gives the S2 head
  against the S1 head, with no tolerance.
- The three builds run on the same runner and use the same compiler, flags,
  LLVM version, and heap mode. The report names them.
- The baseline has no collector workers. The two stage heads start their
  workers by the policy of S1 §1, with the same worker count, which the
  report names. The tolerance applies to each of these scenarios of a head:
  - Cold start with workers: the start-up benchmark with a successful start.
  - Cold start with no worker: the start-up benchmark under the thread
    limit of the S1 §13 startup tests.
  - Warm workers: every other benchmark, after
    `WasmEdge_RuntimeStartCollector()` succeeds before the timed runs.
  - No worker: every other benchmark under that thread limit, with
    caller-driven cycles (S1 §1). Each outermost public entry tries the start
    again, so each run records its number of failed start attempts.
- The pull request records every result. A result outside its tolerance
  blocks the merge until the owner accepts it.

### Inventories in the pull request

Five rules hold only if their list of places is complete. The pull request
contains each list, as a table with one row per place. A row names the authority
that protects the place (an owner, a pin, a root, or `Escaped`), and a test or a
review check for it:

| List | Rule | Where to start |
|---|---|---|
| Every place that drops an owned module | Owner release (S2 §3) | The resets and assignments of `unique_ptr<ModuleInstance>` in `lib/vm`, `lib/api`, and `lib/executor` |
| Every place that makes or stores a reference | Escape check (S2 §2) | The callers of `RefHeap`, the setters of S1 §8, and the intrinsics of S1 §6 |
| Every compiled call and tail call | Callee field and transfer check (S2 §9) | The control flow of `lib/llvm/compiler` |
| Every public read of a module, container, or wrapper after a lookup | Named queries and raw results (S2 §3, S1 §8) | `lib/api/wasmedge.cpp`, `lib/api/wasm_c.cpp`, and `lib/vm/vm.cpp` |
| Every place that resolves or keeps a function body pointer, also on refused and unmanaged branches. The row names the event that ends the pointer and the authority for the whole span | Body lifetime (S2 §2, S2 §9, S2 §10, S2 §11) | The callers of `getFuncInst()`, the `wasm.h` funcref wrappers, the lazy JIT miss handler, and the type queries of `include/runtime/matcher.h` |

Each stage adds the rows for its own rules. The lists are complete and reviewed
at S2 commit 8, which turns on module collections. A row added later says
whether the trees since that commit were wrong or only the list was.

### Both sides of every scenario

Each focused test of S1 and S2 asserts both sides where they can be
observed. The object, module, slot, node, or group stays usable while a
legitimate root, pin, or owner exists, and is reclaimed once that
authority is gone. A check only that a finalizer ran, or that nothing
crashed, is not enough. Each targeted case stays with the stage that
provides its API and hooks:

- the reservation overlap (S1 §2)
- the in-place stack conversion (S1 §3)
- the host tail call and `CallingFrame` (S2 §4)
- the pressure loop over a pending graph that a cleared table emptied. It
  waits for `Idle`, then reads the installed function-slot counts (S2 §7)
- the startup and shutdown commit races (S1 §1 and S1 §10)
- a tombstone that a funcref table holds with no pending module (S2 §10)
- the trigger with no worker: a cycle on the caller (S1 §1), and the
  public collect call from a host callback in a locked VM, which returns
  the deferred status and runs no queued work. The same call at lock depth
  zero also drains the node-less work at or below its sequence cutoff
  (S2 §6)

### Deterministic races

A seam is a point where a test can hold a thread. A cut point is the moment
in a race where the test wants each side to stand. A deterministic test
names the seam that holds each side at the cut point. Other tests are not
deterministic. No new
hook goes into production code. Of the test hooks of `gc-impl`, only
`Allocator::Hooks` stays. `Executor::setPreHostCallHook` and
`GC::PhaseObserver` go (S1 §1). The seams:

| Seam | What it can hold |
|---|---|
| `Allocator::Hooks` of `gc-impl`: `PreCycle`, `TracerPause`, `PreTerminationCAS`, `SweepPause`, `PressureRetry` | `PreCycle`: after the cycle holds the exclusive token, before it leaves idle. `TracerPause`: at the top of tracing one object, before it shades the children. `PreTerminationCAS`: before the termination check. `SweepPause`: at the top of the sweep, before any free. `PressureRetry`: before each pressure retry |
| A host function that blocks on a latch that the test controls | A thread in a `NativeScope` between two of its own API calls: between a root insert and a removal, between a pin and a release, during a handshake |
| A host finalizer that blocks on a latch | A thread in a module destructor, a group finalization, or a delete at once |
| A test-binary replacement of `operator new` that fails a chosen allocation | An allocation failure at a named step, such as the name entry of a registration |
| A subprocess with a resource limit | A failed thread start |

No seam holds a thread in these windows:

- after the first free of a sweep
- between the first cut and the scan of one given registry
- between a visit claim and its entry lock

A test that needs one of these windows is a best-effort race.
It repeats the race many times with no seam and accepts any interleaving,
and its name and comment say so. After each run it checks the result that every
legal order must give:

- A call or a read through a reference reaches the object that was stored.
  In a race with a plain or a standalone delete (S2 §2, S2 §10), it can reach
  the typed tombstone instead, and a call traps. The test records which one
  it saw.
- Nothing that a root, a pin, or an owner holds is freed.
- Each finalizer runs exactly once. At the end the test drops its roots, joins
  its threads, and waits for `Idle` with no lock held. Then it collects until
  the objects and modules that it names are gone, at most three times. S1 tests
  use the collection request of the controller, and S2 tests the public collect
  call.
- A shutdown test that abandons work on purpose skips the finalizer and
  collection checks. It checks only that no finalizer runs twice.
- The run ends before a deadline.

If the test can observe the order, it logs how often each order occurred. A run
that saw only one order does not fail. Three races also need a second test that
runs the whole of each side, one after the other, in both orders: the reuse of a
slot against a stale read, a publication against the last pin drop, and a
shutdown against a sweep. These ordered tests check only the end points. Only
the best-effort race and the review of the span cover a thread that stands
inside the other side. A best-effort race can pass without the overlap that it
targets, also a pressure or shutdown test with no seam. So its comment names
that overlap and says whether its log can show it. No test uses a hook for a
window that the hook does not hold.

### Positive checks for spans with no safepoint

The absence of a hook does not prove that a span has no safepoint, so each
such span gets a check:

- Compiled spans. The compiler tests read the optimized IR on every path of
  these spans, exceptional edges included. They fail on any call that is not on
  an allow list. The list has LLVM intrinsics and runtime intrinsics that do not
  park. So a new intrinsic fails until a reviewer adds it. Each listed runtime
  intrinsic raises the no-safepoint depth of the C++ spans below, so a debug
  build also catches a helper that parks under it. The spans:
  - On every resolved direct path, one span from the first acquisition of
    the callee to the write of the callee field. The first acquisition is
    the table read for `call_indirect`, `return_call_indirect`, and the
    inline fast path. It is the call of `kRefGetFuncSymbol` for `call_ref`
    and `return_call_ref`, and the call of `kRefFunc` for an imported
    `return_call`. A lazy local call or `return_call` writes no callee
    field. On a cache hit, its span runs from the acquire load of its cache
    to the call. A miss materializes code, so the next item covers it.
    The span includes a tail call that grows the kept list with native
    allocation (S2 §9). The test lists each of these paths, and a path with
    no span found fails.
  - On a path that materializes code, three spans (S2 §9): from the read
    to the root, with no safepoint, then the rooted materialization, which
    can park, then from the handoff to the poll, with no safepoint.
  - From the push of the reference buffer of the compiled catch to the
    call of `kCatchPop`. The catch proxy can collect, so the check stops at
    its call.
  - From the return of `kCatchPop` to the loads from its buffers.
  - From function entry to the entry poll.
  - S2: From the return of a compiled call between nodes to the end of its
    transfer check, on the normal and the exceptional edge (S2 §9).
  - LLVM can decline a `tail` hint after this check. That changes no span.
    Only the native return sequence of the caller runs after such a call,
    and it does no GC operation (S2 §9).
- C++ spans. A debug build keeps a per-thread no-safepoint depth. The load
  and root of a getter, the publication of host results, and the fallback
  resolution of S2 §9 raise it. A poll, a `NativeScope` entry, or an
  allocation that can collect asserts that the depth is zero. This is a
  debug assertion, not a test hook, and the tests run in debug builds.

Some cut points have no seam by design, because their span has no
safepoint:

- the direct compiled call span above
- from a load to its root in a `*Retained` getter or a Wasm C API read
- an update of a registry and its shade under the registry mutex

Other cut points lost their window in
this design, such as the store teardown of S2 §3, which now holds both
locks across its detach. Their tests are labeled best-effort races, and
the review checks the span.

Other rules for race tests:

- Every value that a test places in a root location is fully written
  (S1 §3).
- A test whose outcome can depend on a numeric value that matches a reference
  encoding uses values that are not the whole word of a live object, or that
  have a nonzero byte above bytes 0 to 7 (S1 §3). A test that builds a false
  root from a number uses an `i64` with the whole word.
- Repetition and pause measurement stay as extra evidence.

## 7. The documents

Read the overview first, then S1, then S2. Use the decisions document as a
reference.

- Overview (`2026-12-01-process-wide-gc-on-ref-heap-design.md`, this
  document): the intent, the goals, the constraints, the approaches, the
  model, and the delivery rules for both stages.
- S1 (`2026-12-01-gc-stage1-collector-design.md`): the collector of
  `gc-impl` on the reference heap, with structs and arrays under it, and
  the S1 commit plan, tests, and items left to the builder.
- S2 (`2026-12-01-gc-stage2-module-lifetime-design.md`): module lifetime,
  with exceptions under the collector, and the S2 commit plan, tests, and
  items left to the builder.
- Decisions (`2026-12-01-gc-ref-heap-decisions.md`): the decisions of the
  designer, with their reasons.

A rule in S1 that only S2 adds carries the mark S2. A rule without a mark
in S2 belongs to S2. If two texts differ, this order decides:

- For a mechanism that S1 introduces, its S1 section holds the rule. This
  includes a detail with the mark S2.
- For a mechanism that S2 introduces, the S2 section holds the rule. A text in
  S1 with the mark S2 and a link to S2 is only a summary.
- The overview and the decisions document are summaries of both. Only the
  delivery rules of §6 are defined here.
