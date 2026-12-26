# Design: stage 2, module lifetime on the reference heap

This document describes stage 2, in which the collector decides the moment of
a module's death. It builds on the stage 1 document,
`2026-12-01-gc-stage1-collector-design.md`. The overview,
`2026-12-01-process-wide-gc-on-ref-heap-design.md`, gives the intent and the
model.

## 1. Module nodes and lifetime from creation

Stage 2 adds module nodes, the escape flag, release through the owner, module
collections, and finalization. Exceptions move under the collector. A module
node is a small collector-owned record with the lifetime state of one module.
Invariant: a node stays allocated while any marker, waiter, or destructor can
still read it.

### The node

Each module gets a node, allocated apart from the module. It holds:

- The lifetime word. `RefLifetime` moves from the module into the node.
- The module mark, a 64-bit epoch (§4).
- The provider edges, as node pointers, with a node lock. They replace
  `Providers`. Each edge names a distinct provider and holds one import pin on
  it (§3).
- The finalization state: `Live`, `Pending`, `Deleting`, `Condemned` with its
  group, or `Done`. `Deleting` means chosen for a delete at once, until its
  destructor ends. It covers `DeletingQueued` and `DeletingRunning` (§3).
- A `Dead` flag. The destructor sets it after the module's functions and
  containers are gone (§4).
- A hold count.

### The lifetime word

One atomic 64-bit word holds:

- The owner bit.
- A 30-bit import pin count. An import pin is only a marking edge, so an import
  cycle can still be freed.
- A 30-bit async pin count. An async pin makes the module a root.
- The flags `Escaped`, `Pending`, and `Closing`.

An overflowing increment fails with an error and never carries into the next
field: too many importers for an import, or too many calls for an async or named
pin. A decrement below zero is a bug, and a debug build asserts.

The field widths are template parameters of the word and the id type, so unit
tests reach the overflow and rollover bounds quickly with narrow widths.
Production uses the defaults and has no test hook.

### The node table and ids

Nodes live in a process-wide node table. A full id is a 32-bit index and the
32-bit generation of the entry, which goes up at each reuse.

- Index zero and generation zero are never used. Zero means no node.
- An entry whose generation reaches the maximum is retired, so an old id never
  matches a new node. This costs one entry per four billion reuses.
- A function slot header and a shadow frame's callee field hold the index only.
  The node outlives both while they can be read (see below and §9).
- An exception and an unwind record hold the full id, because they can outlive
  the module.

The table grows in fixed chunks and never moves an entry, so a reader needs no
lock. The chunk directory, one array of atomic chunk pointers, is reserved once
as virtual memory for the largest index. With chunks of 4,096 entries, a 64-bit
host reserves 2^20 pointers, 8 MiB of address space. A 32-bit host caps the
index at 2^24, 4,096 pointers in 16 KiB, which fits in a chunk-mode 32-bit
process. The id field stays 32 bits on both.

Under the release lock, a new chunk gets generation one and a cleared state in
each entry, then a release store of its directory pointer. An index reaches a
reader only later, through a header, an exception, a frame, or a container
written after the node existed. The reader loads the pointer with acquire order.
A null pointer is a bug: a debug build asserts, and a release build marks
nothing for that index.

### Node fields that a marker reads

The generation, `Dead`, and the finalization state, including `Condemned`,
change only under the release lock, with release stores. The marker loads them
with acquire order. The first cut takes the release lock, so its markers see
every earlier change. During the cycle, `Dead` keeps the node, `Condemned`
happens only at the end step (§5), and no entry is freed or reused. So a marker
compares the generation of a full id and then uses the node. An object
collection does not mark modules and never resolves an id.

### Where the marker finds a node

The module points to its node. For a function or a tag, the marker reads the
node from a place that stays readable for the whole cycle, never the object.

- A function slot. The index is an atomic 32-bit value in
  `HeapHeader::GrayNext`, which no gray list uses in a function slot and which
  `~FunctionInstance` does not touch. S2 makes the field a
  `std::atomic<uint32_t>`. The slot state bits `Published`, `Deferred`,
  `Retiring`, `Tombstone`, the tombstone mark bit, `Unconsidered`, and the
  completion bits of §4 are atomic bits in `State`, where an object slot keeps
  its color. The header `Kind` tells them apart. `AllNext` links the slot on the
  lists of §4, because a function slot is never on the all-object list.
- The index is valid only while the slot is live or `Deferred` (§4). The moves
  to `Retiring` and `Tombstone` replace it under the phase gate, and the marker
  reads it under the phase gate. The escape check and adoption read it from a
  live slot whose reference the caller holds.
- A tombstone reuses the field for its birth, and a `Retiring` slot for its
  backward list link (§4). A container, a frame, or a root can still hold the
  reference of a tombstone (§10). So the escape check and the transfer check of
  §2 never use the field of a slot that is not live. They load the field with
  acquire order, and then load `Generation` with acquire order. If `Generation`
  differs from the high half of the word, which is never 0, the value names no
  module. The check then sets no `Escaped` flag and no `Published` flag. Step 1
  of each free path of §4 stores 0 in `Generation` first. The birth or the
  backward link comes after it, with release order. So a check that reads one of
  them also reads `Generation` as 0.
- A tag. A `TagInstance` is not a `RefHeap` slot. Its module owns it through a
  `std::unique_ptr`. At the throw, an exception and an unwind record store the
  full 64-bit id of the tag's module next to the tag pointer. The marker reads
  that id, never the `TagInstance`. A stale id fails the generation compare and
  marks nothing.

The stale-id check is a defense. By §2, a reachable exception never holds a
stale id. An unreachable one can: a module that never escaped catches its own
exception with `catch_ref`, drops it, and is deleted at once. The sweep then
destroys the slot without reading its tag or node.

### Holds and the freeing of a node

Three users hold a node:

- A synchronous waiter (§6), taken under the release lock before it reads the
  node across a cycle.
- A destruction, from its start until it publishes `Done`, so its keep-alive
  releases never meet a freed node.
- The claimant of a global single-node entry or a group (§3), from its claim
  until end step 3a, so its queue links never meet a freed node or group.

`Dead` alone never frees a node. A node is freed once it is `Done`, unheld, and
eligible. The free raises the generation at once, under the release lock, so no
old full id matches the entry. No free runs while a module collection is
active. A node that becomes `Done`, unheld, and eligible during one is freed
in step 3 of its end step (§5). A node is eligible:

- With no module collection active at the death: at once. The module freed its
  function slots and unregistered its containers before `Dead` (§4).
- With one active at the death: at the end of that collection, after the
  deferred function-slot frees of §4.
- A member of a condemned group follows the two rules above, with its death in
  the finalization of the group. The node must also wait until the group is
  `Done` and no waiter holds the group. So a group that a thread finalizes
  during a later module collection keeps its nodes until that collection ends. A
  marker of that collection can hold the index of a member, read from a function
  header through a numeric stack value that equals the word of a function
  reference (S1 §3).

The test "module collection active" and the death both happen under the release
lock, so they cannot race the cohort snapshot. These rules let the WASI pattern
of repeated fast deletes keep no dead nodes. During a module collection,
`RefHeap::destroy` defers the slot free (§4), so the slot header, with its
`Kind` and node id, stays readable until after the sweep.

A held node keeps its group, through a group hold count:

- A hold on a node that is or becomes `Condemned` also counts on its group. At
  retirement, the group count becomes the sum of its members' outstanding node
  holds. Each later release of one lowers it by one.
- These holds are separate from the holds of step 3 of §6, one per caller and
  group. The action that took a hold drops it.
- A group record is freed once it is `Done` with a count of zero.

So a waiter that held a node can read its group later. A node `Done` after a
delete at once has no group.

### Lifetime from creation

Today `Executor::instantiate` builds the module behind a local `std::unique_ptr`
and runs the start function before an owner adopts it. In S2 a module has a node
from the start:

1. The first step reserves all function slots of the module, before any other
   effect and any module lock (§7). A failed reservation leaves nothing to undo,
   so the caller can retry.
2. The executor allocates the module and its node on the heap, before the
   element segments and the start function run.
3. On success, it hands the module to its owner, as today. A caller that holds
   it through `std::unique_ptr` gets the rule of §10.

A component creates its unit first (§12).

A module built while the heap part does not exist gets no node (S1 §1). This
unmanaged module registers its containers, also a late first-use registration
(§4), under one process-wide unmanaged-owner record, a root of every cycle (§4).
Its release is in §3.

S2 removes `FailedMod`, `recycleModule()`, `addHolder()`, and `releaseHolder()`
in every case. Today `StoreManager::FailedMod` keeps the last failed module of
each store through `recycleModule()` (`include/runtime/storemgr.h`, called from
`lib/executor/instantiate/module.cpp`) until `terminate()`. It keeps only a
module whose context was built (`ModuleInstance::isContextBuilt`). A failure
before `buildContext()`, which runs after the sections and before the
segments and the start function, deletes the module at once, because no
reference to it exists yet. A holder, changed by
`ModuleInstance::addHolder()` and `releaseHolder()`, lets a module outlive the
store manager, for the Wasm C API only. The owner release (§3) replaces the
first two, and a host root on the function reference replaces a holder (§11).

### Failed instantiation

On a failure, the executor:

1. Unwinds on every error exit, including a trap in the start function: it pops
   every frame and drops every value and temporary root it registered.
2. Releases the module through the owner release (§3), not `recycleModule()`. An
   escaped module waits for the collector. Otherwise it is deleted at once, as
   today.
3. Returns the unused reservations.

So the frame roots of §4 always name live modules.

As in the baseline, another thread can call a function that an early active
segment placed in an imported table before the instantiation ends. The table
store is the acquire and release exchange of the slot primitive (S1 §5), and
the caller loads the reference with acquire order. So the caller sees all
state that the instantiation wrote before that store. State written later,
such as later segments, the data segments, and the start function, has no order
guarantee. An early access to a memory still in data application follows
the exclusion rules of S1 §4. A call in progress keeps the
module through its frame, and a failed instantiation does not wait for it.

### Code ownership

A core module owns its code, because an escaped module can outlive the VM, the
executor, and the AST, also after a failed instantiation. S2 makes this baseline
behavior an invariant, tested on the failed and the successful path. The
overloads that take a borrowed `const AST::Module &`
(`include/executor/executor.h`) copy what the instance needs:

- `addDefinedType` copies types into `OwnedTypes`
  (`include/runtime/instance/module.h`), and function types refer into that
  copy.
- Instructions go into the function's own `AST::InstrVec`
  (`include/runtime/instance/function.h`).
- Data and element instances hold their own vectors.
- A `Symbol` holds the AOT and JIT code through a `std::shared_ptr` to its
  `Executable` (`symbol.h`). The raw `CompiledCode` cache points into the same
  library.
- The one borrowed item is the type of an imported host function, which
  `unsafeImportDefinedType` keeps as a pointer into the provider. The provider
  edge keeps the provider alive.

A review check: no new instance member points into the AST or the executor. The
Wasm C API keeps its import shims alive through the importer's provider edges,
and its host callbacks through the module (§11).

## 2. Escape and why fast deletes are safe

A module escapes when a reference to one of its functions or tags first leaves
its own code. The `Escaped` flag on the node records it. A module that never
escaped, with no pin, is deleted at once at its owner release. Every way out
sets `Escaped` before the value is usable elsewhere. The one exception is the
node of a component unit, which carries `UnitClosed`. No check sets `Escaped` on
it (§12).

### The ways out

- A store into a container of another module, a container with no owner, a
  struct, an array, or an exception payload. The barrier sets the flag (§9).
- A hand-off to the host (S1 §8 and §10), including a C API setter that stores a
  funcref.
- An entry from the host, and an exnref stored outside a stack (see below).
- A stack transfer to a frame of another module: a call, a tail call, a return,
  or a catch. Each reference value from a module other than the receiver sets
  `Escaped` on its module. An exception also sets it on the tag's module and the
  payload modules. This covers `throw_ref` of a reused exnref (`throwException`
  in `lib/executor/helper.cpp`) and a `throw` with only a tag.
- An unwind about to drop a frame of module X whose next frame is in another
  module runs the transfer check on the unwind record first. It can drop the
  last frame of the module that pinned the tag's provider before any catch, and
  the record roots the tag only in a collection. An unwind inside one module,
  such as the mixed-mode unwind in `lib/executor/helper.cpp`, pays nothing.
- A tail call to another module, whatever its type, sets `Escaped` on the
  callee's module. A tail call replaces the caller's frame
  (`include/runtime/stackmgr.h`), so the caller's import pin no longer proves
  that the callee runs: a collection can condemn the importer and drop its pin
  while the provider's frame runs. The flag makes the provider wait for the
  collector, which sees its frame.

### Entry from the host

A reference that the host passes in sets `Escaped` on its module, or for an
exnref on its tag's module. The entry points are the arguments of
`Executor::invoke`, the VM calls, and an async launch, host function results,
and C API setters. The check runs before the first frame of a synchronous call,
before an async launch returns, and for a host function at the publication of
the result roots, before the post-host hook of `Executor::enterFunction`
(`lib/executor/helper.cpp`) and before the thread leaves its `NativeScope`.

A release after the call started sees the flag, and before that the host keeps
the module. A host function result either passed a path that set `Escaped`, or
comes from a function context of a module that the host owns, through
`WasmEdge_ValueGenFuncRef` (`lib/api/wasmedge.cpp`). The host must not release
that owner before it returns (S1 §3), also in a `wasm.h` callback and the C pre-
and post-host hooks. `gc-impl` roots the results at publication
(`runHostFunctionNative`), but only the check stops a post-host hook that
releases the module.

### Exceptions

An exnref stored outside a stack sets `Escaped` on its tag's module. The targets
are a table, a global, a struct, an array, another payload, or the host.

- A store into a table or a global of the tag's module does not set it. The
  container dies with the module. An importer that reads it holds an import pin
  while the value is on its stack, and a later store or hand-off checks again.
- A store into a struct or an array always sets it, except on a
  `UnitClosed` node (§12). An object has no owner.
- `throw` and `throw_ref` follow the transfer and unwind rules above.
- Every payload in an exception slot names only escaped modules, or the node of
  a unit (§12), also through nested exnrefs. The construction of the slot checks
  each payload value: a funcref by its module, and an exnref by its tag's
  module. The payload of that inner exnref passed the same check earlier. So no
  later check walks a payload of a slot: a store, a hand-off, or an entry from
  the host tests only the outer tag.
- A record that a plain `throw` filled has no slot yet. So a transfer, an
  unwind, or a host hook checks its tag and its payload values, one level
  deep. The tag type bounds the count, and the check cannot reach a safepoint.
- An exception that a host hook can see, in the pre-host hook, the post-host
  hook, or a host function argument, sets `Escaped` on its tag's module and
  payload modules before the hook runs.

### The order of escape and visibility

For every way out:

1. An existing authority keeps the module alive until the flag is set: the
   running frame, an import pin, the caller's owner, or a retained root with one
   of these.
2. A sequentially consistent store sets the flag before another thread or a hook
   can use the value:
   - A container store checks before its coherent exchange. The deletion barrier
     shades the old value after it, which is safe because the old value is not
     handed out.
   - A host hand-off checks before it copies the value into the caller's buffer,
     a host root, a wrapper, or an async bag, while the call holds its frame or
     the store lock. This covers the C and C++ getters, the `*Retained` getters,
     `execute` results, async results, and every Wasm C API wrapper creation
     (§11). It also covers host callback results, both an early write by
     `writeResultRoot` and the late write at publication (S1 §3, rule 2 and
     step 3).
   - Constructor publication (S1 §2) and container registration (S1 §4) follow
     the same order.

A scoped root never stands in for the flag, because it does not stop a delete at
once.

### The authority during a call

A module with a running activation cannot be deleted at once. One of these
always holds:

- The host started the call on it, so the embedder rule below or an async pin
  keeps it.
- The activation below called it through an import. Import pins lead from the
  module of that activation to it, through each re-exporter. That module is safe
  by the same rule, so it keeps its pins.
- It escaped: the call went through a reference from another module, or through
  a tail call.

A value or tag of a third module T reaches the callee in two ways. Either T
escaped, or import edges lead from the callee's module to T. No such edge ends
while the module at its start lives. So T also cannot be deleted at once.

The authority lasts until the transfer check of the receiver:

- Normal return. The compiled receiver checks the results before it pops the
  callee field. A collection cannot condemn the module in that field.
- Tail-call chain. Each tail call sets `Escaped` on its callee, and the
  callee field names the last callee. So the last callee and its pins stay.
  The replaced frames are not needed, except one that LLVM keeps under a
  declined `tail` hint, whose module is on the kept list (§9).
- Unwind. The check of the record runs before the callee field or the frame
  goes, whatever the function type (§9).
- Same module. If the last callee is the module of the receiver, no check is
  needed. A value that its own code held came through its own pins or escaped.

An active cycle changes nothing. No handshake completes between the return
and the check, because that span has no safepoint (§9). A cut before the
return found the callee field on the chain or the callee marked, so its
retirement condemns neither the callee nor a provider of it.

### Coverage of the escape check

The check classifies a value by its backing slot, as S1 §8 does: a decoded
function or exception slot names a module. It never trusts the public value
type. The interpreter, compiled code, and the C API check each value stored by:

- `table.set`, `table.fill`, `table.grow` with an initial value, and the C API
  setters.
- `table.init` and `table.copy` into a container of another module or with no
  owner.
- `global.set`, and the initial values of a global, a table, and an element
  instance, at the registration of S1 §4.
- `struct.new`, every `array.new*` form, `array.init_elem`, `array.fill`,
  `struct.set`, and `array.set`, at publication (S1 §2) or in the barrier.
- The payload of an exception built for `throw` or `catch_ref`. The tag is not
  checked at construction, or every module that throws loses its delete at once.
  The tag's module escapes when the exception leaves by a store outside the
  stack, a transfer, or an unwind.
- The references that a restore writes (S1 §9).

A path skips the check only if each value it stores already passed it for the
same target:

- `table.copy` and `table.init` within one module. A value of another module was
  checked at its first entry.
- `array.copy` between objects. Any funcref or exnref in an object already made
  its module escape.

No check is needed for an uncaught exception at the outermost entry, whose
record is cleared (§8), or for a trap, which returns no values.

The transfer check runs only between frames of different modules, for a function
type with a reference parameter or result, for an exception, and for every tail
call. It reads one flag per value and sets it once. Nothing inside one component
unit sets the flag (§12).

In the WASI pattern the WASI module escapes, but a module that keeps WASI
functions in its own tables does not, and is deleted at once.

### Standalone functions and adoption

The C API can create a function with no module, publish a reference to it, and
later adopt it with `WasmEdge_ModuleInstanceAddFunction`. Such a store has no
module to mark, so the slot header gets a `Published` flag in
`HeapHeader::State`. A node id of zero means no module.

- The escape check reads the node id. If it is zero, the check sets `Published`
  and reads the id again. If it is now set, the check sets `Escaped` on that
  module.
- Adoption sets the node id, then reads `Published`. If it is set, the adopting
  module gets `Escaped`.
- Both sides are sequentially consistent, so at least one sees a racing store.
- Every path that gives the runtime a copy runs the escape check first (see
  "The ways out" and "Entry from the host"). For a standalone function it
  sets `Published`, also with no destination module. This covers the
  arguments of a synchronous call, the argument roots of an async launch,
  retained results and getters, both writes of a host function result
  (S1 §3), and the C API setters.
- `WasmEdge_ValueGenFuncRef` only builds the bits for the host and sets
  nothing. A value that only host memory holds is not a copy (§10).

Adoption is legal only into a module that the caller owns. That module is in no
cohort, so it is a root, and the marker sees the new owner. Adoption keeps the
`TypeId` of the slot, and fails with no change on a type mismatch (§10).

Adoption must come before any use of the function on another thread: a call, a
type inspection, or a store of its reference, as the C API documentation of
`WasmEdge_ModuleInstanceAddFunction` states. `Published` still records an
earlier store on the same thread or ordered before it, with no lock. The reason:
`addHostFunc` calls `linkDefinedType`, which sets `ModInst` and `TypeIdx`
(`include/runtime/instance/module.h`, `composite.h`), and this change is not
atomic. Type checks, invocation, the compiled indirect fast path, the checked
store of a C API setter, and function matching (`include/runtime/matcher.h`),
which `WasmEdge_TableInstanceSetData` reaches through `Matcher::matchRef`
(`lib/api/wasmedge.cpp`), read both.

The delete of a standalone function. The caller owns the function until an
adoption succeeds. After a failed adoption, the caller still owns it. A safe
order is: create it, adopt it, and only then store or pass its reference.
`WasmEdge_FunctionInstanceDelete`, or the deleter of its
`UniqueHeapPtr<FunctionInstance>` in C++, ends it:

- If `Published` is clear, no container, frame, or root has a copy. The slot
  takes the free path of §4.
- If `Published` is set, the slot takes the tombstone path of §4. Step 1 of that
  path runs in the delete call, before the destruction gate of §3. So from then
  on each call through a copy traps, also while the destructor waits in a queue.
  A module collection frees the tombstone when no container, frame, or root
  holds a copy.
- The caller guarantees the preconditions of plain destruction for calls,
  dispatch, and raw contexts (§10). No thread is in a call of the function,
  or between the resolution of such a call and its entry. No call that
  passes its reference in is starting. No other thread uses its function
  context. Step 1 traps only a resolution that comes after it. A type read
  through a rooted reference can race the delete, because it reads only
  `TypeId` (§10). A copy that only host memory holds is dead after the
  delete.

### The embedder rule

The fast deletes depend on one rule for the embedder:

> Do not release a module while an invocation that the host started on one of
> its functions is still running. Do not release it while a call that passes
> one of its references into the runtime is still starting. An async
> invocation holds an async pin, so it follows the rule by itself.

A release that breaks the rule can free a module in use, as today. Only the fast
deletes need it, because a frame on a registered stack is a root (§4). The
references of a module M that never escaped exist only in M's frames, M's
containers, and its importers. A frame of M runs only through a host invocation,
which the rule covers, an import, which is a pin, or a reference, which made M
escape. So with no owner, no pin, and `Escaped` clear, nothing can read M, on
every path that drops the last pin. This includes a plain C++ delete of an
importer and the pending exception record.

## 3. Release and admission

Release moves a module toward deletion, and admission adds a pin. A pending
module is released by its owner but not yet deleted. Invariant: a pin is
admitted only on a module that is not pending, so a pin never enters a cohort.

### The release lock

One process-wide release lock serializes every transition that can enqueue or
delete a module: the owner release, the last pin release, the cohort snapshot at
the first handshake, retirement, and the admission of a pin outside a store
lookup. Setting `Escaped` stays a lock-free atomic operation on the node word.
Releases and pins happen at instantiation, release, and async launch, so the
lock is off the per-call path.

In the lock graph of S1 §11, the release lock comes after the store locks and
the link mutex, and before the registry lock. No thread waits for a claim, a
handshake, or a shade while it holds the release lock, the registry lock, or the
phase gate.

### Admission and import pins

A pin taken in a store lookup linearizes at the store lock. The importer looks
up and pins the provider in one step inside `StoreManager::withModuleLocked`
(`include/runtime/storemgr.h`). It never uses `findModule`, which returns a raw
pointer after it drops the lock. The callback takes the release lock inside the
store lock. In one critical section it raises the count and adds the provider
edge, as `withModuleLocked` does today (`lib/executor/instantiate/module.cpp`).
The same section runs the edge barrier of §4. So the first cut sees both or
neither. A component import adds no edge (§12).

The owner release sets `Closing`, unlinks the module from every store as
`terminate()` does today, and only then sets `Pending` under the release lock.
An importer that finds the module, even after `Closing`, pins it before the
unlink, and the release sees the pin. So no lookup reaches a pending module.

Every other admission, such as an async pin on the VM's active module, takes
the release lock. An import with no store lookup checks that the provider is
not pending, raises the count, and adds the edge in one critical section. The
direct routes:

- The Wasm C API shims and host-created modules of §11. `Instance::make` owns
  each shim until the instantiation returns, so a shim is never pending at
  admission.
- A provider object that a C++ caller passes directly and owns. Admission
  refuses a pending one with an error.

Tests cover each direct route and the store lookup, each with a collection that
starts between two imports of one instantiation.

The importer reserves one edge per import in its node before the lookup, so
adding an edge cannot fail. A second import from the same module reuses the edge
and takes no pin. A new edge takes one pin. On overflow, the lookup fails with
an error and adds no edge, and the instantiation fails. So every edge holds one
pin, and the importer's death or retirement lowers each provider's count once.
The edges change under the release lock and the importer's node lock. The marker
reads them under the node lock alone.

The parts of one component unit take no admission between them (§12).
Inline core instances of a unit
(`lib/executor/component/component_module.cpp`) import and
re-export functions, tables, memories, globals, and tags of siblings through
`ModuleInstance::import*`. A provider with the importer's own node gets no pin
and no edge, but keeps the binding and its metadata. So siblings never pin
themselves and keep their delete at once.

### Async pins and async targets

The launch resolves the target before it returns, and pins the module that it
resolved the export from. The worker runs that `FunctionInstance` and releases
the pin with `releaseAsyncPin()` at its end. So the module lives while the
worker waits with no frame, and a new active module cannot change the target.

- For the active module, the launch resolves and pins under the release lock,
  under the VM mutex, while the VM owns the module.
- For a named module, the launch resolves inside
  `StoreManager::withModuleLocked` and pins before the store lock drops. The VM
  mutex does not guard a store that other VMs share.
- The pin is on the exporter, not the defining module. An export can name an
  imported function (`lib/executor/instantiate/export.cpp`) whose defining
  module is already pending. The exporter's import edge keeps it alive, and a
  module collection traces that edge from the pinned exporter.
- A C API launch on a function context whose defining module is pending fails
  with an error (§2).
- A launch on a core function of a component unit takes an owner hold on
  the unit owner instead of an async pin (§12).
- A one-shot run is the exception. At the launch it runs only admission. Its
  worker loads and instantiates, then resolves, pins, and reserves the result
  roots. A failure there is a worker error that the handle reports, and the
  effects of the start function stay (S1 §7).

### Named calls and named queries

`WasmEdge_VMExecuteRegistered` reaches `VM::unsafeExecute` (`lib/vm/vm.cpp`)
with only a name. It uses a raw pointer from a possibly shared store after the
store lock drops. In S2 such a call takes an async pin in the store lookup, as a
launch does, on the module found. So a re-export is covered. It holds the pin
through export resolution, invocation, and the final diagnostic reads, then
calls `releaseAsyncPin()`. It takes the release lock in one case only: its
module was released meanwhile. The release follows the worker rules of "The
owner release and pin releases" and of the last-pin slow path, also at lock
depth zero. So a named call never deletes its module at once. It sets
`Unseen`, and the next trigger condemns the module.

`WasmEdge_VMGetFunctionTypeRegistered` (`lib/api/wasmedge.cpp`) today reads an
export of a raw `findModule` pointer after the store lock drops. In S2 every
named query resolves inside `withModuleLocked` and reads the export under the
store lock. The builder audits the other named queries in `lib/api/wasmedge.cpp`
and `lib/vm/vm.cpp` for this. The returned type context stays borrowed, valid
while the module stays registered. A copy changes the ownership rule. A caller
that releases that module from another VM concurrently synchronizes with the
query, as the C API documentation states.

### Export binding and the export freeze

An import resolves the export in the lookup callback as it pins. Wasm module
exports never change after instantiation. A host module today can change exports
with `insert_or_assign` until its first host call finalizes it
(`include/runtime/instance/module.h`, `lib/executor/helper.cpp`). In S2 its
first link into a store finalizes it, and a later `addHost*` call fails with
`WrongVMWorkflow`.

The freeze linearizes at the module's own mutex, which every `addHost*` call
takes. Under the store lock, `registerModule()` runs:

1. The duplicate name check.
2. The allocation of the map node, with the registration id.
3. `linkStore()`.
4. The freeze, under the module mutex.
5. The insert, which cannot fail.

A refused `addHost*` call changes nothing. The caller still owns the object, and
its type, module identity, and node index are as before. So the caller can add
it to another module. This holds for all four C API add calls.

A registration that fails before the freeze, by a duplicate name, a failed
allocation, or a `Closing` module, freezes nothing. An `addHost*` call that took
the module mutex first finishes first, and its export is linked.

A component registration freezes nothing, because the core modules of a unit
are not in the core store (§12). An embedder must add host module exports
before the registration. The change notes say so.

A re-export chain is pinned edge by edge: importer to exporter, exporter to
defining module. So the defining module, and a host function type borrowed from
it, live as long as the last importer.

### Named deletion

In S2, `VM::unregisterModule()` removes the exact registration in one operation,
under the VM mutex and the store lock:

1. It uses the registration id in the VM's own record, not the id of the
   store's current entry.
2. If the ids differ, it keeps the store entry. Otherwise it removes it.
3. It removes the VM's record.

Then it drops the store lock and, still under the VM mutex, releases the
module, if the VM owns it. The record of an embedder module from
`registerModule(const ModuleInstance &)` has no owner. For it the VM removes
only the entry, the link, and the record, and the embedder still owns the
module. The owner release unlinks the module from every other store that
links it. Each unlink callback takes a store handle mutex, which comes before
every store lock (S1 §11). So the release never runs under a store lock.

So another VM's module under the same name keeps its entry. If a VM has no
record for the name, it unlinks nothing and returns `WrongVMWorkflow`. An
example is a name that another VM or a direct `StoreManager` call registered in
a shared store. The change notes say so. Today an unknown name returns
success (`lib/vm/vm.cpp`). The case "Unregister unknown name succeeds" of
`test/vm/VMTest.cpp` changes in the same commit.

When the entry point drops its mutex, the finalizers drain. The C API wrapper
`WasmEdge_VMDeleteRegisteredModule` calls only this operation. Today it also
unregisters the name after `VM::unregisterModule()` (`lib/api/wasmedge.cpp`),
which deletes any replacement that a drained finalizer registered.

Cleanup keeps the binding of the VM to its store and never rebinds.
`StoreRef` is a C++ reference to the store itself, so `StoreRef.reset()`
resets the whole store. The VM keeps a registration record, with its id, for
every registration that it makes: named modules, built-in hosts,
plugin hosts, and an embedder module from
`registerModule(const ModuleInstance &)`. Today the VM keeps no record of
an embedder module (`VM::unsafeRegisterModule` in `lib/vm/vm.cpp`), and
the second unregister of the C API wrapper removes its name.
`VM::unsafeCleanup` (`lib/vm/vm.cpp`) then acts as follows:

- If the VM owns its store (`Store` is non-null), it calls
  `StoreRef.reset()`, as today.
- If the store is borrowed, it does not reset the store. It first unlinks
  each of its own records by exact id, with steps 1 to 3 above. It takes the
  VM mutex, then the store handle mutex, then the store lock. Then it
  releases its instances. Only after that does it create fresh hosts and
  register them in the same store.

Other VMs' registrations in a shared store stay, with their pinned
invocations.

### The owner release and pin releases

Under the release lock:

- `releaseOwner()`: with no import or async pin, `Escaped` clear, and no module
  collection active, the module is deleted at once after the lock drops, as
  today. Otherwise, in the same critical section, the node gets `Pending` and
  joins the pending list. This includes a module that never escaped but has
  importers, and every member of a mutually pinning cycle.
- `releaseDependent()`, for callers without the lock, lowers the import count.
  The last pin of a pending module takes the last-pin slow path below. It can
  delete at once, as `drainPins` does today.
- `releaseDependentLocked()`, named explicitly at its call sites, is for a
  caller that holds the release lock: retirement (§5) and the edge release of a
  plain destruction (§4). It lowers the count with no slow path, and retirement
  never deletes at once through it. A plain destruction puts a provider that
  becomes eligible for a delete at once on the deferred-delete list.
- `releaseAsyncPin()` lowers the async count on the worker at the end of an
  async invocation. A worker never deletes a module at once. A pending module
  with no pin left stays pending, and the release requests a collection that
  condemns it for a mutator to finalize. If the node is on the pending list
  with a clear `Unseen` flag, the release sets the flag and raises
  `UnconsideredPending` (§7), under the release lock of the slow path below.
  So the trigger of §7 starts that collection, also after an earlier cut
  reached the node through its pin. The worker's completion point of S1
  §7 has no delete in progress, at the cost of one collection. The one
  exception is an owner hold on a component unit (§12). It is the launch
  hold that a core `asyncInvoke` takes on a unit function, or the call
  hold of a `ComponentVM::asyncExecute` worker. Its last release claims
  and runs the delete of the unit on the worker, before the completion
  point.

An unmanaged module has no node. `ModuleInstance::terminate()`, and the C
module-delete call through it, deletes it through the destruction gate below and
unregisters its containers from the unmanaged-owner record. No owner release is
refused. An adoption into VM ownership and a store registration still return an
error.

### The last-pin slow path

A pin release is one compare-and-swap on the lifetime word, as
`RefLifetime::releaseDependent` (`include/runtime/instance/reflifetime.h`)
decides today. The owner release sets `Pending` with a compare-and-swap on the
same word, so the two are ordered.

- Fast path. The old word shows `Pending` clear, or another pin remains. The
  swap lowers the count, and the thread never reads the node again.
- Slow path. The old word shows `Pending` set, and this is the last pin. The
  thread takes the release lock while it still holds the pin, so no cohort
  snapshot or retirement can free the node first. Then it lowers the count and
  applies the rules below.

A pending node is on the pending list or in the cohort of the active module
collection (see "The cohort and the roots"). Under the release lock, the slow
path checks:

1. In the cohort. The thread lowers the count and deletes nothing. If
   marking did not reach the node, retirement condemns it. For a reached
   node, step 3 of the end step of §5 decides. The node becomes
   `DeletingQueued` as a `Staged` global single-node entry with the cycle's
   `CycleSeq`, or goes back to `Pending`.
   Step 4.1 makes the entry claimable. A worker in `releaseAsyncPin()` also
   sets the `Unseen` flag of the node, which the snapshot cleared. The end
   step keeps that flag on a requeue (§7).
2. On the pending list. The thread lowers the count. At zero, with no async pin,
   `Escaped` clear, and no module collection active, the node leaves the list
   and becomes `DeletingQueued` on this thread's deferred-delete list, run at
   its drain. If its `Unseen` flag is set, the thread clears it and lowers
   `UnconsideredPending` (§7). With an active module collection, it stays on the
   list. A worker in `releaseAsyncPin()` never takes this delete. Its node
   stays on the list. If its `Unseen` flag is clear, the worker sets it and
   raises `UnconsideredPending`.
3. Neither. This case is an assertion.

The collection trigger of §7 counts the pending list. A node that leaves the
list for the cohort or for a delete at once lowers the count. A requeue raises
it. Condemnation does not change it, because a condemned node left the list
at the cut.

### The deletion states

A module chosen for a delete at once is `Deleting` from the decision until its
destructor ends with `Done`. The destructor runs after the release lock drops.
Selection and destruction are separate states of the node word, each set under
the release lock:

| State | Set by | Run by | Notifies |
|---|---|---|---|
| `DeletingQueued`, thread-owned | The owner release or the last pin drop on that thread, with no active module collection | That thread, at its drain | No |
| `DeletingQueued`, global single-node entry | The end step of §5 (case 1 of the last-pin slow path), or a worker's handover | Any claimant | No |
| `DeletingRunning` | The thread that starts the destructor | That thread | The request and progress waiters |
| `Done` | The same thread, after the destructor returns and end step 1a runs the node's exit segment | | The request and progress waiters |

Global work is a group, a global single-node entry, a node-less record, or a
ready store close of §11. A claim of global work:

1. Under the queue mutex alone, in one section, unlinks the entry, sets its
   `Claimed` bit, raises the running count of §7 by the work's function
   slots, and raises the all-claims count by one. The claimant raises its
   per-thread claim depth for this controller (S1 §10).
2. For a global single-node entry, takes the release lock, sets
   `DeletingRunning`, and takes a claimant hold on the node (§1). For a
   group, it takes the release lock and takes a claimant hold on the group.
3. Takes the progress mutex, raises the progress generation, and notifies.
4. Detaches the whole deferred-delete list of its thread into a saved head
   in its frame. Steps 1 to 3 run no host code, so the list is the same as
   at step 1. The list is intrusive, with a head and a tail pointer. So
   each detach and splice is O(1) and allocates nothing.

Every intrusive link that the claim touches stays owned by the claimant
until end step 3 returns. A node-less record has no node to hold. So its
claimant frees the storage of the record only after end step 3.

At the end, the claimant:

1. Releases every callback and host-info share of the work.

   1a. Leaves `Finalizing`. Then it runs the exit segment of the work once:
   - The exit segment is the set of entries that the destructors of the
     work and the share drops of step 1 add to the thread's list. Claim
     step 4 left the list empty, so the list now holds only the segment.
   - The claimant detaches the current list as the segment.
   - It runs each gate exit of the segment that is not a module destructor
     (see "The destruction gate"), one time each. An exit that such a run
     defers goes on the thread's list as a new entry.
   - Invariant: each exit enters the gate before it runs host code. Between
     two exits, the claimant is at lock depth zero, is not `Finalizing`, and
     runs no host code. So the gate runs each exit at once as `Finalizing`.
     Every host callback of the segment runs as `Finalizing`, while the
     claim still counts as running and before end step 2 sets `Done`.
   - So a public collect call or a pressure round from such a callback takes
     the `Finalizing` path of §6 and §7. It neither claims nor waits for a
     group or a node, and it does not wait for counted work. It cannot drain
     or wait for the outer claim.
   - The module deletes of the segment stay queued. A cascaded provider
     release is such a delete. If it is a target of §6, step 4 does not wait
     for it, and the boundary drain at the exit of the call runs it.
   - Then it splices back, in this order: the saved entries of claim step
     4, the module deletes of the segment, and the new entries. The
     boundary drain or the outer loop runs them.
   - It claims no other global work in this step.
2. For a node or a group, sets `Done` under the release lock and notifies.
3. Under the queue mutex, lowers the running count as §7 says, removes
   any running link, and notifies the non-group drain wait of §6.

   3a. For a node or a group, drops the claimant hold under the release lock
   alone. This drop can free the node or the group. The queue mutex is a
   leaf, so it never nests with the release lock here.
4. Raises a progress event (§7).
5. Last, under the controller mutex, lowers the all-claims count and its
   claim depth, and notifies the shutdown condition variable.

So a claim completes only after every destructor and share drop that the claim
itself runs returns. This includes every host exit of its exit segment, which
step 1a runs. Two things are outside this completion. One is a last share that
another owner, such as an embedder wrapper, still holds. The other is a
`Deferred` or `Retiring` slot whose free completes on another thread (§4). The
module deletes of the segment, the new entries of step 1a, and the entries from
before the claim also stay outside. So a claim runs a fixed, finite set of host
exits. A pressure round, and the public call from step 1 to step 5 of §6, run a
bounded count of host callbacks. The length of each callback stays unbounded.

A node run of a thread-owned node follows the same rule. The thread that
sets `DeletingRunning` on the node detaches its list at that point, as claim
step 4 does. This covers a delete at once through the gate and an entry of
the outer drain loop. After the destructor returns, the thread leaves
`Finalizing` and runs the node's exit segment by end step 1a. Then it sets
`Done` under the release lock and notifies. Each node run starts at
`Finalizing` depth zero (see "The destruction gate"). So the segment never
recurses.

Unlike the function-slot running count of §7, the all-claims count covers
every claim, also one with no function slot, until the claimant's last
access. Shutdown waits for it (S1 §10).

| State | Mutex |
|---|---|
| Queue membership, the stage (`Staged`, `Ready`) after publication, `Claimed`, and the running count | The queue mutex |
| The all-claims count | An atomic count, raised under the queue mutex and lowered under the controller mutex, where the shutdown reads it. No claim raises it after `QueueClosed` is set |
| `DeletingRunning` and `Done` of a node, and the done state of a group | The release lock |

The group and `Deleting` completion wait uses the release lock as its mutex,
and its predicate is `Done`.

The stage has one owner after publication. The end step of §5 writes
`Staged` and the `CycleSeq` of a global entry or a group under the release
lock. It does so before it publishes the node state: `DeletingQueued`, or
the condemned state of a group member. Before that publication no reader
under the queue mutex can reach the entry. So this write is initialization,
not a second owner. After publication only the queue mutex writes the
stage. The stage is an atomic field. A reader that holds only the release
lock can read it as a hint, but acts only on a read under the queue mutex.
The waiter below does this, for a global entry and for a group.

No lock is taken under the queue mutex. The pressure decision of §7 reads the
running count and the global queue in one queue mutex section. So it never
sees work as neither claimable nor running. The claim writes the atomic
`Claimed` bit under the queue mutex with release order. A request sample reads
it under the release lock with acquire order, and counts `DeletingQueued` with
`Claimed` set as running. No step clears `Claimed`, so it stays set until
the entry or the group is freed.

A diagnostic count of deletes in progress goes up at the decision and down at
`Done`. Every snapshot roots a `Deleting` node, which is registered with no
cohort flag, until it is `Dead`.

A waiter of §6 reads the state under the release lock. It reports a
thread-owned `DeletingQueued` node as deferred. For a global single-node
target, it claims or observes under the queue mutex:

- A `Staged` entry: the waiter waits until `CompletedSeq` reaches its sequence,
  then reads again.
- A queued entry: the waiter claims it and runs it.
- An entry that another thread claimed: the waiter drops the queue mutex, takes
  the release lock, and waits for `Done` by the wait idiom of S1 §11. This holds
  also before the claimant set `DeletingRunning`.
- A `Done` node needs no wait. The waiter reads `Done` under the release
  lock before it reads the queue fields (§6, step 4).

A `~VM` that skips global work uses the same rule for its own targets. A target
set of §6 includes `Deleting` nodes, and its caller waits for them to become
`Done`.

### Deletes at once and the deferred-delete list

A module destructor runs the host finalizer, also on the fast path
(`include/runtime/instance/module.h`). So every delete at once follows the lock
and reentrancy rules of §6, as `Finalizing`. A delete that the destructor or
finalizer starts goes on the deferred-delete list for the outer loop. So a chain
of providers is deleted in a loop, not by recursion.

The lock depth of a thread counts the runtime mutexes that it holds through
public entry points. A releasing thread with a lock depth above zero puts its
delete on its deferred-delete list. Examples are `VM::cleanup` and an
active-module replacement under the VM mutex. The entry point drains the list
after it drops its mutex, with no collection.

Any code on the thread can add to its list. Examples are a nested `~VM` of
another VM, a finalizer, and a callback under a lock. The thread runs the list:

- At every public boundary, one embedder call into the API, that it leaves with
  a lock depth of zero, while not `Finalizing`.
- In the outer loop of a `Finalizing` thread, after the current destructor
  returns.

When a node run starts, it detaches the list. It runs only its own exit
segment before `Done` (see "The deletion states").

The runtime saves and clears the boundary depth around host code, a host
function or a finalizer. So an API call from host code is its own boundary and
drains at its exit.

A list can stay non-empty for an unbounded time, so §6 never waits for an entry
on another thread's list. A step of §6 that "runs its deferred-delete list"
does so only under the conditions above, and otherwise leaves the entries for
the outer drain.

An async worker has no outer drain and never adds to the list. A component
task thread follows the same rule (§12). Its deletes go
to the global finalization queue as global single-node entries, for another
thread (§6). This includes a delete that a host callback on a worker starts.

A component unit shares one node among its parts, so its teardown has two
levels:

- The destructor of a core module or a canonical built-in of a unit runs only
  steps 1 to 4 of the destruction order of §4. It does not set `Dead`,
  release edges, or publish `Done`, because its siblings still name the node.
- The root's teardown ends the tasks and threads of the unit, then deletes every
  part. Then, as the unit owner, it runs steps 5 and 6: `Dead`, the keep-alive
  objects, and `Done`. The unit holds no provider edge (§12).

### The destruction gate

These exits can run host code at a destruction:

- A module destructor.
- `WasmEdge_FunctionInstanceDelete` of a standalone function.
- The destruction of a host function object that a failed instantiation never
  adopted.
- The drop of the last holder of a Wasm C API callback record.
- A Wasm C API host info finalizer (§11).
- A ready Wasm C API store close (§11), as one unit.

All go through one gate. With a lock depth of zero and not `Finalizing`, the
thread runs the destruction at once, in a `NativeScope`, as `Finalizing`.
If that destruction is a module destructor, it is a node run, and its exit
segment runs before `Done` (see "The deletion states"). In the other cases,
the thread defers the object to the deferred-delete list, or to the global
queue on a worker. So a worker never finalizes on any exit, not only
`releaseAsyncPin()`. A module with no node carries its own intrusive work link
in `ModuleInstance`. So the gate allocates nothing, and the `noexcept` path of
`terminate()` cannot fail.

### Closing the store links

`StoreManager::registerModule()` (`include/runtime/storemgr.h`) can call
`linkStore()` after `unlinkAllStores()` (`include/runtime/instance/module.h`)
swapped out its one snapshot of `LinkedStore`. So the owner release sets the
`Closing` bit under the module's link mutex, in the critical section that takes
the unlink snapshot. `registerModule()` calls `linkStore()` under the store lock
before the insert. `linkStore()` checks the bit under the link mutex. If the bit
is set, the registration fails with an error and leaves no store entry. So a
registration links before the snapshot and is unlinked, or fails. The lock order
stays: the store lock, the module's link mutex, the release lock.

The caller of a raw `registerModule(ModInst)` must keep `ModInst` alive for the
whole call, as its owner or through an import pin. The `Closing` bit cannot
protect its own storage. A store lookup pins under the store lock and needs no
such rule.

### Exact registrations and store lifetime

Today an unlink callback erases by name, and the store is keyed by a raw pointer
(`include/runtime/storemgr.h`). `reset()` dereferences each module to unlink it,
and `~StoreManager` calls `reset()`. The callback runs after the link mutex
drops (`unlinkAllStores()`). By then the name can be replaced or the store
destroyed. So:

- Each registration gets an id from a 64-bit store counter, which never wraps in
  practice, kept with the name entry and the link. A callback with a stale id
  leaves the entry, so it never removes a replacement.
- The link holds a reference-counted store handle with a mutex and an alive
  flag, not the raw pointer. A callback takes the handle mutex, then the store
  lock (S1 §11), and does nothing with the flag clear. Callbacks on one store
  run one at a time.
- Registration adds a store entry and its link together under the store
  lock. Unregistration, a reset, and a teardown remove both under it. A
  release removes them apart. Its unlink snapshot removes every link and
  sets `Closing` under the link mutex. Its callback later erases the entry
  under the store lock. Between the two, the entry has no link, and the
  release keeps the module alive. A named query can still read borrowed
  metadata through the entry. A lookup can still pin the module, and the
  release sees the pin ("Admission and import pins"). A new registration
  of the module fails at `linkStore()`.
- A release erases the entry only through its callback, and frees the module
  only after its callbacks return. So an entry under the store lock means a live
  module.
- A VM that replaces its store drops its handle, and the old store's teardown
  unlinks its registrations.
- The component store keeps its borrowed pointers. It uses the registration ids
  and the store handle, its unlink is exact, and a link mutex guards the links
  of an instance (§12, "Registration").

`~StoreManager` and `StoreManager::reset()` take the handle mutex, then the
store lock, and hold both through the detach. For each entry, the detach:

1. Takes the module's link mutex.
2. Removes the link.
3. Drops the link mutex and never touches the module again.
4. Erases the entry.

`~StoreManager` clears the alive flag before it drops the handle mutex. A
release that races the teardown:

- The release took its unlink snapshot first. Its callback blocks on the handle
  mutex, and the release keeps the module alive until the callback returns, so
  through the detach. The callback then finds the flag clear, or no entry with
  its id.
- The detach took the link mutex first and removed the link. The release never
  calls back, and a delete after the detach drops the link mutex is safe.

The store never owns a module: `NamedMod` holds borrowed pointers
(`include/runtime/storemgr.h`). So `VM::unregisterModule()` on a module that
only the store holds unlinks the entry and deletes nothing.

A registration is one failure transaction, in the step order of the export
freeze. If `linkStore()` fails, `registerModule()` frees the map node, and no
link exists. The same order holds for the VM's own registration record.
`VM::unsafeRegisterModule` today calls `Executor::registerModule`, which
instantiates and then links the name in one call (`lib/vm/vm.cpp`). So the VM
allocates the ownership record, with its registration record, history link, and
node hold slot (§6), after validation and the JIT attach, and before that call.
A failure there runs no start function, and the name is never visible. If the
store registration fails after the instantiation, by a duplicate name or a
failed link, the start function ran, but the name was never visible. The
executor releases the instance through the owner release of §3, so an escaped
instance waits for the collector. The VM frees the unused record. The lazy JIT
binding (`LazyJITEngine::registerInstance`) comes after the link and owns no
part of the instance, so it is outside the record. It is the only step that can
fail after the name is visible, and its failure does not fail the registration
(§9 "Lazy JIT state"). `ComponentVM::unsafeRegisterComponent` allocates its
record at the same point.

### The cohort and the roots

The cohort is the set of pending modules that one module collection can condemn.
The snapshot runs at the first handshake of a module collection, the first cut
of S1 §3. The collector holds the release lock and then the phase gate, and:

1. If the pending count fits the capacity that the collector reserved before its
   first handshake (§5), takes the whole pending list as the cohort, flags each
   member, clears its `Unseen` flag, sets `UnconsideredPending` to zero
   (§7), and starts a new empty list. Otherwise it takes no cohort, steps 2 and
   3 do not run, and the cycle runs as an object collection (§5, Failure at the
   cut).
2. Fixes the root set: every registered node without the cohort flag, and every
   cohort member with an async pin (§4). A released module can have an async pin
   and no frame yet, because its worker is queued. By the admission invariant,
   cohort async pins only go down, so retirement needs no second check.
3. Turns on the edge barrier of §4, with the same phase word store that
   publishes marking with the module cycle kind. The scans see a native root
   operation or an edge change before that store, and one after it shades. No
   operation sees one of the three without the others.

Only cohort members can be condemned in this cycle. A module created or released
after the snapshot joins the next cohort and is a root now. A cohort member that
the snapshot roots did not reach cannot be reached later. A reached member goes
back to the pending list at the end of the cycle. Case 1 of the last-pin slow
path can put it on the global queue instead. For example, the only importer R
of a cohort member P can release its owner after the snapshot. Then R is a
root, and marking follows its edge to P. If R drops the edge first, the edge
barrier shades P. So retirement never finds an outside pin into a condemned
group.

### Ownership transitions

In S2, every place that drops an owned module uses the owner release, not a
plain delete of a `std::unique_ptr`. In the VM:

- `unsafeInstantiate` and `unsafeInstantiateAndExecute`, which replace
  `ActiveModInst` today by `unique_ptr` assignment (`lib/vm/vm.cpp`).
- `cleanup`, the unregister of a named module, and `~VM`.

The builder finds the rest by searching `lib/vm`, `lib/api`, and `lib/executor`
for `unique_ptr<ModuleInstance>` resets. `ComponentVM` already releases its
units through `terminate()`, and S2 keeps that path (§12).

## 4. Marking modules and graph stability

A module collection takes its cohort at its first handshake (§3). The cohort
can be empty (§10). It marks modules from roots and condemns the cohort
members that it does not reach. Each node, container, and function slot
that it reads while mutators run stays valid from the snapshot to the end
of the sweep.

### The module epoch

Module marks use a process-wide 64-bit module epoch, not the object parity.
It goes up by one at the start of each module collection and never wraps in
practice. It is an atomic. The cut of a module collection advances it in its
phase-gate section. The store is sequentially consistent and comes before
the store of the marking phase (S1 §3). A module is marked exactly while
its node's mark equals the current epoch. An object collection never
touches module marks, so a skipped module scan leaves no stale mark.

### Roots

In a module collection, the roots are:

- Every registered node outside the cohort.
- Every module with a frame on a registered stack or a shadow frame, or on a
  kept list (§9).
- The `CallingFrame` module of a host function's frame (see below).
- Compiled code that calls a function of another module directly. The
  executor pushes no frame for such a callee, and its values can be numeric
  only. S2 §9 shows how the shadow frame records the callee.
- Every cohort member with an async pin at the snapshot (§3).
- The unmanaged-owner record of §1. Every cycle, object or module, marks each
  container registered under it. A late registration by an unmanaged module
  joins the record under the registry lock, so the cut sees it or the
  registration shades it. A plain delete or a `terminate()` of the module
  unregisters its containers by S1 §4.

The critical section that takes the cohort (§3) fixes the root set. The marker
reads no owner bit or pin count later, so an owner release after the snapshot
does not remove a root. A host module on the stack and a module owned through
`std::unique_ptr` are never pending, so they are always roots (S2 §10).

### The CallingFrame root

At the push of a host function's frame, before the pre-host hook and the
`NativeScope` entry, `enterFunction` records the `CallingFrame` module in the
frame. It is a frame root until the pop after the post-host hook.

`Executor::enterFunction` (`lib/executor/helper.cpp`) takes the
`CallingFrame` from the caller, the current stack frame, or the function's own
module. Without a tail call, the frame below keeps it alive (§2). A tail call
removes that frame, and a root does not stop a delete at once. So before a
tail call removes the caller's frame, it sets `Escaped` on the `CallingFrame`
module. This applies to a tail call into a host function, or into any
function whose frame records a `CallingFrame` of another module. Only the
collector can then delete the module, and the frame root keeps it through both
hooks and the callback.

Test: module C tail-calls a host function. During the callback, C's original
importer drops its frame, retires, and drops C's last import pin. C stays
alive until the post-host hook ends.

### Marking

- Module edges are snapshot-at-the-beginning too. During a module collection,
  adding or removing a provider edge shades the provider's node (the edge
  barrier). A node created during the cycle is born marked.
- A funcref marks the module of its function wherever marking finds it:
  stacks, tables, globals, element instances, struct and array fields,
  exception payloads, the pending exception record, host roots, and scoped
  roots. A host function of no module marks nothing.
- An exception marks its tag's module through its stored node id (§1).
- A marked node traces the tables, globals, and element instances registered
  with it, and its provider edges, which include the modules of its function
  and tag imports.
- The marker reaches a node through a function slot header, a node id in an
  exception or an unwind record, a container's registration, or a frame. It
  reads frames during the handshake, while the thread is parked and the
  frame's module is alive. The rules below protect the other paths.

### Stability of nodes and containers

- Nodes. A node that a marker can find stays allocated until that cycle ends
  (§1). Provider edges change only under the release lock and the node lock:
  at instantiation (`addDependency`), at a plain destruction, and at
  retirement. The marker reads them under the node lock. A change during the
  cycle runs the edge barrier.
- Containers. Each table, global, and element instance registers with its node
  at creation, and unregisters first in its own destructor. The marker reads
  only base class members, which live until the end of the base destructor,
  and calls no virtual function. So a derived class can destroy its own
  members first. For C++ source compatibility the classes do not become
  `final`.
- Container owners. Only construction by the owner module and an explicit
  adoption set `ModInst` and the registry link. Adoption moves a container
  from the root registration to the owner registration under the registry
  lock. A first-use registration (S1 §1) never sets or changes `ModInst`. It
  uses the existing owner under the same lock, so it sees the final owner.
  Adoption comes before any use of the container on another thread (S1 §4).
  A container of a module with no node registers under the unmanaged-owner
  record.
- Unregistration follows S1 §4: close to claims under the registry lock, wait
  for claims, and shade the edges of an unvisited container. The marker claims
  under the registry lock, so never on a closing container.

### Function slots and the deferred free

Each free of a function slot, at a module destruction or at
`WasmEdge_FunctionInstanceDelete` on a standalone function, runs this path
once. Three deletes take the tombstone path instead: a plain delete, a
`terminate()` of a module with no node, and the delete of a published
standalone function (§2).

1. Under the phase gate, in one critical section: always store 0 in
   `Generation`. `Length` keeps the last generation (S1 §2). If a module
   collection is active, mark the header `Deferred` and put the slot on the
   deferred-free list, which `AllNext` links. Then `decodeRef` and every other
   normal lookup refuse the slot.
2. After the gate, run the destructor.
3. Free a slot that is not deferred, under the phase gate.

A deferred slot has two completion bits: destructor returned, and deferring
cycle ended. Each side sets its bit atomically. The side that sets the second
bit removes the slot from its list under the gate and frees it. A destructor can
span cycles N and N+1, so a deferred slot has two states, each with its own
list:

- `Deferred`, on the deferred-free list. While N runs, a marker of N can find
  the slot.
- `Retiring`, on the retiring list. The step that ends N walks the deferred-free
  list under the phase gate and sets the cycle bit of each slot. It frees each
  slot whose destructor returned. It moves each other slot to `Retiring` and to
  the retiring list. The slot keeps its storage for the destructor, and the
  marker's allocated-slot query refuses it. The snapshot of N+1 comes later, so
  no marker of N+1 finds it.

A late destructor takes its own slot out of the middle of the retiring list. So
this list has links in both directions: `AllNext` holds the forward link, and
`GrayNext` the backward link. The node index is no longer needed there.
`Generation` is 0 by then, so the checks of §1 ignore the field. Both lists
belong to the phase gate.

A deferred slot carries its own count. Step 1 can mark `Deferred` a slot
that counted work of §7 holds in the running count. If so, it also sets a
`CountedDeferred` bit in the slot header in the same phase-gate section.
Then, under the queue mutex, it lowers the stored slot count of its work
item by one. The running count of §7 does not change. The phase gate and
the queue mutex are taken one after the other, never nested.

The thread that sets the second completion bit frees the slot. It consumes the
bit before the free, in the phase-gate section that unlinks the slot from its
list. In that section it reads `CountedDeferred`, clears it, and adds 1 to a
local counter. Only then does it free the slot. The `RefHeap` locks nest under
the phase gate. So a reused slot never shows `CountedDeferred`. Then it drops
the phase gate. If it holds the release lock, it drops that too. Under the queue
mutex, it lowers the running count by the counter. Then it raises one progress
event of §7. The end step sets its bit under the release lock, so it does this
decrement in its step 4.1 (§5). The second bit is set once, so the decrement
happens once.

The work item and the claim record hold no deferred slot. So the claim can
end, and its node or group can be disposed, before the slot is free.

The tombstone path. A plain delete gives each function slot the life live, then
`Tombstone` with the body destruction, then free (§10):

1. Under the phase gate, in one critical section, it stores 0 in `Generation`
   and sets `Tombstone`. It keeps `TypeId` (§10) and `Length`, which holds the
   last generation. It stores the low 32 bits of the current `CycleSeq` (S2 §5)
   in `GrayNext` as the birth, in place of the node index, and links the slot
   through `AllNext` on the intrusive tombstone list, which the phase gate owns.
   A slot that takes this path is never on the lists of the deferred free. This
   replaces step 1 above. This step raises no count. A cut does not select a
   module collection for a tombstone whose destructor still runs.
2. After the gate, the body destructor runs once. For a plain delete and a
   node-less `terminate()`, it runs here. For a published standalone function,
   it runs through the destruction gate of §3, which can queue it. The queue
   entry owns the body. It is an intrusive work link in the `FunctionInstance`,
   so the gate allocates nothing, and a drain runs the destructor with no lookup
   of the slot. The tombstone becomes eligible only when this destructor
   returns, after any number of cycles. The return publishes in this order:
   1. It publishes the slots in batches of the sweep's batch size of step 4.
      For each batch, in one phase-gate section, it sets the
      destructor-returned bit and `Unconsidered` on each slot of the batch.
      It raises the tombstone count and the unconsidered-tombstone count by
      the number of slots in the batch.
   2. After the last batch, under the queue mutex, it lowers the running
      count of §7 by the number that its work item stored. Uncounted work
      stored zero.
   3. It raises the progress generation of §7.

   So the unconsidered count still rises before the running count falls.

   The slot keeps only its header.
3. The marker's allocated-slot query accepts `Tombstone`. Under the phase
   gate it sets the tombstone mark bit and reads no node.
4. The sweep of module collection N runs after step 3 of the S1 §5 sweep
   drops the all-object list mutex. Under the gate, in one short section,
   it detaches the tombstone list. It walks the detached list with no gate.
   It takes the gate once for each batch of entries, whose size the builder
   picks, and checks each entry of the batch:
   - It unlinks and clears each entry whose destructor returned, whose mark
     bit is clear, and whose birth differs from the low 32 bits of N.
   - It clears the mark bit of each entry that it keeps.
   - For each entry whose destructor returned and whose birth differs from
     the low 32 bits of N, kept or freed, it tests and clears
     `Unconsidered` in the same section as the eligibility check. If the
     bit was set before the clear, it lowers the unconsidered-tombstone
     count. Otherwise it does not. Nothing else lowers that count. So each
     raise of the count is lowered at most once.

   Both predicates compare the low 32 bits of the birth with the low 32
   bits of N. One helper does the comparison, with the width as a template
   parameter. After a rollover, a match only defers an older tombstone by
   one cut. For an entry whose destructor returned, whose mark bit is
   clear, and whose birth matches, the sweep sets `Unconsidered` in the
   same section. If the bit was clear, it raises the unconsidered-tombstone
   count. So a deferred tombstone is unconsidered again, also if an earlier
   cycle checked it, and pressure collects again.

   After it drops the gate, it frees the unlinked slots of the batch with
   only the `RefHeap` locks, lowers the tombstone count, and raises the
   progress generation. After the walk, it splices the kept entries back
   under the gate. A plain delete during the walk adds to the live list
   under the gate.

So N never frees a tombstone born in N. A tombstone born in N, or one whose
destructor returns after the sweep checked its entry, stays unconsidered, so
pressure collects again (§7). A publisher or an invalidator waits on the gate
for at most one batch. The sweep runs after marking and before the end step
releases the token, so no marker reads a freed tombstone. An object
collection skips function-typed tables, so it never frees a tombstone or
reads its mark.

### From a funcref to a node

The marker takes the word of a function reference from a root location, a
container, or the deletion barrier:

1. Under the phase gate, a `RefHeap` query of its own, separate from the live
   check of normal lookups, checks for a readable function slot: live, or with
   the state `Deferred`. A `Retiring`, free, or reserved slot is not readable.
   The state word decides, not the list that holds the slot. The query compares
   the generation of the word:
   - It first compares the high half with `Generation`. If they are equal, the
     slot is live.
   - If `Generation` is 0, it reads `State` with acquire order. Only for
     `Deferred` or `Tombstone`, it compares the high half with `Length`, the
     last generation of the slot. Such a slot cannot be reserved while the
     marker holds the gate, so the plain read of `Length` has no race.
   - In every other case, the word names no readable slot, and the marker stops.
   - For a `Tombstone` slot that passes, the query sets the tombstone mark bit,
     and the marker stops.
2. In the same critical section, it reads the node index from `GrayNext`.
3. After the gate, it holds the node by the rule of §1.

The marker dereferences no `ModuleInstance` and no `FunctionInstance`. A
standalone function has no node and marks nothing. A `Dead` node is never
condemned, so a mark on a module that died in this cycle is harmless.

### The order of destruction

The body of `~ModuleInstance()` runs before its members, such as
`OwnedFuncInsts` and the container vectors
(`include/runtime/instance/module.h`), are destroyed. So for every delete,
plain, by the collector, or by the owner release, the body tears down the
members in this order:

1. It sets `Closing` and unlinks every store, so no named lookup can find or
   pin the module. Today the destructor already unlinks first
   (`include/runtime/instance/module.h`), and S2 adds `Closing`. The owner
   release already unlinked, so this matters only for a plain delete.
2. It runs the host finalizer.
3. It clears the container vectors. Each container unregisters first.
4. It clears `OwnedFuncInsts` and the tags, by the free path above.
5. Under the release lock, it sets `Dead` on the node and releases its
   provider edges with `releaseDependentLocked()`. The check of §1 for an
   active module collection happens here.
6. After the release lock drops, it destroys its keep-alive objects (S2 §11).
   No wrapper destructor runs under the release lock.

After step 4, only a function header on the deferred-free list of an active
cycle names the node. Step 5 keeps the node until that cycle ends. A cycle
that starts during steps 1 to 4 sees a node that is not `Dead`, a live root.

A derived destructor runs before step 1, while the module is still linked.
The marker reads only claimed containers, function headers, and the node, so
it stays safe. A plain C++ delete is outside the contract while a store links
the module, or while a finalizer or another thread can look it up. The owner
unregisters it and destroys its importers first (S2 §10). After step 1, a
debug build asserts zero import and async pin counts.

### What the host finalizer can see

The host finalizer of step 2 runs after the derived destructor. It can use only
its own host data and the data of the module's own memories, which step 3 did
not destroy yet. §5 gives the result of other calls on the module and the uses
that the contract forbids. The rule covers the C API finalizer of the host data
of a base `ModuleInstance` with no derived class. A C++ plugin module keeps its
state in derived members and uses its own destructor. A component unit runs no
guest code at its teardown (§12). The builder audits the built-in callbacks for
any that needs more. The documentation states the rule.

## 5. Retirement and cycle completion

At the end of a module sweep, retirement turns the unmarked cohort members
into one condemned group. The end step publishes every end-of-cycle change in
a fixed order and completes the qualifying requests. Each reader that sees the
`Completing` phase takes a defined action. Nothing after the first free
allocates, so this part cannot fail.

### Retirement

Retirement runs in one critical section under the release lock:

1. The condemned members become one group. The group record gets `Staged`
   and the cycle's `CycleSeq` first (§3). Then each node becomes `Condemned`.
   The group hold count is the sum of the outstanding node holds of its
   members. Each later release of a member's node hold lowers it by one.
2. Detach at the node level, while every member is alive:
   - Edges between members are removed. Their pin counts go down with no
     delete decision, because the group owns every member.
   - Edges to an outside node are released with `releaseDependentLocked()`
     (§3), which deletes nothing at once. An outside module at count zero
     stays pending for the next collection, because a stack or a reference
     can still reach it.
3. Under the registry lock, the members and their containers leave the
   registries. Each container moves to the terminal `Detached` registration
   state, which later cycles never scan. The slots stay allocated until
   finalization.
4. The group goes on the cycle's private list as `Staged`, where no thread can
   claim it. The queue mutex is not taken under the release lock, so step 4 of
   the end step links it into the queue as `Ready`. Until then the cycle owns
   the group.

As a defense only, the marker drops a `Condemned`, `Done`, or `Dead` node
before it enqueues it. The read is safe by the node rule of §1. No pin into
the group can remain. Marking follows the import edges of a live importer to
its providers, and each earlier group was detached at its own retirement.

### Memory reserved at the cut

The sweep is irreversible, so these records are reserved before the commit
check of S1 §10:

- Before a module collection takes the exclusive token, with no collector lock
  held and no reader parked, the collector allocates its group record, which
  contains its queue entry, as one block. It reads the pending count of §3 with
  one acquire load and adds a margin that the builder picks. With a pending
  count of zero, the collector allocates nothing, and the capacity is zero.
- The reservation runs on the thread that drives the cut, with no collector
  lock and no token.
- At the cohort snapshot (§3), under the release lock and the phase gate,
  the cut takes the cohort only if the pending count fits the capacity.
  Otherwise it takes no cohort. This is a resize abort (see Failure at the
  cut). The cut allocates nothing under those locks or while readers are
  parked (S1 §11).
- An empty cohort is a normal case. The epoch advances, and the cohort needs
  no record, so the cut allocates nothing and cannot fail. Retirement and
  the group steps do nothing.
- At each request, the caller allocates its sample, sized by its target set.
  `~VM` and the public collect call allocate it outside the release lock
  (§6, step 1).
- A deferred-delete entry, a survivor queued as a global single-node entry,
  and a queue entry of a node-less record are intrusive links, with no
  reservation.

A free of `RefHeap` allocates nothing (S1 §2). So a free after the commit
cannot fail the sweep. A managed release that defers host work uses only
intrusive links.

### The end step

The end step takes the phase gate inside the release lock (S1 §11):

1. Under the release lock: retirement, steps 1 to 4 above.
2. Under the phase gate as well:
   - It walks the deferred-free list and sets the cycle bit of each slot. If
     this is the second completion bit, the end step frees the slot by §4. It
     adds each `CountedDeferred` bit that it consumes to one integer,
     `FreedCountedDeferred`, and keeps no slot pointer. Each other slot moves
     from `Deferred` to `Retiring` and to the retiring list, where the backward
     link replaces the node index (§1, §4).
   - The parity flips.
   - The phase word becomes `Completing`, which ends "module collection
     active". It is not `Idle` yet.
3. Still under the release lock:
   - The nodes that died during this cycle with no hold are freed (§1). So
     is each node that became `Done`, unheld, and eligible during it.
   - For each reached cohort member, it reads the lifetime word once. With
     no owner, no import pin, no async pin, and `Escaped` clear, the node
     becomes `DeletingQueued` as a `Staged` global single-node entry with
     the cycle's `CycleSeq`. The entry gets `Staged` and the `CycleSeq`
     before the node word shows `DeletingQueued` (§3). Every other reached
     member goes back to `Pending`. Escape sets `Escaped` before the
     escaping reference becomes visible (§2, "The order of escape and
     visibility"). So a member that a visible escaped reference reaches
     always shows the bit and goes back to `Pending`. If a worker set the
     `Unseen` flag of a member in this cycle, its requeue raises
     `UnconsideredPending` (§7).
   - The sample of each qualifying request with no sample is written. It
     records such a member as `DeletingQueued`. The request is not complete
     yet.
4. The locks drop. Then, still with the exclusive token:
   1. Under the queue mutex alone, it links the intrusive entry of each
      global single-node entry of step 3, and moves it and this cycle's
      groups from `Staged` to `Ready`. Both become claimable then. In the
      same section, it lowers the running count by `FreedCountedDeferred`
      (§4).
   2. Under the release lock alone, it sets the completion flag of each
      qualifying request, writes the `System` samples or raises the
      resize-abort counts of a cut that took no cohort (see Failure at the
      cut), and publishes `CompletedSeq`. In the same section, it calls
      `notify_all` on the request condition variable. Then it takes the
      phase gate inside the release lock (S1 §11), stores `Idle`, and drops
      both. The `Idle` store completes the cycle for the pressure wait of
      §7. `CompletedSeq` stays a release-lock field for readers under the
      release lock.
   3. It releases the token.
   4. After the stores of step 4.2, it takes the progress mutex, raises the
      progress event of §7, and wakes the waiters.
   5. Last, under the controller mutex, it lowers the active-coordinator
      count of S1 §10 and notifies the shutdown condition variable. After a
      background resize abort, or a requeue that raised `UnconsideredPending`
      to a threshold (§7), it first sets the pending trigger. After
      this step, the thread touches the controller only through the
      pending trigger check of S1 §1. That check needs no token, no
      worker, and no count. So the shutdown wait of S1 §10 step 5 can
      pass at the free token.
      Admission took the token and raised the count in one controller mutex
      section (S1 §10), so a coordinator that holds the token is counted.

The queue mutex is a leaf and never nests with the release lock. The token
orders the cycles, so completions are published in sequence order. A claimed
group, or a claimed global single-node entry, never needs the token. Only a
request that needs a later cycle waits for the token or for `CompletedSeq`.
At `ShutDown` it returns with the shutdown outcome. Shutdown waits for the
all-claims count of §3, also for claims on caller threads.

The token release never starts a cycle inline. After step 4.5, the
outermost token-using driver of the thread checks the pending trigger, as
S1 §1 says. So an end step never recurses.

The `Completing` phase runs from the store in step 2 to the store of `Idle` in
step 4.2. In it, a `Condemned` node can have a `Staged` group and an
incomplete request. Readers of the phase, a node state, or a request read
under the release lock, and act as follows:

- A new cut waits for `Idle` and for the exclusive token.
- A new request counts a `Condemned` node of a `Staged` group, or a node of a
  `Staged` global entry, as in progress. It waits until `CompletedSeq`
  reaches the current cycle, then acts on the live group state (§6). It
  stores the current `CycleSeq`, so for a target node that went back to the
  pending list only a later cut qualifies. The
  result takes group members from the live group and other nodes from the
  sample of the later cycle.
- A fast release of a `Condemned` node does nothing. The collector owns it.
- The pressure loop of §7 waits until the phase word shows this cycle
  complete (§7, step 2), so the group counts are installed.

The end step of an object collection, step 5 of S1 §5, has a request part.
Under the phase gate, it flips the parity and stores `Completing`. Then, under
the release lock alone, it writes the sample of each qualifying request, and
the `System` samples of a failed cut (see Failure at the cut), and does
step 4.2. Then it does steps 4.3 to 4.5. An object collection cannot
fail after its commit, so it has no failure outcome.

### Requests and completion

The public collect call and the pressure paths of §7 use a request to wait for
the result of a qualifying cycle. The module epoch of §4 stays for module
marks only.

The cycle sequence. At its first cut, each cycle, object or module, takes the
next number of a process-wide 56-bit `CycleSeq`. It does so in the critical
section that takes the cohort, under the release lock and then the phase
gate. An object cut takes the release lock for that step only.

The phase word of S1 §3 publishes the sequence. It is one 64-bit atomic
that holds the cut's `CycleSeq`, the phase, and the kind. In its phase-gate
section, the cut stores the new sequence and the marking phase in one
sequentially consistent store. Later phase stores keep the sequence. A
thread reads `CycleSeq` only from this word, with one load. So no reader
sees a new sequence with an old phase, or the reverse. A cycle that starts
and ends between two loads shows a higher sequence in the second.

The sequence never wraps. Copies in records, such as requests and groups,
are `uint64_t` and always stay below 2^56. The packing helper of S1 §3 reads
and writes the sequence, and comparisons use a plain `>`. The cut checks
the next value before it stores it. If the current value is 2^56-1, the cut
calls `std::abort()` in every build, with no log. It holds the release lock
and the phase gate while readers are parked, and a logger can run host code
(S1 §11). This limit cannot
occur in practice. At 10^6 cuts per second, it takes more than 2000 years.

The request record is intrusive, in the caller's frame:

- It carries its preallocated sample and its node holds, which the caller
  owns.
- Under the release lock, the caller links it into the request list and
  stores the current `CycleSeq` in it, which orders it against each cut.
- It has its own completion flag and sampled result. The cycle that writes
  the sample also stores its own `CycleSeq`. A sampled record is frozen.
  Every later cut, end step, and shutdown abort skips it, so a waiter that has
  not unlinked keeps its first result.
- The release lock owns the link, the sample, and the flag. The waiter reads
  them under it. It waits by the wait idiom of S1 §11 on the request
  condition variable, whose mutex is the release lock.
- Two places notify the request condition variable: step 4.2 of the end
  step, and the shutdown of S1 §10. A waiter on it sleeps until one of
  these holds: its completion flag is set, its resize-abort count differs
  from the value that it read before it slept, `CompletedSeq` reaches the
  sequence that it waits for, or `ShutDown` is set.
- Step 4.2 covers every transition that a request waiter needs: a normal
  completion, a failed reservation, a resize abort, and the `CompletedSeq`
  that a waiter for `Staged` work needs (§3, §6 step 4). The waiter checks
  its predicate under the release lock before it sleeps. So a waiter that
  is already asleep before step 4.2 wakes.
- On every exit, also on shutdown or failure, the caller unlinks the record
  under the release lock before it drops its holds and its frame.
- The end step holds no record pointer across a lock drop. Step 4 walks the
  list again.

Qualification. A cycle qualifies only if its number is higher than the stored
number, and:

- For an object request, the cycle is of either kind, because a module
  collection also marks and sweeps objects.
- For a module request, the cycle is a module collection, or an object
  collection that the cut selected. If the pending list is not empty or the
  tombstone count of §4 is above zero, the cut selects a module collection, also
  with an empty cohort. So a selected object collection cannot condemn a module
  or free a tombstone, and no funcref table needs a scan. A failed cut
  reservation and a resize abort do not select an object collection (see Failure
  at the cut). A target node deleted at once before the cut is `Done` or
  `Deleting` in the sample.
- While the module gate of §13 is closed, the cut selects an object
  collection, and every object collection qualifies for module requests,
  also with pending nodes or tombstones. The gate flag selects this rule at
  the cut.

Sampling. A module collection writes the sample in step 3 of its end step. An
object collection writes it in its own end step, with the live state of each
target node. It makes no group. No cycle overwrites a sample. The sample
records the state of each target node (§6). For each `Condemned` target, both
kinds record its group, also a group that an earlier cycle made and that is
`Ready`, claimed, or `Finalizing`. So step 3 of §6 holds that group, and step
4 claims it or waits for it. A node
pending in the sample stays pending in the result, so the waiter does not
wait for a group that a later cycle makes. A sampled group only picks the
target group, and the waiter acts on its live state (§6).

Completion. Step 4.2, or the end step of an object collection, sets the
completion flag. This comes after the sweep, the retirement, and the move to
`Ready`, and before the token release. A waiter that sees its flag returns at
once.

### The late destructor of a detached container

A member's container can die during a later module collection. Then its slots
can hold words of freed objects, whose slots a new allocation reuses. So the
destructor first reads the registration state under the registry lock:

- `Detached`: it skips the unregistration protocol of S1 §4, with no visit
  claim wait, no pending-unregister count, no shade, and no read of an entry.
  It frees its buffer and returns. A second call does nothing.
- A container that never left a registry follows S1 §4.

### What finalization can read

At finalization, the sweep freed the objects that only the group held,
retirement dropped the provider edges, and earlier members are deleted. One
rule covers every callback during finalization: a host finalizer, a derived
destructor, and the finalizer of a Wasm C API environment. A component unit is
never finalized by the collector (§12).

- It can use its own environment data, its module's own memories and host
  data, and runtime objects that the host owns through its own handle, such as
  a VM or an unreleased module.
- The module context of its own module is valid until its destructor ends. These
  calls on it are refused with a stable result. A registration returns an error,
  because `linkStore()` sees `Closing`. A second owner release does nothing.
  Admission refuses an import pin or an async pin, as for a pending node. An
  export lookup returns not found.
- All other uses are contract rules that the runtime does not detect, because
  the object can already be gone. This covers each saved raw context.
- It must not read a reference from its module's tables, globals, or element
  instances. It must not call or read an imported function, tag, table,
  memory, or global, or use a saved reference or another member of its group.

The documentation of each callback states the rule. A finalizer that needs
state from a peer keeps it in its own environment.

### Stale copies after a plain delete

A plain C++ delete turns the module's function slots into tombstones (S2 §10),
and a call through a tombstone traps. By §4, no slot is reused while a copy
remains in a table, a global, or a root. So a stale copy cannot lead the marker
to an unrelated module. A managed release never frees a slot that a live root
names.

### Failure at the cut

If the reservation before the cut fails with a pending count above zero:

1. The cut takes no cohort, and the cycle runs as an object collection. The
   pending list and `UnconsideredPending` (§7) stay unchanged. The work
   stays as a backlog. A later collection request starts a module
   collection: a release that raises `UnconsideredPending` at a threshold,
   a public collect call, or a failed allocation. There is no other retry
   policy, except after a resize abort (see below).
2. The failure has one completion point: step 4.2 of the end step of the
   same cycle. Under the release lock it writes a `System` sample into each
   module request with a lower stored sequence and no sample. It sets their
   flags with the other completions and publishes `CompletedSeq`. Object
   requests qualify by the normal rule. A shutdown abort skips every record
   with a sample. So no waiter waits for a later cycle. The collector logs
   nothing and calls nothing.
3. The waiter reports the failure after it drops every collector lock. The
   public collect call returns that error. The pressure loop returns
   `RefHeapFull`. `~VM`, which is `noexcept`, logs it, drops its holds, and
   returns with its modules pending.

A resize abort takes no cohort, as in step 1, but it is not a failure. Step 4.2
writes no sample. It raises a resize-abort count in each module request with a
lower stored sequence and no sample. The notification of step 4.2 wakes a waiter
on the request condition variable, because its count changed. A waiter in the
token wait of §6 step 2 wakes at the token release of step 4.3. Either waiter
reads its count under the release lock. Below the bound, it goes back to step 2
of §6 and runs or joins the next cut itself, and that cut sizes again. So a
retry never needs another coordinator. When the count of a request reaches a
bound that the builder picks, its waiter reports the failure as in step 3.

A cycle that a trigger started has no request record. After its resize abort,
its coordinator sets the pending trigger again in step 4.5 of the end step,
under the controller mutex, before it lowers its count, so the cycle loop of S1
§1 runs one more cycle, which sizes again. A count of consecutive background
resize aborts, under the release lock, limits these retries to the same bound. A
cut that takes a cohort sets it to zero. At the bound, the coordinator does not
set the trigger again. The work stays for the next threshold crossing.
`UnconsideredPending` stays above zero, so that crossing starts a module
collection (§7).

If `~VM` cannot allocate its own sample, it installs no request, logs the
failure, drops its holds, and returns (§6, step 1).

Tests:

- The reservation fails on every cut. Each caller returns.
- The group record allocation fails once, and no module is released after
  it. `UnconsideredPending` stays above zero, and no collection starts.
  A public collect call then starts a module collection, which condemns
  the cohort. One thread, no seam.
- Best effort: threads release modules in a loop while another thread runs
  the public collect call. Each call returns, with its targets condemned or
  with the failure after the resize-abort bound. Best-effort race: no seam
  between the sizing and the cut.
- Best effort, because S1 §13 has no seam at the end step: a public collect
  call waits while a background cycle of another thread hits a resize abort,
  and no other coordinator follows. The caller wakes, drives the next cut
  itself, and returns with its targets condemned or with the failure at the
  bound. Run it once with the caller asleep on the request condition
  variable and once in the token wait.
- Best effort, with no synchronous request: threads release modules in a
  loop, so background cuts lose the sizing race. The cycle loop runs at most
  the bound of retries in a row and returns. After the releases stop, the
  next release that reaches a threshold starts a module collection that
  condemns the backlog.
- Best effort, because S1 §13 has no seam at the end step: a waiter sleeps
  on the request condition variable before step 4.2, in three runs. The
  cycle completes normally, or its reservation fails (seam: a replaced
  `operator new` fails the group record), or the waiter waits for the
  `CompletedSeq` of a `Staged` entry. In each run the waiter wakes and
  returns with no later event.
- A death test calls the limit check of the cut with the sequence 2^56-1.
  The process aborts. One thread, no seam.
- An allocation failure is injected at the cut and in a release that defers.
- A condemned group is destroyed during a later module collection, after the
  sweep reused the slots of its swept objects. No shade reads them.

## 6. Finalization and requests

Host finalizers can take store locks and call the embedder. So finalization
deletes the members of each condemned group on a mutator thread, outside every
collector lock, after the mutators resume. `~VM` and a new public call run a
collection at once, then wait for the groups of their target sets. Exactly one
thread finalizes each group, no finalizer runs under a runtime lock, and no
wait cycle can form.

### The finalization queue

The collector owns the finalization queue:

- A group is `Staged` on its cycle's private list, `Ready` on the queue (§5),
  `Finalizing` by one thread, or `Done`. A thread claims a `Ready` group by
  the claim of §3.
- Finalization deletes each member once. Then, on every exit, also on an
  exception, the finalization loop makes the group and its members' nodes `Done`
  and ends the claim in the order of §3.
- Completion is tracked per node from release to `Done`, so a waiter can find
  the group of any released module.

The owner release already unlinked the module, as `terminate()` does today
(§3). A member's node has no edges, so `~ModuleInstance` sees no dependents,
as it asserts today, and no providers. No reference can reach its function
slots.

Node-less work. The queue also holds a standalone function, a callback record
that a worker handed over (§3), or a ready store close of §11. No target set
holds it. Any drain claims and runs it. A standalone function frees one function
slot or leaves a tombstone, so its end is a progress event of §7. A store close
joins the queue only after the admitted count of its block is zero (§11). So no
claimant and no drain waits for an admitted callback.

Each queue entry gets an enqueue sequence under the queue mutex. The public
collect call selects work in three classes:

- Group work comes from its sample: each group of a sampled target, `Ready`
  or later.
- A global single-node entry is handled only as a node target, by step 4 of
  the synchronous wait. This rule takes precedence over the cutoff. An entry
  linked before the request has a node that is `Deleting` at the request.
  So the node is in the target set, or it is already `Done`.
- Node-less records come from a sequence cutoff. The caller first takes the
  latest sequence in its own queue mutex section and keeps it as a local
  value. Then it links its request under the release lock (§5). The two
  sections never nest. The request record never holds the cutoff, and no
  cycle reads it.
- A node-less record queued between the two sections is outside the drain
  on purpose. A module released between them and still `Pending` at the
  request is in the target set, and a later qualifying cut decides about
  it.

Only the public collect call waits for queued or running node-less entries
at or below its cutoff. `~VM` and the pressure loop do not. The call finds
the entries again under the queue mutex each time, and keeps no entry
pointer across an unlock. It finishes once no queued or running node-less
entry is at or below the cutoff. It checks this under the queue mutex, with
the wait idiom of S1 §11. The check walks the node-less entries of the queue
and of the running list. Later
entries do not delay it. If it finds `QueueClosed` set instead, it returns
the deferred status.

An enqueue after `QueueClosed` (S1 §10) still links the entry, and the queue
keeps the intrusive owner. `QueueClosed` affects only claims: no claim takes
an entry after it. The entry stays at exit, as other queued work does. So a
committed cycle that publishes its staged work after the close links it. An
async callback that hands over a ready store close links it, and the close
never runs. That is a bounded leak at exit. A late release caller links its
work and returns. A waiter for that work returns the deferred status.
Thread-owned drains and the destruction gate still run on the releasing
thread (S1 §10).

### Where groups are finalized

A finalizer runs host code and can enter the runtime, so it runs on a
registered mutator thread, never on a background collector worker. In
`gc-impl` a worker can finish a cycle, so any thread can finalize any group.
A thread claims groups as a synchronous caller, in the pressure path, or else
at its next runtime entry after a cycle ends: an `execute`, a release, or an
allocation-driven collection.

A thread claims and finalizes a group only while it holds no runtime lock:

- Each thread keeps a lock depth in its per-thread record (S1 §10). A VM entry
  point (`VM::instantiate`, `VM::execute`, and the others in
  `include/vm/vm.h`) raises it while it holds the VM mutex. No code that can
  claim a group runs under a store or module lock.
- The collector never takes a VM mutex. A collection runs no host code after
  its reservation, and that reservation holds no collector lock (§5).
  So a mutator can drive a cycle at any lock depth. It must be running, with
  its roots registered and no collector lock held (entry, registry, or
  release lock, phase gate, or queue mutex). A failed struct, array, or
  exception allocation, and the public collect call, run their cycle at
  once, also under a VM mutex and with no worker. The condemned
  groups stay queued.
- Finalization never runs under a VM mutex, with or without workers. A VM
  entry point claims queued groups after it drops its mutex, so a finalizer
  that enters the same VM cannot deadlock on it.

### Results before the drain

A finalizer can release every root of the current VM, and the C API wrapper
(`lib/api/wasmedge.cpp`) copies results only after the VM call returns. So the
drain runs at the boundary of the embedder call: its outermost public entry,
C++ or C, which raises a per-thread boundary depth. The runtime clears the
depth when it enters host code, so a call from host code is a new embedder
call (§3).

Every public call that returns retained results, a `*Retained` getter
included, ends as follows:

1. It keeps the results in operation-scoped roots, not in the producer's bag,
   and writes nothing to the caller yet. `invoke` takes these roots as its
   result destination (S1 §7).
2. Only at the boundary, at lock depth zero and not `Finalizing`, it runs the
   thread's deferred-delete list and drains the finalization queue. An inner
   call of the same embedder call skips this step.
3. It copies the results to the caller's buffer, commits them to the
   producer's bag (S1 §8), and drops the operation roots.

Only step 3 writes the caller's buffer, and it cannot fail after the
reservation of S1 §3. A finalizer in step 2 cannot see the results, so it
cannot drop one before the caller gets it. After step 3, a release by a later
finalizer acts as a release by the caller. A nested call, from a host callback
or a finalizer, commits its results when it returns. The outer call keeps its
own until its own commit.

A host callback result needs its own authority at its publication (S1 §3).
A root that a deeper callback drops does not count, also a root of the same
value. The callback that owns the result span can release a root, and the
release is deferred to its exit. A release in a deeper callback than the
owner is a contract violation.

An entry point that returns retained results, an `Expect`, or a
`WasmEdge_Result` is a boundary, and so is every destructor and release call.
It raises the boundary depth and runs step 2 when it leaves (§3). An entry
point that returns a borrowed pointer, a reference, or `void` without an
error, such as the active module getter or a function type getter, is not a
boundary. It drains nothing, so a drain never frees what a borrowed result
points to.

### Finalizers that enter the runtime

Finalizers run outside the collector locks, in a `NativeScope`. A finalizer
can execute, launch, release modules, allocate, or call the public collect
call. Forbidden calls: on a `Finalizing` thread, a VM cleanup, a VM delete,
and a wait on an async handle. On a thread with this VM on its invocation
stack, such as in a host callback of the VM, a cleanup and a delete. At a
lock depth above zero, a cleanup of any VM. This check comes first, before
the cleanup gate or the cleanup mutex (S1 §7). Each forbidden call returns at
once, and the callback finishes as usual:

- `VM::cleanup()` and `WasmEdge_VMCleanup` stay `void`. The call changes
  nothing, logs an error, and asserts in a debug build.
- `WasmEdge_VMDelete` logs an error, asserts in a debug build, and does not
  delete. The VM stays valid.
- A C++ `~VM` or `~Executor` cannot refuse. Its precondition is that it never
  runs on a finalizer thread, or on a thread with that VM on its invocation
  stack. A violation logs an error and calls `std::abort()` in every build,
  because a return frees state that admitted workers use.
- `Async::get` returns `WrongVMWorkflow`. `waitFor` and `waitUntil` return
  false, and `wait` returns (`include/common/async.h`). The C calls, such as
  `WasmEdge_AsyncGet` and `WasmEdge_AsyncWait`, return the same results.
- A launch from a `Finalizing` thread that finds `CleanupPending` set fails
  with `WrongVMWorkflow` and does not wait for the cleanup (S1 §7).
- The inline finalizer of a failed host-info set at a lock depth above zero
  is also refused by every entry point that can wait for a VM mutex or a
  component entry mutex. This includes the direct `ComponentExecutor` calls
  and the VM getters (§11).
- A last component owner drop outside any entry and any abort record can
  run on a `Finalizing` thread or while the thread holds a runtime long
  lock (branch (d) of §12). Such a drop never claims a teardown record and
  never waits.
  This covers the inline finalizer of a failed host-info set, which runs as
  `Finalizing` with the lock depth and the long-lock count of its caller
  (S1 §10). The drop links
  the record of the unit as `Queued` and puts the unit on the teardown list
  of the thread (branch (d) of §12). The thread drains that list at its
  next point that holds no lock and is not `Finalizing`. That is its
  deferred-delete drain (§3), or completion step 4 of S1 §7 on a core async
  worker. A component unit never goes to the global finalization queue.
- `~ComponentExecutor` and `~ComponentVM` never run on a `Finalizing` thread.
  With a registered store root, they also never run under a runtime long lock
  (§12, "The executor of a task"). A violation aborts the process before any
  lock (§12, "Tasks and threads"). So a finalizer that destroys a direct
  executor with a parked task never waits for its registry teardown.

A finalizer must not destroy a producer with an active public call on any
thread, also the producer whose drain runs it. So after a drain, an entry
point, its C wrapper, and the recovery of §7 can still use the producer, its
root bag, and its generation.

A closing producer. `~VM` sets `Closing` under its mutex before its drain, for
a finalizer of that drain that enters the same VM on the same thread. To
destroy a VM during its own call or while another thread calls it stays
undefined, as today, so admission needs no race with the destructor:

- An entry point that returns `Expect`, or a C function that returns a
  `WasmEdge_Result`, checks `Closing` under the VM mutex at its start. Then it
  returns an error that touches no store and no module. This covers the C
  wrapper, which calls the VM method before it touches VM internals.
- A getter that returns a reference or a borrowed pointer, such as
  `VM::getStoreManager()` or the active module, and a call that returns
  `void`, cannot report an error. During `~VM` such a call is outside the
  contract. It stays an externally synchronized borrowed access, as the
  documentation states.
- For a debug assertion only, each VM and executor counts its active public
  calls, from before the first read of VM state until after the drain and the
  commit.

The VM object stays valid until `~VM` returns.

### Workers and the Finalizing state

Workers do not finalize. A worker raises its lock depth for its whole run, never
deletes a module at once, and sends every other destruction that can run host
code to the global queue (§3 and its gate). The one exception is the last
release of a unit-owner hold (§12). A core `asyncInvoke` takes one as its launch
hold, and a `ComponentVM::asyncExecute` worker takes one as its call hold.
The worker
claims and runs the delete of the unit before its completion point, with no lock
held. That delete also runs the virtual destructor of each host-created root
that its cascade detaches (§12, "Host-created instances"). A derived destructor
is inert and is not a finalizer, so it keeps this rule. So it has nothing to
drain at its end, and no finalizer runs on a worker that its producer waits for.
A host function that deletes its own VM or executor from one of their workers
stays unsupported, as today. A function-slot reservation that fails in a worker
returns `RefHeapFull`, unless another thread finalized the groups.

A thread is `Finalizing`, a depth in its per-thread record (S1 §10), while it
runs any module destructor: a group member, a delete at once, or an entry of its
deferred-delete list. It is also `Finalizing` while a failed host-info set calls
its finalizer inline, in a `NativeScope` (§11). That inline call is the one
exception to the rule that workers do not finalize. It neither claims nor waits
for a group. A group
that it makes eligible, or a delete that it starts, stays queued or goes on
its deferred-delete list. The node run of the current destructor runs its
exit segment (§3 end step 1a). The outer drain loop runs the rest after
that, so destructor call stacks stay one level deep. The loop
claims queued groups again after each one, until it can claim none.

A destructor is `noexcept`, so a host exception in a finalizer ends the
process, as today. Process exit does not drain the queue. After the shutdown
of S1 §10, every wait of this section returns at once.

### The synchronous wait

A synchronous caller, `~VM` or the public collect call, holds no module,
store, or VM lock while it waits on its request (§5):

0. Preparation.
   - `~VM` only: before the request, it releases the active module,
     the registered modules, the built-in modules,
     and the plugin modules, in the order of the `VM` destructor today
     (`include/vm/vm.h`). Each goes through the owner release with a node
     hold. `ComponentVM` releases its units as in §12. What
     member destruction releases after the request is outside the guarantee.
   - `~VM` only: after its async workers end (S1 §7), and before the snapshot
     of step 2, it releases the host roots that the VM and its executor
     retained, such as unreleased `execute` results, but not those of a live
     `Async` handle.
   - Both callers: at lock depth zero and not `Finalizing`, it empties the
     thread's deferred-delete list. Otherwise it leaves the entries for the
     outer drain (§3) and skips steps 3 to 5. So a caller that reaches step 3
     never waits for a `Deleting` node of its own. Entries that its own
     claims of step 4 add stay on its list. It never waits for them, and the
     boundary drain at the exit of the call runs them (see No wait cycle).
1. In one critical section under the release lock, it fixes its target set
   and records the current `CycleSeq` as a module request. Steps 3 to 5 use
   the sample of the qualifying cycle. The target set:
   - For `~VM`: every module that this VM released that is not `Done`. At
     each release (`cleanup`, an active-module replacement, an unregister, and
     `~VM` itself), the VM first takes a hold on the module's node. Each module
     ownership record of the VM carries its intrusive history link and its
     node hold slot. The VM allocates the record when it gains the owner, at
     instantiation or registration, which can fail and report the error. So
     every release step of a release and of `~VM` is allocation-free, and
     never drops the only owner before the VM records the node. Only the
     wait sample of `~VM` allocates. The VM drops the holds of `Done` nodes
     at its next release. `~VM` drops every hold before it returns, on every
     path. A delete at once leaves its node `Done`, which the set skips, or
     `Deleting`, which the set includes.
   - For the public call: every node that is `Pending`, `Deleting`, or
     `Condemned` in a group that is not `Done`, at the request. The caller
     takes a hold on each. Under the release lock, it enumerates the
     pending list, the cohort of the running cycle, and the `Deleting`
     nodes. It also enumerates the members of each group that is not
     `Done`.
   - A cohort member at the request stays a target. Its state stays
     `Pending`, so `~VM` runs or joins a cycle in step 2. The running cycle
     took its cut before the request, so it does not qualify. If it condemns
     the member, the sample of the next qualifying cycle records that group,
     and the request waits for it. If the abort or the end step puts the
     member back on the pending list, the next qualifying cut considers it
     again.
   - The set is fixed by node identity at the request. A release after the
     request, a cascaded release of a provider, or a release by a keep-alive
     of §11 adds no node to the set. Such a node outside the set finishes
     later.
   - A cascaded release of a node that is already in the set leaves it in
     the set. An example is a sampled pending provider whose last pin the
     destructor of another target drops. The call reports this node from
     the sample, as pending. It does not wait for it, and it does not count
     it as left on another thread. A claim of step 4 put its delete on the
     caller's own list, and the boundary drain at the exit of the call runs
     it.
   - A thread-owned `DeletingQueued` node at the sample (the table of §3) is
     reported as deferred, and not waited for even if it starts running
     later. Step 4 handles every other node in a deletion state by its live
     state.
   - `~VM` allocates no sample under the release lock. It counts its
     targets under the lock, drops it, and allocates the sample. Then it
     retakes the lock and enumerates. If the count grew, it drops the lock
     and allocates again, a bounded number of times. The last enumeration
     is the critical section of this step.
   - If the sample allocation of `~VM` fails, `~VM` still makes all its
     releases of step 0. It waits for no target, also not for running
     work. It drops its node holds and returns as on the deferred path
     (see The deferred status).
   - The public call sizes its sample by the same recipe as `~VM`. It reads
     its cutoff once, before the first count, and reuses it on every retry.
     Work in that gap is node-less only, so it is outside the drain. The
     last allocation adds a margin that the builder picks. The call takes
     node holds only in the final enumeration, after the count fits the
     capacity. So it has no partial holds to unwind.
   - If the sample allocation of the public call fails, or the bound runs
     out, the call links no request and holds nothing. It runs no cycle and
     returns the allocation error.
2. It runs or joins such a cycle.
   - The public call always does, because it is also the explicit heap
     collection of a program with only structs, arrays, and exceptions. With
     an empty target set, it still drains the node-less entries at or below
     its cutoff (see The finalization queue). It does so only at lock depth
     zero and not `Finalizing` (see The deferred status).
   - `~VM` does only if its set holds a `Pending` node. Otherwise it goes to
     step 3 with the sample taken at the request, so a VM whose modules were
     all deleted at once runs no global cycle.
   - In `gc-impl`, `Controller::collect` returns `false` while another
     collection or a `table.grow` holds the exclusive token. The caller then
     waits for the holder by the wait idiom of S1 §11, so it never blocks a
     handshake, and tries again. At `ShutDown` it returns with the shutdown
     outcome.
   - A cycle that another thread started after the request counts, but not a
     grow or a cycle whose snapshot came first. A completed qualifying cycle
     ends the loop. The pressure path of §7 uses the same condition.
3. Under the release lock, it takes one hold on each group in the sample,
   however many set members the group holds. Until then its node holds (§1)
   keep the group alive. A node still `Pending` after the qualifying cycle is
   reachable, so it is not eligible. The caller drops every hold that it took
   on every return path.
4. For each target group and each global single-node target, the caller
   acts on the live state, not on the sample. It first reads `Done` under
   the release lock, which owns it (§3). If the target is `Done`, it does
   not wait. Otherwise it drops the release lock and reads the stage, the
   queue membership, and `Claimed` under the queue mutex. Only these
   queue-owned fields select the action:
   - A `Ready` group that is not claimed: it claims the group and finalizes
     it.
   - A global entry that is still queued: it claims the entry and runs it.
   - A claimed or `Finalizing` group, or a claimed global entry, also before
     its claimant published `DeletingRunning`: it drops the queue mutex,
     takes the release lock, and waits for `Done` of the group or node, by
     the wait idiom of S1 §11.
   - Claim end step 2 sets `Done` before end step 3 removes the running
     link (§3), and no step clears `Claimed`. So a target that became
     `Done` after the first read still shows `Claimed`, with or without its
     running link. Such a target takes the claimed case above. That wait
     checks `Done` under the release lock before it sleeps, so it returns
     at once.
   - The two claim cases above need `QueueClosed` clear. If it is set, the
     caller claims nothing for that target and does not wait for it. The
     public call returns the deferred status (S1 §10). `~VM` returns as on
     the deferred path.
   - A `Staged` group or global entry: it waits until `CompletedSeq` reaches
     that cycle, and reads again.

   No path waits for a notification without first checking the live predicate
   under its mutex. It waits for a thread-owned `Deleting` node of the set only
   if its destructor already runs, on a `Finalizing` thread. A node still queued
   on another thread's list counts as deferred. A target that a claim of this
   step puts on the caller's own list is not waited for, and does not count as
   left on another thread. The result reports it from the sample (step 1). The
   boundary drain at the exit of the call runs it. A `~VM` that skips global
   work in step 2 uses the same rule for its own targets.
5. It returns when every group of the sample is `Done`. The public call
   reports how many nodes of its set were still `Pending` in the sample, and
   how many were left queued on another thread. If any were left queued, it
   returns the deferred status. `~VM` returns with those deletes still queued,
   to finish when their thread drains, as its documentation says.

So a return of the public call does not show that one given module is gone. A
host that unloads its own callback code follows S1 §10 instead.

The public call drains a fixed set: the groups of its sample, its global
single-node targets, and the node-less entries at or below its cutoff. Its
claims also run their exit segments (§3 end step 1a). Later work does not
delay it, also work that its own finalizers start outside those segments.

The bound covers steps 1 to 5. The drain of step 0 and the boundary drain at
the exit of the call are the outer drain of §3. Each runs until the thread's
list is empty, and a destructor that it runs can add entries. So neither has
a bound. So the call bounds the work that it selects, not its run time. A
boundary drain can delay the return after every target is done. The
documentation of the public call and of its result codes states this scope.

A queued thread-owned delete owns its module and its host data. A host
module's destructor can also read other state, such as a callback environment
pointer. The embedder keeps that state alive until the thread that holds the
delete leaves its outermost runtime call. Then it calls the public collect
call if it needs completion, as the documentation of `~VM` and of
`WasmEdge_VMDelete` states.

`~VM` promises completion only for eligible modules of its set. A module that
another VM, a container with no owner, a retained exnref, or a host root still
reaches stays pending and finalizes later. Releases that no synchronous caller
covers form the idle backlog of §7.

### The deferred status

A caller at lock depth above zero, such as a host callback inside
`VM::execute` or an async worker (S1 §7), must not wait for its own outer
entry point. A `Finalizing` caller leaves the groups for its outer loop, with
a weaker guarantee: every group of its set is `Done`, queued, or being
finalized. Both run only steps 0 to 2, leave the groups queued, and take no
group holds. On this path the public call also claims no node-less entry and
waits for none, whatever its cutoff. The caller can be the thread that runs
such an entry. Or the claimant of the entry can wait for a VM mutex that the
caller holds. `~VM` on this path drops its node holds before it returns. The
public collect call reports that finalization was deferred, as a status in C++
and a distinct result code in the C API. The outer entry point or another
thread finalizes the groups later. The builder names the public call in C++
and in the C API.

### No wait cycle

Only a thread that is not `Finalizing` and at lock depth zero waits on another
thread. Its deferred-delete list is empty, or holds only entries that its own
claims (§6 step 4, §7 step 1) spliced back by §3 end step 1a. It waits for one
of these:

- A group that the other thread finalizes. That thread is `Finalizing`, and
  never waits for a group or a node.
- A `Deleting` node that runs its destructor on the other thread, which
  makes that thread `Finalizing`. A waiter never waits for a node queued on
  another thread's list (step 4).

No thread waits for an entry on another thread's list. A waiter reports a
queued thread-owned node as deferred (step 4). Pressure never waits for a
thread-owned delete (§7). Shutdown waits only for claims (S1 §10). A gate
exit that is not a module delete has no waiter. So the entries that step 4
leaves on the caller's list are outside every dependency, and the caller
can wait with them.

So every thread that a waiter depends on reaches its drain with no runtime
wait. Step 4 still does not wait for a node queued on another thread. That
thread can sit in a callback under a VM mutex, or run its outer invocation,
for an unbounded time, and its host code can wait for this thread.

A finalizer can wait in the runtime only for work that never waits for a
`Finalizing` thread:

- The VM mutex of an invocation, whose holder is at lock depth above zero.
- The exclusive token, whose holder runs no host code.
- Pressure progress, which never counts the waiter's own destructor.

The forbidden calls above do not wait. A launch from a `Finalizing` thread
that finds `CleanupPending` set fails at once, and cleanup runs no deferred
host destruction while it holds the cleanup mutex (S1 §7). So the no-deadlock
claim covers every runtime wait of a finalizer.

Host synchronization is outside this argument. A finalizer that waits in host
code for a thread that waits for it deadlocks, as any host code can today. The
runtime adds no edge to such a cycle. The documentation of the finalizer
callback states that a finalizer must not wait for host work that needs the
finalizer to return first.

## 7. Triggers and pressure

Triggers start module collections. The pressure path recovers slots after a
`RefHeapFull` reservation failure. The thresholds are sampling heuristics, not
bounds. A pressure failure returns `RefHeapFull` at exhaustion, at the round
cap, or at shutdown. At exhaustion, it promises only that a final retry of
the requested batch failed (see The function-slot pressure loop).

### The background trigger

A release that adds a module to the pending list requests a collection, and
requests are batched. The destructor return of a plain delete raises the
tombstone count of §4 and requests one too. The count threshold counts each
tombstone as reclaimable work.

A count, `UnconsideredPending`, is the number of pending-list nodes that no
cut has seen yet. It is a per-node count, not an event count. Each node has
an `Unseen` flag, a release-lock field outside the lifetime word. Each
release that adds a node to the pending list sets the flag and raises the
count under the release lock. A requeue by the end step of §5 sets no flag.
It raises the count only for a node whose flag a worker set during the cycle,
by case 1 of the last-pin slow path of §3. The end step clears that flag on a
node that it queues for deletion.
The last async pin release of a worker sets a clear flag of a pending-list
node and raises the count (§3).
The cohort snapshot of §3 clears the flag of each member and sets the count
to zero. A node that leaves the pending list without a cut, by case 2 of the
last-pin slow path of §3, clears a set flag and lowers the count. A cut that
takes no cohort, after a failed reservation or a resize abort, leaves the
flags and the count unchanged (§5). So the count is zero when no pending
node is unseen.

At a count or a memory threshold, which the builder picks, the trigger starts
a collection in two cases:

- `UnconsideredPending` plus the unconsidered-tombstone count of §4 is above
  zero.
- The last module collection condemned a group or freed a tombstone.

So reachable pending modules and held tombstones can stay above the
thresholds until a new release, a newly eligible tombstone, or another
collection.

Each raise of `UnconsideredPending` checks the thresholds after the release
lock drops. A release that adds a node acts as below. A worker's last pin
release (§3) sets the pending trigger of S1 §1 if a threshold holds, and
wakes a collector worker if one runs. A requeue by the end step of §5 sets
it at step 4.5, and the token release check of S1 §1 takes it. With no
collector worker, the next poll, allocation, token release, or public
collect call of any thread runs the collection. With no later runtime
entry, the node stays pending. This is the caller-driven rule of S1 §1.

A release that reaches a threshold under a VM mutex collects at once, also
with no worker (§6). Its groups stay queued until the entry point drops the
mutex. By S1 §11, a registered thread blocks on a VM mutex in a
`NativeScope`, so the handshake does not wait for it.
Its reservation also runs under that mutex ("Memory reserved at the cut", §5).
The same holds for a cut that a pending trigger starts at a safepoint poll.

A thread that reaches a threshold under a collector lock, as in
`releaseDependentLocked()` under the release lock, sets a pending trigger. Its
next safepoint poll runs the cycle, so a long invocation cannot defer it without
a bound. A short release or a nested finalizer can reach no later poll. The
trigger then follows the rule of the last pin release above. An allocation
failure is never deferred (§6).

### The memory estimate

The memory threshold measures retained bytes. At its release, each module
stores in its node an estimate, the sum of:

- The live pages of its own memories times 64 KiB.
- Its live table entries times 8 bytes, the size of a `RefVariant`.
- Its function slots.
- The size of its compiled code.

Live sizes count, not reserved capacity, so a large memory alone can reach the
threshold. The end step of §5 takes the estimate again for each module that
goes back to the pending list. A pending module can still run and grow, so
nothing bounds its bytes between two samples, as the documentation says.

The sample reads only race-free copies:

- The port keeps a relaxed atomic copy of the page count of each memory and
  the size of each table, which every grow and shrink updates. Today
  `MemoryInstance::getSize` reads the plain minimum of the memory limit
  (`include/runtime/instance/memory.h`), and a table grow writes `LiveSize`
  plainly, while other threads can change both. A stale copy suits a
  heuristic.
- Under lazy JIT, the code size is a relaxed atomic counter of the lazy
  record, which it raises under its lock when it publishes code.
- Each estimate is a saturating 64-bit value.
- The totals are exact 128-bit sums, updated under the release lock, so a
  removal subtracts exactly what the add added and a total never overflows. A
  threshold check saturates the total to 64 bits.

The trigger counts only pending modules, because a condemned group needs a
finalizing thread, not a collection. A second total, of the condemned groups
that are not yet `Done`, serves the pressure loop and diagnostics. Only its
drain bounds the condemned backlog (see The finalization backlog).

### Reclamation points

A pending module below both thresholds is reclaimed at the next of these
points, and not before:

- An allocation-driven collection (struct, array, or exception).
- A failed function-slot or exception-slot reservation.
- A later release that reaches a threshold.
- `~VM`, or the public collect call.

The loss of the last root of a pending module or a tombstone is not an event.
For example, a guest clears a table entry. If no point above follows, the module
stays pending, also in a process that runs only numeric code. An embedder that
needs a bound calls the public collect call.

So a process can keep a short tail of pending modules, by design. No
timer thread reclaims it, because that adds a thread to every process for a
rare case. The groups that a threshold collection condemns are finalized at
the next entry at lock depth zero.

### Recovery by slot kind

Recovery depends on the partition of `RefHeap` that ran out: data, functions,
or exceptions (`include/runtime/refheap.h`).

- Struct, array, and exception slots come back through any sweep. If such a
  reservation fails, the thread at once runs a collection whose first cut
  comes after the failure (§5, §6). It waits for an active cycle whose
  snapshot came first, then runs or joins the next one. It retries once after
  the sweep, and needs no pending module. The sweep destroys an exception,
  and its payload vector, before it frees the slot, as `RefHeap::free`
  expects.
- Function slots come back only through finalization, or through the free of a
  tombstone by a module sweep (§4). A slot at its last generation leaves every
  count of this section as a freed slot does, but no reservation gets it again
  (S1 §2).

Function recovery needs lock depth zero (§6). It never runs under a module,
container, store, or VM lock, because a collection can need a module's
containers and a finalizer can enter module APIs. Today
`ModuleInstance::addFunc` and `addHostFunc` call `FunctionInstance::create`
under the module mutex. So function slots are reserved before any module
lock:

- Instantiation reserves its function slots first, as one batch, all or
  none. A partial reservation returns its slots before the recovery starts.
  `addFunc` consumes a reservation and cannot fail for lack of space. It
  still makes room in both function lists first, as today, and can fail
  with a `System` reason: `RefHeapFull` for a list entry, or
  `AllocationFailed` for a constructor that runs out of memory (S1 §1). Each
  failure returns the unused reservation.
- At `e4284a28a`, a function import from an official plugin that is not
  installed gets a stand-in host function that traps (`PluginMockFunction`,
  `lib/executor/instantiate/import.cpp`). The importing module owns this
  function in a slot of its own, and the import adds no provider edge and no
  pin. So the batch counts each function import whose module name is in the
  official plugin table, whether or not the plugin is installed. The name alone
  decides, so a store change after the count cannot make the batch too small.
  Unused reservations return as above.
- `addHostFunc`, and the C API that adds a host function, create the slot
  before they take the module lock.
- `catch_ref` holds no module or container lock, because exceptions no longer
  live in the module.

A function-slot reservation fails with one of two kinds of S1 §1:

- `Impossible`: the request exceeds the usable total capacity of the function
  partition. It fails at once.
- `Capacity`: the request exceeds the free capacity minus the current
  reservations. It starts the loop below.

### The function-slot pressure loop

When a function-slot reservation fails with `RefHeapFull` at lock depth zero
and not `Finalizing`, the thread runs a loop of rounds. Each round:

1. At the round start, it reads the latest enqueue sequence of §6 under the
   queue mutex. It claims and finalizes only entries at or below it, and only
   claimable work as step 6 defines it: work whose stored or installed
   function-slot count is above zero, or a node-less entry with a function slot.
   It skips work with no function slot, such as a store close with no function,
   and leaves it for ordinary finalization. After each claimed item with a
   function slot, it retries the reservation, and a success ends the loop. It
   retries also when the item left its slots `Deferred` or made them
   tombstones. Step 5 decides about those slots before any wait. It
   reads no per-item total. Ordinary finalization outside pressure keeps its
   rule of §6. One host callback can take an unbounded time, but a stream of new
   entries cannot keep one round from its retry.
2. It loads the phase word of §5 once. If the word shows a module collection
   that is active or `Completing` (§5), the word's `CycleSeq` is the start
   sequence S of that cycle. It waits by the wait idiom of S1 §11 on the
   progress mutex, until cycle S is complete or `ShutDown` is set. Cycle S is
   complete in two cases: the word's sequence is above S, or it equals S with
   the phase `Idle`. The end step stores `Idle` before it takes the progress
   mutex and raises a progress event (§5, step 4.4). So a waiter that checks the
   word under that mutex cannot miss the wake. If another cut follows at once,
   this also holds. The cohort is off the pending list and the function-slot
   counts of its groups are not installed yet. This wait is short. Step 2 never
   waits for an object collection. After the wait, it runs step 1 again with a
   new cutoff, which it reads under the queue mutex after the wait. It finds
   each entry again under the mutex and keeps no pointer. So it claims the
   linked entries of an adjacent later cycle too, but no entry linked after the
   new cutoff. It has no path that drains everything.
3. In the first round, it runs a synchronous module collection whose first cut
   comes after the failure (§5), even with an unchanged pending list, and
   finalizes the groups that it condemned. With a tombstone count above zero,
   the cut runs as a module collection also with an empty pending list (§5), and
   its sweep can free the tombstones. A list can become collectible when a table
   or global is cleared, a retained value is released, a frame returns, or a
   snapshot edge goes away. In a later round, it collects again only after a
   progress event, or if `UnconsideredPending` (see "The background trigger") or
   the unconsidered-tombstone count of §4 is above zero. So an owner release
   after the last cut starts a collection. A root release, such as `releaseRef`
   (S1 §8), raises neither count and is no progress event. The loop does not
   observe it, and the contract below covers it. A tombstone that a module
   collection already checked is not a reason to collect again. A tombstone is
   never storage to wait for. Only a cut of this step waits for an object
   collection. If a cycle of either kind whose snapshot came first holds the
   token, the cut waits for the holder by step 2 of §6. Then it runs or joins
   the next cycle. Steps 2, 5, and 6 never wait for an object collection.
4. It reads the progress generation under the progress mutex, and the
   module epoch of §4. Then it retries the reservation. If the retry
   succeeds, the loop ends.
5. Otherwise, it reads the running count, the global queue, and the phase word
   in one queue mutex section, as in step 6. After it drops the queue mutex,
   it reads the unconsidered-tombstone count under the phase gate and
   `UnconsideredPending` under the release lock. Then it decides in this
   order:
   1. If the global queue holds claimable work, it starts the next round at
      once and does not wait, also while counted work runs. Step 1 of that
      round claims the work.
   2. If either count is above zero, it starts the next round at once. Step 3
      of that round collects.
   3. If other threads have counted work in progress, it waits by the wait
      idiom of S1 §11 on the progress mutex and its condition variable. It
      waits until the generation differs from the one of step 4 or
      `ShutDown` is set, then starts the next round.
   4. Otherwise, it goes to step 6.

   The progress mutex guards the generation, so the wait cannot lose a wake.
   A tombstone that becomes eligible after step 4 ends the wait, because its
   destructor return raises the progress generation (§4). So does a group or
   an entry that becomes `Ready`. Each raise of `UnconsideredPending` ends
   it too, and the next round collects in step 3. The classes of work are
   those of §6:
   - Counted: a group that another thread finalizes and whose installed
     function-slot count is above zero, a node whose destructor runs
     (`DeletingRunning`, §3), and each function slot that such work left
     `Deferred` or `Retiring`, until it is physically free or a tombstone.
     Such a slot carries `CountedDeferred` (§4).
   - Not counted, because its owner can block for an unbounded time: a node
     on another thread's deferred-delete list (`DeletingQueued`). The result
     reports its slots, as in §6.
   - Not counted, for the same reason: function slots that another thread
     reserved and did not yet consume or return (S1 §1), such as the unused
     part of an instantiation batch. So a reentrant allocation inside a start
     function never waits for its own batch. The return of a reservation
     is a progress event, so a waiter for counted work wakes and retries.
   - Claimed in step 1 of the next round, not waited for: claimable work on
     the global queue, a group with a function slot or a node-less entry such
     as a standalone function that a worker handed over.
6. It stops and returns `RefHeapFull` for one of three reasons, and logs
   which one at debug level:
   - Exhaustion: no counted work, no claimable work, no active module
     collection, no unseen release, and no unconsidered tombstone remains.
     Exhaustion is exactly the checks below. It reads four values in one queue
     mutex section (§3). The running count must be zero, and the global queue
     must hold no claimable work. Here claimable work is global work whose
     stored or installed function-slot count is above zero, or a node-less entry
     with a function slot. It loads the phase word once, then the module epoch.
     The word must show `Idle` or an object collection, and the module epoch
     must equal the one of step 4. Otherwise the loop starts another round. The
     debug log names an accepted object collection as ignored. After it drops
     the queue mutex, it reads that the unconsidered-tombstone count is zero,
     under the phase gate, and that `UnconsideredPending` is zero, under the
     release lock. Otherwise the loop starts another round. Then it reads the
     progress generation again. If it differs from the one of step 4, the loop
     retries the reservation and does not return. A destructor return raises the
     unconsidered count before it lowers the running count (§4). So a move out
     of the running count is visible in the unconsidered count. Last, it retries
     the reservation of the requested batch once more. A success ends the loop.
     A failure returns `RefHeapFull`. The failed final retry is the
     linearization point, not the queue mutex section. Pending modules that the
     collection reached do not keep the loop going.
   - The round cap, which the builder picks, also while progress continued.
     It counts each round that starts at step 1, however the round ends.
     This includes a round that waits in step 2, joins a cut of another
     thread, or restarts from step 6. If another thread supplies the cut
     of step 3, that cut counts as the round's collection.
   - Shutdown.

So a slot freed after step 4, also by an unrelated thread, ends the wait at
once. A wait can last as long as a host finalizer on another thread that holds
the slots. The round bound limits the number of waits, not their length, as
the documentation states.

The contract of a `RefHeapFull` return at exhaustion: each condition of
step 6 held at its own observation, in the stated order. The final retry of
the requested batch failed after all of them. Work that appears after an
observation is not excluded. Function slots that another thread reserved
are not excluded either, so exhaustion can return while another thread
holds the last batch. The failed final retry is the only
linearization point. The contract does not say that no
slot is free, because one free slot does not make a batch fit. It does not
promise that no pending module was unreachable at the last qualifying cut.
The events of step 3 deliberately under-approximate root loss. A table or
global overwrite, a frame return, and a root release such as `releaseRef`
have no cheap signal and start no new round, so a caller that knows of one
can retry.

A pressure failure reports four numbers apart: the estimate of pending modules,
the function slots that condemned groups and `Deleting` modules hold, the
function slots of work in progress, and the function slots that other threads
reserved and did not yet consume or return. A reachable pending module counts
only in the first. The report also gives the number of rounds.

The running count. The collector counts the function slots of counted work,
for pressure only. Shutdown uses the all-claims count of §3 instead. Each
change happens under the queue mutex and is followed by a progress event:

- Each work item has a `Counted` bit and stores the number of slots that it
  added. The queue mutex section that raises the count writes both
  together.
- Global work is charged only at claim step 1 of §3. Here global work is a
  group, a global single-node entry, or a node-less record.
- At its destructor start, a thread-owned node is charged. The charge
  takes the queue mutex after the release lock drops and before the
  destructor runs. If the item has `Counted` set, the destructor start adds
  nothing. So a global single-node entry is charged once.
- Uncounted work, such as a plain delete or
  `WasmEdge_FunctionInstanceDelete`, stores zero and leaves `Counted`
  clear.
- It goes down by one for each counted function slot that becomes free with
  no deferral, and the stored number of its item goes down with it.
- A counted slot that becomes `Deferred` leaves the stored number of its
  item at once and carries `CountedDeferred` (§4). It stays in the count
  until both completion bits of §4 are set and the slot is free. That is at
  the cycle end or the destructor return, whichever comes last. The thread
  that frees it consumes the bit before the free, then lowers the count by
  one (§4). So the count never goes below zero.
- The claim end of §3, or the destructor return of a thread-owned node,
  lowers the count only by the number still stored in the item.
- A claimed node-less entry with a function slot counts like
  `DeletingRunning` until its slot is free or a tombstone.
- When the destructor of a node-less release or a plain delete returns, it
  lowers the count by its stored number, in the order of step 2 of the
  tombstone path (§4), and its slots join the tombstone count. The sweep
  that frees a tombstone lowers the tombstone count and raises the progress
  generation, on whatever thread it runs.
- Work with no function slot, such as a group with none, never enters the
  count and never makes the loop wait.

Progress events. A progress event raises the progress generation under the
progress mutex and notifies. Each change of the running count is one, and so is
any physical free of a function slot by any thread. This includes the free of an
unpublished standalone function by `WasmEdge_FunctionInstanceDelete` on the
host's own call, which is not counted work, and the return of a rejected batch's
reservations. A group or a queued global entry with function slots that becomes
`Ready` is a progress event too. So a waiter in step 5 wakes and claims the work
in step 1. The `Idle` store of a module collection is one too.
So is each raise of `UnconsideredPending`, so an owner release ends a wait
of step 5. The raiser takes the progress mutex, a leaf, under the release
lock (S1 §11). The `Idle` store
of an object collection, and work with no function slot, notify the waiters but
do not raise the generation.

### Pressure under a lock or while finalizing

At lock depth above zero, or on a `Finalizing` thread, the thread neither
finalizes nor waits for finalization (§6). It runs steps 2 and 3 without
finalizing and retries the reservation once. If that retry fails, it returns
`RefHeapFull`, for example to a host function under a VM mutex further up the
stack.

### The instantiation retry

A VM entry point can recover from a marked pressure failure of an
instantiation by running it once more:

- The mark. Only the up-front function-slot reservation of an instantiation (§1,
  §12), at lock depth above zero, after its one retry, returns `RefHeapFull`
  with an internal mark. It comes before any effect, so nothing is undone, and
  no input with visible effects is retried. A failure after an effect, such as
  for a component part that the up-front count missed, is not marked (§12). At
  lock depth zero, the reservation runs the whole loop itself and is never
  marked.
- The recovery is one pass that only finalizes and collects. It reserves
  nothing and does not wait for other threads. Its steps:
  1. It reads the latest enqueue sequence of §6 under the queue mutex. It
     claims and finalizes the claimable work at or below that cutoff, as
     step 1 of the pressure loop does, with no reservation retry between
     the items.
  2. It runs one synchronous module collection whose first cut comes after
     the marked failure (§5), as step 3 of the first round of the pressure
     loop does. Then it claims and finalizes the claimable groups that this
     collection condemned.
  3. It returns. Its result is no error, and the rerun decides.
- The pass never waits for work that another thread runs: a claimed group,
  a finalizer, a delete on another thread's list, or counted work. It skips
  steps 2, 5, and 6 of the pressure loop. The cut of step 2 has the only
  wait of the pass, the wait of any synchronous collection: if a cycle
  whose snapshot came first holds the token, the cut waits for that holder
  by step 2 of §6, which runs no host code. Then it runs or joins the next
  cycle.
- The pass ends after step 3, whatever it freed. At `ShutDown`, the
  collection of step 2 returns the shutdown outcome, and the pass returns.
  A stop of the producer does not end the pass. The rerun sees it at its
  first poll (§12).
- One entry point call runs the instantiation at most twice, each with at
  most two up-front reservation attempts, so at most four attempts in all.

The rerun repeats only the instantiation. Earlier effects stay.
`VM::unsafeRunWasmFile` (`lib/vm/vm.cpp`), for example, sets the VM stage when
it stores the module, and in JIT mode copies the AST and attaches a JIT
executable. So right before the instantiation, the entry point takes its
generation snapshot and records the stage and the loaded unit. The rerun uses
the same AST and attached executable, and never loads, validates, or attaches
again. A one-shot async worker holds the VM mutex and never finalizes
(S1 §7, §6), so its marked failure returns plain `RefHeapFull` after its one
retry. `VM::instantiate`, the synchronous one-shot runs,
`ComponentVM::instantiate`, and the named registrations
`VM::unsafeRegisterModule` and `ComponentVM::unsafeRegisterComponent`
(`lib/vm/vm.cpp`, `lib/vm/component_vm.cpp`) handle a marked error:

1. The entry point reads the lock depth of §6. If its own mutex is not the
   only runtime lock of the thread, or the thread is `Finalizing`, it runs
   no recovery and returns plain `RefHeapFull`. An example is a host
   callback under the mutex of another VM that calls `VM::instantiate`.
   Otherwise the entry point drops its mutex and lowers the lock depth.
2. It runs the one-pass recovery above at lock depth zero.
3. It takes the mutex again, and checks the stage and the loaded unit against
   the snapshot. The VM generation goes up at every load, cleanup,
   active-instance change, and registration or unregistration through the VM,
   so it catches each change of the VM's own state.
4. If they match, it runs the instantiation again, once. Otherwise it returns
   `RefHeapFull`.

A named registration validates, and in JIT mode copies the AST and attaches the
executable, before it instantiates. Its rerun keeps that validated AST and the
attached executable, and keeps the ownership record of §3, which the VM
allocated before the first attempt. The rerun checks the name again, as each
instantiation with a name does today (`Executor::instantiate`,
`lib/executor/instantiate/module.cpp`). If another registration took the name
during the recovery, a core rerun returns `ModuleNameConflict`. A component
registration follows the same steps, with the unit batch of §12. Its rerun
checks the name in `ComponentExecutor::instantiate`
(`lib/executor/component/component_module.cpp`) and returns
`ComponentRegistrationConflict`, as today. Each kind keeps its own code also at
the store link (`include/runtime/storemgr.h`,
`include/runtime/component/storemgr.h`). The registration of an existing
instance instantiates nothing and is never marked.

The entry point uses no VM state while the mutex is dropped:

- The retry resolves the named bindings of a shared store again, by design. A
  finalizer that changed them changes the result, as a change before the call
  does.
- The configuration of a VM does not change after its creation, so the retry
  does not check it.
- The inputs stay alive. A synchronous call borrows the caller's bytes, path,
  or AST, which the caller keeps for the call. A one-shot entry point owns its
  input (S1 §7). The destination is the VM itself, which stays alive by the
  rule of §6.

The mark never leaves the entry point. A marked failure of the rerun returns
plain `RefHeapFull`.

### The finalization backlog

Condemned groups keep their function slots until they are finalized. So the
queue counts in the function partition of `RefHeap` and the backlog total, not
in the trigger. A thread at lock depth above zero cannot drain it. A long
async worker whose host callbacks release modules, with no other thread in the
runtime, accumulates groups without a bound until another thread enters or the
worker ends. This backpressure is by design, and the documentation of the
async calls states it:

- Every runtime entry at lock depth zero drains the queue: an `execute`, a
  release, and an allocation. The end of a worker does not (§6).
- Without such an entry, a function-slot reservation in the worker fails with
  `RefHeapFull` once the function partition is full. It never waits and never
  deadlocks. Struct, array, and exception slots still recover through sweeps.
- The public collect call from another thread at lock depth zero drains the
  backlog queued at its sample (§6).
- If the instantiation of a one-shot launch fails so, its handle gives
  `RefHeapFull`. The embedder calls the public collect call from a thread at
  lock depth zero that is not a worker, and launches again. An embedder that
  uses only async calls must make that call from time to time.

## 8. Exceptions

Exceptions are collector objects (S1 §2) that the sweep destroys before it
frees their slots (S1 §5). The pending exception record keeps the storage of
S1 §3. The invariant: from a throw until publication, abandonment, or
replacement by a trap, the record roots the tag, the payload, and the
exception, with no gap.

### The unwind record

The thread-local `PendingExn` (`include/executor/executor.h`) holds the tag,
the payload, and, for `throw_ref`, the exception slot. `proxyThrowRef` and
`proxyCatchPop` (`lib/executor/engine/proxy.cpp`) keep the exception
identity in it while the mixed-mode unwind (`lib/executor/helper.cpp`) drops
frames. In S2:

- Each registration owns an unwind record, and `PendingExn` points to the
  record of the current registration. A nested registration saves and
  restores the pointer, as for the auxiliary roots. So a host callback that
  enters a second executor keeps the outer record.
- The record holds the tag, the node of the tag's module, the payload, and, for
  an exnref, the word of the exception reference, not only an
  `ExceptionInstance *` (S1 §3).
- The collector scans the exception slot and the payload values that the
  reference map of S1 §5 names. A module collection marks the tag's module
  through the stored node and never reads the `TagInstance` (see §4).

### The root lifetime of the record

A throw fills the record, and it stays a root until one of these clears it:

- Publication: the payload values, and for `catch_ref` the exnref, are on
  the value stack or in the shadow frame.
- Abandonment: the exception leaves the outermost entry as an error.
- Replacement by a trap from an unrelated instruction, a host error, or a
  failed allocation in the catch. The code that raises the trap clears the
  record and the pending tag together and discards the guest exception. No
  handler sees it, and the trap unwinds as any trap does.

So a `catch_ref` allocation, and a pressure collection inside it, run while
the record roots the tag and the payload.

A rethrow keeps identity. `throw_ref` fills the record with the reference word,
tag, node id, and payload of the existing exception. A `catch_ref` of a record
with a reference word publishes it and allocates nothing. Only a record filled
by `throw` allocates at its `catch_ref`.

Every hand-off keeps the record filled. Today the compiled-to-interpreter
hand-off in `lib/executor/helper.cpp` clears `PendingExn` before it calls
`throwException` with a local tag and exception pointer, which leaves a gap.
In S2 it passes the record on. The interpreter catch path pops frames,
publishes, and then clears the record.

### The compiled catch

Today `proxyCatchPop` copies the whole payload, `v128` and other numeric values
too, into a raw output buffer for SSA values, and clears the pending tag, by
which compiled code detects an outstanding exception. In S1 and S2 the compiler
adds a reference buffer, a `uint64_t *` laid out by the catch clause. Each slot
is one 8-byte reference word, 8-byte aligned (S1 §4). In the payload a reference
is bytes 0 to 7 of a 16-byte `ValVariant` cell, and the proxy copies only that
word into the slot.

- `catch` or `catch_ref`: one slot per reference field of the tag type, and
  one more for the exnref of `catch_ref`.
- `catch_all_ref` (`lib/llvm/compiler/function_compiler.cpp`): one slot for
  the exnref, because the tag is known only at run time. The record
  protects the payload in the exception until the exnref is in its slot.

The steps:

1. Before `kCatchPop`, the compiled code pushes a shadow frame whose slots
   are the reference buffer, all set to null.
2. The proxy writes the numeric values into the output buffer, and the
   reference fields and then the new exnref into the reference buffer. For
   `catch_all_ref` it writes only the exnref.
3. Only then does the proxy clear the record and the pending tag.
4. The compiled code loads references only from the reference buffer. The
   load of the exnref publishes it to the guest.

A collection inside the proxy, such as at the exnref allocation, reads only
null or written slots. A failed allocation keeps its error, as in the
interpreter (S1 §2): `RefHeapFull` for a failed reservation, and
`AllocationFailed` for a constructor that fails. For either error the proxy
clears the current record and the pending tag, and then traps with that
error by the trap rule above. Compiled dispatch sees no outstanding
exception. The record of an outer registration stays.

The layout is the same in S1 and S2. In S1 the same frame roots a payload
with a struct or an array (S1 §3). In S1 the exnref slot of `catch_ref`
and `catch_all_ref` gets the module-owned exception, as `kCatchPop` gives
it today. That is a new exception, or `PendingExn.Inst` on a rethrow. S1
commit 4 tests both cases (S1 §13 §6). S2 commit 3 changes only the owner
of the allocation: the collector, the birth color, and the escape check.
The S1 version bump (S1 §6) covers the change of `kCatchPop`. At later
safepoints the values live in shadow frames, as any value does.

### Tags after a plain delete

A plain delete (§10) frees the `TagInstance`s of the module, but an escaped
exception can outlive them.

- Validation. `throw_ref` in the interpreter (`runThrowRefOp`,
  `lib/executor/engine/controlInstr.cpp`) and in `proxyThrowRef` first
  resolve the full node id that the exception stores for its tag's module.
  For a stale generation or a `Dead` node, they trap as a call through a
  tombstone does and read no `TagInstance`. So a stale tag never enters an
  unwind record. Every other runtime or host read of the tag of an
  exception does this check first.
- Contract. The preconditions of a plain delete exclude an unwind record
  that holds a tag of the module. They also exclude the span from a
  successful check of a tag of the module to the moment its record holds
  it. This covers the republication of the payload in `runThrowRefOp` and
  `proxyThrowRef` (see §10).

## 9. Compiled code and lazy JIT

Compiled code must keep every module that it runs in rooted, also across
direct calls into another module. Lazy JIT code (code compiled at the first
call of a function) must stay valid while any executor can call it. The
escape check and the transfer check of §2 give the same result as in the
interpreter.

### The escape check

The escape check runs in the same C++ barrier on every reference store,
whether marking runs or not. It reads one flag on the target module and
sets it once. The transfer check is not in the barrier but at calls,
returns, and catches between modules (see "The transfer check").

### Lazy JIT state

The handler of a miss serializes its check of the compiled state against
`unsafeUpgradeToCompiled` under the engine lock
(`include/executor/executor.h`). Today `unsafeUpgradeToCompiled`
(`include/runtime/instance/function.h`) stores the code pointer plainly and
destroys the interpreted body, and in S1 two executions under the shared
lock of a worker and `VM::execute` can race on it.

S1 changes the upgrade:

- The interpreted body stays alive until the module is deleted.
- The code pointer is published with a release store. The inline fast path
  of `call_indirect`, the proxies, and `enterFunction` read it with acquire
  order.
- `enterFunction` loads the code pointer once per dispatch and takes the
  compiled or the interpreted path from that value.
- The interpreted path reads instruction bounds and local counts from the
  kept body, which never changes. So the repeated reads of `runFunction`
  (`lib/executor/engine/engine.cpp`) agree.
- A cache miss that finds no code after materialization takes the executor
  fallback.

A test upgrades a function while another thread runs it in the interpreter.

Today the `LazyJITEngine` of the VM holds the lazy JIT state
(`lib/llvm/lazyjit.cpp`). Module replacement, unregister, and `instantiate`
call `unregisterInstance`, and `cleanup` drops the engine through
`clear()`. In S2 a named core worker takes no VM mutex, and an escaped
module can run through another executor. So lazy code gets its own lifetime:

- The JIT state of one AST module is one shared, reference-counted object:
  the module-level state that `prepare` makes, with its JIT library, its
  compiled code addresses, and its pending compile states. The pending map
  of the engine holds one share while the AST module can be instantiated
  again, as today. The record of each instance of that AST module holds one
  share. The object frees its code at its last share.
- Each module whose lazy binding succeeded owns one reference-counted record
  with its share of that object, its own function bindings, and a lock. The
  node of the module holds the record until the module is deleted.
- The JIT engine is reference-counted, and each record holds a share.
  `unregisterInstance` and `clear()` drop only the references of the VM, so
  a queued or running invocation keeps the record and the engine alive.
  `unregisterInstance` moves no state back to the pending map, because the
  map kept its share. `clear()` drops the shares of the pending map.
- So two instances of one AST module run the same code. A miss of either
  one compiles a function once and records its address in the shared
  object, and the other one binds that address at its next miss. The
  delete of either instance leaves the other callable.
- The cache of a lazy local call (see "The call sites") is a global of the
  shared JIT library, so it is image-wide. It holds only a code address of
  the shared object, which stays valid while any instance holds a share.
  The module context is per instance. A hit passes the context of the
  caller, so each instance runs the shared code on its own globals and
  memories.
- A hit does not bind the callee in the record of the calling instance.
  Another path of that instance, such as a table call, binds it at its
  next miss. The caller of a hit runs compiled code that a bound entry of
  its instance started. So that instance always has a record.
- A miss stores its result in the cache only if the result is not null. A
  miss that takes the executor fallback or traps stores nothing. The
  shared object compiles each function once, so every store for one
  function writes the same address. A failed miss never overwrites an
  address that another instance published.
- The record lock guards only the lifetime fields of the module and the
  lookup of its pending state. Compilation, linking, the publication of
  code ranges, and error rollback stay under the engine mutex, as in
  `compileOnDemand` (`lib/llvm/lazyjit.cpp`). A miss takes the record lock,
  then the engine mutex. Neither lock is a leaf.
- A miss checks and upgrades the compiled state under the engine mutex and
  publishes the new code with release order. Any executor sees the old path
  or the complete new code.
- A materialization registers the range of the new code in the code-range
  table of S1 §6 before it publishes the code pointer.
- Before the shared object frees code at its last share, it retires each
  range record of that code (S1 §6).

A module can run before its record is installed. Its start function runs
before the name link. An active segment can write its functions into an
imported table that another thread calls. A caller can find the name
before `registerInstance` runs. Today `registerInstance` is `noexcept` and
allocates the function index map (`lib/llvm/lazyjit.cpp`). In the port:

- Every function instance starts in interpreter mode with its interpreted
  body. A miss on a module with no installed record finds no pending
  compile and takes the executor fallback. So a call before the binding
  runs complete interpreted code.
- The node holds the record in an atomic pointer. A miss loads it with
  acquire order before it takes any lock. A null pointer means no record,
  and the miss takes the fallback with no lock. A record is complete
  before its store, and it is never replaced or freed while the module
  lives. The running call keeps the module live (see "The callee field"
  and §10). So the miss can then take the record lock and use the engine
  share of that record.
- `registerInstance` returns `Expect<void>` and is not `noexcept`. Before
  it takes the engine mutex, it allocates the record and fills the
  function index map. Under the engine mutex, it copies the share of the
  pending map into the record and installs the record in the node with one
  atomic pointer store with release order. The pending map keeps its own
  share. The copy and the store cannot fail. So a second instantiation of
  the same AST module binds to the same object while the first instance
  lives.
- If the allocation fails, nothing is installed and the pending state
  stays. The module stays usable and fully interpreted. The VM logs the
  failure as best effort and keeps the result of the registration.
- After the install, the rebinding of functions that an earlier
  instantiation compiled publishes each code pointer with release order. A
  call before that publication runs interpreted.

Tests: a queued async invocation runs while the VM replaces its active
module. A second executor calls an escaped, partly compiled module while
the first compiles another of its functions. Two modules that share one
engine miss at the same time. Two instances of one AST module share its
JIT state, and the delete of either one leaves the other callable.

### The callee field

A direct call between modules jumps to the compiled symbol of a function of
another module. `proxyTableGetFuncSymbol` (`lib/executor/engine/proxy.cpp`)
can return such a symbol. `call_indirect`, `call_ref`, and their tail-call
forms call it with no executor frame, a tail call with `musttail`
(`lib/llvm/compiler/function_compiler.cpp`). Another thread can clear the
table entry while the callee runs. `Escaped` stops a delete at once but
does not mark the running callee.

- The shadow frame header gets a callee field with the node index of a
  module (see §1). In `gc-impl` the header is `Prev`, `Count`, and `Slots`.
- At a call site between modules, the caller writes the callee module that
  the proxy returned into the shadow frame that it pushes around the call.
  A call within one module writes the own module of the caller.
- In S1, a call site with no live reference pushes no frame (S1 §3). In S2,
  a `call_indirect` or `call_ref` site that calls a resolved symbol always
  pushes a frame, also with no live reference. Such a frame has no slot.
  The site pushes it before the write of the callee field and pops it
  after the call. The inline fast path keeps its own rule below.
- The marker treats the module in the callee field as a frame root while
  the frame is on the chain.
- The trap diagnostics copy only the node index of the field (S1 §6
  "Trap diagnostics").
- Every entry from the executor into compiled code pushes an entry shadow
  frame with the entered module in its callee field. So compiled code
  always has a shadow frame under its current function.
- A plain `call` of an import goes through the executor and does not change.

### The call sites

The sites jump to a symbol that `createRefGetFuncSymbol` or a proxy
resolved: `call_indirect`, `call_ref`, `return_call_indirect`,
`return_call_ref`, and the imported fast path of `return_call` in
`compileReturnCallOp`, which tail-calls the foreign symbol directly.

The builder audits every compiled call and tail call by its control flow,
not by the users of `createRefGetFuncSymbol`. The audit includes:

- The lazy JIT local call of `compileCallOp`. It loads a per-function cache
  with acquire order and calls a hit directly. A miss calls the
  `kFuncGetFuncSymbol` intrinsic, which can compile the callee, and stores
  the result with release order.
- The lazy JIT local `return_call` of `compileReturnCallOp`, with the same
  blocks. It uses `createRefGetFuncSymbol` only for imports.
- The executor fallback of a miss with no code.

For each path, the audit states three things. The arguments are in place
before the `NativeScope` (see "From resolution to entry"). The callee field
of the replaced frame gets the node index of the callee before the jump.
Return and unwind identify the transfer, by the rules below.

A local call that is not a tail call writes no callee field, with one
exception. If its callee can tail-call another module, the site pushes a frame
with the own module of the caller (see "Return calls and tail calls"). A local
tail call pushes and writes nothing at its jump, because the head frame
already names its module. A lazy miss pops its miss record before the jump
(see "From resolution to entry"). Compiler tests check the IR of each path.

### The inline fast path of `call_indirect`

The fast path reads the 8-byte table entry with `load atomic i64` (S1 §5) and
checks four things. The callee is live, with the generation of the word, and has
the expected type. It is defined in the own module of the caller and has
compiled code. Then the fast path calls the code with no proxy (`FastBB` in
`compileIndirectCallOp`, `compileFuncSlotDecode`,
`lib/llvm/compiler/function_compiler.cpp`).

The compiler cannot tell whether the callee tail-calls another module. So
it computes one flag per module: any function of the module can do so (see
"Return calls and tail calls"). With the flag, the fast path pushes a
shadow frame with the own module of the caller and pops it after the call.
A tail call to another module then overwrites that frame, not the frame of
the caller. Without the flag, the fast path does not change.

Nothing between the table read and the call can reach a safepoint.

### From resolution to entry

A proxy resolves a `FunctionInstance`, its code pointer, and its context.
Another thread can clear the entry right after. The callee must stay rooted
until the callee field holds its module. No path of this section protects
against a plain delete. Its contract covers it (§10).

Callee with compiled code. From the start of the resolution to the write of
the callee field, there is no safepoint and no `NativeScope`. Neither the
proxy nor the compiled code before the call polls or allocates, and the
entry poll of the callee comes after the write. So no collection can start,
and the module escaped into the table, so no delete at once can happen.

Callee without compiled code. Today `proxyTableGetFuncSymbol`,
`proxyRefGetFuncSymbol`, and `proxyFuncGetFuncSymbol` reach LLVM through
`checkLazyCompilation` and `compileOnDemand` (`lib/llvm/lazyjit.cpp`). In
S2 the proxy does these steps:

1. Probe the compiled state with an acquire load. If code exists, return as
   above.
2. In the running state, load the reference once and put it in a scoped
   root, with no safepoint between.
3. Materialize the code in a `NativeScope`. Return to the running state and
   resolve only the rooted reference.
4. Drop the root as the last action, after the last point that can park.

Arguments at a miss. A lazy miss or a fallback call can enter a
`NativeScope`. Before that, every reference argument is in the slots of a miss
record or on the value stack. A raw buffer or a register alone is not enough.

- A compiled lazy miss, of a local call or a local `return_call`, pushes a
  miss record before it calls `kFuncGetFuncSymbol`. The miss record is a
  second shadow frame alloca of the activation that runs the miss. Its
  slots hold the reference arguments, and its callee field holds the own
  module of that activation.
- The miss block owns the miss record. It pops the record after
  `kFuncGetFuncSymbol` returns, before it branches to the compiled callee or
  to the executor fallback. A trap restores the chain from its checkpoint.
- From the pop to the entry poll of the compiled callee, there is no
  safepoint. On the fallback edge, the proxy pushes the arguments to the
  value stack before any safepoint (S1 §6).
- `proxyCallIndirect` and `proxyCallRef` push the arguments to the value
  stack, then root the callee and materialize. Today they compile first.
- The executor fallback pushes the arguments before it materializes.

A path that can reach a safepoint before the write roots the reference
until the frame exists: any resolution that compiles or allocates, and the
executor fallback, which serves a callee with no compiled symbol and an
interpreted callee.

- For `call_ref`, the operand stays in the shadow frame of the caller.
- For `call_indirect`, the fallback proxy reads the slot again after the
  probe. In the running state it loads the entry once and roots it, with no
  safepoint between, and resolves and runs only that reference. It drops
  the root after the executor pushed the callee frame, before the first
  poll of the callee.

Checks of the spans. The compiler tests and the debug no-safepoint depth of
Overview §6 split a site that can materialize into three spans:

1. From the read of the reference to its root: no safepoint.
2. The rooted materialization: a safepoint is allowed. At its start the
   check asserts the root and the place of every argument.
3. From the drop of the root, through the write of the callee field, to the
   entry poll of the callee: no safepoint.

The direct path for compiled code and the inline fast path do not allocate in
the reference heap. A kept-list growth uses only native memory (below).
They keep one span with no safepoint from the table read to the write.

Tests: the only reference to a struct is the only argument at a lazy miss
and at a fallback call, through `proxyCallIndirect`, `proxyCallRef`, and a
compiled miss. Each proxy compiles a callee on demand while another thread
clears the entry and forces a module collection.

### Return calls and tail calls

The compiler uses
`musttail` only when the callee type equals the caller type. Otherwise it
sets the optional `tail` hint of LLVM, for every kind of return call
(`lib/llvm/compiler/function_compiler.cpp`).

LLVM can decline the `tail` hint. The baseline documents that such a call is
not guaranteed to use constant stack. S2 does not make this worse. Both kinds
of return call follow the same rules, and the compiler adds no code after
either. So LLVM can still honor each hint that it honors today.

If LLVM declines a hint, the native frame of the old module stays, and its code
runs a plain return later. So that module must live until then, also if a later
tail call overwrites the callee field. For this, each mutator registration has
a kept list of node indexes:

- The compiler computes one flag per module: it contains a return call that is
  not `musttail`. Before a tail call to another node, a module with this flag
  sets `Escaped` on itself and adds its node to the list, if the part of the
  current entry does not hold it. This runs in the intrinsic of the transfer
  check.
- Every node on the list is a root of a module collection (§4).
- Each entry from the executor into compiled code records the length of the
  list. The return, a trap, or an unwind of that entry cuts the list back to
  that length. The fault target restores it with its checkpoint (S1 §6).
- The search for a node covers only the part above the length of the current
  entry. Only the entry that added an item removes it, so the cut never
  removes an item of an outer entry. The part of one entry has at most one
  item per module, at any depth. A search compares the last item first, so
  a loop in one module costs one compare. Otherwise it costs one compare
  per item of that part. So a chain through N distinct modules in one entry
  costs a number of compares that grows with the square of N. The design
  accepts this cost, and the documentation states it. A nested entry can
  add a module again that an outer entry holds.
- The list keeps a module until its entry returns, also when LLVM honored
  every hint. So a long entry that tail-calls through many modules keeps each
  of them, at 4 bytes per module.
- The list grows with `new (std::nothrow)`, not in the reference heap. So the
  growth never polls, parks, or enters a `NativeScope`, and the span from
  resolution to the write of the callee field keeps no safepoint (see "From
  resolution to entry"). The intrinsic is on the allow list of Overview §6.
  Its review covers both calls of a growth: the allocation and the free of
  the old storage.
- The growth calls the global `operator new` and `operator delete`, and the
  allocation can call an installed `new_handler`. The allocator contract of
  S1 §11 covers all three: no WasmEdge API and no dependent wait.
- The intrinsic is `noexcept`. The nothrow form returns null on failure, and
  the intrinsic then takes the trap path below. An exception that escapes
  the allocator ends the process and never crosses compiled code.
- If the list cannot grow, the tail call traps with `AllocationFailed` before
  the jump. The resolved callee is never entered. No safepoint lies between
  its resolution and the trap, and the trap restores the checkpoint. So the
  callee and its arguments need no root.

A callee with no compiled symbol goes through the executor, which pushes its
frame, as today.

A tail call to another module:

- Before the jump, it writes the new callee module into the
  callee field of the head shadow frame, with no safepoint between.
- The head must be the frame that the call site of the tail-calling
  activation pushed.
- Per function, the compiler computes whether it can tail-call another
  module. It can if it contains `return_call_indirect`, `return_call_ref`,
  or an imported `return_call`. It can also if it tail-calls
  a local function that can.
- A direct local call to such a callee always pushes a frame with the own
  module of the caller, even with no live reference. The activations below
  keep their own frames. Other local calls do not change.

In `gc-impl`, `pushShadowFrame` pushes nothing at a call site with no live
reference. X calls `f` of A with a frame, and `f` calls the local `g` with
no frame. If `g` tail-calls B, it overwrites the frame that roots A, and
`f` still resumes in A.

A trap or an unwind restores the shadow chain from its checkpoint, as in
`gc-impl`, and the callee fields go with the frames.

The storage of the head frame in a tail chain:

- The head record and its slots are allocas in the native frame of the
  activation whose call site pushed them. That activation waits in a call that
  is not a tail call, so its native frame lives until it pops the record. A
  tail call pushes and pops no record on its jump path. It writes only the
  callee field. A lazy miss pops its miss record before the jump.
- At a tail call, the tail-calling activation has no record on the chain.
  Each record that its own call sites pushed was popped when that call
  returned. So no scan follows storage in a native frame that an honored hint
  discards or that a declined hint keeps, for any mix of the two.
- The reference arguments of a tail call are SSA values or, at a lazy miss,
  in the slots of the miss record (see "From resolution to entry"). The
  callee spills them to its own record at its entry poll (S1 §6, "Arguments
  and results of compiled code").
- The executor fallback in a tail position is a plain call of a proxy, not a
  jump, and it writes no callee field. So the head still names the module of
  the tail-calling activation, whose native frame runs the return after the
  fallback. The executor frame roots the callee. A compiled callee gets its
  own entry frame and its own part of the kept list.

### The transfer check

Compiled code runs the transfer check of §2 through a new intrinsic, because the
symbol proxies do not see the values. An executor frame for every foreign callee
slows calls without references, which an anti-goal forbids (Overview §2). The
references cross in a buffer that the intrinsic takes as a `const uint64_t *`,
one 8-byte word per slot. S1 §6 lists its signature.

- The intrinsic runs only between nodes. Two core modules of one component
  unit share a node (§12), so a call between them runs no check. Their
  separate `ModuleContext`s still select the code, the exception dispatch,
  and the `CallingFrame` provider.
- Node id zero means no node, not a shared node. A zero on either side
  counts as a call between nodes, so the check runs on each value. Only a
  host function has node zero: a standalone function, or a function of a
  module with no node (§10). Every module with Wasm code has a node,
  because its instantiation reserves its function slots first (§1). So two
  zero sides never meet in compiled code. The executor applies the same
  rule to arguments, results, an unwind, and the `CallingFrame` module. A
  side with no node gets no flag. A standalone value gets `Published` (§2),
  and a module with no node is a root while it exists.
- Between nodes, it runs for every tail call and for every function type
  with a reference parameter or result. The compiler knows both. This type
  rule covers only the normal transfer of values.
- On the exceptional edge, the check runs for every call between nodes,
  whatever its type, also `() -> ()`. That edge already starts with the
  pending tag test, so a call with no exception pays nothing more.

The check runs at these points:

- Parameters. The caller checks its arguments before the transfer. They
  stay rooted in the shadow frame around the intrinsic call.
- Exceptional returns. The test of the raw pending tag
  (`checkPendingException` in `lib/llvm/compiler/function_compiler.cpp`)
  comes first. On the exceptional edge the results are placeholders and get
  no check. The same intrinsic checks the unwind record instead and sets
  `Escaped` on the module of the tag and the payload modules (see §2). Then
  the unwind restores the shadow chain from its checkpoint and pops the
  frame with the callee field. After a tail-call chain, where the
  intermediate caller runs no check, the record names the tag of the last
  callee, so no callee field is needed.
- Results. On the normal edge, the receiving frame checks the results
  before it uses them, by a compare of its callee field with its own
  module. After a tail chain, that field names the last callee, which
  produced the results.
- Tail calls. A tail call to another module also sets `Escaped` on the
  callee module (see §2), in the same intrinsic, for every type.
- Third modules. The check tests funcrefs and exnrefs of a third module by
  value in either direction, not by the own flag of the callee.
- Local callees that can tail-call another node. Two sites push a frame for
  such a callee: the direct local call, and the inline fast path under the
  module flag. Each is a receiving site of a call between nodes. On the
  normal edge it runs the result check, for a type with a reference result.
  On the exceptional edge it runs the check of the unwind record, for every
  type. Each check runs before the site pops its frame.

## 10. Host modules, `unique_ptr` modules, and the C API

Some modules are not released through `terminate()`. They live on the
stack, inside another object, or in a `std::unique_ptr`. This section
covers them, containers with no owner, and the S2 additions to S1 §8. The
invariant: a module that the runtime cannot defer is a root while it
exists.

### Host modules and `unique_ptr` modules

- A host module on the stack or inside another object keeps its owner bit
  until it is destroyed, so it is a module root. Its destructor unregisters
  its containers and destroys its functions, and its function slots become
  tombstones.
- The VM still destroys the modules that it instantiated before its host
  modules.
- A heap-allocated host module released through `terminate()` takes the
  normal path.
- `Executor::instantiate`, `registerModule`, `PluginModule::create()`, and
  C++ embedders own modules through `std::unique_ptr<ModuleInstance>`, whose
  delete skips `terminate()`. Such a module counts as a host module on the
  stack.
- `PluginModule::create()` (`lib/plugin/plugin.cpp`) deletes a new plugin
  module that lacks a host function and returns null. That module never
  escaped, and its delete is a plain delete.
- The C++ documentation states the order rule, and the C++ API does not
  change. The C API and the VM use `terminate()`, so they get the fix.

### Modules with no node

A module constructed while the heap part does not exist gets no node
(S1 §1).

- `ModuleInstance::terminate()` deletes it, because no node shares its
  ownership. `WasmEdge_ModuleInstanceDelete` goes through `terminate()`.
- A deferral of the destruction gate uses the module's own work link (§3),
  so the path allocates nothing and cannot fail.
- Its function slots become tombstones at `terminate()`, as at a plain
  delete.
- No owner release is refused, so no handle leaks.
- An adoption into VM ownership and a registration in a store still return
  an error.

### Tombstones

A plain delete turns each function slot of the module into a tombstone, by the
tombstone path of §4. A tombstone names no module, so the marker reaches no node
through it. Only a module collection scans every location that can hold a
funcref. So only it frees a tombstone, after it finds no reference to it. No
slot is reused while a container, a frame, or a root holds a copy of its
reference. A copy in host memory, such as a `WasmEdge_Value` variable, does not
count. The host must not use it after the delete. An exnref of the module has no
tombstone. It keeps a stale tag id, and a use of that tag traps (§8).

A tombstone keeps its dynamic type. Every function instance that gets a slot
has a canonical type id in `TypeId` before publication. The id is written
once and never changes, and a tombstone keeps it. Today the standalone host
function constructor (`include/runtime/instance/function.h`) succeeds with
no `HostTypeId` when `registerRecGroup` fails. In the port a factory
replaces it. The factory takes the slot reservation, registers the type, and
writes the id. On a `registerRecGroup` failure it fails and returns the
reservation.

Adoption keeps the id. At `e4284a28a`, `ModuleInstance::addHostFunc` with a
`UniqueHeapPtr<FunctionInstance>` adds the type through `unsafeAddHostFunc`:
`unsafeImportDefinedType` registers the host function's defined type as a
one-type group in the module's `Types` and `CanonTypeIds`. Then the make step
calls `linkDefinedType`. `importHostFunction` takes the same type path. Before
`linkDefinedType`, adoption checks that the new `CanonTypeIds` entry equals
`TypeId`. On a mismatch it drops the type with `unsafeDropLastType`, fails, and
changes nothing.

`Matcher` (`include/runtime/matcher.h`) reads the type of a function
reference from the header, not from the body. So `ref.test`, `ref.cast`,
`ref.eq`, a table type check, and typed host argument validation treat a
tombstone as a function of its type. Every use of the body traps or gives
null: a call, `call_ref`, a tail call, `getFuncInst()`, a conversion to a
function context, and a conversion to a `wasm_func_t`. The `*Retained`
getters return the reference.

The type read is the rooted lookup `RefHeap::getFuncTypeId`. It takes no gate
and tests neither `Generation` nor `Tombstone`. It reads only `TypeId` of the
slot that the word names. A reservation writes `TypeId` before the release store
of `Generation`, and the value never changes. The caller holds a rooted
reference, so no free can run (see above). So the lookup needs no single
observation of the move from live to `Tombstone`. `Matcher`, `ref.test`,
`ref.cast`, a table type check, and typed host argument validation use only this
lookup. A call, `getFuncInst()`, and a conversion still require that
`Generation`, read with an acquire load, equals the high half of the word. In a
debug build, the check of this lookup runs under the phase gate, as one
observation. It accepts a live slot or a `Tombstone` by the generation rule of
§4 (see "From a funcref to a node").

The generation does not replace the tombstone. It shows that the function of a
word is gone, but it cannot give the type of that function.

When the destructor of a plain delete or a node-less release returns, its
slots become eligible. The order is step 2 of the tombstone path (§4). In
batches, they get `Unconsidered` and join the process-wide tombstone count
and the unconsidered-tombstone count. Then they leave the counted running
work of §7, and then the progress generation rises. A module collection
sweep checks each eligible tombstone, kept or freed. If the low 32 bits of
its birth differ from those of the cycle, the sweep clears `Unconsidered`.
It lowers the unconsidered count only on a set-to-clear transition of the
bit. An unmarked eligible tombstone whose birth matches gets `Unconsidered`
again (§4). The sweep that frees a tombstone lowers the tombstone count and
raises the progress generation, on whatever thread it runs. At a
threshold, a newly eligible tombstone can start the background trigger,
also with an unchanged total tombstone count (§7).

If the pending list is not empty or the tombstone count is above zero, the cut
selects a module collection (§5). An empty cohort is a normal case. The epoch
advances, and the reservation is zero sized, so no group record or queue entry
is allocated and the reservation cannot fail. Retirement and the group steps do
nothing, but the marker scans the function-bearing roots and containers. The
collection qualifies for module requests. The function-pressure loop of §7
treats an unconsidered-tombstone count above zero as a reason to run another
module collection, never as storage to wait for. The birth of §4 serves only
the two predicates of the sweep.

### Plain destruction

The destruction gate of §3 covers only `terminate()`, the owner release,
and the collector. A stack object or a `std::unique_ptr` runs its derived
destructor before the base can set `Finalizing`, so the gate cannot run.

For a plain delete, the caller guarantees these preconditions. A debug
build asserts the ones that the runtime can see. The C++ documentation
states the others.

- The thread is not a collector worker or an async worker. Asserted.
- The thread holds no VM mutex of a VM that uses the module. Asserted
  through the lock depth of §6.
- The module has no import pin and no async pin. Asserted on the lifetime
  word.
- The module is unlinked from every store. Asserted on `LinkedStore`.
- No other thread is in a call with a raw context of the module or its
  containers.
- No thread is in a call to a function of the module, or between the
  resolution of such a call and its entry (§9). This covers guest and
  compiled dispatch through a table or a funcref that read the slot header
  before the delete. A call ends only after the transfer check of its
  receiver (§2). The tombstone trap covers only a resolution after
  step 1 of the tombstone path (§4). The runtime gives no body-lifetime
  protection on this path. The release through `terminate()` keeps the full
  protection of §3.
- No thread is in a throw, a catch, or an unwind whose record holds a tag
  of the module. No thread is between a successful node check of such a
  tag and the fill of its record, in `throw_ref` or another checked read
  of an exception's tag (§8). A record gets its tag from a live frame or a
  checked `throw_ref`. So the raw tag compare of a compiled catch compares
  two live tags.

### Containers with no owner

- `addHostTable()` and `addHostGlobal()` make the host module the owner, so
  a marked host module traces them. The builder checks code that reads
  `getModule()` on tables and globals, for example
  `lib/executor/coredump.cpp`.
- A table or a global that the embedder creates with no module is a root
  while it exists. A store into it makes the target module escape.

### The C API

The C API adds these rules to S1 §8:

- Standalone functions. A function with no module has no node, so a
  retained funcref does not keep it alive. §2 states what its delete
  requires and leaves. The documentation of the delete call and of the
  getters says so.
- Borrowed funcrefs. A funcref from a plain getter is valid only while the
  caller owns the module. Otherwise, for example after a failed
  instantiation, the caller uses the `*Retained` getter. The container is
  not enough, because another thread can overwrite the slot.
- Retained results. A host that never releases retained funcref results
  keeps their modules until `releaseAllRefs` or the end of the VM or
  executor, as the change notes state.
- Module delete. The documentation of `WasmEdge_ModuleInstanceDelete` says
  that the module can live on while the runtime references it. A module
  with no node is deleted at once.
- Store lookup. `WasmEdge_StoreFindModule` returns a borrowed module context
  after the store lock drops, as today. The name is no authority. So the caller
  holds an authority of Overview §5 for that module. Or it synchronizes with
  every unregister and owner release of it, from the lookup to its last use. The
  documentation of the call says so. S2 adds no retained lookup.

## 11. The Wasm C API

The Wasm C API (`wasm.h`) keeps host objects, import shims, and wrappers
alive for the modules that use them. In S2 the modules own what they need,
and the collector traces it. So a late teardown never calls into a
destroyed manager or import.

### The keep-alive bundle

Today each shim (`wasm_import_module_t`) owns copies of its imports in its
`imports` list (`lib/api/wasm_c.cpp`). `wasm::Instance::make` makes them
before it registers the shims. On success the shims move into
`wasm_instance_t`. When the allocation manager is destroyed, its
`release_refs` clears their imports. On failure `Instance::make` links each
shim into the `failedShims` list of the store and terminates it. The failed
module pins each shim, so the shim and its imports live until the last
holder of that module releases it. The destructor of `wasm_store_t` clears
the imports of each shim still in the list.

These copies are wrappers, and the list borrows the store. In S2
`ModuleInstance` gets a list of owned keep-alive objects with no wrapper.
S2 removes the `imports` list of the shim, and `failedShims` with
`link_failed` and `unlink_failed`. It also removes the loop in the
destructor of `wasm_store_t` and `release_refs` of `wasm_instance_t`. The
destructor of `ModuleInstance` drops the keep-alive list after the provider
edges (§4, step 6). `wasm_instance_t` owns only its module handle, which its
copies share (see "References in wrappers"). The delete of the last wrapper is
an owner release, as for a failed instance.
`instantiateModule` takes the keep-alive bundle as a parameter. The
executor allocates the module with its node and moves the bundle in at
once, before import resolution and the first active segment. On failure
the bundle leaves with the module.

The bundle holds no wrapper. An exported `wasm_func_t` view owns its
`wasm_instance_t` through the allocation manager, so a copied view in the
bundle is an owner outside the collector. Per import kind:

- An export of another instance: nothing. The import pin and the traced
  provider edge of the importer keep the exporter alive.
- A host-created object (`wasm_func_new`, `wasm_table_new`,
  `wasm_memory_new`, `wasm_global_new`): only the shared callback record of
  a host function (see "Host callbacks"). Each such object lives in its own
  host module. The wrapper and its copies share the owner handle, and the
  last delete is the owner release. The importer holds an import pin and a
  traced edge on the module.
- A shim: no owner (see "Shims").

So the close of the manager never destroys what a bundle holds. Once the
wrappers are gone, the collector frees a cycle of provider edges and
container references.

### Shims

A shim is a temporary host module that re-exports provider objects for one
import name.

- A shim holds a provider edge on each module that it re-exports from. The
  importer takes an import pin and a provider edge on the shim.
- On every exit, `wasm::Instance::make` unregisters the shim names after
  the call and then releases the owner of each shim. Today a scope guard
  in `Instance::make` unregisters by name, also on an early return
  (`lib/api/wasm_c.cpp`). In S2 it unregisters by the registration
  identity of §3. Callbacks still see the names during the start function.
  A nested instantiation that needs the same name fails its registration,
  as today.
- An unpinned shim is deleted at once. A pinned shim becomes pending, held
  only by the import edges of its importers. It shares a cohort with an
  importer that dies with it.
- `Instance::make` is one public entry point, so the drain of §6 runs only
  after it unregistered and released the shims.

A host-created table that holds a funcref of its importer is a root while
its wrapper lives, and pending after. Example: guest M imports host table T
through shim S, and T holds a funcref of M. After the wrappers of M and T
go, one collection condemns M, S, and the module of T as a group. An owner
handle on S makes S a root, which marks T and M, and the cycle is never
freed.

### Exported views and wrapper imports

An exported view is a `wasm_func_t`, `wasm_table_t`, `wasm_memory_t`,
`wasm_global_t`, or `wasm_tag_t` from `wasm_instance_exports`. The header
`wasm.h` declares no `wasm_tag_t`, so the host sees a tag view only as a
`wasm_extern_t`. At `e4284a28a` a tag view keeps nothing alive. In S2 each view
roots the exporting module with an async pin, not an owner. The
`wasm_instance_t` wrapper keeps the owner handle.

- A view takes its pin once, at creation, while the instance still owns
  the module. So the pending check of admission (§3) passes. Admission can
  still refuse the pin on a count overflow (§1), and the creation then
  fails.
- A copy shares the pin through a reference-counted pin holder and admits
  no new pin, so it works after the owner release. The last holder
  releases the pin, at its delete or at store close.
- A re-export pins the exporter. The traced provider edge of the exporter
  keeps the defining module alive.

Failures at creation:

- Each view allocates its wrapper and its pin holder before it takes the
  pin. So a refused pin leaves nothing of that view to release.
- If a view fails an allocation or its pin, `wasm_instance_exports`
  deletes every view that it made and returns an empty vector, as a failed
  lookup does. Today `wasm::Instance::exports` (`lib/api/wasm_c.cpp`)
  leaves a slot null instead.
- The deletion runs in staging, inside the admission and before the
  commit section. In reverse order, it unlinks each staged view from the
  manager under the block mutex. After it drops the block mutex, it drops
  the pin holder, which releases the async pin by §3. Any delete that this
  release starts goes through the gate of §3.
- A close can be pending on this path. The manager is not `Closed` before
  the last admission release, so the unlinks still work. The commit
  section then writes the empty vector, which is also the close result.
  The close never sees the deleted views.
- If a host-created object fails its wrapper or callback record after its
  module exists, the creation releases the module owner and returns null.

Wrappers as imports:

- A view. The importer needs an import pin on the exporter, and admission
  refuses a pin on a pending module (§3). So a view of a released exporter
  fails the instantiation with a released-provider error, as the
  documentation of `wasm_instance_new` states.
- A funcref wrapper. A `wasm_func_t` from a table read or a result has no
  exporter. Its host root roots the defining module. A shim pins the module
  that a wrapper names: the exporter for a view, the defining module for a
  funcref wrapper. Both pins go through admission, so a pending defining
  module fails the import with the same error. A call through the wrapper
  still works (see "Calling a funcref wrapper").
- A root or a view pin never becomes an owner edge. A view pin lent to the
  importer keeps the exporter a root and can defeat cycle collection.

### References in wrappers

Today `make_funcref` wraps a raw `FunctionInstance *`, and the store keeps no
reference that reached the engine (`lib/api/wasm_c.cpp`). After the function is
deleted, its word traps on a call or reads as null. A view of a function whose
module has no `wasm_instance_t` holds that module through `addHolder()` until
the view is deleted. A failed module is an example. During an instantiation such
a view also waits on the `pending` list of the store, for the new instance that
owns its module.

In S2 these wrappers hold a host root on their reference value, in a new
`retained` set of the store: an owning `wasm_ref_t`, a `wasm_val_t` with a
reference, an exported reference, and the argument wrappers of a callback. A
funcref root marks its module (§4). So a pending or failed defining module stays
alive, and `make_funcref` needs no owning instance. The root replaces the holder
and the `pending` list. The `retained` set is a new shared root registry of S1
§3, with its own registry mutex in the lock order of S1 §11. S1 has no such set
(S1 §3). Store close releases the roots in its step 2.

Body use. A funcref wrapper reaches its body only through the word of its root.
Each call, conversion, and import through the wrapper resolves the body again
with the generation check of §10. A type query uses the rooted type lookup of
§10, which reads only the header. So a wrapper made while its function was live
stays safe after a plain delete or a standalone delete. Then a call traps, a
conversion gives null, and a type query gives the kept type. An import fails
with the released-provider error, because the tombstone names no module to pin.
A guest instance, a host-created object, and a shim each have a node, and only
`terminate()` or finalization deletes them. So for them the root also keeps the
body. An exported view holds a pin, which keeps the body by §3.

No wrapper can name a tombstone, also in a program that mixes `wasm.h` with
the C API or the C++ API. No `wasm.h` call takes a value or an object of those
APIs. A `wasm.h` store keeps its own store manager and executor in
`lib/api/wasm_c.cpp`, and its types are opaque outside that file. Its guests
import only through its shims, and its callbacks get only values of its
guests. So each function that a `wasm.h` reference can name belongs to a guest
instance, a host-created object, or a shim of a `wasm.h` store. Each of these
has a node and is never plain deleted or standalone. So the tombstone branches
above are defense in depth, and no test can reach them. The body-lifetime
inventory of Overview §6 reviews them. A change that adds a bridge between
`wasm.h` and the other APIs must add a test that uses a wrapper before and
after the delete.

Same-wrapper use. The block mutex does not guard a wrapper object (see "Locks").
The embedder must synchronize two threads that use one wrapper object at once:
delete, `set_host_info`, `get_host_info`, and copy. A delete that races with any
use of the same wrapper is a precondition violation. Copies of one wrapper hold
their own shares and need no such rule. The wrappers of one host object share
its host info, which has a mutex of its own (see "Host objects and host info").

Cardinality. The `retained` set is a multiset, and each wrapper owns
exactly one root:

- `make_funcref`, `wasm_ref_copy`, `wasm_val_copy`, a table or global read,
  a result conversion, and each callback argument create a wrapper with one
  root.
- A wrapper delete releases only its own root. Callback argument wrappers
  are deleted after the callback returns, as today.
- A `wasm_val_t` owns only its wrapper pointer. `wasm_val_delete` deletes
  the wrapper, `wasm_val_copy` makes a new one, and a call that takes an
  owned value takes the wrapper.
- A C struct assignment copies the pointer and moves no root. The
  documentation states that a call that deletes or takes the struct gets
  exactly one copy.
- A vector conversion is staged. After its admission and before the
  invocation, `wasm_func_call` allocates the staging vector and the failure
  trap. If either allocation fails, the call ends in its commit section before
  guest code runs, with `results` unchanged. A pending close gives the "store
  closed" trap. Otherwise the call returns the immortal "out of memory" trap
  (see "Host callbacks"). After the
  guest runs, it converts each element into the staging vector. If one
  conversion fails, it deletes the staged wrappers in reverse order, leaves
  `results` unchanged, and returns the preallocated failure trap. Guest
  effects stay. A pending close takes precedence over this failure (see
  "Outputs after a self-close"). After every conversion succeeds, the
  commit section moves the staged values into `results` (see "Host
  callbacks"). After the commit section, the call deletes the unused
  trap, which no store links (see "Outputs after a self-close"). A failed
  call never returns null.
- A failed root add fails the conversion.
- An exported view holds a pin, not a root.

Copies. Every `*_copy` call returns a new wrapper, also `wasm_trap_copy`,
`wasm_module_copy`, `wasm_instance_copy`, and `wasm_extern_copy`. Today a
copy returns the same object with a higher link count (`copy_ref()`,
`lib/api/wasm_c.cpp`). In S2:

- The copy belongs to the store of its source. A copy of a reference adds
  its own root to `retained`, as "Cardinality" states, and shares no root
  with its source. It takes a share of each other shared part of its
  source: the pin holder of a view, the owner handle of a host-created
  object or an instance, the AST holder of a module, and the host-info
  record. A copy of a `wasm_foreign_t` takes a handle on its foreign object
  instead. The delete of either wrapper leaves the other valid.
- Host info that a caller sets through a copy does not show through its source,
  and the reverse, because each wrapper keeps its own share. A `wasm_foreign_t`
  is the exception. Its foreign object holds the host info, so a set shows
  through every wrapper of the object (see "Host objects and host info").
- The copy allocates its wrapper, then adds its root. If either step
  fails, it frees what it made and returns null, as a failed wrapper
  allocation does today. The source and the root count do not change.
- Store close releases the root of every wrapper in its step 2, copies and
  sources alike, and destroys every wrapper in its step 3. A copy made in
  an admitted callback is one of them.
- An immortal trap is the one exception. Its copy returns the same pointer
  (see "The immortal traps").
- The change notes state that a copy is a new pointer.

Equality. `wasm::Ref::same` and every `*_same` call compare the `inner`
pointer. In S2 `inner` always names the underlying object: the function,
table, memory, global, tag, or host object. It never names a wrapper. For a
`wasm_foreign_t`, the host object is its foreign object
(see "Host objects and host info"). For the other kinds:

- A trap: `inner` names a reference-counted trap object with the message,
  the frames, and the origin. Each wrapper of the trap holds a share, and
  the last share drop frees it. The drop is inert. An immortal trap is its
  own trap object.
- An instance: `inner` names its module instance. The wrappers of one
  instance share its owner handle, as the wrappers of a host-created
  object do (see "The keep-alive bundle"). The last delete is the owner
  release.
- A module: `inner` names its AST module. The wrappers of one module share
  the AST module and its binary through a reference-counted holder.
  `wasm_module_obtain` builds a new AST module, so its result does not
  compare equal to the source.
- A tag view: `inner` names its tag instance. Copies share the pin holder,
  as for the other views (see "Exported views and wrapper imports").
- A function: `same` compares the whole reference word, not `inner`. The root or
  the pin keeps the slot from reuse. So a wrapper of a tombstone never equals a
  wrapper of a function that was created after the delete.
- A `wasm_extern_t` or a `wasm_ref_t` takes the rule of the kind that it
  views.

So a copy and a second read of one funcref compare equal, and so does each
copy with its source. A foreign reference read through a box in another
store also compares equal to its source. Host info does not change
equality.

Reads with no gap. `wasm_table_get`, result and global conversions, and
callback argument conversion run as a registered mutator in the running
state:

1. Load the reference and add its root to `retained`, with no safepoint
   between, as a `*Retained` getter does (S1 §3). No block mutex is held.
2. Read the function metadata, which the root keeps alive. A tombstone has
   no body, so its conversion gives a null `wasm_func_t` reference. Before
   it returns that null reference, it releases the root of step 1. This is
   a success. A failed wrapper allocation in step 3 also releases the root,
   but it fails the conversion.
3. Create the wrapper, which takes the root, and register it under the
   block mutex. On failure, release the root.

A callback argument stays on the stack of the caller, and a result in
operation roots, until its wrapper holds the root.

Callback argument failure. `wasm_hostfunc_t::run` converts every argument before
it calls the callback, for the C and the C++ callback kinds
(`lib/api/wasm_c.cpp`). It also allocates the argument and result vectors first.
A failure of a vector allocation, a root add, or a wrapper allocation fails the
whole call before any host code runs:

- `run` deletes the argument wrappers that it made, in reverse order. Each
  delete releases its own root. It never passes a null in place of a live
  reference. A null or a tombstone argument converts to a null wrapper, which is
  a success.
- `run` returns `Unexpect(ErrCode::Value::AllocationFailed)` to the executor and
  does not call the callback. The callback admission ends as usual, after this
  cleanup.
- An outer `wasm.h` operation treats that error as a guest trap (see "A refused
  entry"). A pending close takes precedence, so the operation returns the "store
  closed" trap. Otherwise it builds a trap with the message of the error, or
  returns the "out of memory" trap if that fails.
- A pending close does not change the cleanup. The thread still holds its
  admission, so the manager is not closed and each delete unlinks its wrapper.

Callback results go the other way. Before a callback runs, the executor
reserves its result roots as operation roots (S1 §3 "Host callback
results"). `wasm_hostfunc_t::run` writes each converted reference result
into those roots with `writeResultRoot`, before it deletes the argument and
result wrappers. The primitive runs the escape check while the result
wrapper still holds the source. So `run` does not depend on an escaped
source wrapper, and no wrapper delete removes the last root of a result.
A callback that returns its argument is safe too. So is a close at the end
of the callback admission, with the bulk root drop of its step 2.

Calling a funcref wrapper. `wasm_func_call` through a funcref wrapper takes
no pin, also on a pending module. The root keeps the module alive, only the
collector can delete an escaped module, and the running frame is a root.
The generic C API refuses an async launch on a pending module (§3),
because a launch takes a pin. A synchronous `wasm.h` call takes none.

### Host objects and host info

Today `make_externref` boxes the raw `wasm::Ref *` through
`RefVariant::tryMakeExtern` (`lib/system/refheap.cpp`), which fails the
conversion on a full heap. The box does not keep the object alive. The way back,
`conv_cppval_from_wasmedge` (`lib/api/wasm_c.cpp`), calls `copy_ref()` on the
pointer. The delete of the last handle releases the box
(`RefHeap::unboxExtern`). If a guest table or global still holds the
externref after that, it reads as null, because the generation of the box ended.
S2 keeps this rule (decided 2026-12-26). It changes what the box names.

The foreign object. Today the `inner` field of a `wasm_foreign_t` is the address
of its first wrapper (`wasm_ref_base_t`, `lib/api/wasm_c.cpp`), and one link
count in the manager of one store counts its handles. In S2 each wrapper is an
object of its own, and wrappers of one host object can be in several stores. So
`wasm_foreign_new` also allocates a foreign object, and `inner` names it:

- The foreign object holds a handle count, a mutex, and at most one share of a
  host-info record. It names no store, block, or wrapper.
- Three things hold a handle: each wrapper of the object, in any store, a global
  wrapper (see "The value of a global"), and a block (see "Returned objects"). A
  box in a guest holds none.
- A holder of a handle can always take another one. The foreign object lives
  until the last handle drops. So two operands of `wasm::Ref::same` never name a
  reused address, and two distinct live objects never compare equal.
- If `wasm_foreign_new` cannot allocate the foreign object, it returns null, as
  a failed wrapper allocation does today.

The box. The box of a host object names its foreign object:

- `RefHeap::boxExtern` interns by the pointer and a producer tag
  (`ExternTag`, `include/common/types.h`). So a foreign object has at most one
  box in the process, in whichever store it is boxed. Concurrent boxings give
  the same box.
- The boxing operation holds a handle through the wrapper that it converts. So
  no box is made for an object whose count is zero.
- If `boxExtern` fails, the conversion fails. Nothing else changed, and a later
  boxing can succeed.
- A foreign object is the only thing that the Wasm C API boxes. The box needs no
  admission and no entry in the block.

A read. A conversion from guest to host needs a handle on an object whose last
handle another thread can drop at the same time:

1. A new `RefHeap` function takes the reference, the tag, and a function
   pointer. Under the mutex of the boxes, it checks the generation and the tag,
   and calls the function on the pointer in the box.
2. That function raises the handle count, unless the count is zero. It is one
   atomic loop. It takes no lock, allocates nothing, and runs no host code, as
   level 11 of S1 §11 requires.
3. If the check or the raise fails, the conversion gives a null reference.
4. Otherwise the conversion builds a wrapper in its destination store, which
   takes the handle. If the wrapper fails, the conversion drops the handle after
   every lock is released.

The last drop. The thread that lowers the count to zero runs these steps. It
holds no lock of the Wasm C API:

1. Release the box with `RefHeap::unboxExtern`, which takes the mutex of the
   boxes. An object that was never boxed has no entry there, and the call does
   nothing.
2. Take the host-info share out of the foreign object, and free the object. No
   read can reach it: a read before step 1 failed at the zero count, and a read
   after step 1 fails at the generation.
3. Drop the host-info share through the destruction gate of §3.

So the finalizer cannot get the object back from a guest, as at `e4284a28a`
(test `ReleasedForeignLeavesTable` in `test/api/APIWasmCRegressionTest.cpp`).
The gate can defer the finalizer, but the externref reads as null from step 1.
The slot of the box can be used again, with a new generation (S1 §2).

Provenance:

- `ExternBox` (`include/runtime/refheap.h`) holds the producer tag. The Wasm C
  API uses its own tag. Every other caller uses the default tag. So one address
  boxed by both APIs gives two boxes.
- A conversion back checks the tag first. A box without the Wasm C API tag
  converts to a null reference, and the pointer is not read.
- In the other direction, `WasmEdge_ValueGetExternRef`
  (`lib/api/wasmedge.cpp`) and every other raw-pointer accessor return
  null for a box with the Wasm C API tag.
- The tag is in the box, in the shared heap, so an attached runtime copy
  needs no registry of its own.
- Other callers such as `WasmEdge_ValueGenExternRef` box any pointer, and
  nothing frees their boxes, as today.

Several stores. A handle belongs to the store of its wrapper, but the object
belongs to none:

- A store close drops the handles of that store only. If another store holds a
  handle, the object, its box, and its host info stay. A guest of any store then
  still reads the object.
- If the close drops the last handle, each guest that still holds the externref
  reads null.
- An operation on store A can read a wrapper of store B. The embedder keeps B
  open while the operation reads it, as "Wrappers of other stores" in "Host
  callbacks" states.

Returned objects (decided 2026-12-27). A callback can return a host object and
keep no handle. Today `wasm_hostfunc_t::run` never deletes the result wrappers
of a C callback, so the object lives until the store of that wrapper closes. For
a C++ callback it destroys them. If one of them held the last handle, the guest
gets null. In S2:

- Each block has a set of returned foreign objects. The set holds one handle for
  each object in it.
- For each non-null `externref` result, `run` boxes the object and inserts it
  into the set of the own block of the callback. Both come before the delete of
  the result wrappers. An object already in the set adds nothing. The rule is
  the same for C and C++.
- `run` takes ownership of each result wrapper, for C and C++. A C callback that
  returns a wrapper that it keeps must return a copy (`wasm_val_copy`). At
  `e4284a28a` it could return the wrapper itself, because `run` never deleted
  it. The documentation of `wasm_func_new` and the change notes state this.
- If the insertion cannot allocate, `run` deletes the argument and the result
  wrappers and returns `Unexpect(ErrCode::Value::AllocationFailed)`. An object
  that an earlier result of the same call inserted stays in the set.
- Store close drops the handles of the set, in its step 3. Nothing else does.
- So a callback that makes a new object for each call uses memory until the
  store closes, and the finalizers wait for that close. The guest can hold the
  object for that whole time. If the guest drops it earlier, no collection tells
  the host. The documentation of `wasm_func_new` states this cost.

Host info. Today the allocation manager calls the finalizer of
`wasm_*_set_host_info_with_finalizer` under the entry and the block
(`lib/api/wasm_c.cpp`). Store close reads a copy that `link()` cached, so a
finalizer set after the link never runs at the close. In S2 the host info and
its finalizer live in one shared, reference-counted host-info record. It
replaces the copy in the manager entry and fixes this baseline bug.

- For a host object, the foreign object holds the one share of the record. So
  host info that a caller sets through any wrapper shows through every wrapper
  of the object, in every store, as today.
- For every other kind, each wrapper holds a share of its own. A copy takes a
  share of the record of its source.
- New host info makes a new record. The setter allocates it after its
  admission attempt. The setter then swaps the share in the foreign object or in
  the wrapper, and drops the old share.
- The mutex of a foreign object is a leaf and guards only its host-info share. A
  setter swaps under it, and a getter reads the info under it. So two threads
  can use two wrappers of one object. The embedder orders a setter with each use
  of the info that a getter returned (see "Borrowed results").
- Each record carries its own intrusive work link. So the gate defers the
  last drop of a record with no allocation.
- The finalizer runs once, for the last share. The dropping thread first
  releases every foreign object mutex, block mutex, and manager lock. The drop
  goes through the destruction gate of §3. The documentation of
  `wasm_*_set_host_info_with_finalizer` states that the finalizer can run after
  the source store closed.

The time of the finalizer (decided 2026-12-26). The last drop of a handle runs
the finalizer of a host object, as at `e4284a28a` (test `PassedRefIsFinalized`
in `test/api/APIWasmCRegressionTest.cpp`). A box in a guest does not delay it. A
host that needs the object later keeps a handle. The documentation of
`wasm_foreign_new` states this.

The value of a global (decided 2026-12-26). At `e4284a28a` a `wasm_global_t`
keeps in `keepval` a copy of the value that the caller set, until the next set.
S2 keeps this effect for a host object only, and with a handle in place of a
wrapper:

- If `wasm_global_new` or `wasm_global_set` stores a `wasm_foreign_t`, the
  global wrapper takes a handle on its foreign object. So a read gives the
  object also after the caller deleted its wrapper. The handle names no wrapper,
  so a close of the store of the source wrapper is safe.
- The next set through the same wrapper that succeeds replaces the handle, also
  with none. A refused or failed set leaves it. The delete of the wrapper and
  the store close drop it. Each drop comes after every lock is released.
- A set drops the old handle after it releases its admission. The drop touches
  only the foreign object, so a close that runs first does not matter.
- The setter takes the new handle before it writes the global, and swaps the
  kept handle under the block mutex after the write. If two threads set through
  one wrapper at once, the global can hold one object and the wrapper keep the
  other. If the embedder deleted its own handles, it orders such sets. The
  documentation of `wasm_global_set` states this.
- A copy of the global wrapper takes its own handle on the object that its
  source keeps. It reads that object and raises the count in one section under
  the block mutex. From then on the two wrappers are separate.
- A set by a guest or through another wrapper of the global does not drop the
  handle. So a wrapper keeps at most one old object.
- After the delete of the wrapper that made the last set, the object can end. A
  read through a copy that was made before that set then gives null. At
  `e4284a28a` the copies shared one kept value. The change notes state this.
- For a function reference the wrapper keeps nothing. The collector traces the
  value of the global. A kept root could hold the module of an old value.
- A table keeps no handle, as today.

Example. Wrapper W of foreign object F in store A has host info H1, and C is a
copy of W. A guest table of A holds the box of F, and an earlier read of the
table gave wrapper R. A set of H2 through C replaces H1 in F, so the finalizer
of H1 runs. W, C, R, and a new read all give H2. After the delete of W, C, R,
and the wrapper of the new read, the finalizer of H2 runs, and the table entry
reads as null.

Other wrapper kinds. Only a `wasm_foreign_t` converts to `externref`:

- A non-null wrapper of another kind, such as a function, table, memory, or
  global wrapper, fails its conversion to `externref`, also in the source store.
  The conversion never gives null. So no value is lost, and a non-nullable
  destination never gets null. A box for such a wrapper has to keep a module
  alive with no trace for the collector.
- The refusal is a type error, not an allocation failure, so no call reports
  `RefHeapFull` for it. `wasm_table_set` and `wasm_table_grow` return false,
  also for a zero delta. `wasm_table_new` and `wasm_global_new` return null.
  `wasm_global_set` leaves the value unchanged. `wasm_func_call` returns a
  `FuncSigMismatch` trap before guest code runs, as for an argument of the
  wrong kind. A callback result fails the call with `HostFuncError`, as a
  result of the wrong kind does today, and the caller sees a trap. The C++
  methods do the same. The documentation states this.
- `wasm_global_set` returns `void`, so its caller cannot tell the refusal
  from a set of the old value. `wasm_ref_as_foreign` is an unchecked cast,
  so no call can check the kind first. A caller that must know passes only
  null, a wrapper from `wasm_foreign_new` or from an `externref` read, or a
  copy of one. S2 adds no check call.

In the direction from guest to host, three non-null `externref` values convert
to a null wrapper with no root. The caller cannot tell them from a guest null,
also in a table or a global of a non-nullable type:

- A guest struct or array held as `externref`, which is not a box, as today.
- A box without the Wasm C API tag (see "Provenance").
- A box whose last handle is gone.

The refusal above is the direction from host to guest, and it never gives
null.

### The backing block and store close

A `wasm_ref_base_t` links through a raw `wasm_store_t *` and the `allocmgr`
of the store (`lib/api/wasm_c.cpp`). The store can go while a module with
such wrappers is pending, and the keep-alive objects must not borrow the store.
So the allocation manager and the imported host callbacks move into a
reference-counted block. The store and each keep-alive hold one reference.

Concurrent callbacks on one block are supported for function calls,
wrapper conversion, and table, memory, and global access. The admission
orders no data access, so this support has limits:

- A reference global and a table entry use the coherent reference words of
  S1 §5. Two accesses to one of them, through any wrappers or through a
  wrapper and a guest, need no embedder lock.
- A numeric global keeps a plain `ValVariant`
  (`include/runtime/instance/global.h`), as today. If two accesses to one
  numeric global overlap and one of them writes, the embedder must order
  them. This holds for alias wrappers of one global, and for a wrapper and
  a guest on another thread.
- A memory grow changes the data pointer and the page count
  (`MemoryInstance::growPage`, `include/runtime/instance/memory.h`). The
  embedder must order each grow of one memory, through a wrapper or a
  guest `memory.grow`, with every other grow of that memory. It must also
  order the grow with each `wasm_memory_data`, `wasm_memory_data_size`,
  `wasm_memory_size`, and `wasm_memory_type` call on that memory.
- A pointer from `wasm_memory_data` is valid until the first event that
  "Borrowed results" lists. A memory pointer of the C API is valid until the
  next grow, shrink, or restore of that memory. It also ends when the caller
  loses its authority for the module. Each use of either pointer is ordered
  with each such event, as the call that returned it is.

These rules keep the baseline behavior and add no lock. The documentation
of `wasm_global_set` and `wasm_memory_grow` states them.

One thread per store is the documented
rule. So two threads cannot use one store at once
for loading, validation, or instantiation (`wasm_module_new`,
`wasm_module_validate`, `wasm_instance_new`). A debug build asserts on a
violation through a per-store busy flag. A same-thread reentry, such as an
instantiation from a start callback, stays supported. The embedder
synchronizes the callback environment, as the documentation of
`wasm_func_new_with_env` states.

Locks. The block mutex is a leaf. It guards only the wrapper list of the
manager, the set of returned objects, the kept object of each global wrapper,
and the admission state. The retained roots use their registry mutex (see
"References in wrappers"). No path holds either mutex across host or guest code.

The wrapper list is intrusive. Each object that the manager tracks carries its
own manager entry: the destroyer and a list link. A copy is a new wrapper with
its own entry, so the entry needs no link count. Today `wasm_allocmgr_t::link`
(`lib/api/wasm_c.cpp`) allocates a node in `entries.emplace`. In S2 `link`
splices the object into the list, so it cannot fail, and `unlink` removes it.
Every other allocation that a section needs comes before it takes the mutex,
except the insertion into the set of returned objects.

`wasm_allocmgr_t` owns `wasm_instance_t` handles. A module that holds the
block keeps the manager alive, and the manager keeps the module alive. So
close must drop the wrappers first. `wasm_store_delete` closes the store as
a step separate from the destruction of the block:

1. Set `Closing` on the block under the block mutex. The remaining steps
   need an admitted count of zero on the block (see "The deferred
   close"). Then set `Closed` on the manager. A closed
   manager registers no wrapper, and a release through it does nothing.
   Only then does close enumerate the wrappers and the returned objects of the
   store.
2. Release the host roots of the store (`retained`).
3. Destroy every wrapper that the manager holds, as the destructor of
   `wasm_allocmgr_t` does today: releasers, then finalizers and destroyers.
   This drops the owner handles of `wasm_instance_t` wrappers and
   host-created objects, and the async pins of views. Their modules go
   through the owner release. Then drop the handles of the set of returned
   objects.
4. Drop the reference of the store to the block.
5. Destroy the `wasm_store_t` object, with its loader, validator, and
   engine pointer. This is the last step of the close unit.

After step 3 no wrapper holds a module. Two instances that import from
each other form only a graph of provider edges, which the collector
reclaims. The last keep-alive destroys the block.

The deferred close. The handle is consumed at the call, and the close never
waits.

- If the admitted count is zero at the call, the close is ready at once.
- Otherwise the close becomes a pending-close record on the block. While
  the admitted count is above zero, it is on no deferred-delete list and
  not on the global queue, so no drain runs it.
- The thread that lowers the count to zero makes the close ready, after
  its callback and wrapper cleanup. So no claimant and no public collect
  drain waits for an admitted callback.
- If that cleanup drops the last share of a host info, the gate of §3 runs
  its finalizer at once or defers it. The finalizer runs before the close
  only when it runs at once. A deferred finalizer and the ready close are
  two units of the gate, with no order between them. This is safe,
  because a host-info finalizer can run after its store closed (see
  "Host objects and host info").
- `wasm_store_delete` consumes the handle, but a pending close takes
  ownership of the `wasm_store_t` object. The object, with its loader,
  validator, and engine pointer, lives until the close unit runs. So
  `Instance::make` and a function call can use store state after a
  callback deleted the store.
- The close unit destroys the store object in its step 5, on the thread
  that runs the unit. That is the thread that lowers the count to zero,
  or a claimant after the destruction gate defers the unit.
- The documentation of `wasm_store_delete` names four separate points.
  The last admitted operation ends and makes the close ready. The close
  unit runs then or later, and destroys the store object. Each callback
  environment lives until the last drop of its callback record runs its
  finalizer. A pending module that imports the host function can hold the
  record after the close. The engine must outlive every operation on its
  stores, but not the close unit, which uses no engine state.

A ready close is one unit of host-destruction work for the destruction
gate of §3, which runs it at once or defers it. When it runs, it marks the
thread `Finalizing` for its duration. So the gate defers each host-code
exit inside the close until the close unit returns: wrapper finalizers,
host-info finalizers, and the drops of callback records.

### Host callbacks

A host callback is the C function of a host function, with its environment
and finalizer. Today `wasm_hostfunc_t` and its alias hold a raw
`wasm::Store *` (`lib/api/wasm_c.cpp`), and an alias does not own the
environment. In S2 the callback moves into a shared callback record, and
the host function holds a reference to the block, not to the store.

- The original host function and every alias copy hold the record. When
  the last holder drops, the finalizer runs.
- The destruction gate of §3 runs or defers the last drop in a wrapper
  delete, a store close, or a module destructor. It does the same for a
  host function object of a failed instantiation that was never adopted.

A callback can run on another thread, through another VM, or through a
funcref that another store retained. The gate against store close is one
admission cut for the whole block, with `Closing` and one admitted count
under the block mutex:

- Every public Wasm C API operation that uses a store wrapper takes one
  top-level admission for its whole duration, on the block of its
  destination store. Examples are `wasm_func_call`
  (`lib/api/wasm_c.cpp`), `wasm_instance_new`, and the table, memory, and
  global calls. The admission covers argument conversion, the invocation,
  trap construction, and result conversion.
- A top-level entry into any callback of the block, with no admission of
  the thread on the block, is also a top-level admission.
- An admission takes the block mutex. If `Closing` is clear, it raises the
  count. Otherwise it raises nothing.
- A top-level admission fills an admission record in the frame of its
  operation or callback entry. The record names the block and links to the
  previous top of the admission stack of the thread. The admission pushes the
  record after it raises the count, and the release pops it after it lowers
  the count. A refused admission pushes nothing.
- The stack head lives in the per-thread record of S1 §10, not in a
  `thread_local` of one runtime copy. Attached copies share one ABI, so they
  share the record layout too. Wasm C API handles can cross attached copies
  (see "Handles and runtime copies").
  An operation through attached copy B, inside a callback that copy A
  admitted on the same block, sees the admission of A and runs as nested.
- A thread has an admission on a block when a record on its stack names that
  block. The check walks the stack. The walk, the push, and the pop allocate
  nothing, and the stack has no depth cap. So in an entry on A, then on B, then
  on A again, the entry on B is top-level and the second entry on A is
  nested.
- A thread with an admission on the block runs callbacks of the block, and
  creates wrappers, as nested work with no new admission, also
  after `Closing` is set. So a self-close in a callback waits for the
  outer operation.
- The top-level admission lowers the count in its release, after the
  cleanup of its argument and result wrappers (see "The release point"). Today
  `wasm_hostfunc_t::run` deletes them, and then `wasm_func_call` reads
  `func->store`.
- The same cleanup in `run` deletes the trap that the callback returned.
  Ownership of that trap stays as today. The delete comes before the
  commit of the callback admission. So a self-close of the same block
  cannot free the trap first.
- While `Closing` is clear, reentrant calls and calls from other VMs
  proceed.
- After `Closing` is set, a new top-level callback entry fails with
  `HostFuncError` and does not run the callback (see "A refused entry").

Entry through a raw wrapper. The admission protects only operations that
are already admitted. It also protects entries through a block share: a
host callback reached through a funcref, an escaped guest, or another VM.
Such a callback keeps its `HostFuncError` refusal after `Closing`. A public
operation that enters through a raw wrapper handle reads the wrapper
before it has an admission. So each `wasm_store_delete` of a store must
happen before or after each such entry, and the embedder synchronizes
this. The rule covers every `wasm_store_delete`, also one called inside an
admitted operation. Each raw-wrapper entry must happen before the release
that lowers the admitted count of the closing block to zero. For example,
the embedder finishes the entry while an admitted operation that it
synchronizes with still runs. Any other entry at the same time as a close
is a precondition violation. The documentation states this.

Between its read of a raw wrapper and its admission attempt, an operation
allocates nothing and runs no host code. So the window that the embedder orders
holds only that read and that attempt. Every allocation of staging comes after
the admission. A host-info setter also allocates its new record after its
admission attempt (see "A failed host-info set").

Handles and runtime copies. The embedder passes a C or C++ handle of the Wasm C
API only to a runtime copy that uses the shared state of the copy that made it.
The attach comes first, as S1 §10 requires for every runtime object. A handle
that goes to an independent copy is a precondition violation, as the
documentation states. A release build does not detect it. Each block stores the
address of the shared state block (S1 §10) of the copy that made it. An
admission in a debug build asserts that the running copy uses that state.

Wrappers of other stores. An operation can read wrappers of other stores: the
module and import wrappers of `wasm_instance_new` (`Instance::make`), and call
arguments. The embedder must keep the store of each such wrapper open for the
whole operation. The Wasm C API rule that a store owns its objects says so. A
close of that source store during the operation is a precondition violation. The
rule also covers the trap and the result wrappers that a callback returns. The
store of each must stay open until `run` consumes it. The callback's own block
is the exception. The callback holds an admission on its block, top-level or
nested, until `run` consumes the result. So a close of that block stays pending,
and a callback of block B that closes B and returns a trap of B is valid. This
holds also when the outer operation runs on another block A. A callback that
closes a third store C, on which it holds no admission, and returns a trap or a
result wrapper of C violates the precondition, as the documentation states. Only
the destination block takes an admission. A callback of another block that the
operation reaches is a top-level entry on that block, as above. No operation
holds two block mutexes.

The immortal traps. The runtime has two immortal traps: "store closed
during the call" and "out of memory". Both are constant-initialized static
objects, built with no allocation and no manager. They exist before the
first Wasm C API call. Each is a `wasm_trap_t` with a static message, no
frames, no origin, a null manager link, and no host info. Each runtime copy
has its own two objects, and a handle can cross attached copies (see "Handles
and runtime copies"). So every operation recognizes an immortal trap by its
null manager link, never by its address. No other wrapper that a caller can
hold has a null link. On them:

- `wasm_trap_delete` and `wasm_ref_delete` do nothing.
- `wasm_trap_copy` and `wasm_ref_copy` return the same pointer.
- `wasm_trap_as_ref` and `wasm_ref_as_trap` give the same object.
- `wasm_trap_same` and `wasm_ref_same` compare pointers.
- `wasm_trap_get_host_info` and `wasm_ref_get_host_info` return null.
- A `set_host_info` call with no finalizer stores nothing and takes no
  ownership, as a refused one does.
- A `set_host_info_with_finalizer` call stores nothing, takes ownership,
  and disposes of the info as a refused setter does (see "A failed host-info
  set"). So the finalizer runs once, and every wrapper follows one rule. The
  caller needs no test for an immortal trap.
- A `get_host_info` call right after either set returns null. The
  documentation states this.
- `wasm_trap_message` copies the static message. If that allocation fails,
  it gives an empty vector.
- `wasm_trap_trace` gives an empty vector, and `wasm_trap_origin` gives
  null.
- The C++ `wasm::Trap` methods do the same.

Outputs after a self-close. A top-level operation ends with one commit
section. After every allocation and every conversion into staging is
done, it takes the block mutex once. In that one section it checks for a
pending close and writes every output into caller storage. The writes are
pointer and value moves with no allocation and no host code. The release
of the admission lowers the admitted count (see "The release point"). With
no cleanup after the commit, the release is part of the commit section.

- If no close is pending, it moves the staged values into caller storage.
- If a close is pending, from a self-close or from any other admitted
  operation, it writes the close results below. The staged wrappers and
  the guest trap stay owned by the manager, and the close destroys them.

Staging also allocates objects that the manager does not own. Examples are
the message bytes of `wasm_trap_message`, the frames of `wasm_trap_trace`
and `wasm_trap_origin` (`lib/api/wasm_c.cpp`), the backing array of
`wasm_instance_exports` and of a result vector, and the preallocated
failure trap of `wasm_func_call`. One rule covers them in both `commitC`
and `commitCpp`:

- Until the commit section, the staging object owns each of them, and no
  store links them. The failure trap links into the manager only in the
  commit section that returns it, with a list entry that staging
  allocated earlier.
- On `Committed`, the commit section moves each output to the caller. A
  staged vector holds borrowed pointers to its wrapper entries, and it
  never deletes an entry. The caller's `ownvec` takes the entries in the
  commit section.
- On `ClosePending`, and for every object that the commit does not
  return, the operation frees it after it drops the block mutex. Examples
  are the unused failure trap, the message bytes, the frames, and a vector
  backing array. It frees only the backing array of a vector, never its
  entries, because the close destroys them. The staged old entries of
  caller storage are not such objects. `commitCpp` drops them as wrapper
  deletes, as below. No store can reach these
  objects, so a concurrent close cannot free one of them first.
- After a successful commit, a later close destroys the output wrappers
  like any other wrapper of that store. The store owns its objects.

Nested operations. An operation on a block where the thread already holds an
admission is nested (see "Host callbacks"). It takes no admission, so it has
no token of its own:

- It stages and commits as a top-level operation, with the same close
  results. Its commit section reads the pending close under the block mutex
  and writes its outputs.
- Its commit section does not lower the admitted count and never makes a
  close ready. Only the release of the top-level admission does either.
- So after a self-close of the same block, a nested call gets the close
  results. The outer operation and its callback keep their argument and
  result wrappers until the top-level release.
- A nested commit that sees no pending close writes owners of the block. It
  has no release, so the runtime never clears them. If the callback later
  closes the block, each such owner is dead, as is any owner that the
  callback moved out of a nested result. This covers a nested `Func::call`,
  a nested getter such as `Table::get`, and the owning vector of a nested
  `Instance::exports`. The callback gives each up as "Owning C++ results and
  a close" states, before it destroys it.

A call ends its staging with one internal outcome: `Values`, `GuestTrap`,
or `ConversionFailed`. The commit section reads this outcome together with
the close state:

- A pending close takes precedence over the other outcomes. The operation
  then returns the "store closed" trap. The close destroys the guest trap.
  The call frees the failure trap after the commit section.
- Only `Values` writes outputs. It writes them as the commit rules above
  and below state.
- `GuestTrap` and `ConversionFailed` write no result, with or without a
  pending close, because no complete result vector exists.
- These outcomes apply to `wasm_func_call`. The close result of
  `wasm_instance_new` stays as below.

Result bounds. Each format keeps its baseline length (`wasm_func_call` and
`wasm::Func::call`, `lib/api/wasm_c.cpp`):

- The C length is the smaller of the result count of the signature and
  `results->size`. If `results` or its `data` is null, the length is zero.
  `commitC` writes only the entries within that length and leaves the
  others unchanged.
- C staging converts only the results within that length. A reference
  result outside it takes no root and builds no wrapper, so it cannot give
  `ConversionFailed`.
- The C++ length is the result count of the signature. `commitCpp` grows a
  shorter vector and leaves the extra entries of a longer vector unchanged.
- A pending close keeps these bounds. If staging ended with `Values`, each
  entry within the length gets its close result. On other outcomes, only the
  clear changes those entries. The other entries stay unchanged.

Each operation has an internal `stage` step and one commit per format,
`commitCpp` or `commitC`. `stage` takes the admission of a top-level operation
and converts into internal staging. A nested operation takes no admission
("Nested operations"). Each commit finishes its own format conversion into
staging before it takes the block mutex, the C `copy_ref` included. In the one
commit section it only moves pointers and values. A top-level operation also
releases its admission (see "The release point"). The public C++ method is
`stage` plus `commitCpp`, and the C function is `stage` plus `commitC`. Neither
adapter touches the output after its commit. This split covers the global and
table getters, `wasm_func_call`, `wasm_instance_exports`, the `*_copy` calls,
and the trap message, trace, and origin calls.

Old contents of caller storage. C++ `wasm::Func::call` takes a `vec<Val>`
that can already hold values, and today it replaces each entry or the whole
vector (`lib/api/wasm_c.cpp`). `Val::operator=` and `vec::operator=`
(`thirdparty/wasm/wasm.hh`) destroy the old references. That destruction
can unlink a wrapper under its block mutex or drop the last share of host
info. So a commit section never destroys an old entry:

- `commitCpp` displaces old contents only when staging ended with
  `Values`. Only then does the commit write outputs, with or without a
  pending close.
- After the admission, staging allocates two arrays: the staged result array
  and an array of empty `Val` entries for old entries. Each has one entry per
  result of the signature. `stage` reads that count from the wrapper in the
  same window as its read of the block pointer. Staging also holds one empty
  `vec<Val>`. So the storage fits both paths below, whatever the vector holds
  at the commit.
- If one of these allocations fails, the call writes no output. It still ends
  in its commit section and its release, as every staging failure after the
  admission does. A pending close takes precedence and gives the "store
  closed" trap. Otherwise the call returns the "out of memory" trap. The
  vector stays unchanged, except for the clear of a pending close.
- Each `Val` array comes from a checked `new (std::nothrow) Val[n]`. Only a
  non-null array becomes a `vec<Val>`, through `vec<Val>::adopt`. For a
  signature with no results, staging allocates no array and uses
  `vec<Val>::make()`, because `adopt` asserts that a zero size comes with
  a null array. Staging
  never uses `make_uninitialized` or the size constructor of `vec`
  (`thirdparty/wasm/wasm.hh`), which the baseline uses to grow the vector.
  That constructor asserts on a null array, and without assertions
  `operator bool()` reports success for it.
- The commit section reads the size and the backing array of the vector,
  and only then chooses a path. A host callback on the calling thread can
  change or replace the vector during the invocation. The commit uses the
  shape that holds at the commit, and it allocates nothing.
- A vector with a null backing array and a nonzero size is invalid.
  `vec::invalid()`, `release()`, `reset()`, and a move leave this state, with
  the size `SIZE_MAX`. The commit checks the backing array before it uses the
  size. It treats an invalid vector as one with no entries. So it takes the
  short path and installs the new backing array, and a successful commit
  replaces an invalid destination. The staged `vec<Val>` then holds the
  invalid state, and its destructor frees nothing.
- The commit section moves each old entry into its empty staged entry with
  `Val::reset(Val &)`, then moves the new value into the emptied caller
  entry. A short vector moves into the empty staged `vec<Val>` with
  `vec::reset(vec &)`, and the new backing array moves into the emptied
  caller vector. Each step moves a pointer into an empty target. So it
  destroys nothing, frees nothing, and runs no host code.
- After the commit section and before its release, `commitCpp` drops the staged
  old entries outside every lock, as ordinary wrapper deletes. So its admission
  still holds during the drop. Each takes the block mutex of its wrapper for the
  unlink and drops host info through the gate of §3. So a host-info finalizer
  that this drop runs sees the caller storage fully committed.
- An old wrapper of the destination block is nested work of the
  admission. A pending close waits for that admission, so the close never
  destroys a wrapper that the drop already deleted. An old wrapper of
  another store follows "Wrappers of other stores" in "Host callbacks".
  That rule covers every entry within the result count, on every outcome,
  from the start of the call until it returns. It also covers an entry that a
  callback or a finalizer put there, also after the commit section. The
  embedder keeps the store of each such entry
  open until the call returns, because the clear can read the entry. So a
  callback of store C that closes C while such an entry holds a wrapper of C
  violates the precondition, as the documentation states. The runtime never
  reads an entry beyond the result count. So the store of such an entry can
  close during the call.
- The caller must not use the vector from another thread during the call,
  as today. A finalizer that the drop runs can read or change the vector,
  because the commit already ended.
- On `GuestTrap`, `ConversionFailed`, and `Refused`, the vector stays
  unchanged, old contents included. With a pending close, only the clear
  changes it (see "The clear").
- The C adapter writes plain `wasm_val_t` entries and never destroys old
  contents, as today. So it displaces nothing.

The release point. A top-level operation lowers the admitted count once, in a
release section under the block mutex. If no cleanup follows the commit section,
the release is part of that section. Only `commitCpp` with staged old entries
has such cleanup. Its commit section ends with the admission still held. It
drops the old entries, and then it takes the block mutex again for the release.
If the release lowers the count to zero while a close is pending, the close
becomes ready after the release, as in "The deferred close". The clear of
C++ results runs inside the release section, before it lowers the count. A
nested operation
has no release (see "Nested operations").

Owning C++ results and a close. A close destroys every wrapper of the store,
as the destructor of `wasm_allocmgr_t` does today. But a C++ owning object runs
its deleter at scope exit. `Val::~Val` and `Val::reset` destroy a held reference
(`thirdparty/wasm/wasm.hh`), and `Ref::destroy` reads wrapper state
(`lib/api/wasm_c.cpp`). So a C++ object that points at a wrapper of a closed
store is dead:

- The embedder must not destroy it. It gives the pointer up with `release()`
  for an `own<T>`, or with `release_ref().release()` for a `Val`. This is the
  Wasm C API rule that a store owns its objects, and the documentation states
  it for C++. The C++ documentation of `wasm::Store` gives one example with
  three such owners. They are the result of a nested call, a value moved out
  of a result vector, and an entry beyond the result count. The example gives up
  each one after the close.
- An owner is dead from the start of the store delete, also while the close
  stays pending and runs later on another thread. So the embedder needs no
  completion event. It can give an owner up before or after the delete, but
  it never destroys one after the delete starts.
- An exception that unwinds a scope destroys the owners in it. So the
  embedder deletes the store only after each scope with an owner of it ends.
  Otherwise it gives those owners up right after the delete, before any code
  that can throw.
- The runtime takes this duty over for one set of owners only. The set is the
  owners of the destination store in the first result-count entries of the
  result vector of a top-level C++ `Func::call`. The clear reads them as the
  vector holds them at the release or at a refusal. The set includes new
  outputs and old entries that the call left unchanged. It also includes an
  owner that a callback or a finalizer moved or swapped within those entries.
  Every other C++ owner of a closed store stays with the embedder. Examples are
  entries beyond the result count, also an output that a finalizer moved
  there. Results of a nested operation and an owner moved out of the vector
  are other examples.
- A commit section that sees a pending close writes the close results, so it
  writes no owner of the closing store. It displaces old entries as on an open
  store. The drop deletes each of them before the release, so the close never
  destroys one of them.
- Each top-level release section of C++ `Func::call` reads `Closing` with
  the count. If it sees a pending close, it runs the clear in that section,
  before it lowers the count. This holds for every release that sees the
  close, also when another admission keeps the count above zero. A refused
  C++ `Func::call` runs the clear in its refusal section. So the close
  becomes ready only after every such clear.
- The refusal section of C++ `Func::call` is the admission section of `stage`
  that finds `Closing` set. `stage` gets the result vector for this. It runs
  the clear before it unlocks the block mutex, and `commitCpp` then takes no
  lock and touches no entry. The precondition of "Entry through a raw
  wrapper" orders that section before the last release of the block. So no
  close destroys a wrapper of the block before the clear ends, although the
  refused call holds no admission.
- "The result and a close" gives the result for each start of the close. The C
  adapter writes plain `wasm_val_t` entries and clears nothing. A C caller must
  not delete a wrapper of a closed store, as today.

The clear. The clear reads the size and the backing array of the result vector
as it is at the release or the refusal. It treats an invalid vector as one with
no entries. It visits each of the first `min(result count, size)` entries. It
skips an entry whose kind is not a reference or whose `Ref *` is null. For
another entry, it reads the manager link of the wrapper through the
`wasm_ref_t` cast that `Ref::destroy` uses (`wasm_ref_base_t`,
`lib/api/wasm_c.cpp`). The link names its block in S2. That link never changes
after the wrapper is built, so the read needs no other lock. An immortal trap,
which `wasm_trap_as_ref` can put in a vector, has a null link. The clear
compares the link with the closing block by address and never dereferences it.
So a null entry, an immortal trap, and a wrapper of another store stay. If the
link names the closing block, the clear sets the entry to null with
`release_ref().release()`. The clear destroys nothing, allocates nothing, and
cannot fail.

The clear runs under the block mutex. In a release section the call still
holds its admission. In a refusal section the precondition orders the section
before the last release. So no close destroys a wrapper of the block before or
during the clear. A
wrapper of another store is live, because its store stays open until the call
returns (see "Old contents of caller storage"). So each wrapper that the clear
reads is live, and the clear never uses a pointer to freed storage. It selects
entries by their store, not by a recorded index or address. So a new wrapper of
an open store at a reused address stays. An output that a finalizer swapped
within the result count is still cleared. A section under the leaf block mutex
touches at most the result count of the signature in caller storage. It reads
one field of each wrapper there.

The result and a close. The start of the close of the destination store
decides what C++ `Func::call` returns:

1. Before the commit section, as in a callback or before the admission. The
   call returns the "store closed" trap. If staging ended with `Values`, the
   commit section writes the close results below.
2. After the commit section and before the release, as in a finalizer that the
   drop of an old entry runs. The thread holds the admission, so the close stays
   pending at least until the release. The call returns the result that its
   commit chose, with no trap, and numeric entries keep their values. The
   release section sees the pending close, and the clear gives up each owner of
   that store in the result entries. This holds also when another operation
   holds the last admission and runs the close later.
3. After the release. The call returns its committed result and changes no
   entry. Each owner of that store is the embedder's, as for any owner.

In each case the caller can destroy the vector at scope exit if no entry beyond
the result count holds an owner of that store. The C adapter has no cleanup
after its commit section, so only cases 1 and 3 apply to `wasm_func_call`.

Results after a close. A C++ caller finds the dead owners of a closed
destination store without a wrapper read:

- The first result-count entries hold no owner of the destination store, on
  every outcome of a top-level call, the "store closed" trap included. The
  clear gave each up, also among entries of other stores.
- On an outcome other than `Values`, an entry of another store in those
  entries stays valid, because its store stays open, as the precondition
  requires. On `Values`, the commit displaced it, the drop deleted it, and the
  entry holds its close result.
- The runtime never writes an entry beyond the result count. So the caller
  knows the store of each such entry, and it gives up each owner of the closed
  store with `release_ref().release()`.
- A C caller deletes no wrapper of the closed store, as today. The C adapter
  clears nothing, so the caller applies its own knowledge of each preseeded
  entry to the whole buffer.

Aliased storage. The argument vector and the result vector of `wasm::Func::call`
can be one vector. `stage` reads each argument entry only in argument
conversion, before the invocation, and never reads it again. The baseline also
converts every argument before it writes a result. The argument wrappers keep
their roots until the commit section displaces them. A result conversion builds
a new wrapper with its own root, also when the guest returns a reference that
came from an argument. So the commit displaces each old entry once, the drop
deletes it once, and the new result stays valid.

The close results for each output shape, for a close that starts before the
commit section:

- Trap-returning operations (`wasm_func_call`, `wasm_instance_new`): if
  staging ended with `Values`, each reference output becomes null, and
  each numeric output gets its value. The operation returns the "store
  closed" trap. `wasm_instance_new` returns null and stores that trap in
  `*trap`.
- Operations that return an owning pointer (`wasm_table_get`, the
  `*_copy` calls, and the export getters): null.
- Operations with an owning vector output (`wasm_instance_exports`,
  `wasm_trap_message`, `wasm_trap_trace`): the empty vector
  `{0, nullptr}`. `wasm_trap_origin` returns null.
- Value outputs (`wasm_global_get`): a null reference, or the numeric
  value. This holds only when staging ended with a value. A failed
  conversion leaves `*out` unchanged (see the single-value rule below).
- Setters with a `bool` result (`wasm_table_set`, `wasm_table_grow`,
  `wasm_memory_grow`): the effect stays, and the result reports it.
- `void` setters (`wasm_global_set`): the effect stays.
- Borrowed results (`wasm_memory_data`, `wasm_memory_data_size`,
  `wasm_memory_size`, and the `*_get_host_info` calls): null or 0.

Borrowed results. Each call that returns a borrowed result takes an
admission for the read only. An admission does not pin memory past its
return. After a successful return, the result stays valid until the
first of these events:

- A grow, a shrink, or a restore of that memory, through any API, for memory
  data (S1 §9).
- The next `set_host_info*` call on its wrapper, for host info. For a host
  object, it is the next such call on any wrapper of the object. Another share
  can keep the old record, but the embedder cannot see the shares. So the setter
  ends the result in that case too.
- The delete of its wrapper.
- The `wasm_store_delete` call for its store.

The embedder orders every later use before that event, as for a raw-wrapper
entry. The same-wrapper rule already orders a setter on the same wrapper. For a
host object, the embedder also orders the setters on its other wrappers. No new
lock or state is needed. The documentation of `wasm_memory_data` and
`get_host_info` states this.

A refused entry. The precondition of "Entry through a raw wrapper" orders some
entries before the last admission release of a closing block. Such an entry, and
a callback entry through a block share, can find `Closing` set. If the admission
of a public operation finds `Closing` set, the operation runs nothing and has no
effect. Such an operation returns the "store closed" trap. An admitted operation
also returns it when a close is pending and its own rule gives the close
precedence, as for a refused callback and a failed callback argument. A
trap-returning operation returns that trap, and `wasm_instance_new` returns null
with that trap in `*trap`. An owning pointer is null, and a vector output is
empty. A value output stays unchanged. A borrowed result is null or 0. A `bool`
setter returns false, and a `void` setter does nothing. The exception is a
refused `wasm_*_set_host_info_with_finalizer` call (`lib/api/wasm_c.cpp`), which
has no status to report the refusal. It consumes the info (see "A failed
host-info set"). A refused `wasm_*_set_host_info` with no finalizer takes no
ownership and stores nothing.

A failed host-info set. A `void` setter has no status, so
`wasm_*_set_host_info_with_finalizer` always takes ownership of the info. It
fails in two ways. In both cases the setter stores nothing. The wrapper, or
the foreign object of a host object, keeps its old info:

- The admission is refused. The setter does not read the wrapper again. It
  allocates the new record, which no other holder sees, puts the info and the
  finalizer in that record, and drops the only share through the destruction
  gate of §3. So the finalizer runs
  as any host-info finalizer: at once at lock depth zero and not `Finalizing`,
  otherwise on the deferred-delete list, or on the global queue on a worker.
- The allocation of the new record fails, after a refused or a held admission,
  or in a nested setter. A top-level setter first releases its own admission, so
  a pending close can run there. A nested setter has no admission of its own
  ("Nested operations") and releases none. Its thread keeps the outer admission,
  as in any callback.
  No storage for a deferral exists. So the setter calls the finalizer on the
  info once, on the calling thread, before it returns. It raises the
  `Finalizing` depth of the thread (§6) for that call and lowers it after. As an
  immediate run of the gate does, it enters a `NativeScope` with no short lock
  held before the call and leaves it after. So a registered running caller
  publishes its roots (S1 §3), and a collection proceeds while the finalizer
  blocks. This holds also on a worker or a component task thread. It is the only
  finalizer that runs there (§6).

The inline call of the second case runs under the restrictions of a finalizer,
and the runtime enforces them through that depth:

- The forbidden calls of §6 "Finalizers that enter the runtime" return their
  errors: a wait on an async handle, a VM cleanup, and a VM delete. A launch
  that finds `CleanupPending` fails at once (S1 §7).
- The gate defers every destruction that the finalizer starts, and the finalizer
  neither claims nor waits for a group (§6).
- The checks of the caller's lock depth still apply, because the call does not
  lower that depth. So under a VM mutex or on a worker, a cleanup of any VM is
  refused too.
- At a lock depth above zero, the thread can hold a VM mutex or a
  component entry mutex. There every entry point that can wait for a VM
  mutex or a component entry mutex refuses at once, on any VM or store,
  before it waits. Only this inline call runs a finalizer at a lock depth
  above zero, so the check reads `Finalizing` and the lock depth. A nested
  call of the finalizer reads the same state, so it is refused too:
  - A fallible entry returns `WrongVMWorkflow`. These are the `VM` and
    `ComponentVM` load, validate, instantiate, register, unregister, run,
    execute, and launch calls. They also include the direct
    `ComponentExecutor` calls `invoke`, `instantiateComponent`, and
    `registerComponent`, which take entry mutexes through `runEntry`.
  - A getter that cannot return an error logs an error, asserts in a debug
    build, and returns its empty result without the lock.
    `getFunctionList` of `VM` and `ComponentVM` returns an empty vector.
    `getActiveModule`, `getActiveComponent`, and `getImportModule` return a
    null pointer, and `holdsModule` returns false. Their C functions, such
    as `WasmEdge_VMGetFunctionListLength`, `WasmEdge_VMGetFunctionType`,
    `WasmEdge_VMGetActiveModule`, and `WasmEdge_VMGetImportModuleContext`,
    give the same empty results.
  - `cleanup` follows §6.
  - Calls that wait for neither lock stay allowed, such as the Wasm C API,
    core `Executor` calls, and `getStoreManager`.
- At that call the setter holds no admission of its own, and no block mutex,
  foreign object mutex, or claim. The outer admission of a nested setter stays
  held. So a close of that block stays pending while the finalizer runs, and the
  outer operation keeps its wrappers. The info never entered the runtime.
- The documentation states that the finalizer can run before the call returns,
  with the restrictions of a finalizer, when the set fails.

A refused callback entry runs nothing and makes no trap object. It
returns `Unexpect(ErrCode::Value::HostFuncError)` to the executor. The
executor and any WasmEdge API or VM caller see only that error. An outer
`wasm.h` operation on another block B treats the error as any guest trap:

- If no close is pending on B, the operation builds a normal trap that B
  owns.
- If that trap allocation fails, the operation returns the "out of
  memory" trap.
- If a close is pending on B, the precedence of "Outputs after a
  self-close" applies.

The admission and the commit section live in the shared implementation of
the C++ `wasm::` methods, through `stage` and the commit of each format.
So a C++ caller gets the same rule. The shared steps report one internal
outcome, `{Committed, ClosePending, Refused}`, with the staged value:

- The C adapter leaves `*out` unchanged on `Refused`. On `ClosePending`, it
  writes the close result of the output shape.
- C++ `Global::get` must return a value. For a reference kind, both
  `ClosePending` and `Refused` return a `Val` of the global's `ValKind`
  with a null `Ref`. This holds also for a non-nullable global type,
  because `wasm.h` has no nullability. The documentation states this.
- For a numeric kind, `ClosePending` returns the read value, and `Refused`
  returns zero of that kind.
- `stage` reads the `ValKind` of the global from the wrapper before it
  tries the admission, in the same window as its read of the block
  pointer. The precondition of "Entry through a raw wrapper" orders that
  window. The `Refused` outcome carries the kind, so the C++ adapter reads
  no wrapper after a refusal. The C adapter reads no wrapper either, and
  leaves `*out` unchanged.
- C++ `Table::get` returns a null `own<Ref>` on both outcomes.

A single-value read can fail after a successful admission, when the root
add or the wrapper allocation fails. The staging outcome is then
`ConversionFailed`, and the read releases any root that it added:

- `wasm_global_get` leaves `*out` unchanged, with or without a pending
  close. No complete value exists, as for a `ConversionFailed` outcome of
  `wasm_func_call`. A caller that preseeds `*out` with a sentinel can tell
  this failure from a null, a tombstone, or a guest value with no host form
  (see "Host objects and host info"). Each of these writes a `wasm_val_t` of
  the global's kind with a null reference, so the sentinel cannot tell them
  apart.
- C++ `Global::get` returns a `Val` of the global's `ValKind` with a null
  `Ref`, as on `Refused`. The C++ API cannot tell it from a null.
- `wasm_table_get` and C++ `Table::get` return null. The API cannot tell
  it from a null entry.
- The documentation of C++ `Global::get`, `wasm_table_get`, and C++
  `Table::get` states that an allocation failure looks like a null
  reference. The documentation of `wasm_global_get` states that the
  failure leaves `*out` unchanged.

The C rule of `wasm_global_get`, in order of precedence:

1. `Refused`: `*out` stays unchanged.
2. `ConversionFailed`: `*out` stays unchanged. A pending close does not
   change this.
3. A value with a pending close: `*out` gets a `wasm_val_t` of the
   global's kind with a null reference, or the numeric value.
4. A value with no pending close: `*out` gets the value.

For a reference kind, C++ `Global::get` returns a `Val` of the global's
`ValKind` with a null `Ref` in cases 1 to 3. For a numeric kind, it returns
zero in case 1 and the read value in cases 3 and 4. A numeric read adds no
root, so case 2 cannot occur.

An import alias in another store stays bound to its source store. It
converts its references through the source store, and its wrappers belong
to the source block. So it traps once the source store set `Closing`.

This is a deliberate compatibility change, which the change notes state.
An escaped guest can outlive its store. Its call to a host function of the
closed store traps, because the call wrappers belong to the closed store.
This holds also with no reference argument and a live environment.

A callback can delete its own store or another store. The close then runs
after the admitted work ends (see "The deferred close"). So it never waits
for its own call or for a VM mutex that it holds.

## 12. Components

A component unit is the tree of instances that one top-level component
instantiation owns. It holds the instance that the instantiation returns,
every nested instance in `OwnedCompInsts`, their core module instances, and
their canonical built-ins (`include/runtime/instance/component/component.h`).
The top-level instance is the unit owner. A nested instance of a store
definition is its own execution root, so its `getRoot()` returns itself
(`lib/executor/component/component_instance.cpp`). It still belongs to the
unit of the instance that owns it. In this section, "the root" means the unit
owner, never the result of `getRoot()`. The component layer lives in
`include/runtime/instance/component/`, `include/runtime/component/`, and
`lib/executor/component/`. Its owner is `VM::ComponentVM`
(`include/vm/component_vm.h`), and no C API reaches it.

S2 manages the core parts of a unit as one module node. S2 keeps the
`RefLifetime` model of the component layer. It changes that lifetime model
in three places:

- A dependency also takes an owner hold on the provider's unit owner (see
  "Dependencies between units").
- `~ComponentExecutor` aborts the tasks of each store where it started a
  task thread (see "Tasks and threads").
- A canonical built-in dispatches through the executor of the current
  entry (see "Tasks and threads").

The other changes to the component layer are in the subsections below: the
unit context, the sizing pass, the built-in link, the lock depth of an
entry, the stop state of each top-level call, the lookup holds, the
release of owners outside the VM mutex, the exact component unlink, the
abort of a teardown inside an entry, and the store and stack checks of a
built-in. `ComponentVM` becomes a producer of S1 §7 in S1 (S1 §7).

### The unit is closed to references

No core reference leaves a unit through the component layer. A funcref or
an exnref of a unit can reach only the unit's frames, the unit's containers,
and heap objects that only those reach.

- A core module of a unit resolves its imports only through the core
  instances of the same unit (`ComponentExecutor::instantiateModule`,
  `lib/executor/component/component_module.cpp`).
- A top-level component import cannot bind a core module
  (`lib/executor/component/component_import.cpp`). A nested import can
  bind a core module definition from its instance arguments, through
  `findCoreModule()`, but never a core instance. The nested instance then
  instantiates that definition as its own part. A component exports only
  core module definitions, not core instances
  (`ComponentExecutor::addExport`).
- Component values carry no heap references (S1 §8). A resource crosses as
  a handle with an integer representation.

The builder keeps these three facts as preconditions. A change to the
component layer that lets a core instance or a core reference cross units
needs a new design for the unit. The change notes say so.
A canonical built-in takes and returns only numbers on its core side, so it
is not another way out.

A C++ embedder can also reach the core parts of a unit directly. It gets
the active instance through `ComponentVM::getActiveComponent`
(`include/vm/component_vm.h`). Then it gets a core part through
`getCoreModuleInstance`, `getCoreFunction`, `getCoreTable`,
`getCoreGlobal`, and the other core getters of `ComponentInstance`. With
such a handle it can call `Executor::invoke` or pass the handle to a core
API. It can also read a reference and keep it in a host root (S1 §3).

S2 rejects one use, because the node identifies it. A unit node refuses an
import pin from any other node, with the error for a pending provider (§3).
`Executor::registerModule` refuses a core module of a unit with the same
error. So no outside module can import a part of a unit, and no outside
importer can outlive its provider.

Every other access is borrowed. This covers `Executor::invoke`, a getter,
a `*Retained` getter, and a setter. S2 does not detect a misuse,
because a raw word does not name the unit of its caller. It requires an
authority instead:

- The embedder keeps the unit owner alive while it uses such a handle, or
  any reference that it got through one. The `ComponentVM` that holds the
  unit is that authority until `cleanup`, its next instantiation, or
  `~ComponentVM`.
- A reference of the unit is a funcref or an exnref of the unit, or a
  struct, an array, or an exception that the embedder got through a direct
  access of the unit.
- The embedder releases every host root that holds a reference of the
  unit before it lets the unit owner go.
- The embedder never stores a reference of the unit into a container or an
  object outside the unit. It never passes one into a call of another
  module or unit.
- The embedder passes into the unit only null, an `i31ref`, a host
  `externref` that wraps no heap object, or a reference of the same unit.
  This covers the arguments of a direct call or launch, and a store
  through a core handle of the unit. The closed flag below skips the
  escape check on a store into an object. So an object that a root outside
  the unit reaches must never receive a reference of the unit.
- A break of the rule can leave the word of a deleted function, whose use traps
  or reads as null. It can also use a deleted body during a call, as a break of
  the embedder rule of §2 can. Under the rule, no reference from a direct access
  outlives the unit, so `UnitClosed` stays correct.

The documentation of `getActiveComponent` and of the core getters of
`ComponentInstance` states the rule.

### The closed flag

A unit's own reference can still enter a struct, an array, or an exception
payload through an ordinary GC instruction. An object has no owner, so by §2
that store sets `Escaped`. Instead, a unit node carries a `UnitClosed` flag. The
builder sets it when it creates the node and never clears it. The escape
check, the barrier of §9, and the transfer check never set `Escaped` on a
`UnitClosed` node. So every delete of a unit stays a delete at once.

The rule is safe for these reasons:

- By the preconditions above, only the unit's frames, its containers, and
  other such objects reach an object that holds a reference of the unit. No
  root outside the unit reaches it, except a host root that a direct access
  keeps under the authority rule above. The same rule lets no outside
  object into the unit.
- A host hook that sees a reference during a core call of the unit follows
  the embedder rule of §2. It keeps no reference past the call.
- A C++ embedder that reaches a core part of the unit directly follows the
  authority rule of "The unit is closed to references".
- If no module collection is active at the delete, no usable reference
  reaches the object afterward. A cycle frees it once no root reaches it.
- A false root can still reach such an object. This is a value stack slot that
  passes the candidate rule of S1 §3, such as an `i64` that equals the whole
  word of the object. A later cycle then traces the object and reads a funcref
  or a tag field of the deleted unit. The stale funcref names no slot. The slot
  query of §4, "From a funcref to a node", compares the generation and refuses a
  free, `Retiring`, or reserved slot, and a slot of another kind. After a reuse,
  the slot has another generation, because a function slot never repeats one (S1
  §2). This holds also if the reused slot is a tombstone. A stale tag field
  fails the generation compare of its node id (§1). So the marker reads no freed
  memory and marks no other module. The cost is a false retention of the object
  while the false root lasts, as S1 §3 accepts for every false root. So the fast
  delete needs no guarantee that the slots of the unit stay unused.
- If a module collection is active, the free path of §4 defers each function
  slot of the unit. A marker that traces the object later finds a readable
  `Deferred` slot and a `Dead` node, which it never condemns (§4, "From a
  funcref to a node").

### The unit as one node

- The unit has one node. Each core module and each canonical built-in of
  the unit joins that node at its creation, before its element segments
  and its start function.
- A call between two parts of the unit runs no check of §9, because the
  parts share a node.
- No store and no transfer sets `Escaped` on the unit node (see "The
  closed flag").
- The node is never pending, so it is never in a cohort (§3). It is a root
  of every module collection while the unit lives. The marker traces the
  containers of the unit's core modules as for any live module (§4).
- The node root traces no task stack. Each task stack has its own
  registration, with its operands and its pending exception record (S1 §3).
  The collector scans it while the task runs, while it parks in a canonical
  built-in, and while it unwinds after an abort. While the task runs, its
  resumer waits in a `NativeScope` with its own roots published. A task that
  parks outside every core call holds no reference ("Tasks and threads").
- The teardown aborts and joins each task thread of the unit before the core
  modules go ("Release and teardown"). So no task stack holds an object of
  the unit after the unit is deleted.
- The node holds no provider edge. A dependency between units is a
  component-layer dependency, not a core import (see "Dependencies between
  units").
- The executor passes the unit context down every nested instantiation as a
  parameter. The context holds the node, the slot pool, and the final
  teardown member. The executor never derives them from `getRoot()`. A
  nested instance that is its own execution root uses the context of its
  owner. So the batch is never split, and the node ends only after the
  whole tree of the unit owner is gone.
- A canonical built-in joins the node at its reservation, with its
  canonical `TypeId` (§10). Its node id is never zero, so it is never a
  standalone function of §2. `addCoreHostFunction` creates it with no
  module. The first synthesized instance that exports it links its module
  and type index through `ModuleInstance::importHostFunction`
  (`lib/executor/component/component_module.cpp`). A later re-export uses
  `importFunction` and changes neither. No core code can call a built-in
  before that first export, because a core module imports only through core
  instances. The link is dispatch metadata. The node and the slot do not
  depend on it.

### Release and teardown

The component layer releases a unit through `RefLifetime`
(`include/runtime/instance/reflifetime.h`). `ComponentInstance::terminate()`
drops the owner, and the last dependent or the owner deletes the root. In
S2, every top-level owner goes through `terminate()`, also after a failed
instantiation (see "Failed and partial units").

- A unit never waits for the collector, because it never escapes. Every
  delete of a root is a delete at once (§2, §3). Some deletes run later,
  but not for the collector. The zero-transition branches of "Store locks
  of a teardown" decide where each one waits. For example, a delete inside
  an entry that step 2 does not run in place waits on the list of the
  entry root. A unit that a
  temporary drop sets to zero waits on the teardown list of its thread,
  and another thread can claim it ("Store locks of a teardown"). A unit
  that the executor registry holds waits for the registry's owner hold
  ("Tasks and threads").
- A unit teardown runs no host finalizer and no guest code. Each host capture
  that it drops is inert (see "Host captures in a teardown"). So the deferral of
  §3 applies to core module deletes, not to a unit. A unit delete runs at any
  lock depth, also on a task thread. It runs in place, except as the
  zero-transition branches of "Store locks of a teardown" queue it. A task
  thread never drops the last owner of its own unit.
- The teardown runs inside `~ComponentInstance` of the root. For a
  host-created root it runs in `detach()` instead, and the destructor runs
  later ("Host-created instances"). The destructor
  body ends the tasks and threads of the unit and releases its handles and
  streams. It aborts and joins each task thread by the rules of "Tasks and
  threads". Then the members go: the canonical built-ins, the core modules,
  the lifted functions, and the nested instances.
- The teardown of each core module and each canonical built-in runs only
  steps 1 to 4 of the destruction order of §4. It does not set `Dead`,
  release edges, or publish `Done`, because its siblings still name the
  node.
- After the last part goes, the root's teardown runs steps 5 and 6 for the
  unit node: `Dead`, the keep-alive objects, and `Done`. The builder puts
  this in a member that the root destroys last, so it runs on both delete
  paths.
- A module collection that runs during the teardown follows the rule for a
  delete at once (§3, §4). It sees the node live or `Dead`, never a freed
  part.
- The teardown runs no guest code. A resource destructor runs only at
  `resource.drop` (`lib/executor/component/component_canon_resource.cpp`),
  and `releaseHandles()` discards live own handles without a destructor
  call.

### Host captures in a teardown

A unit teardown destroys callables but never calls them. The destructor of
a callable's capture is still host code. S2 sorts the drops in two kinds:

- The callables of the component layer are inert. The executor creates the
  `OnStart` and `OnResolve` callbacks of a task
  (`include/runtime/component/task.h`), the lifted functions, and the
  canonical built-ins. Their captures hold only pointers and values. An
  abstract resource import gets an empty destructor
  (`component_import.cpp`). A unit owns no host function object, because a
  function import borrows its provider's function
  (`ComponentInstance::addFunction`). It also has no stand-in function of §7,
  because validation refuses a core module import with no argument
  (`lib/validator/component_validator.cpp`).
- A host capture reaches a unit in two ways
  (`include/runtime/component/callingframe.h`). One is a `SpawnBody` that
  a host function posts through `CallingFrame::spawn`. The other is the
  predicate that a host function passes to `CallingFrame::waitUntil` or
  `waitAny`. The thread keeps the predicate until the wait ends. Both
  captures can outlive the host call. The teardown of the task drops a
  spawn body, and `Thread::clearWait` drops a predicate at a wake, a
  handoff, or an abort (`include/runtime/component/thread.h`).
- The core pre-host and post-host hooks (S1 §6) are not dropped or
  called by a teardown. A parked canonical built-in holds no hook copy,
  and an aborted resume runs no post-host hook. So the inert rule does not
  cover hook captures.

S2 requires each host capture that the component layer can drop at a teardown to
be inert. An inert destructor frees memory and touches only the host's own data.
It does not call the runtime, wait, take a lock that the runtime takes, or
release a module, a unit, or a Wasm C API object. The rule covers spawn bodies,
wait predicates, and the destructors that `addHostResourceType` takes. Today
these destructors already run inside `~ComponentInstance`, under the locks of
the caller. The plugin documentation states the rule, and the change notes say
so.

A wait predicate is also called. `Thread::isReady` calls it on the
pumping thread, between task runs. That thread holds the entry mutexes of
the store and runs at a raised lock depth, outside a `NativeScope`. So S2
requires each predicate to be short and to only read host data. It does
not call the runtime, wait, block, or take a lock that the runtime takes.
A pumping thread that is registered delays a handshake while a predicate
runs. The plugin documentation states this rule with the capture rule.

A host body can also run during a teardown. An abort resumes a host task
that waits in `CallingFrame::waitAny`, `waitUntil`, or a wait helper, and
the wait returns `ComponentAsyncAborted`
(`include/runtime/component/callingframe.h`). The rest of the body runs on
the task thread while the aborting thread holds the lock set and waits for
the join. So:

- The resumer installs its entry record in the `Thread` object before the
  resume, as at every resume ("Tasks and threads"). A teardown that runs
  outside an entry installs an abort record with the executor of the
  task. The nested-entry check treats an abort record as a set entry
  record. The task thread stays at a lock depth above zero.
- An abort sets an `Aborting` flag on the root `Thread` of the stack before
  it resumes the innermost thread. The flag covers every frame of that
  stack: the aborted task, each outer task that shares the stack, and
  their core and host frames. Only the resumer clears it, after the stack
  ends. A restore of saved core state in an outer
  frame keeps the flag. `Thread::park` reads the stack flag, not only the
  `Wake` of its own thread (`include/runtime/component/thread.h`). So no
  frame of an aborted stack parks again.
- Every check below reads the stack flag: the `CallingFrame` operations,
  the nested-entry check, the stack check of a built-in, and the
  post-host hook rule of S1 §6. A check of only the wake reason of the
  current task is not enough, because `abortTasks` resumes only the
  innermost thread.
- After the abort, each `CallingFrame` operation of a task on the stack fails at
  once with `ComponentAsyncAborted` and changes nothing. A later wait never
  parks. `spawn` drops its body as an inert capture and never runs it. A
  component entry on the thread fails with `ComponentCannotEnter`, because the
  thread has an entry record or an abort record. A canonical built-in fails its
  stack check.
- `runSpawnedTask` and the host call path end the task as aborted,
  whatever the body returns
  (`lib/executor/component/component_task.cpp`). A body that drops the
  error and returns success resolves nothing.
- The runtime enforces a refusal only at fallible entry points. These are
  each `CallingFrame` wait, `spawn`, each `ComponentExecutor` and
  `ComponentVM` entry point, each entry point that can wait for a VM mutex
  (§6), and each canonical built-in. Each fails at once, before any wait.
- The frame operations that cannot fail keep their meaning.
  `CallingFrame::getExecutor` and `getInstance` return the same objects as
  before the abort. Both stay alive until the join ends, because the
  teardown destroys members only after its joins. `isCancelled` returns
  its last value.
- A release during the unwind never waits and never deletes in place. An example
  is a destructor that drops an `OwnerPtr` that the body captured. The stack
  flag is set, so the drop follows branch (c) of "Store locks of a teardown"
  under an entry record or an abort record. The unit goes on the list of the
  resumer. The resumer drains it after the abort walk ends and it drops its
  locks. A core module release goes to the global queue, as every delete on a
  task thread does (§3).
- Every other effect is an embedder precondition, not an enforced refusal.
  S2 requires the rest of an aborted host body to be inert, as a capture
  destructor is. It frees its own data and returns. It reads runtime state
  only through `getExecutor` or `getInstance`, and changes none. It does
  not wait by other means, and does not take a lock that the runtime takes.
  The plugin documentation states this rule with the capture rule.
- So a prompt return after an abort is a contract of every component host
  function. The runtime cannot force it. A body that blocks by its own means
  after a wait failed blocks the teardown, which still holds its entry locks.
  A plugin with such a body must change: after each failed wait, the body frees
  its own data and returns. The change notes state this.

Host-created instances:

A host-created component instance, such as a plugin instance, is not a unit. No
top-level instantiation creates it, it has no core module instantiation, and it
has no node. It can still own root tasks, because `startSpawnedTasks` starts a
spawned host task in the root of its instance
(`lib/executor/component/component_task.cpp`). So a host-created root follows
the lifetime rules of this section as its own unit owner:

- It records itself as its unit owner. The executor registry, a lookup, and an
  import take their owner holds on it with `tryAddDependent()`.
- Its owner releases it with `terminate()`. `ComponentVM` keeps each plugin
  instance from `PluginComponent::create` (`include/plugin/plugin.h`) in a
  `ComponentInstance::OwnerPtr`. So a reset in `cleanup` or `~ComponentVM` is an
  owner release. A parked task keeps the root alive until the task ends or its
  executor goes.
- An embedder that owns a host-created instance and registers it with
  `registerComponent(const ComponentInstance &)` must release it with
  `terminate()` once any publication of it completed. A plain delete of a
  published root is not supported, also when no executor holds it. A stream end
  can link it to a live sibling with no hold, and only the delete protocol runs
  `detach()` under the full set. A plain delete is valid only for an instance
  that no path published. A completed publication sets a `Published` bit in
  the root. In a debug build, `~ComponentInstance` asserts that a host-created
  root with that bit has `Dead` set. A failed publication can leave a lock
  block, but it sets no bit. So in a debug build a plain delete of a
  published root aborts. A release build does not detect it. The
  documentation of `registerComponent` states this.
- Its delete is a root delete in two phases. It has no node, so the node
  steps of "Release and teardown" do not apply.
- The locked phase takes the teardown lock set and follows its stream links
  as a unit delete does ("Store locks of a teardown"). It runs the runtime
  part of the base class through a new non-virtual
  `ComponentInstance::detach()`, which runs no plugin code. Its steps keep the
  order of the root branch of `~ComponentInstance` today
  (`include/runtime/instance/component/component.h`):
  1. `unlinkAllStores()` on the root and on each nested instance.
  2. It sets `Terminating` and runs `abortTasks`.
  3. It sweeps the thread table. It resumes each parked innermost thread with
     `Aborted`, clears each thread index, and clears `Threads`.
  4. `releaseHandles()`. This releases the subtask and borrow holds, and drops
     the guest and host-table stream ends of the root and each nested instance.
     In S2 it also drops the ends on the transit list of the root. The drop of
     a host-table end drops the ends in its buffer ("One lock set for entries
     and aborts").
  5. `drainEndedTasks()`.
  6. `releaseStreams()`. Step 4 ran first, so no live end names the root as its
     holder, and the migration never picks the dying root.
  7. `releaseProviders()` on the root and on each nested instance. Then it
     releases the owner holds of the root and of each nested instance
     ("Dependencies between units").
  8. It sets `Dead` and clears the root pointer of the lock block, under the
     block mutex.
- S2 adds to these steps only what it adds to every root delete. These are the
  abort drains of "One lock set for entries and aborts" and the registry rules
  of "Tasks and threads". The destructor of an instantiated root runs the same
  steps in the same order.
- The destroy phase runs the virtual destructor, so the destructor of a
  derived plugin class and every member destructor. It runs only after the
  thread holds no teardown lock, no entry mutex, and no fallback mutex. The
  delete chains the detached root through a separate intrusive destroy link
  of `ComponentInstance`, not its unit-owner link. A cascaded provider leaves
  the `releaseProviders()` list before it joins the chain. An outermost
  delete destroys it after it drops its set. A cascade or a delete in place
  inside an entry leaves it on that chain until the outer pass or `runEntry`
  drops its locks. `~ComponentInstance` of the root and of each nested
  instance skips the work that `detach()` did,
  and only drops the root's block reference.
- So plugin code never runs under a teardown lock set, also in fallback
  mode. The allocation-free promise covers only the locked phase.
- A derived destructor follows the inert rule of a host capture ("Host
  captures in a teardown"). It frees memory and touches only host data. It
  does not call the runtime, wait, or take a lock that the runtime takes.
  The plugin documentation states this. So it can run on any thread that
  runs a delete. A core async worker that runs a unit delete at
  completion step 4 ("Direct async launches") runs the destroy chain of
  that delete too. It runs the chain after it drops its set and before
  its completion point, and hands nothing to another thread.
- The delete of a host-created root ends when its virtual destructor
  returns. On a worker this is before the count decrement of S1 §7. So
  the producer of the worker, which waits for that count, also waits for
  each derived destructor that the worker runs.
- A plugin factory can create it before the heap part exists. Its
  constructor needs no heap part and allocates no lock block. A factory
  that cannot construct its instance returns null, and `ComponentVM` logs an
  error and skips it. But the teardown table and the
  per-thread record are in the heap part (S1 §10). So every path that
  publishes a component owner hold, a store link, a registration, or an
  entry first calls `RefHeap::tryGetGlobal()` (S1 §1). With no heap part it
  fails with that error before it publishes anything. Then the first
  publication allocates the lock block of the root and installs it with a
  compare-exchange on an atomic block pointer. A loser frees its own block.
  A failed allocation fails that publication with `AllocationFailed`, also
  before it publishes anything. `registerComponent` returns either error.
  `ComponentVM` registers no plugin instance, logs the error, and deletes the
  instance at once.
- An instance that no path published has no hold, no link, no record, and
  possibly no lock block. No other thread can name it, so its delete takes no
  lock. This is true exactly when no publication completed. Its last release
  deletes it in place with no table record. Every published instance follows the
  table rules.

### Store locks of a teardown

A teardown changes state outside its own store. `releaseStreams()` moves a
stream that another store holds into the `OwnedStreamInsts` of that store.
`releaseHandles()` wakes a subtask or a stream peer in another store
(`include/runtime/instance/component/component.h`). These changes run
under the entry mutexes of the stores that they touch.

- The lock set of a teardown starts at the root of the unit owner. It is
  closed over six links of each root in the set. These are its provider
  edges (`Providers`), its owner holds (see "Dependencies between units"),
  the execution root of each instance in the ownership tree of its unit
  owner, its stream links, and the two abort links of "One lock set for
  entries and aborts". The set is taken in address order.
- The entry mutex of a root lives in a separate lock block, not in
  `ComponentInstance`. This replaces the `EntryMutex` member
  (`include/runtime/instance/component/component.h`). A block holds the
  mutex, an atomic reference count, a `Dead` flag, and a pointer to its
  root. A root that an instantiation creates allocates its block when it is
  created. A host-created root allocates it at its first publication
  ("Host-created instances"). A failure there is
  an `AllocationFailed` of that instantiation or publication, before the
  root is published. The root holds one reference.
- A lock set holds one block reference for each root in it. A pass takes the
  reference only while the root is surely alive. Four cases qualify: a temporary
  hold, a root of its own unit, a held store where the pass found the link, and
  a fresh nested root that an entry locks ("Tasks and threads"). The entry takes
  that reference when the root joins its set. The pass drops the reference only
  after it unlocks the mutex.
- `~ComponentInstance` of a root sets `Dead` and clears the root pointer under
  the block mutex, which its teardown holds. For a host-created root, `detach()`
  does this, and the destructor only drops the reference. Then the root drops
  its own reference. The last reference frees the block. So a teardown can
  destroy a root while it or an outer pass still holds the root's mutex. This
  covers a nested root, a cascaded provider, and a delete in place inside an
  entry. The later unlock uses the live block, never the freed root.
- A pass that locks a block with `Dead` set removes that root from its
  set and reads none of its fields. A dead root has no link left, because
  its teardown unlinked it under the same lock.
- The stream links of a root are the roots that each stream names, for each
  stream that an instance of the root owns or holds an end of. A stream names
  its owner root, the roots of its two end holders, and the same three roots of
  each stream that its `Peer` fields name. `stream.forward` and `future.forward`
  link ends of two different stream objects (`StreamInstance::onForward`,
  `include/runtime/instance/component/stream.h`). `unlinkPeer` then writes the
  `Peer` field and the event state of the other stream. A subtask crosses stores
  only along a provider edge. But a stream end can move to a store with no edge
  to the stream's owner. For example, a common importer lifts an end from one
  provider and lowers it into a sibling provider (`liftStream` and the lowering
  path, `lib/executor/component/component_canon_handle.cpp`). The stream links
  put that holder in the set. An end in transit names its transit root in
  place of a holder ("One lock set for entries and aborts"). So each store
  that `releaseStreams()` or `releaseHandles()` changes is in the set.
- A pass reads the links of a root only while it holds the entry mutex of
  that root. A root's `Providers`, owner holds, handle tables, and owned
  streams change only under that mutex. `Providers` and the owner holds
  only grow until the root's teardown.
- Each stream records its owner root in a new field. A write to the owner,
  a holder, or a `Peer` field of a stream, or to its event state, runs
  under the entry mutex of the stream's owner root. A write that changes
  the roots that a stream names also holds the entry mutex of each root
  that the stream names before and after the write. Two streams that a
  `Peer` field links name the same roots. The rule covers `onDrop`,
  `onForward`, `unlinkPeer`, a move of an end between handle tables, and
  the migration in `releaseStreams()`. It binds the teardown and ordinary
  entries alike.
- So a pass reads the fields of a stream only while it holds the entry
  mutex of a root that the stream names. While the pass holds that root,
  no drop, move, forward, or migration can change the roots that the
  stream names. A root that the pass finds there stays alive while the
  pass holds the lock, because the teardown of the found root must lock
  the held root before it unlinks the stream. The pass takes the
  temporary hold on the found root before it unlocks. It reads no holder
  as a hint.
- The pass starts with the root of the unit owner. It locks its set in
  address order, reads the links of each root in the set, and adds each new
  root. Then it unlocks and locks the larger set in address order. It stops
  when a round adds no root.
- A root of the unit that the pass deletes needs no hold. A store-bound
  nested instance that is its own execution root is such a root
  (`lib/executor/component/component_instance.cpp`). The delete owns it,
  and the root goes only after the pass ends. The pass never calls
  `tryAddDependent()` on that unit, because its lifetime word is already
  zero.
- For each other new root, the pass takes a temporary owner hold on the
  root's unit owner with `tryAddDependent()` before it unlocks, so the root
  stays alive while no lock covers it. A temporary hold raises a lifetime
  word that is not zero. It never revives a unit.
- A delete pass takes no temporary hold on a unit that an import or owner
  hold of the deleted unit keeps, directly or through a chain of such
  units. Only the deleted unit releases the first hold of that chain, in
  its body, so the unit stays alive between rounds. If the pass took a
  temporary hold on such a unit before it found the chain, it drops that
  hold under its locks. The chain keeps the count above zero, so that drop
  never reaches zero. So the release in the body can set the count of such
  a unit to zero, and its delete runs as a cascade under the outer lock set
  (see below).
- The teardown drops the temporary holds after it drops its locks. A drop
  that sets a count to zero never deletes in place. A cascaded delete is
  the one exception (see below). It links the record of
  that unit as `Queued` and puts the unit on the teardown list of the
  thread, through the intrusive link that the deferred list of an entry
  uses. A thread with a `Running` record claims and runs from this list
  only units with a lower address than that record. After its record
  leaves the table, it claims and runs the rest, lowest address first. It
  drains the list only while it is not `Finalizing` and its long-lock
  count is zero, as branch (d) states. A
  claim removes the unit from its list (see below). So a last drop never
  starts a
  nested teardown that waits for the outer delete, on a yield or at the
  end of a pass.
- A hold fails only on a unit whose count is already zero. A provider
  edge or an owner hold keeps its target above zero. A stream link or an
  abort link does not. An abort link runs from a provider to the callers
  of its tasks and to the stores that share a stack with them. That is
  against the direction of the import hold (`abortTasks`,
  `include/runtime/instance/component/component.h`). So a pass can still
  find a unit at zero, for example a unit that a stream links to a live
  provider. An importer with a parked lifted call does not reach zero,
  because the registry hold on its root stack keeps it above zero ("Tasks
  and threads"). Two neighbors can
  also both reach zero before either one locks its set, for example after
  an importer forwards a stream end between two sibling providers and
  goes. The rules below apply to each failed hold, whatever link found
  it.
- A unit at zero that a pass finds stays allocated while the pass holds
  the store where it found the link. The teardown of that unit locks this
  store before it ends. A stream names both roots, a caller imports its
  provider, and a shared stack is an abort link in both directions.
- So each delete of a unit owner has a teardown record in a process-wide
  teardown table. The record is an intrusive member of the unit owner, so
  the table allocates nothing. A leaf mutex and a condition variable guard
  the table, and the table orders its records by the address of the unit
  owner. A record holds a state, `Queued` or `Running`, its runner thread,
  a mark count, and an attempt number. The attempt number comes from a
  process-wide 64-bit counter when the record joins the table.
- The zero transition and the link of the record are one step. For a
  unit owner, a release that can set the lifetime word to zero takes the
  table mutex first. This is a drop of the owner bit with no dependents,
  or a drop of the last dependent with no owner bit. Under the mutex, the
  release changes the word with a compare-exchange. If the word reaches
  zero, it links the record in the same section.
- A release from any other value stays lock-free, as
  `RefLifetime::releaseDependent` is today
  (`include/runtime/instance/reflifetime.h`). For a unit owner,
  `releaseOwner()` becomes a compare-exchange loop with the same split.
  So a unit at zero always has a record in the table. A pass that sees
  zero takes the table mutex and finds the record there.
- The one exception is an instance that no path published. This is true
  exactly when no publication completed. It has no
  hold, no link, and no record, so its last release deletes it in place
  with no table record ("Host-created instances").
- A thread claims a `Queued` record under the table mutex: it sets the
  state to `Running` and names itself the runner. Only the claimant runs
  the delete. The record leaves the table when the teardown ends, before
  the unit owner is freed.
- In the section of the zero transition, the dropper also decides. It
  takes the first of these branches that applies:
  - (a) A drop that a cascade covers links the record as `Running`, and
    the cascading thread runs the delete in place (see below).
  - (b) A drop inside an entry, on a stack whose `Aborting` flag is
    clear, follows the in-entry decision below. It runs the delete in
    place or puts the unit on the list of the entry root.
  - (c) A drop on a stack whose `Aborting` flag is set, under an entry
    record or an abort record, links the record as `Queued`. It puts the
    unit on the list of the resumer that runs the abort. For an entry,
    that is the list of the entry root. For an abort record, it is the
    teardown list of the resumer's thread. The resumer drains it after the
    abort walk ends and it drops its locks. So an unwind never starts a
    second walk over the stores and the abort links of the walk in
    progress.
  - (d) A drop on a `Finalizing` thread links the record as `Queued`.
    So does a drop outside an entry while the thread holds a runtime long
    lock: a VM mutex, core or component, the exclusive token, or the host
    reader window. The long-lock count of the per-thread record (S1 §10)
    shows this. A worker's raise of its lock depth for its whole run does
    not count. A host code lock is outside the runtime's view, so a drop
    under one is an embedder restriction (S1 §11). Each puts
    the unit on the teardown list of its own thread. The thread drains it
    at its next point that holds no lock and is not `Finalizing`. That is its
    deferred-delete drain at a public boundary (§3), or completion step 4
    of S1 §7 on a core async worker (§6). So a host callback that holds a
    core VM mutex or another long lock never claims or waits. The delete
    of a failed new root under a `ComponentVM` mutex is the one exception
    ("Owner releases and the VM mutex").
  - (e) Any other drop claims its own record and runs it after the
    section. If the thread has a lower `Running` record, the drop links
    the record as `Queued` and puts the unit on its thread list instead.
- So under (e) a dropper outside any pass, which includes a core async
  worker, always claims and runs its own record, and `terminate()`
  returns after the delete ends. After the section, a dropper reads the
  record only through a later claim under the table mutex. So a pass
  that wins never frees a record that the dropper still reads.
- A component unit never goes to the global finalization queue of §6.
- The deferred list of an entry and the teardown list of a thread use
  one intrusive link in the unit owner. The link is doubly linked, and a
  unit is on at most one list. The table mutex guards every list link and
  list head. A claim removes the unit from its list in the same section.
  A drain takes the lowest unit and claims it in one section.
- So no list links a claimed unit, and a foreign claimant can free the
  unit while the original list stays valid. The head of an entry list
  lives in the entry root. The head of a thread list lives in the
  per-thread record. Each owner drains its list before its head goes.
- A waiter copies the address and the attempt number of a record under
  the table mutex. Its predicate is that no record in the table has that
  attempt number. It never reads the record after the record leaves the
  table. So a later unit at the same address never holds the waiter. A
  mark goes through the live record, because the marker holds the store
  where it found the unit, and so the unit is not freed.
- If a hold fails on a unit with a lower address, the pass yields. It
  unlocks and drops its temporary holds by the rule below. If the lower
  record is `Queued`, the thread claims it and runs that delete itself,
  while its own record stays `Running`. Otherwise it waits in a
  `NativeScope` until the lower attempt leaves the table. Then it starts
  again.
- If a hold fails on a unit with a higher address, the pass marks that
  unit's record as behind its own delete. It raises the mark count of
  that record and notes the mark next to the root in its root list. It
  then adds the root with no hold and goes on. A delete checks its record
  after it locks its full set and before its destructor body runs. If its
  mark count is above zero, it unlocks, drops its temporary holds, and
  waits in a `NativeScope` until the count is zero. Then it starts again.
  A delete that yields frees nothing.
- A marker lowers the count of each record that it marked, under the
  table mutex, and notifies the condition variable. It does this when it
  yields or starts again, and when its own record leaves the table. It
  keeps its marks across the rounds of its pass, because it uses the
  marked root with no hold. The marked unit stays allocated until its
  count is zero, because its delete waits for that.
- So a marked delete waits only for the deletes that marked it. It never
  waits for an unrelated lower attempt.
- A delete waits only for a delete with a lower address, so no wait
  cycle forms, and the lowest delete of a group never waits. A thread
  runs a delete only if its address is lower than every `Running` record
  of that thread, so a run never waits for its own thread. A cascaded
  delete is exempt, because it takes no lock and no wait. No lifetime
  word goes up from zero.
- The proof also covers inherited locks. A teardown wait holds no entry
  mutex and no fallback mutex. It can hold a `ComponentVM` unique mutex
  only in a unique section of a top-level instantiation or a named
  registration. The places are the pre-body pass of its `runEntry`, a
  delete that this pass claims, and the delete of a failed new root
  ("Owner releases and the VM mutex"). It waits only
  for an attempt that its own pass found at zero, or for an attempt that
  marked it. That attempt takes entry mutexes, the fallback mutex, and
  the table mutex, but never a VM mutex. An entry that holds an entry
  mutex and waits for that `ComponentVM` mutex is not supported, as
  "Owner releases and the VM mutex" states. So no wait cycle forms
  through an inherited lock.
- A pass that belongs to no delete, the pass of the registry teardown or
  of `runEntry`, has no record in the table. If a hold fails in it, the
  pass yields. It unlocks and drops its temporary holds. It claims and
  runs the found delete if its record is `Queued`. Otherwise it waits in
  a `NativeScope` until that attempt leaves the table. Then it starts
  again.
  Such a pass never marks a delete. A delete never waits for it, so no
  wait cycle forms. The pass of a top-level instantiation or a named
  registration runs under the unique `ComponentVM` mutex. It can wait for
  or claim a foreign delete there, before the body starts. The proof above
  covers this, because the attempt it waits for or runs never takes a VM
  mutex.
- An outermost delete outside an entry takes the lock set in a
  `NativeScope`, with no short lock held, before the destructor body runs.
  This covers an owner release through `terminate()`, a failed top-level
  instantiation after `runEntry` returns, and the units that
  `~ComponentVM` releases.
- A delete that another teardown cascades, through `releaseProviders()` or
  an owner hold, runs in place under the outer lock set. It takes no lock
  and no wait, so it is exempt from the queue rule and from the address
  rule. Its own set is a subset of the outer set.
- The bypass needs one condition: the cascading thread holds the full
  lock set of the cascaded unit. The set of a teardown pass always
  contains it, because the closure follows provider edges, owner holds,
  and the ownership tree. In any other case, the drop follows the
  ordinary rule above.
- The last drop of a cascade links the record as `Running` in the
  section of the zero transition. The cascading thread is the runner.
  So no pass sees the unit at zero before its record is `Running`, and no
  other thread can claim it.
- No other pass can find the unit during the cascade. Every root that
  links to it is in the held set, because each link names both of its
  roots. The record is never in the table before that step, because only
  the zero transition links it. A debug assert checks this.
- A delete inside an entry can run on the entry thread or on a task thread
  that the entry resumes. The dropper decides between in place and the list
  in two steps, and it publishes the record only after both.
- Step 1 runs before the release, under the entry locks only. The dropper
  walks the closure of the unit from its held roots. It reads the links only
  of roots in `LockedStores`, takes no new lock, reads no teardown record,
  and allocates nothing. It uses a scratch list that `runEntry` reserves
  before the body, with one slot for each root that `LockedStores` can hold.
  The entry runs one thread at a time, so one decision uses the list at a
  time. The result is conclusive when every root of the closure is in
  `LockedStores`. Any other result is inconclusive.
- Step 2 is the section of the zero transition, under the table mutex. If
  the word reaches zero after a conclusive step 1, the dropper reads the
  record of each other unit owner in the scratch list. These units stay
  allocated, because the entry holds their stores. If none of them has a
  record in the table, the dropper links its own record as `Running`. It
  names itself the runner and runs the delete in place after the section.
  Otherwise, or after an inconclusive step 1, it links the record as
  `Queued` and puts the unit owner on the list of the entry root.
- The entry holds a temporary hold on each foreign unit of `LockedStores`,
  and a call, lookup, or registry hold keeps the unit of the entry root.
  So a drop in the body reaches zero only for a unit that none of these
  holds covers. Such a unit has no root in `LockedStores`, so its step 1
  is inconclusive. A conclusive step 1 needs a topology that the current
  runtime does not build. The in-place run is a defensive path, and its
  test drives the zero transition of the table directly.
- So a dropper never publishes a claimable record while it still decides,
  and no thread claims a delete in place. The list uses an intrusive link
  in the unit owner, so it allocates nothing. Another thread can claim a
  listed unit. `runEntry` claims and runs the listed units after it drops
  its locks, lowest address first, as outermost deletes.
- The drain of the entry list follows branch (d). After `runEntry` drops
  its locks, its thread can be `Finalizing` or can still hold a runtime
  long lock. An example is an entry in a host callback under a core VM
  mutex, or the entry of a top-level instantiation under the
  `ComponentVM` unique mutex. Then `runEntry` claims no listed unit. Under
  the table mutex, it moves each listed unit to the teardown list of its
  thread. The thread drains that list as branch (d) states. So the drain
  of an entry never waits for an entry mutex under an inherited long
  lock.
- A delete in place takes no new lock and no wait. Its whole set is held,
  and step 2 found no unit at zero in it. A unit that reaches zero later
  must lock a store that the entry holds before its teardown changes any
  state. So two linked units on the list of one entry never wait for each
  other on that thread. If the higher one runs first, it claims the lower
  `Queued` record and runs it.
- The table, the records, and the lists are intrusive, so a join, a claim,
  a mark, and a wait allocate nothing. Only the root list and the hold
  list of a pass grow. A pass grows them only between two rounds, while
  it holds no lock. Before the body, `runEntry` also reserves space in
  `EntryStores` and `LockedStores` for fresh nested roots, and the scratch
  list of the in-entry decision. If a fresh
  nested root does not fit, its instantiation fails with
  `AllocationFailed` before it takes its entry mutex.
- If `runEntry` cannot grow its lists, it drops its locks and holds and
  returns `AllocationFailed` before the body runs. The entry changed no
  state.
- A delete cannot fail, because `terminate()` and `~ComponentInstance`
  are `noexcept`. If the pass of a delete or of the registry teardown
  cannot grow its lists, it drops its locks and holds and starts again in
  fallback mode. A process-wide fallback mutex serializes these passes. A
  thread takes it with no entry mutex held. In fallback mode, the pass
  keeps its set in three intrusive fields of the lock block of each root.
  These are a link, a state, and a unit pointer. Only the holder of the
  fallback mutex uses them. The state has a hold kind, which is clear,
  held, or marked, and a locked bit. The unit pointer names the unit owner
  of the hold or the mark, so a release never reads the root. So the pass
  allocates nothing. Its record
  stays in the table until its teardown ends.
- The fallback state lives in the blocks, not in the roots. The
  destructor body can destroy a root before the pass clears its state.
  Examples are a nested root of `OwnedCompInsts` and a root of a cascaded
  unit. The pass holds a block reference for each root in its set, so each
  block outlives its root until the pass ends. A held or marked root of
  another unit stays alive, because its unit count is above zero or its
  delete waits for the mark. A root of the pass's own unit, a root of a
  cascaded unit, and a detached host root can become `Dead` while the pass
  holds their blocks. The cleanup reads only the blocks, so a `Dead` block
  is safe in any state.
- A fallback pass keeps the fallback mutex from its start until its
  cleanup walk ends after the destructor body. It keeps the mutex also
  between the rounds of its pass, while it holds no entry mutex. It takes
  entry mutexes under it, which keeps the lock order of S1 §11.
- Between two rounds, the pass unlocks each block that has the locked
  bit and clears that bit. It keeps the link, the hold kind, and the unit
  pointer, because the next round uses them.
- Before a fallback pass releases the mutex, it runs one cleanup walk
  over its chain. For each block, in chain order, it does these steps:
  1. It reads the link to the next block.
  2. It copies the state and the unit pointer. Then it clears the link,
     the state, and the unit pointer of the block.
  3. If the locked bit was set, it unlocks the entry mutex of the block.
  4. It lowers the mark under the table mutex, or it drops the temporary
     hold. A drop to zero puts the unit on the teardown list of the
     thread, as above, and runs no delete.
  5. It drops its reference to the block. This can free a `Dead` block.
- So the walk reaches each block through a link that it read before it
  changed or released that block. It unlocks each locked block once, and
  it releases a hold or a mark only after it unlocks that block. It reads
  no field of a root, so a `Dead` block is safe in any state. A block that
  the pass added in the current round and did not lock yet has a clear
  locked bit, so a partly acquired set needs no other step.
- The walk takes only the table mutex, which is a leaf, and it never
  waits. After the walk, the pass releases the fallback mutex. Only then
  does it release its adopted list and drain its thread list by the rule
  above. So no claimed delete and no other pass starts under the fallback
  mutex, and no other fallback pass sees its state.
- To yield, or to wait as a marked delete, the pass runs the same walk
  and releases the mutex. Then it waits or claims the lower delete, and
  it starts again in fallback mode.
- A delete in place inside an entry never starts fallback mode, because
  it cannot drop the locks of the entry. It grows no list, because step 1
  uses the reserved scratch list and step 2 reads only records. A step 1
  that does not fit the scratch list is inconclusive, so the unit goes on
  the list of the entry root.
- The destructor body allocates nothing either, so a delete ends under
  any number of allocation failures. Today the body allocates in three
  functions that `noexcept` code reaches
  (`include/runtime/instance/component/component.h`). `abortTasks` builds
  a task set, thread vectors, and a store set. `releaseProviders` builds a
  vector of deletes. `releaseStreams` grows the stream list of the new
  owner.
- The port replaces each of these with intrusive fields. `Task` gets an
  abort link and an abort flag, which form the abort set. `abortTasks`
  reads the threads of a task in place, checks the implicit thread
  inline, and scans the set again until a scan adds nothing. The root of
  a `ComponentInstance` gets a link for the stores that lost a thread.
  `releaseProviders` links each provider to delete through the
  intrusive link of its unit owner. Each stream gets an owned link, so the
  owned streams of a store are an intrusive list, and a migration relinks
  the stream.
- Slot recycling allocates nothing either. Today `removeSlot` and
  `removeHostStreamHandle` push the freed index on `FreeSlots` or
  `FreeHostStreamHandles`, and the push can grow the vector inside `noexcept`
  code. An aborted host copy reaches this push through `copyHostBuffer` and
  `dropStreamHandle`. A failed step reaches `removeSlot`. In S2 each add path
  reserves room in its free list for every slot of its table before it publishes
  the new slot. A free list never holds more indexes than its table has slots,
  so a remove never grows it.
- In S2 `addSlot` and `addHostStreamHandle` return `Expect<uint32_t>`. A failed
  table growth or a failed reserve returns `AllocationFailed` before the add
  changes the table or the holder. Each caller passes the error on.
- In S2 `addStreamHandle` also returns `Expect<uint32_t>`. It calls `addSlot`
  first and writes the holder only after that succeeds. Today it writes the
  holder before `addSlot`, and `addSlot` can grow the table inside `noexcept`
  code (`include/runtime/instance/component/component.h`).
- A failed add of a moved end is an ordinary error of its step. Both branches
  of `lowerStream`, `lowerHostValue`, and the collect of a host read pass
  `AllocationFailed` on. Before the add runs, the end is already on the transit
  list after the mark of the step. The step lifted it, or it took the end out of
  a table or a buffer. So the rollback drops the end with `onDrop`, as for a
  later error, and removes the handles that the step installed before it. No
  end is left with no holder and no transit list.
- A new stream gets two handles, one after the other, in `runCanonStreamNew`
  (`lib/executor/component/component_canon_async.cpp`) and `newHostStream`
  (`lib/executor/component/component_host.cpp`). If the second add or its room
  check fails, the call removes the first handle and drops both ends with
  `onDrop`. No code saw either handle, so no waiter gets an event. In S2
  `newHostStream` returns `Expect<std::pair<uint32_t, uint32_t>>`.
- One walk at a time uses each such field. A walk holds the entry mutex
  of the store that owns the task, the stream, or the root. No walk nests
  in another on one thread. A drop during an unwind queues its delete,
  and `releaseProviders` runs its cascaded deletes after the abort walk
  of the outer delete ends.

### One lock set for entries and aborts

Each entry, each abort, and each join takes its lock set by one rule. A
direct entry on one side of a stream can reach the other side. An abort
follows callers out of the stores of its entry. So the roots of
`getStoreRoots()` are not enough.

- Every lock set also closes over two abort links of each root in the
  set. The first is the stores of the tasks that `abortTasks` reaches
  from the root. These are the callers of its tasks and the tasks that
  share a stack with them. The second is the provider roots of those stores,
  because the last loop of `abortTasks` cancels callees in them
  (`include/runtime/instance/component/component.h`).
- `runEntry` takes its set by the pass above before it runs the body. The
  pass starts at the entry root, and for an instantiation also at the
  providers of the binding table. It follows provider edges, the stream
  links, and the abort links. It does not follow owner holds or the
  ownership tree, because an entry defers each delete outside its set.
  The set becomes the new `LockedStores` list of the entry.
- An entry keeps two lists. `LockedStores` is its lock set. `EntryStores`
  is the set of stores that it runs: `getStoreRoots()` of the entry root,
  as today, plus each fresh nested root. `EntryStores` is a subset of
  `LockedStores`.
- Only a store of `EntryStores` gets the `EntryRoot` of the entry, gives the
  pump its poll set and its ready threads, has its trap read, and is drained
  after the body. A built-in checks its store against `EntryStores`. A store
  that is only in `LockedStores` is a neighbor. The entry locks it so that a
  stream operation or an abort can write its state. It never runs a task of the
  neighbor. It reads the trap of a neighbor only to skip a stack with a frame of
  it (below). After the body, it drains a neighbor only if an abort of the entry
  ended a thread of that neighbor (see below).
- So a ready task or a closed stream of a neighbor stays in place. An
  ended task of a neighbor also stays, unless an abort of the entry ended
  it. The next entry that runs that store handles it, as today.
- An entry adds roots to its set only before the body starts. The one exception
  is a fresh nested execution root, which joins inside the body ("Tasks and
  threads"). No other thread can name it yet. Before the body, for a new root,
  the entry takes a temporary owner hold, unlocks, and locks the larger set in
  address order, as the pass does. The entry changed no state before the body,
  so a restart is safe. It drops the temporary holds after it drops its locks.
- A link forms or changes only under the entry mutexes of every store
  that it joins, in an entry or a teardown. This covers a provider edge, a
  caller edge, a shared stack, and a stream end that moves, drops, or
  forwards. So a set that a pass reads under its locks stays closed until
  its locks drop. The body and its abort reach no store outside the set.
- So an ordinary stream operation runs under the entry mutexes of the
  stream owner and of both end holders. `startStreamCopy` reads both
  buffers and writes into the guest memory of the peer. `onDrop` and
  `onForward` change the peer
  (`lib/executor/component/component_canon_async.cpp`,
  `include/runtime/instance/component/stream.h`). Two direct entries on
  opposite sides of a stream run one after the other.
- An end leaves a handle table in `liftStream`
  (`lib/executor/component/component_canon_handle.cpp`). Today
  `removeStreamHandle` clears its holder, and the end has no holder until
  `lowerStream` writes the new one. Today `releaseStreams()` drops such an end
  at the owner's teardown (`include/runtime/instance/component/component.h`).
- In S2 an end never has a null holder. `liftStream` sets the holder of the end
  to its transit root and sets a new `InTransit` flag of that role. The transit
  root is the root of the store whose activation receives the value. This is the
  callee root for an argument and the caller root for a result. For a value that
  a host function receives, it is the root of the host task. For an end that
  leaves a host table, it is that host root (see below).
- This holder write follows the stream write rule above. The stream links of the
  lifting root put the transit root and the owner root in the set of the entry.
  So the entry holds all three roots.
- Each root keeps an intrusive list of the ends for which it is the transit
  root, through a new link per role in `StreamInstance`. The stream links of a
  root include each stream on that list. So a pass that starts at the transit
  root finds the owner and the peer of each end in transit.
- `lowerStream` puts the end in the table of the receiving instance and writes
  the new holder. The end stays on the transit list until its step ends
  (below). `lowerStream` holds the locks of the transit root, the receiving
  root, and the owner root. Between two guests, the lift and the lower run in
  one `onStart` or `onResolve` call of a task, inside one entry. So such an end
  is in transit only inside that entry.
- A host body never holds a raw end. Before the body runs, `runHostTask`
  (`lib/executor/component/component_task.cpp`) calls `lowerHostValue`
  (`lib/executor/component/component_host.cpp`) on each argument. In S2
  `lowerHostValue` puts the end in the host table of that root with
  `addHostStreamHandle`. The host argument step then ends and takes the end off
  the transit list (below). So the host root is an ordinary holder, also while
  the host task waits or parks. A host read of stream values and the results of
  an embedder call enter the host table in the same way.
- `liftHostValue` runs after the body, inside the same entry. In S2
  `removeHostStreamHandle` writes no null holder. It keeps the host root as the
  holder, sets `InTransit`, and links the end on the transit list of the host
  root. So for an end that leaves a host table, the transit root is that host
  root. The `onResolve` call of `onReturn` then lowers the end into the caller
  under the same entry.
- The host-table branch of `lowerStream` moves the end of an embedder value
  from the host table into the receiving table. The end goes on the transit
  list of the host root for the rest of its step, as below. `dropStreamHandle`
  removes a host handle and drops its end with `onDrop` in one step, or it
  refuses a busy end and changes nothing (below). So outside a step, no live
  end is in a table and on a transit list at once, or in neither.
- A conversion step owns each end that it moves. A step is one `onStart` or
  `onResolve` call of a guest task, or one stream copy. The host argument step,
  the host result step, the lift of a host write, and the collect of a host read
  are also steps. The host argument step is the `onStart` call of a host task
  and the `lowerHostValue` calls of `runHostTask` on its arguments. The host
  result step is the `liftHostValue` calls on the results and the `onReturn`
  call that lowers them. So each step contains the producer and the consumer of
  its intermediate values. The step is the only owner that rolls them back.
- Before a step moves an end, it records the last end on the transit list of
  its transit root. Each end that the step lifts, or takes out of a table or a
  buffer, goes on that list after the mark. The end stays there until the step
  ends, also after a lower gives it a new holder and a new handle.
- The transit link of an end also records its transit root, so the unlink
  needs no holder. A second record names the place that the step put the end
  in. It is a guest handle, a host handle, or a slot of a host buffer. For a
  handle it keeps the receiving instance and the index, and for a slot it keeps
  the carrying end and the slot number. The code that puts the end there
  writes the record in the same section. A nested instance has its own guest
  table, so the record names that instance, not its root.
- The rollback removes exactly the handle or the slot value that the record
  names. Both records clear when the step unlinks the end. A slot of a later
  buffer list keeps no record. The collect of a host read starts a new step, so
  an end from an earlier copy then gets new records.
- At a successful end, the step unlinks each end after its mark and clears
  `InTransit`. An end that the step put in a buffer goes on the buffer list of
  that buffer (below). An end that the step put in no table and no buffer has
  no owner, so the step drops it with `onDrop`. An example is a result of a host
  task that `onReturn` does not lower because the task already resolved.
- If a step fails, it walks the ends after its mark in reverse order. It removes
  the handle that the step gave an end, if any, and drops the end with `onDrop`.
  So a handle that a failed lower installed never stays in a receiving table.
  The step does not restore a buffer slot. An example is a composite value whose
  second field fails after its first end was lifted or lowered. The step does
  this under the locks of its entry, so the peer sees the drop at once. A shared
  provider that survives the failed call keeps no such end.
- A failed step can leave a partial range in guest memory. An example is the
  index of an end whose handle the rollback removed. The runtime does not
  restore that range, and its bytes are unspecified, as after a trap today.
  An index in it names at most a slot of the table of the receiving store. So
  the range gives that store no end of another store, as a stale index of its
  own does today. A call through a direct core handle sees the same bytes,
  and the runtime does not fence it. The rules below decide which code of the
  receiving store can still run:
  - A failed call step returns its error to the caller, which traps as today.
    For an argument, the core function of the callee never starts. The task of
    the callee runs the lower, so `setTrap` also latches the error on the
    callee store, as today. `runEntry` then poisons that store, so no later
    activation reads the range. Only `Terminated` leaves the callee store
    usable. Then no callee code got a pointer to the range, and a later
    activation that gets it from `realloc` reads unspecified bytes. For a
    result, the caller is the receiving activation.
  - `moveElements` loads every value before it stores any, so a load failure
    writes nothing. If a store into a guest destination buffer fails, the copy
    step sets `Poisoned` on the root of the store of that buffer at once. A
    live read of that store owns the buffer, so the step ends the store. The
    step holds the locks of its entry, which cover that store. It sets the bit
    for every error, also `Terminated` from a stop and `ComponentAsyncAborted`.
    It sets the bit whatever trap the store latched before. No trap reset
    clears the bit.
  - The step also latches a trap on that store in every case. If no trap is
    latched, it latches the error, or `ComponentTrap` for
    `ComponentAsyncAborted`, which `setTrap` ignores. An earlier trap stays.
    So a poisoned store always has a latched trap until `runEntry` aborts its
    tasks, and the scheduler tests only the trap.
  - In S2 `runEntry` aborts each trapped store of `EntryStores` after the body,
    as today. It also does this before the body, for a store that was a
    neighbor of an earlier entry, and then it runs no body. The abort resumes
    its threads with `Aborted`, and no trap check applies to such a resume.
  - In S2 `pump` reads the traps of all stores of `EntryStores`, not only of
    its own roots. So a trap also ends a pump that runs for a callee of the
    trapped store. The check runs before each poll, so no poll waits for a
    thread of a trapped store. The drain loop of `runEntry` repeats the same
    check before each thread.
  - `resumeThread` is the one place that resumes a thread with `Normal`. In S2
    it first checks each store with a frame on the stack of the thread. If one
    has a latched trap, it returns before it changes any state. This covers the
    target of an `onResume` handoff and the first thread of `pump`. The abort of
    the trapped store unwinds that stack.
  - A trapped store can be a neighbor, whose trap does not end the pump. So
    `findReadyThread` and `pollWaiting` skip a thread that `resumeThread`
    refuses. The pump neither polls for such a thread nor picks it again.
  - If the stack of `runImplicitTask` did not end, the call latches the error
    of `pump` on its store with `setTrap`. Then it aborts each trapped store of
    `EntryStores`. So its own store is always in the abort, and the stack
    unwinds before the call returns and its body goes. A debug assert checks
    that the stack ended.
  - The existing checks of `isPoisoned` in
    `invoke` and `runCanonLower` refuse each later call with
    `ComponentCannotEnter`. So the store never runs again or reuses the index,
    also with no live activation at its next entry.
- A failed copy also retires both buffers. After the rollback, the step calls
  a new `onCopyFailed(Role, Other)` on the stream of the end that started the
  copy. `Other` is the peer stream that `onCopy` returned, and the reciprocal
  end is the end of the peer role on `Other`. After `onForward`, `Other` can be
  a different object from the stream itself. These two ends are the transfer
  pair.
  - `onCopyFailed` first gives each end of the pair with no event a new event
    with progress zero. An end with an event keeps it, with its progress.
    `onCollect` reads the peer link, so after the unlink both ends collect
    `Dropped` with that progress. Then it calls `unlinkPeer(Role)` once. So it
    unlinks only the transfer pair. A debug assert checks that the end still
    links to `Other`.
  - `onCopyFailed` does not touch the other role of either stream object.
    `onCreatorGone` walks both roles of one object, so the copy does not use
    it. The copy calls no `onMove`, so no progress changes.
  - If a read or a write started the copy, its end collects its own event with
    `onCollect` before it returns the error. So that end is done, not busy. A
    guest caller traps as today. A host caller gets the error from
    `copyHostBuffer`. If a forward restarted the copy, the forwarder gets the
    error. Then neither end collects there, because both holders wait.
  - A pending peer collects `Dropped` on its next turn, and its end is done. So
    no later copy reads either buffer, and no copy reaches a consumed slot.
  - An earlier copy can already have filled a part of the buffer of a pending
    peer. The event that it left counts exactly those elements. They stay
    valid, so a guest reader finds them in its memory. A host `readStream`
    gives them out with `Dropped` and puts their ends in the host table. The
    failed copy retires only the rest of the buffer.
  - A host writer drops the ends left in its buffer when `writeHostBuffer`
    returns, also on an error. An empty slot names no end, so no end is dropped
    twice.
- So the transit list is empty outside a step. A debug assert checks this at the
  end of each step, after its commit or its rollback.
- Between steps, a host buffer can own stream ends. `writeStream` puts the ends
  of its values in the `HostVals` of the writer buffer. A copy into a host
  reader puts ends in the `HostVals` of the reader buffer (`moveElements` in
  `lib/executor/component/component_canon_async.cpp`). Each slot of `HostVals`
  owns the end that it names. The stream end that owns the buffer is the
  carrying end.
- In S2 each host buffer keeps an intrusive list of the ends that its slots
  own, through the link of the transit list. An end is on at most one list. A
  buffered end records its carrying end and sets a new `Buffered` flag. Its
  holder is the holder of the carrying end.
- The stream links of a root include the streams on the buffer list of each
  end that the root holds. So a pass that reaches the carrying end finds the
  owner and the peer of each buffered end. The carrying end is busy while its
  buffer owns ends, so its holder does not change (below). A buffered end is
  never busy, because `liftStream` refuses a busy end. So a buffered end
  carries no buffer of its own.
- A copy takes each consumed slot by move. In S2 `moveElements` moves the value
  out of the source slot and leaves an empty value. Today it copies the value,
  and the source slot still names the end. `readStream` moves each read value
  out of the reader buffer before `lowerHostValue` puts the end in the host
  table. So a partial copy leaves only the unconsumed suffix in the source
  buffer. A host-to-host copy moves the end to the buffer list of the reader
  buffer, and the end takes the holder of the reader end.
- A host buffer drops the ends that it still owns at two points. `writeStream`
  drops them when `writeHostBuffer` returns, also on `Cancelled`, on `Dropped`,
  or with an error. A write that `writeStream` refuses as busy returns before
  it fills the buffer, so it drops no end. So each write starts with an empty
  buffer. `onDrop` of the carrying end drops
  them before it unlinks the peer and clears the holder. This covers an aborted
  host read, which drops its end in `copyHostBuffer`.
- Each such drop takes the end off the buffer list, clears its slot, and calls
  `onDrop`. It runs under the lock set of the carrying stream. So the slot and
  the list never disagree, and no end is dropped twice. The carrying stream gets
  no new event and no progress from these drops.
- A forward drops a guest reader end and a guest writer end (`onForward`). A
  guest end has no host buffer, so a forward drops no buffered end.
- A host end is busy while a host copy on it waits. In S2 `writeStream` and
  `readStream` refuse a busy end with `ComponentCopyBusy`, as the check of
  `runCanonStreamCopy` does for a guest end. `liftHostValue` refuses a busy end
  with `ComponentStreamRemoveBusy`, as `liftStream` does. `writeStream` and
  `readStream` also refuse a done end, with the codes of `runCanonStreamCopy`.
  Both checks run before any lift and before any buffer change. So a refused
  write consumes no end, and the host still holds each handle that its values
  name. A write that passes the checks is a step or a copy, and each end that
  it lifted is consumed on every result. So a second host write
  on the handle of a waiting write fails before it touches the buffer. The first
  waiter keeps its own buffer and its own event.
- In S2 `dropStreamHandle` returns `Expect<void>` and refuses a busy end, as the
  guest drop does. It returns `ComponentStreamRemoveBusy` for a reader end and
  `ComponentStreamDropBusy` for a writer end, and it changes nothing. So another
  task cannot drop the end of a waiting copy, clear its event, or let a drain
  free its stream. The waiting copy keeps its end and its stream until it
  collects. The drops in `copyHostBuffer` and `drainStream` run after
  `onCollect`, so the end is not busy then. A teardown resumes the waiter with
  `Aborted` before it drops the ends of its tables ("Host-created instances").
- `spawnStreamWrite` consumes its handle only when its write was not refused.
  In S2 it returns `Expect<void>`. It refuses a busy end with
  `ComponentCopyBusy` before it spawns, so the host function gets the error. An
  end can become busy after the spawn and before the first turn of the body.
  Then `writeStream` in the body returns `ComponentCopyBusy`. The body logs the
  refusal, keeps the handle, and returns success. A done end is refused in the
  same two places. A detached writer has no
  caller, and a local refusal is not a trap. So the trampoline of
  `startSpawnedTasks` latches nothing, and `runEntry` aborts no task.
- Another task can drop an idle end before the first turn, and a new end can
  reuse its slot. So in S2 each host-table slot has a 64-bit generation that
  each remove raises. The helper captures the generation of the writer handle
  and of each handle that the value names. An unknown handle fails before the
  spawn with `ComponentUnknownHandle`. The body compares the generations at
  its first turn, before it calls `writeStream`. A mismatch is a refusal as
  above, so the body touches no end and keeps every handle. The comparison
  and the start of the write run in one turn, and a writing end is busy. So no
  task can replace the writer between them or before the drop at the end.
- The refusal runs before the write fills its buffer, so the ends that the
  value names stay in the host table. So a refused helper leaves the first
  writer, its buffer, its event, and its handle unchanged. On every other
  outcome, the body drops the handle, as today.
- `liftHostValue` also refuses a done end, as `liftStream` does. A stream end
  that collected the drop of its writer fails with
  `ComponentStreamLiftAfterDrop`. A future end that collected its value fails
  with `ComponentFutureLiftAfterSuccess`. The host-table branch of `lowerStream`
  applies the same busy check and done check to the end of an embedder value.
  The refusal runs before the end leaves the host table, so the end stays there.
  The step fails, and the host call or the host write returns that error. So a
  done end never enters a buffer or a guest table.
- A root teardown drops only the ends that the root retains. These are the ends
  in its tables and on its transit list. The drop of a host-table end also drops
  the ends in its buffer. The teardown drops them before `releaseStreams()`, so
  the migration never picks the dying root as a holder ("Host-created
  instances").
- If the owner of a carrying stream goes first, `releaseStreams()` moves the
  stream with its buffers. No holder changes, so the buffered ends stay with
  the root that holds the carrying end. `onCreatorGone` then unlinks both ends
  as today, so no value of the buffer reaches the peer. A waiting host write
  collects `Dropped` and drops its unread ends when it returns. A host read
  buffer drops its ends with the drop of its end.
- `runEntry` aborts a trapped or stopped store under its own set. The root
  destructor aborts under the set of its outermost delete, and a cascaded
  delete under the outer set. Each of these sets contains the abort links,
  as the set of the registry teardown does ("Tasks and threads").
- Every abort reaps the threads that it ended. Before it drops its locks,
  the aborting thread calls `drainEndedTasks` on each store that lost a
  thread to the abort, also on a neighbor. Today a terminating root does
  this for a store with no entry (`abortTasks`). A drained root thread
  lowers its registry count ("Tasks and threads"), so an ended stack in a
  neighbor holds no unit. A ready task or a closed stream of the neighbor
  still waits for its next entry.
- A walk reads the mutable state of a store only while it holds the entry
  mutex of that store. This state is its owned tasks, its threads, its
  wait state, and `Providers`. To find a new store, the walk reads only
  the store of a task that a locked store or a locked stack names.
- That field is a new `StoreRoot` of `Task`, set at creation and never cleared.
  It is separate from `Opts.Inst`, which `Task::onAbort` clears
  (`include/runtime/component/task.ipp`). The walk never takes the store from
  `Opts.Inst`.
- Under the lock of the store that names it, the walk follows only a task whose
  `Task::onAbort` has not run, which it reads as a set `Opts.Inst`. Its subtask
  or its stack is parked in a locked store, so the task stays alive. Its store
  stays allocated too. A delete of that store aborts the task first, and by the
  abort links that abort locks the store that names the task.
- An aborted task that a subtask handle still holds has no threads and no caller
  link. The walk skips it, because no abort or cancel reaches through it. A
  parked stack resumes only under the entry mutex of the store whose task parked
  it. So its tasks do not change while the walk holds that store.
- The walk takes the temporary owner hold on the unit owner of the new
  store before it unlocks. It reads that store in the next round, under
  its lock.
- So an entry can lock stores that it does not call. It waits for an
  unrelated entry that shares a stream or a parked call chain with it. The
  documentation of `ComponentExecutor::invoke` states this.
- An entry keeps its whole lock set until the body ends, also while the
  pump waits in `Poll::wait`. It never releases or hands off a lock inside
  the body. So a synchronous wait in an entry is supported only for
  progress that a store of `EntryStores` or the OS makes: a ready task, a
  handle, or a deadline.
- A wait for progress that only another entry can make is not supported.
  An example is a host task that waits for a neighbor to copy its end of
  a stream. The pump never polls for it. With only a predicate, the pump
  reports `ComponentAsyncDeadlock` or `ComponentCannotBlockSync` at once,
  as today. With a handle or a deadline, the entry keeps the neighbor
  locked until the handle, the deadline, or a stop ends the wait. The
  entry of the neighbor waits for its entry mutex until then.
- Two entries move data through a stream by turns. A copy that finds the
  buffer of the other end posted completes both sides at once
  (`startStreamCopy`). A task that parks on the stream event stays parked
  when its entry ends, and a later entry of its store resumes it. The
  documentation of `ComponentExecutor::invoke` states that one entry never
  waits for the progress of another.

### Function slots

Today each core function and each canonical built-in takes one heap slot at its
creation (`ModuleInstance::addFunc`, `ComponentInstance::addCoreHostFunction`).
A later core module can need slots after an earlier start function ran.

- The first step of a component instantiation reserves the function slots of the
  whole unit as one batch (S1 §1). A sizing pass walks the unit's definitions
  and changes no instance. It counts the functions of each core module
  instantiation and each canonical built-in. A synthesized inline-exports module
  re-exports existing functions and takes no slot. Each core instance and each
  component instantiation counts once per occurrence.
- The pass follows every definition that the unit instantiates, not only
  the root's copy of the AST. This includes a component definition that an
  import binds from the store (`component_import.cpp`), a definition from
  an instance argument or an outer alias, and a core module definition that
  a nested import binds from its arguments. It resolves each index as the
  real walk does.
- The pass looks up each store-bound definition once and records it in a
  binding table. The real walk takes each such binding from the table and
  does not look up the store again. So a registration change between the
  pass and the walk cannot change the count.
- The same table holds the instance and function providers that the
  pre-link pass binds, each with its lookup hold (see "Dependencies
  between units").
- A definition binding holds a share of the definition. S2 changes
  `registerDefinition` (`include/runtime/component/storemgr.h`) to take a
  `std::shared_ptr<const AST::Component::Component>`. The store holds one
  share while the name is registered. `findDefinition` returns a copy of that
  share, made under the store mutex, so a lookup and an unregister are
  ordered. The binding table keeps the share, and `addComponentDefinition`
  stores it with the definition.
- A nested instance walks a store-bound definition in place, and its type
  table points into that definition (`ComponentInstance::addType`). So the
  unit drops its share only after the nested instances that walk the
  definition are gone. An unregister or a rebind drops only the share of the
  store.
- A registered definition must not change, its validation flag included,
  from its registration until its last share drops. So the sizing pass, the
  real walk, and every later read of the unit see one definition. The
  documentation of `registerDefinition` states the rule.
- The count uses checked arithmetic. An overflow fails before any effect,
  with an error not marked as retryable.
- Only the batch can fail with the `Capacity` reason of S1 §1, and only that
  failure can be marked (§7). `ComponentVM::instantiate` handles a marked
  failure as `VM::instantiate` does.
- Each part takes its slots from the unit's pool. A later part reserves no
  slot, so a retry never runs an earlier start function twice.
- A part that needs more slots than the count found is a failure after an
  effect. It is not marked as retryable.
- The unit keeps its reservations in one pool. Unused ones return to
  `RefHeap` on success and on failure.

### Failed and partial units

A part can publish a function into a table of an earlier sibling, by an
element segment, before a later part fails.

- A failed instantiation deletes the whole unit at once, with its partial
  modules, and undoes nothing. Because the unit is closed, no table outside
  the unit holds the published function.
- An allocation failure after the first publication of a part is a partial
  failure. Examples are a guest struct or array, a `memory.grow`, and later
  parts. It is not marked as retryable (§7).

Top-level owners:

- `ComponentExecutor::instantiateComponent` and the owning overload of
  `registerComponent` (`include/executor/component/executor.h`) return a
  `ComponentInstance::OwnerPtr`. It is a `std::unique_ptr` with a deleter
  that calls `terminate()`. `ComponentVM` keeps its owners in this type.
- So a reset by an embedder is an owner release. It never deletes a unit
  that a lookup hold or the executor registry still holds. The last hold
  deletes the unit ("Tasks and threads"). For a parked task, that is when
  the task ends or when an executor that its root `Thread` records is
  destroyed.
- The executor never deletes a new unit in place. If the walk, a later
  step, or the final name registration fails
  (`lib/executor/component/component_module.cpp`), it withdraws the unit
  from its registry first. Under the registry mutex, it removes each root
  of the unit's tree and keeps their owner holds.
- Then it aborts and drains each withdrawn root, as "Teardown of the
  registry" does for one root, and releases the holds. Then the owner
  goes out of scope, and its release is the last. No other executor can
  hold a root of the new unit, because no store names the unit yet.

Fresh nested roots:

- A nested instance of a store definition is a new execution root
  (`lib/executor/component/component_instance.cpp`). It is created inside
  the entry of the unit, after `runEntry` chose its locks. Its core start
  functions can start task threads (`runImplicitTask`,
  `lib/executor/component/component_module.cpp`).
- So the nested instantiation creates the instance and does three steps before
  its first section. It adds the instance to the `OwnedCompInsts` of its parent.
  It takes one reference on the lock block of the new root and locks its entry
  mutex with `try_lock`. It adds the root to the `EntryStores` and the
  `LockedStores` of the entry and sets its `EntryRoot`. The parent adds the
  dependency after the instantiation returns, as today.
- The `try_lock` always succeeds, because no other thread can name the
  root yet. It has no store name, no dependent, and no stack. So the
  address order of `runEntry` does not apply to it. `runEntry` keeps the
  guard with its other locks and unlocks it at the end of the entry.
- After these steps, the teardown pass of the unit owner finds the root
  in the owner's tree. A `newRootThread` on it meets the precondition of
  "Tasks and threads", so a start task on the root can publish a registry
  entry.
- A failed nested instantiation leaves its partial instance in the
  parent. The failure ends the whole unit by the path above, so no nested
  root goes before its unit.

Direct async launches:

- `Executor::asyncInvoke` (`include/executor/executor.h`) can launch a
  core function of a unit through a direct core handle ("The unit is
  closed to references"). The unit node is never pending, and an async
  pin on it does not keep the unit owner. So the launch takes an owner
  hold instead.
- In step 3 of the launch order (S1 §7), the launch reads the unit owner
  from the unit context of the function's node, and takes an owner hold
  with `tryAddDependent()`. The unit context records its unit owner for
  this. A failed hold fails the launch, as for a pending module. The
  unit node takes no async pin. A launch that fails after the hold drops
  its argument roots before it releases the hold, as the worker does (S1 §7).
- The worker releases the hold in step 4 of its completion (S1 §7). So the
  queued worker, and the worker after its handle is `Done`, keep the unit. In
  step 3 the worker already dropped its argument roots, its share of the result
  bag, and the payload. So a reference argument of the same unit has no root
  left when that release deletes the unit, and no host root outlives the unit. A
  last release claims and runs the delete of the unit on the worker before its
  completion point, as an outermost delete outside an entry (branch (e)). The
  worker holds no lock, so no thread that waits for the worker blocks that
  delete.
- The launch hold covers the worker, not the results. A result of the call that
  is a funcref, an exnref, a struct, an array, or an exception is a reference of
  the unit ("The unit is closed to references"). The handle holds it, and so
  does each root that a retained getter such as `WasmEdge_AsyncGetRetained`
  returns.
- So the embedder rule covers these results. The embedder keeps the unit owner
  alive until it deletes the handle and releases each retained root. A GC root
  keeps no `UnitClosed` unit alive, and the worker can drop the last launch hold
  right after `Done`.
- For a launch whose results hold no reference, the embedder keeps the unit
  owner alive only until the launch returns.

### Dependencies between units

A unit that imports a component instance or a lifted function of another
unit calls `ComponentInstance::addDependency()`. The dependency raises the
provider's `RefLifetime` count. The importer's teardown releases it in
`releaseProviders()`.

- The provider's core modules stay in the provider's node. The importer's
  node holds no edge to it, and the marker does not trace the dependency.
- A dependency keeps the provider deleted no earlier than the importer. This
  is the rule of the component layer, and S2 keeps it.
- A function import can name a function of a nested instance, through
  `getComponentInstance()`. `addDependency` raises only that instance's
  `Life`. But its owner deletes it through a `std::unique_ptr`, whatever
  the count. So each instance records its unit owner at creation, and the
  function and instance imports also take an owner hold on the provider's
  unit owner.
- An owner hold is separate from `addDependency`. In an active entry,
  `addDependency` also sets the `EntryRoot` of the provider's root and adds
  that root to `EntryStores`, and `getStoreRoots()` follows `Providers`
  (`include/runtime/instance/component/component.h`). The unit owner of a
  nested provider can be a different root from its execution root. So an
  owner hold only raises the `Life` count of the owner with
  `addDependent()`, in a separate set on the importer. It never changes
  `Providers`, `EntryRoot`, or `EntryStores`, so an owner hold adds no
  root to the lock set of an entry.
- The importer's teardown releases its owner holds after
  `releaseProviders()`. An owner whose last count goes is then deleted as a
  cascaded delete (see "Store locks of a teardown"). So a nested provider
  loses the importer's dependency before its owner can delete it.
- `StoreManager::registerFunction` borrows its function, with no unlink
  callback. The caller keeps the unit owner of the function alive while
  the function is registered.

Lookups and binding:

- A store lookup returns a borrowed pointer after it drops the store lock
  (`StoreManager::findInstance` and `findFunction`,
  `include/runtime/component/storemgr.h`). Another `ComponentVM` that
  shares the store can unregister and release the instance in that gap.
- So S2 adds `StoreManager::acquireInstance` and `acquireFunction`. Under
  the store lock, each one finds the entry and takes a hold with a new
  `RefLifetime::tryAddDependent()`. For a function, the hold is on its
  component instance. Each one takes the owner hold on the unit owner in
  the same way.
- `tryAddDependent()` fails when the lifetime word is zero, because the
  delete of the instance already started. A failed hold reads as a missing
  name. Under the store lock an entry names a live object, because
  `~ComponentInstance` first runs `unlinkAllStores()`, and its callback
  waits for the store lock. So a hold never revives a deleted instance.
- `addDependency` adopts a hold. If the provider is already in
  `Providers`, the extra count drops, and it is never the last. A hold
  that is not adopted drops after its use. If that drop is the last, it
  deletes the instance as an outermost delete (see "Store locks of a
  teardown").
- The pre-link pass of `ComponentExecutor::instantiate`
  (`lib/executor/component/component_module.cpp`) binds each instance and
  function import of the top-level import section once. It acquires each
  one and records the provider in the binding table of "Function slots".
- The import walk (`component_import.cpp`) takes each provider from the
  table and does not look up the store again. A name that the pre-link
  pass did not find fails in the walk with `ComponentUnknownImport`, as
  today. So a rebind after the pre-link pass changes no provider, and
  `LockedStores` gains no root that `runEntry` did not lock.
- A named execute (`ComponentVM::unsafeExecute` with a component name,
  `lib/vm/component_vm.cpp`) acquires the instance and keeps the hold
  through the invoke. The worker of `asyncExecute` does the same. It
  acquires the instance when it runs, not at the launch (S1 §7).
  The public entry point drops the hold after it drops the VM mutex (see
  "Owner releases and the VM mutex").
- The rule of `registerFunction` stays. So `acquireFunction` reads the
  component instance of a function that its caller keeps alive.

### Registration

`Runtime::Component::StoreManager` (`include/runtime/component/storemgr.h`)
is separate from the core store. It holds borrowed root pointers and an
unlink callback per name. A definition is the exception: the store holds a
share of it (see "Function slots").

- A component registration does not touch the core store. It freezes
  nothing, because the core executor finalized the exports of each core
  module at its instantiation.
- S2 keeps the borrowed pointers and the callbacks of the component store.
  It adds the registration ids of §3. Each registration gets an id from a
  64-bit store counter, kept with the name entry and with the link in
  `LinkedStores`. `registerInstance` returns the id, and
  `ComponentExecutor::registerComponent` passes it to its caller.
- The component store also gets the store handle of §3. A link in `LinkedStores`
  holds the handle, not a raw `StoreManager *`. The unlink callback takes the
  handle mutex, then the store lock, and does nothing when the alive flag is
  clear. `~StoreManager` and `reset()` of the component store detach their
  entries as in §3. Only `~StoreManager` clears the flag, as in §3. A
  `reset()` keeps the handle alive, so a registration after a reset links
  the same live handle. A stale callback after a reset finds no entry with
  its id and erases nothing.
- So a callback that took its snapshot before an unregister, a reset, or the
  destruction of the store reads no freed store. A borrowed component store can
  be destroyed when no thread calls into it, as the core store can.
- The unlink callback of `registerInstance` gets the id of its link. It
  erases the name only when the entry still has that id. So a late callback
  never erases a replacement, also when the replacement registers the same
  instance under the same name.
- `unlinkAllStores()` sets a `Closing` flag of the instance under the link
  mutex, in the section that swaps out `LinkedStores`. `terminate()` and
  `~ComponentInstance` both run it. `linkStore` checks the flag under the
  link mutex. If the flag is set, `registerInstance` erases the entry that
  it inserted, under the same store lock, and returns
  `WrongInstanceAddress`. So no store publishes an instance after its owner
  release, and a re-registration of an owner-released unit fails.
- A lookup can find the entry between the swap and the callback. Its hold
  then keeps the instance alive as a dependent, as an import pin does after
  the core `Closing` (§3). After the callback erases the entry, no lookup
  finds the instance, and no new entry can appear. So the callback is the
  cut of lookup admission.
- A short link mutex in `ComponentInstance` guards `LinkedStores`.
  `linkStore` and `unlinkStore` take it inside the store lock.
  `unlinkAllStores()` swaps the map out under it, and calls the callbacks
  after it drops it. So the order is the store lock, then the link mutex.
  A callback takes the store lock with no link mutex held.
- `~ComponentInstance` runs `unlinkAllStores()` first, as today. So an
  unregistration that finds the instance under the store lock reads a
  live object, and its `unlinkStore` finds the map empty or intact.
- The lookups that take a hold are in "Dependencies between units".

A `ComponentVM` unregisters only its own registrations, as `VM` does
(§3, "Named deletion"):

- The VM keeps a record of each registration that it makes: the name, the
  id, and the instance. This covers named units in `RegCompInsts`, plugin
  instances, and an embedder instance from
  `registerComponent(const ComponentInstance &)`.
- `unregisterComponent` first finds its own record by name. It calls a new
  `StoreManager::unregisterInstance(Name, Id)`, which erases the entry under
  the store lock only when its id matches. Then the VM removes the record
  and detaches the owner, if it has one (see "Owner releases and the VM
  mutex").
- If the VM has no record for the name, it unlinks nothing and returns
  `WrongVMWorkflow`. An example is a name that another VM or a direct
  `StoreManager` call registered in a shared store. The change notes say
  so.
- `unsafeCleanup` calls `StoreRef.reset()` only when the VM owns its store
  (`Store` is non-null). With a borrowed store, it unregisters each of its
  own records by exact id, detaches its owners, and then registers its fresh
  plugin instances in the same store. Other VMs' registrations stay.

### Component calls

`ComponentExecutor::invoke` (`lib/executor/component/component_executor.cpp`)
runs the guest body under the entry mutex of each store root. The body
lowers the arguments, calls the core function, lifts the results, and calls
`post-return` (`lib/executor/component/component_task.cpp`).

- The core calls run on the core executor of the `ComponentExecutor`, as
  today. S2 adds no pin on the unit for a component call. A named execute
  keeps its lookup hold through the invoke, which is not a pin. A unit cannot be
  freed by the collector during a call, because the collector never frees
  a unit.
- A canonical built-in is a core host function in the unit's node.
  Allocation in it follows S1 like any host function.
- A component entry raises the lock depth of its thread while it holds the
  entry mutexes, as a VM entry does for the VM mutex (§6). The entry
  mutexes are long locks (S1 §11). Each `ComponentVM` entry point raises
  the depth while it holds the mutex of the `ComponentVM`.

### Owner releases and the VM mutex

`ComponentVM::cleanup` holds the VM mutex through `unsafeCleanup`
(`lib/vm/component_vm.cpp`), which releases units. In S2 the last release
of a unit takes its teardown lock set (see "Store locks of a teardown"). A
foreign entry can hold one of those entry mutexes and run host code that
calls a getter of the same `ComponentVM`. The getter waits for the VM
mutex, and the teardown waits for the entry mutex. A `NativeScope` lets
the collector go on, but it frees neither mutex. So:

- No `ComponentVM` entry point releases a unit owner while it holds the VM
  mutex. Under the mutex it only detaches. It unlinks the names from the
  store, moves the owners out of `ActiveCompInst`, `RegCompInsts`, and
  `PlugInCompInsts` into a local list, and resets its state.
- After it drops the VM mutex, the entry point calls `terminate()` on each
  owner of the list. A named execute drops its lookup hold at the same
  point.
- This covers `cleanup` and its reload of plugin instances, the
  replacement of the active instance in `instantiate`, and
  `unregisterComponent`. `~ComponentVM` releases its units after its own
  steps, and no other thread can call into a `ComponentVM` that is being
  destroyed.
- A unique section of the VM mutex releases no unit owner, with two
  exceptions below. Only a top-level instantiation or named registration
  waits for entry mutexes under it. `ComponentVM::instantiate` and each
  `registerComponent` overload that takes a path, bytes, or an AST take
  the VM mutex unique (`include/vm/component_vm.h`). They run `runEntry`
  under it.
- The exception is a failed unit of such a call. The executor withdraws
  its roots, aborts them, and releases its new owner inside the
  executor, under the VM mutex ("Top-level owners"). No getter reaches
  that unit, but its lock set can hold a shared provider.
- The second exception is the pre-body pass of such a call. It can find a
  foreign unit at zero and wait for its attempt, or claim it and run its
  delete, under the VM mutex ("Store locks of a teardown"). This drop was
  not made by the VM, and the same restriction on host functions below
  covers it.
- So a host function in a foreign entry that calls into a `ComponentVM` while
  that VM instantiates or registers a component is not supported. It is a wait
  under a lock that the other thread needs, as in S1 §7.
- An execute holds no VM mutex while it waits for entry mutexes. Under the
  shared lock, `execute` and the worker of `asyncExecute` resolve the
  target and take a call hold on its unit owner with `tryAddDependent()`.
  A named execute uses its lookup hold. Then each one drops the shared
  lock, calls `ComponentExecutor::invoke`, and drops the hold after it.
  A synchronous execute drops the hold before it returns. The worker of
  `asyncExecute` drops it in step 4 of its completion (S1 §7). If that
  drop is the last, the worker claims and runs the delete of the unit
  before its completion point (branch (e)), as the worker of a direct
  launch does ("Direct async launches").
- So an entry that holds a provider mutex can call a unique entry point of
  a `ComponentVM`. An execute of that VM can wait for the provider at the
  same time.
- A `ComponentVM` entry point that runs an entry reads the entry record of
  its thread before it takes the VM mutex. This covers `instantiate`,
  `execute`, and each `registerComponent` overload that takes a path,
  bytes, or an AST (`include/vm/component_vm.h`). If the record is set, it
  returns `ComponentCannotEnter` and takes no lock, as a nested entry
  does. So the nested call fails also while another thread holds the VM
  mutex unique and waits for a store that the current entry locks.
- Other entry points of a `ComponentVM`, such as a load or a getter, take
  the VM mutex as today. A call to one of them from an entry while that VM
  instantiates or registers on another thread stays unsupported, as
  above.
- A synchronous execute is admitted as a launch is (S1 §7), and it counts
  in the worker count of the `ComponentVM` until it returns. So `cleanup`
  waits for it outside the VM mutex before it resets the statistics, the
  store, and the plugin instances. Other unique sections run beside it, as
  a core worker runs outside the VM mutex (S1 §7, "VM cleanup and S2
  workers").

### Tasks and threads

A component task with its own stack runs on its own OS thread
(`Runtime::Component::Thread`, `include/runtime/component/thread.h`). One
side holds the stack at a time. The resumer waits in `resumeStack` while
the task runs, and the task waits in `parkStack` while the resumer runs.
The resumer holds the entry mutexes of `ComponentExecutor::runEntry` for
the task.

Lock depth on a task thread:

- A task OS thread runs at a lock depth above zero for its whole life, as
  an async worker does (§6). The handoff carries no authority, because the
  task thread never reads the depth of its resumer.
- So a task thread never claims a group, never waits for a group, and
  never deletes a core module at once. It sends every other destruction
  that can run host code to the global queue (§3).
- A function-slot reservation on a task thread follows "Pressure under a
  lock or while finalizing" (§7). So no finalizer runs on a task thread
  while its resumer holds an entry mutex.

The handoff waits:

- `resumeStack`, `parkStack`, the join in `resumeStack`, and the join in
  `~Thread` are waits of S1 §11. A registered thread enters a
  `NativeScope` with no short lock held before each one, and leaves it
  after. This covers a resumer that entered from host code, from an
  attached copy, or from another registration.
- A task parks in one of two places. Inside a canonical built-in, the task
  is in the `NativeScope` of that host call, and its roots are published
  (S1 §3). Outside every core call, the task has no registration and no
  roots.
- So a parked task never delays a handshake. Its registration and its core
  operands stay visible to the collector until it unwinds.

Abort and join:

- An abort resumes a parked task with `WakeReason::Aborted`. The task
  returns an error from its built-in and leaves the `NativeScope`. It
  unwinds its core frames as a running mutator. It unregisters when its
  outermost core call returns.
- The thread that aborts and joins waits in a `NativeScope`. A collection
  during the unwind scans the frames of the task until it unregisters.

Stop and cancel:

- Each top-level call of `ComponentVM` is an invocation of the
  `ComponentVM` producer (S1 §7). This covers `execute`, `instantiate`,
  both `asyncExecute` overloads, and the path, bytes, and AST overloads of
  `unsafeRegisterComponent` (`lib/vm/component_vm.cpp`). The path and
  bytes overloads call the AST one, which reaches the named instantiation
  through `ComponentExecutor::registerComponent`. The registration of an
  existing instance runs no entry and needs no state.
- The call creates its own stop state before it enters, with the start
  generation of the `ComponentVM`. A synchronous call keeps the state on
  its own stack, and a launch keeps it in its worker. A call creates the
  state once, before its first attempt, and the instantiation rerun of §7
  keeps it. So a stop during the recovery ends the rerun with `Terminated`
  at its first poll.
- The call passes the state to `ComponentExecutor::invoke`,
  `instantiate`, or `registerComponent`, and `runEntry` records it on the
  entry. An entry never
  records the current stop state of its thread. So a stop of the
  `ComponentVM` reaches the scheduler of a synchronous call before any
  core call starts. The state lives until the entry ends.
- An entry never nests in another entry on one thread (`runEntry` rejects
  it). A host function that calls into another `ComponentVM` starts a
  top-level call of that producer, with its own state. So no entry
  inherits the state of an unrelated producer.
- `ComponentExecutor::invokeCore` installs the recorded state as the
  current stop state of each core call that the entry runs, on any task
  thread.
- A direct call of `ComponentExecutor::invoke`, `instantiate`, or
  `registerComponent` gets no state from a caller. Then `runEntry` creates
  an entry state whose producer is the core executor of the
  `ComponentExecutor` (its `Core` member), with the start generation at
  the entry. The state lives on the entry's stack until the entry ends.
- `invokeCore` installs that state as it installs a recorded one, also on
  a task that the entry resumes. So every entry has a state, and a resumed
  task never installs none. `Executor::stop` of the core executor reaches
  each core call of the entry, as it reaches a direct core call today. An
  `atomic.wait` of such a call registers with the core executor.
- The pump never reads this created state, so the scheduler waits of a
  direct entry are not interruptible, as today. The documentation of
  `ComponentVM::getExecutor` states this.
- A task can park in a canonical built-in and resume under a later entry,
  of the same or another producer. At each resume, the resumer stores the
  stop state of its own entry in the `Thread` object
  (`Runtime::Component::Thread`) before it hands over the stack. If the
  entry belongs to another executor than the one that started the stack,
  that executor first registers the root of the stack (see "The task
  registry").
- On a task thread, the current stop state always comes from the `Thread`
  object. After a park returns and after a nested core call returns, the
  task installs the state of its `Thread` object. It never restores a saved
  pointer. So a parked task holds no share of an earlier entry's state,
  and that state retires at its invocation's completion (S1 §7).
- The producer pointer and the generation address are part of the stop
  state, so they switch with it. An `atomic.wait` registers with the
  producer of the state installed at the wait, and no wait spans a park.
- A resume outside an entry, by teardown or by a store delete, stores a
  stop state on the resumer's stack with its flag set. The resumer waits
  until the stack parks or ends, so the state outlives its use.
- So a handle cancel or `ComponentVM::stop` reaches core code on a task
  thread at its next poll. The core call returns `Terminated`, the store
  latches it as its trap, and `runEntry` aborts the tasks with no
  poisoning, as an orderly termination does today.
- A stop does not reach a task that blocks in host code, as in S1 §7.

The scheduler wait:

- When no task is ready, `ComponentExecutor::pump` blocks in
  `pollWaiting` (`lib/executor/component/component_task.cpp`). Its
  `Poll::wait` is a wait of S1 §11. A registered thread enters a
  `NativeScope` with no short lock held before it, and leaves it after.
  This covers a pump on the embedder thread and one inside a core task
  stack.
- The poll set borrows the `Thread` objects of the stores that the entry runs
  (`EntryStores`). The pumping thread holds their entry mutexes for the whole
  wait. So no other entry changes their `Waiting` lists or drains their threads.
  The teardown of each executor that a waiting root thread records needs the
  same mutex, so its hold on the store stays. The collector frees no unit.
- With a recorded stop state, a blocking poll that has a handle or a
  deadline waits at most one stop slice of 100 milliseconds, and then
  returns as for a deadline. After each poll, the pump reads the stop
  state of its entry. If it is stopped, the pump latches `Terminated` as
  the trap of the entry root. The trap check of the pump loop then takes
  the orderly abort path of `runEntry`.
- A wait that only `CallingFrame::waitUntil` or a predicate of `waitAny`
  describes awaits only progress inside the scheduler, as today. The pump
  calls the predicate between task runs and never polls for it. A
  predicate that waits for another OS thread is not supported. A host
  function uses a handle or a deadline for that.
- If no thread is ready and the poll set has no handle and no deadline,
  the pump reads the stop state first. If it is stopped, it latches
  `Terminated` as above. Otherwise it reports `ComponentAsyncDeadlock` or
  `ComponentCannotBlockSync`, as today. A deadlock never becomes a loop
  of slices.
- So a handle cancel, `ComponentVM::stop`, and the teardown of S1 §7 reach
  a pump that waits for I/O within one slice. The teardown wait for an
  admitted component worker ends the same way. A pump with no recorded
  stop state waits as today.

Async launches:

- `ComponentVM` is a producer of S1 §7 from S1 commit 3 on, with its own launch
  mutex, `Closing`, and worker count. It shares the stop generation of its core
  executor, as `VM` does, so `ComponentVM::stop` and that executor stop the same
  invocations (S1 §7, "Stop semantics").
- Both `ComponentVM::asyncExecute` overloads (`lib/vm/component_vm.cpp`)
  use the launch order of S1 §7. They resolve the target on the worker,
  under the shared lock of the `ComponentVM`, in S1 and S2. A unit takes
  no async pin, because it is never pending.
- `~ComponentVM` runs the teardown steps of S1 §7 before it releases its
  units. Its cleanup waits for the worker count as `VM::cleanup` does
  (S1 §7, "VM cleanup and S2 workers").

The executor of a task:

- A task body names the `ComponentExecutor` that started it
  (`lib/executor/component/component_task.cpp`), and its core calls run on
  that executor's core executor. A provider unit can outlive its owner
  through `RefLifetime`, with a suspended task.
- After a resume under an entry of another executor, member frames of that
  executor and of its core executor can run on the stack and park there.
- S2 requires that no task thread runs after an executor with a frame on its
  stack goes. So `~ComponentExecutor`, the owner of the registry, aborts
  every task of each store root where it started or resumed a root thread.
- `~ComponentVM` runs the teardown of S1 §7 and releases its units in its
  body. Its executor member is destroyed after the body and before its
  core executor (`include/vm/component_vm.h`). So the order stays.
- An embedder can construct a `ComponentExecutor` directly, as the
  component tests do (`test/component/ComponentRegressionTest.cpp`). Its
  destructor runs the same registry teardown. The embedder keeps the
  borrowed core `Executor` alive until that destructor returns, as the
  reference member already requires. To destroy an executor while another
  thread runs an entry of it is not supported, as today.
- A `~ComponentExecutor` inside an entry of any executor, also on a task
  thread that an entry resumed, aborts the process before any wait, as
  `~ComponentVM` does (see "Teardown of the registry").
- `~ComponentExecutor` cannot refuse, as `~Executor` cannot (§6). Its
  precondition is that it never runs on a finalizer thread or a
  `Finalizing` thread. The inline finalizer of a failed host-info set is
  such a thread. The check reads the `Finalizing` state of the per-thread
  record (S1 §10), as the entry check does. A violation logs an error and
  calls `std::abort()` in every build, before the registry teardown takes
  any lock. So a finalizer under an inherited VM mutex never reaches an
  entry mutex wait through this destructor. `~ComponentVM` has the same
  precondition and check.
- A second precondition covers inherited long locks. The destructor
  never runs while the long-lock count of the per-thread record is above
  zero and its registry holds a store root (S1 §10). An example is a core
  VM callback that holds the core VM mutex. The destructor reads the count
  and, under the registry mutex, the root set, before any other lock. A
  violation logs an error and calls `std::abort()` in every build. An
  empty registry has no teardown wait, so that destruction stays
  supported. `~ComponentVM` checks the registry of its executor member in
  its body, before its own teardown.

The task registry:

- The executor keeps a set of store roots and a `Closing` flag under its
  registry mutex, a leaf lock. The set is an intrusive list of registry
  records, one for each root. `newRootThread` inserts the store root
  before it calls `newThread`. In one section under the mutex, it does these
  steps:
  1. It checks `Closing`. If it is set, the attempt refuses with `Terminated`.
  2. It looks up the root. If it finds a record, it raises the count and is
     done.
  3. Else it allocates a record with `new (std::nothrow)`. A failed allocation
     is the `ComponentTrap` below.
  4. It takes the owner hold on the unit owner of the root with
     `tryAddDependent()` (see "Dependencies between units"), links the record,
     and raises the count.
- A store-bound nested instance can be its own root, and its owner deletes
  it through a `std::unique_ptr`, whatever its count (`OwnedCompInsts`).
  So the hold goes on the unit owner, not on the root. It never changes
  `Providers`, `EntryRoot`, or `EntryStores`.
- The caller holds the root's entry mutex, and the teardown set of the
  unit owner contains the root. So the unit owner is not yet destroyed at
  the insertion, but its delete can have started. If the hold fails,
  `newRootThread` inserts nothing and refuses as for `Closing`. It frees
  the unused record.
- `newRootThread` returns `Expect<Thread *>`. The error names the reason
  that the attempt found under the registry mutex, and no caller reads
  `Closing` again to learn it. `Terminated` is a refusal: `Closing` is set
  or the owner hold failed. Then `newRootThread` inserts nothing and starts
  no thread. `ComponentTrap` means that the insertion failed to allocate or
  that the host failed to start the thread. A thread that fails to start
  lowers the count again (see below).
- On `Terminated`, the caller latches `Terminated`, as a stop does, so the
  entry takes the orderly-abort path and the store is not poisoned. On
  `ComponentTrap`, it traps as `startSpawnedTasks` does today
  (`lib/executor/component/component_task.cpp`). So a task that an A-started
  stack spawns after the cut of A's teardown never runs, also under an entry
  of another `ComponentVM`.
- `newThread` also becomes fallible and returns `Expect<Thread *>`. Today
  it builds the `Thread` inside `push_back`
  (`include/runtime/instance/component/component.h`). The `noexcept`
  constructor grows `StackThreads` and assigns a `std::function` before
  its `try` (`include/runtime/component/thread.h`). An allocation failure
  there ends the process. A root thread also starts its OS thread before
  the vector owns it, and a failed start returns an ended `Thread`.
- The port orders the setup so that each step that can fail comes before
  the OS thread starts:
  1. `newThread` reserves one more slot in `OwnedThreads`.
  2. It allocates the `Thread` with `new (std::nothrow)`. The constructor
     sets fields only and allocates nothing.
  3. It reserves one more slot in the `StackThreads` of the root. For a
     root thread, it also builds the stack body. Each step catches
     `std::bad_alloc`.
  4. For a root thread, it creates the OS thread. A `std::system_error`
     from the host is a failed start.
  5. It moves the owner into the reserved slot of `OwnedThreads` and
     pushes the thread into the reserved slot of `StackThreads`. For a
     nested thread, this step also marks the old innermost thread
     `Blocked`, just before the push. These steps cannot fail.
- The nested constructor no longer marks its outer thread `Blocked`. So
  on a failure in steps 1 to 3 the caller stays `Running` and stays the
  innermost thread of its stack, as before the call.
- Step 3 also reserves the activation storage of the new thread. Today
  `Task::addThread` (`include/runtime/component/task.ipp`) grows the `Threads`
  of the task, and `ComponentInstance::addThread` grows the thread table. Both
  are `noexcept`. `onEnter` calls them at the first turn of the task, and
  `runCanonThreadNewIndirect` calls them after `newRootThread` returns. So both
  run after step 5, and for a root thread after the OS thread started.
- In S2 a task and an instance each keep a count of reserved activations. Step
  3 raises the count of the task and of its instance, if the task has one. It
  then reserves capacity for the current size plus the count in the `Threads`
  of the task, in the thread table, and in `FreeThreads`.
- The `Thread` owns its reservation through one flag, which step 3 sets when it
  raises the counts. `addThread`, the end of the thread, and `~Thread` each
  release it: if the flag is set, they clear it and lower both counts. So the
  delete after a failure in step 3 or step 4 returns the reservation, and
  nothing returns it twice. A debug assert in the destructors of the task and
  of the instance checks that the count is zero.
- If the thread table is empty, step 3 first pushes the null entry of index
  zero. A failed push is a failure of step 3. So the size that the reserve
  counts includes that entry, and `addThread` never pushes it.
- Step 1 also reserves capacity in the `Waiting` list of the store for the
  size of `OwnedThreads` with the new slot. A thread lives in the
  `OwnedThreads` of the root of its task's instance, and `pushWaiting` queues
  it only on that root. `Waiting` holds a thread at most once, and each drain
  removes an ended thread from `Waiting` before `OwnedThreads` drops it. So
  `pushWaiting` never allocates, in `startSpawnedTasks`, in `resumeThread`, or
  in `runCanonThreadResumeLater`.
- `addThread` releases the reservation and writes into reserved storage, so it
  never allocates. `removeThread` pushes on `FreeThreads`, which never holds
  more indexes than the thread table has slots, as for handle slots.
- A thread can end before its activation is registered. An example is a task
  that is aborted at its entry gate. The path that marks such a thread ended
  releases its reservation. An ended thread holds none, so `~Thread` never
  reads a task that the store already dropped.
- The work before `newThread` can fail too. `newTask` reserves the slot in
  `OwnedTasks`, allocates the `Task` with `new (std::nothrow)`, and returns
  `Expect<Task *>`. `newRootThread` becomes a template that takes the callable
  itself. It builds the `std::function` inside its own catch, before the
  registry insertion. Each failure is `ComponentTrap`.
- `Task::postSpawn` (`include/runtime/component/task.h`) is `noexcept` and
  grows `Spawns`. In S2 it catches a failed growth, drops the body, and sets a
  flag in the task. `startSpawnedTasks` then traps the store as for a failed
  start and starts no body. So `CallingFrame::spawn` keeps its signature.
- If a step fails, `newThread` deletes the `Thread` and returns
  `ComponentTrap`. No OS thread exists then, so the delete joins nothing
  and needs no `NativeScope`. The store never lists the thread, so
  `drainEndedTasks` never sees it.
- So a failed start is an error, not an ended thread. `newRootThread`
  lowers the registry count once for each error of `newThread`, and no
  drain lowers it again. The check for a thread that is ended at birth
  goes.
- A nested thread takes steps 1, 2, 3, and 5. Its callers, `liftCall`
  and `runImplicitTask` (`lib/executor/component/component_task.cpp`),
  return `ComponentTrap` and end their new task as aborted, as below.
- Each caller that created a task before the call disposes of it.
  `thread.new-indirect` creates no task, so it has nothing to dispose of.
  After a failed `newTask`
  there is no task either, and the caller returns or traps in the same way. A
  created task has no thread, so it ends as aborted before its first turn, and
  the store drops it at its next drain. `liftCall` and `runImplicitTask` return
  the error. `startSpawnedTasks` stops its loop and drops the spawn bodies that
  are left as inert captures. `runCanonThreadNewIndirect`
  (`lib/executor/component/component_canon_async.cpp`) returns `Terminated` on a
  refusal, so the guest call unwinds. On `ComponentTrap` it returns the index
  -1, as today.
- The registry holds no thread or task pointer. A thread ends and is
  joined in `resumeStack` or `~Thread`, and its store drops it in
  `drainEndedTasks`, as today. The owner hold keeps the unit, and so the
  root and every `Thread` object that it owns, alive while the root is in
  the set.
- Each registry entry counts the root threads of its root that this
  executor started or resumed and that the store did not drop yet.
  `newRootThread` raises the count before `newThread`, and lowers it if no
  thread starts. The caller of `newRootThread` holds the root's entry mutex
  inside an entry. So a rollback that lowers the count to zero moves the
  record to the adopted list of that entry, as below.
- Each root `Thread` records the executors that hold a count for it. The
  first is the executor that started it. The list changes only under the
  root's entry mutex.
- A resume by another executor registers too. Executor A starts a root
  thread, and its stack parks. An entry of executor B resumes that stack.
  Then member frames of B can run on the stack and park there, for example
  in `thread.suspend` or in a lowered import that waits. So before
  `resumeThread` resumes a stack whose root `Thread` does not record B, B
  registers the root of that stack in its own registry:
  1. B reserves one more slot in the executor list of the root `Thread`,
     with `std::nothrow`.
  2. B runs the registry steps of `newRootThread` for the store root of the
     stack: the `Closing` check, the record, the owner hold, and one count.
  3. B adds itself to the executor list. This step cannot fail.
- A failure of step 1 or step 2 resumes nothing and changes no state of the
  thread. It is handled as a failure of `newRootThread`: a refusal latches
  `Terminated`, and a failed allocation traps the store with `ComponentTrap`.
  A slot that step 1 reserved stays in the list storage and goes with the
  `Thread`.
- Executor A keeps its count, because frames of A stay on the stack. So the
  teardown of each executor with a frame on the stack waits for or refuses
  that stack as for its own tasks (see "Teardown of the registry"). Only a
  resume with `Normal` registers. An abort resumes with `Aborted` and takes
  no registry step, so an abort never fails.
- `drainEndedTasks` drops a root thread under an entry of any executor.
  It then lowers the count in the registry of each executor that the
  thread records, under each registry mutex in turn. The drainer holds the
  root's entry mutex, and the teardown of each such executor takes the
  same mutex before it ends. So each such executor is alive.
- `drainEndedTasks` is the only drain that drops a root thread. Today
  `drainEndedTask` (`include/runtime/instance/component/component.h`) also
  erases an ended root thread of its task, for example one that
  `thread.new-indirect` started in a nested call. In S2, if a root thread of
  the task is still in `OwnedThreads`, also an ended one, `drainEndedTask` does
  nothing. The next `drainEndedTasks` drops that task and its threads. Before
  `drainEndedTask` erases nested threads, it removes them from `Waiting`.
- A count that reaches zero unlinks the root's record from the set under
  the registry mutex. The record carries the owner hold. The drainer moves
  the record onto an intrusive adopted list through the same link, so the
  transfer allocates nothing. The list belongs to the current entry, to the
  teardown pass that drains, or outside both to the per-thread record of
  S1 §10. One abort can move records from many registries, one for each
  drained root whose count reaches zero. A record names only its root and
  its hold, so it outlives its executor safely.
- `runEntry` releases adopted holds after it drops the entry mutexes. A teardown
  pass releases its adopted list after it unlocks and drops its own holds. A
  pass in fallback mode releases it only after it releases the fallback mutex.
  The owner of a list releases each hold and then frees the record, which
  allocates nothing. If a release is the last, it deletes the unit owner as an
  outermost delete outside an entry, with its own lock set ("Store locks of a
  teardown"). A nested root never takes the path of a standalone `delete`.
- So a root leaves the registry when the last task that the executor
  started or resumed in it ends. This is true also when the entry of
  another executor ends that task, and that executor keeps its own parked
  tasks in the root.
- A drop can also run outside an entry, for example when the registry
  teardown of one executor drains a task that another executor started,
  or when the abort of a delete drains a neighbor.
  Then the thread that lowers the count to zero adopts the owner hold. It
  releases the hold after it holds no lock, as an outermost delete outside
  an entry.
- A drop that finds no registry entry is ignored. This covers a root that
  its executor withdrew ("Top-level owners") and a root of a registry that
  its teardown already emptied.

Teardown of the registry:

- `~ComponentExecutor` sets `Closing` and empties the set in one section
  under the registry mutex. This is the admission cut. A later `newRootThread`
  of this executor refuses, so no root and no new stack joins after the
  drain. A stack that already runs keeps running until the abort of its
  root reaches it. A nested thread shares the stack of its caller, so the
  abort of that stack reaches it too.
- For each root R, in a `NativeScope`, teardown computes its lock set by
  the pass of "Store locks of a teardown", starting at R. The set
  contains the abort links of "One lock set for entries and aborts". A
  walk that resumes nothing finds them.
- The walk reads a store only under its entry mutex. A sibling provider Q
  of an importer of R can run its own entry without R. So Q joins the set,
  and the pass locks it, before the walk reads its tasks or the abort
  touches it.
- The unwind of an aborted stack starts no task and enters no new store.
  So the abort reaches no store outside the set.
- So no other entry runs on a store that the abort touches, and no other resumer
  drives one of its stacks. Under the locks, teardown calls `abortTasks` on R
  with no poisoning. Then it calls `drainEndedTasks` and `drainClosedStreams` on
  R, as `runEntry` does after an orderly termination. It calls `drainEndedTasks`
  on each other store that lost a thread to the abort ("One lock set for entries
  and aborts"). It drains no other locked store. So a lock-only neighbor keeps
  its ended tasks and its closed streams, and a root thread there that another
  executor started or resumed keeps its hold. The next entry that runs the
  neighbor, or the teardown of that executor, drains it. It unlocks, drops the
  temporary holds of its pass, and releases its owner hold on the unit owner of
  R. A last release deletes that unit as an outermost delete.
- This aborts every task of R, also one that another `ComponentVM`
  started. Its activation ends as aborted, and the store is not poisoned.
  The documentation states this.
- The provider stays usable. A later entry by another `ComponentVM` starts
  new tasks on that VM's executor, and the provider's built-ins dispatch
  through it.
- A `~ComponentVM` or a `cleanup` inside a component entry is not
  supported, as a nested entry is not today (`runEntry` returns
  `ComponentCannotEnter`). This covers the entry thread and a task thread
  that an entry resumed. A synchronous task runs on its own OS thread
  while its resumer holds the entry mutexes, and it need not be an async
  worker. So each thread records the entry root that it runs under.
  `runEntry` sets it. At each resume, the resumer stores its entry root in
  the `Thread` object with its stop state, and the task installs it after
  each park returns.
- `~ComponentVM` and `cleanup` read that record before their first wait
  and before any join. If it is set, they log the error and call
  `std::abort()`, in every build. A wait there can need a mutex that the
  resumer holds, or join the current stack, so it never ends. The
  documentation of `~ComponentVM` and `cleanup` states the rule for C++
  code on a task thread (S1 §7).
- A canonical built-in names no executor. `CanonFunction::run`
  (`lib/executor/component/component_canon.cpp`) dispatches through the
  executor of the current entry on its thread. The thread-local `InEntry`
  flag of `ComponentExecutor` becomes a pointer to the current entry: its
  executor, its entry root, and the stack that the OS thread runs, which
  is null on the embedder thread. It lives in the per-thread record of
  S1 §10, which attached copies share. `runEntry` sets it. On a task
  thread, it
  comes from the `Thread` object: at each resume, the resumer stores its
  own entry there with the stop state, and the task installs both after
  each park returns. A root thread body starts with the entry that
  started the thread.
- A built-in runs only inside the entry that locks its store, on a stack
  of that store. Before `runCanon` reads the target instance, it checks
  that the store root of the built-in is in the `EntryStores` of the
  current entry. That list belongs to the entry, so the check reads no
  state of another store. Then it checks that the current stack of that
  store is the stack that this OS thread runs.
- A built-in that fails either check, or that runs with no entry on its
  thread, returns `ComponentCannotEnter` and touches no component state.
  This covers a host callback that calls a built-in of another unit
  through a direct core handle while an unrelated entry runs. So a
  built-in never reaches a destroyed executor or a stack that another
  thread drives. An entry keeps its executor alive. Teardown ends every
  task thread with a frame of the executor, because the executor
  registered the root of each such stack when it started or resumed it.

## 13. The commit plan

The S2 commits follow Overview §6. Each message carries its behavior matrix.

### The module gate

Module collections stay off until commit 8, which converts the last owner.
Until then a released module that cannot be deleted at once stays pending.
This is a leak, not a wrong free. While the gate is closed, as in the
trees of commits 6 and 7, the gate flag selects the rule at the cut: every
object collection qualifies for module requests, also with pending nodes
or tombstones. It counts every `Pending` node of its set as still pending,
so the public call and `~VM` return. Only a module collection frees a
tombstone, so tombstones also stay until commit 8. Tests that need a module
collection land in commit 8.

S1 deletes each module at once at its owner release. Each S2 commit only adds
reasons to keep a module: a pin, `Escaped`, or an active collection. An
unconverted owner path keeps the S1 behavior. So no intermediate tree deletes
a module earlier than S1. The remaining gaps are those of S1, and the build
guard keeps them out of releases. Commit 8 enables the gap tests of S1 §12, for
every compiler mode, and the build guard goes only in the last commit.

An exception stores the node id of its tag module, so exceptions move under
the collector after the nodes exist. They also need the transfer check, which
keeps the tag module of an escaping exnref from a delete at once. So commit 2
is the transfer check, and commit 3 moves exceptions.

### The commits

1. Module nodes and their protocols:
   - nodes, ids with generations and their two forms, the header bits, the
     lifetime word, and node freeing (§1)
   - the release lock, pins and admission, edge reservation and
     deduplication, the store links with the `Closing` bit, registration
     ids, the store handle, named calls, named queries, and named deletion
     (§3)
   - the escape check on every write path, at every entry from the host, in
     constructors, and for standalone functions (§2)
   - the cohort, the root snapshot, the edge barrier, and the module epoch
     (§3, §4)
   - stability: container claims, the deferred-free path of function slots,
     `Retiring` with its own list, the generation compare of the marker lookup,
     and the destructor order of `~ModuleInstance` (§4)
   - retention by slot kind in the C API (§10)
   - the triggers, and the second plugin API version bump (§7, S1 §10)
2. The transfer check in the interpreter and in compiled code. The
   `CallingFrame` module as a frame root. The compiled call sites with the
   callee field, the rule from resolution to entry, and the kept list of
   return calls. The lazy JIT record of each module, the shared JIT state
   of each AST module, the shared engine, and the fallible
   `registerInstance` (§9, "Lazy JIT state"). The AOT
   version bump (§2, §4, §9).
3. Exceptions as collector objects: the unwind record, its clear points,
   rethrow identity, the exnref in the compiled catch, and the node check of
   `throw_ref` (S1 §2, §8).
4. Module lifetime from creation:
   - the unwind and release of a failed core instantiation, with
     function-slot reservation first, and the removal of `FailedMod` and
     `recycleModule()` (§1). The two baseline Wasm C API tests that expect
     a later failure to release a failed module stop checking that release
     here. Commit 8 adds their collect call (see "§11 The Wasm C API" in
     §14).
   - the owner release on every VM ownership transition (§3)
   - the lock depth, the deferred-delete list, and the VM retry after a
     one-pass recovery with at most one rerun (§3, §7)
   - async targets resolved at launch, and workers that neither finalize
     nor delete at once (§3, §6)
5. Host modules, `unique_ptr` modules, and modules with no node. Tombstones
   for the function slots of a plain delete: the `Tombstone` state, its mark
   bit, its birth, and the tombstone count. Containers with no owner, and the
   C API rules (§10). The tombstone cut waits for commit 8 (see the module
   gate).
6. Retirement and finalization (§5 to §7): the group detach, the rule for
   what finalization can read, the queue, the `Finalizing` state, waiter
   holds, and target sets. The synchronous drain of `~VM`, the closing VM,
   the public collect call, and results committed after the drain. The
   pressure loop and the memory threshold.
7. The Wasm C API (§11): the keep-alive bundle with no wrappers, which replaces
   the import list of each shim and the failed-shim list of the store,
   host-created objects in their own modules, exported views with pins, and
   roots in reference wrappers, in the new `retained` set of the store. Foreign
   objects that count their handles, and the backing block. Store close with the
   store-wide admission cut and the deferred close. Host callbacks. The baseline
   test `GlobalKeepsReleasedRef` (`test/api/APIWasmCRegressionTest.cpp`) puts a
   global wrapper into an `externref` global. It changes here, and it expects
   each such set to leave the value unchanged (see "§11 The Wasm C API" in §14).
   The baseline test `ForeignBoxGivesNull` (`test/api/APIWasmCUnitTest.cpp`)
   boxes the address of a wrapper with the Wasm C API tag. Here it boxes the
   foreign object instead, through the private header of S1 §10, and its other
   checks stay.
8. The component unit node, its parts, its teardown, and the reservation
   pool. The task registry of `ComponentExecutor`, with the registration
   at a resume by another executor, the teardown abort of its stores, and
   the built-in dispatch through the entry executor with
   its store and stack checks. The lookup holds, the release of owners
   outside the VM mutex, the exact component unlink, the per-call stop
   state, and the abort of a teardown inside an entry (§12).
   `ComponentVM` is a producer from S1 commit 3 (S1 §12). This commit
   turns module collections on and enables the gap tests (S1 §12). So the first
   tree that collects modules already passes every lifetime test.
9. If `fix/module-instance-lifetime` landed, removal of its store retention
   (Overview §2). The same tests pass before and after that removal. The one
   exception is the test of a failed module in a live store (§14), which this
   commit enables. In both cases, the S1 build guard and its option go (S1 §12).

## 14. Tests

The S2 tests follow the seams, the best-effort rule, and the other test rules
of S1 §13.

### §1 Module nodes and lifetime from creation

- A failed module wrote into P's table in a second store. It stays callable
  after its own store is deleted, and a collection after P's free frees it.
  The same holds for a failed start function that stores a funcref into an
  imported table and traps.
- A failed module F writes a funcref into P's table, and its store stays
  open. The test clears the entry, and a module collection frees F while the
  store lives. Without `fix/module-instance-lifetime`, this runs from commit
  8. If that branch landed first, its retention keeps F, so commit 9 enables
  the test (§13).
- A failed core instantiation leaves a funcref in an imported table, and its
  VM and AST are freed. The call works in the interpreter, AOT, and JIT.
- Another thread calls a function F that an early segment placed in an
  imported table. F calls host function H, which holds on a latch. The start
  function calls a host function that waits until H is reached, and then
  traps. Instantiation returns its error before the test opens the latch. A
  module collection in that interval keeps the module through the frame of
  F. After the latch opens, F reads a global of its module and returns its
  value. The test clears the table entry, and the next module collection
  frees the module. A second run fails a later segment instead. That run is
  a best-effort race, because no seam holds the instantiation between two
  segments. ASan reports nothing. Seam: latch.
- Repeated instantiation and fast deletes with no collection keep the node
  count bounded.
- A narrow lifetime word and id type reach count overflow and generation
  rollover. The increment fails, no other field changes, and no retired
  entry is reused.
- A delete at once of an unheld module, with its keep-alive destructor on a
  latch while a module collection starts and ends. The node is freed once,
  after the destructor publishes `Done`.
- A function slot destructor on a latch while its cycle ends. The slot moves
  to `Retiring` and loses its node index. The node is freed after `Done`, and
  its entry is reused. No cycle reads the `Retiring` header.
- Two threads make the public collect call with one pending node as their
  only target. A host finalizer of its module holds the group finalization
  on a latch, so neither request ends. The test reads the group count until
  it is two. A hold from before retirement counts in the sum, and one from
  after it counts at once. So the test does not depend on the order. After
  the latch opens, with staggered releases, the group stays through `Done`
  until the second release. Seam: a host finalizer on a latch.

### §2 Escape and why fast deletes are safe

- M wrote into P's table. M stays callable after
  `WasmEdge_ModuleInstanceDelete(M)` and is freed after P. If `table.set` of
  null clears the slot, the next collection frees M while P lives.
- The WASI pattern: many modules store a registered host module's function
  in their tables and are deleted. Each is freed at once.
- A funcref stored with `WasmEdge_TableInstanceSetData` makes its module
  escape and keeps it alive.
- A non-escaped D imports from an escaped M that P's table references. After
  both releases, D is deleted at once and M lives until P is freed. Each is
  deleted once.
- `VM::instantiate` replaces an escaped active instance. The old instance
  lives while another module's table references it.
- In the interpreter, AOT, and JIT, a cross-module tail call and catch set
  `Escaped` on the modules of the transferred references and the tag.
- In the interpreter, AOT, and JIT, a tail call from M into C passes M's
  funcref, and a `throw_ref` delivers an exnref with M's tag to C. M's
  importer is released meanwhile. M lives until the invocation ends.
- Z, reached through an escaped funcref, holds the only import pin on a
  non-escaped M. M tail-calls C with its own funcref, Z and M are released,
  and a collection condemns Z. M lives while C's stack holds the funcref.
- A `std::unique_ptr` intermediary is plainly deleted while its provider's
  funcref is on the stack after a tail call. The provider lives.
- In the interpreter, AOT, and JIT, R calls X, and X tail-calls B, which pins
  T. B returns a funcref of T to R. In a second run, the type is `() -> ()`,
  and B throws T's tag. In a third run, B tail-calls R first, so R receives
  from itself. Another thread releases X, B, and T, and forces collections. T
  works in R. ASan reports nothing. Best-effort race: no seam.
- M passes B a struct with M's funcref in a field, with no setter, and M is
  released with no collection. M lives while B holds the struct. The same
  holds for `array.new_fixed`, an array bulk initializer, and a `catch_ref`
  payload.
- A host function returns a funcref of a module that its post-host hook
  releases. The module lives while the caller holds the funcref.
- In AOT and JIT, a direct compiled call to another module passes and returns
  a funcref and an exnref of a third module, also by tail call. The third
  module escapes both ways.
- A table stores a standalone function's reference, then
  `WasmEdge_ModuleInstanceAddFunction` adopts the function. After the module
  release the funcref works, and the module is freed after the table.
- `WasmEdge_TableInstanceSetData` stores a standalone funcref, and another
  thread adopts it after a join. The adopting module escapes, and the setter
  read stable metadata for its type match.
- A standalone function is never stored. In separate cases its reference
  is an argument of `WasmEdge_ExecutorInvoke`, an argument of an async
  launch, and a host function result by the early write and at
  publication. Each path sets `Published`, and a delete after the call ends
  leaves a tombstone. A value from `WasmEdge_ValueGenFuncRef` that never
  enters the runtime leaves `Published` clear, and the delete frees the
  slot at once.
- The host passes A's funcref from `WasmEdge_ValueGenFuncRef` to B through
  `Executor::invoke`, then releases A with no collection. A later call by B
  works. The same holds for a queued async launch, a host function that
  returns A's funcref, and an exnref with A's tag.
- Module A imports tags of T1 and T3. A catches an exnref with T3's tag, throws
  it as the payload of T1's tag, and catches the outer exnref with `catch_ref`.
  The host gets the outer exnref, and A, T1, and T3 are released. B unpacks the
  inner exnref and rethrows it. T3's tag matches, and ASan reports nothing.

### §3 Release and admission

Release races:

- An owner release and the last-pin release of one module race. The module
  is deleted or enqueued once.
- The same race with a cohort snapshot, for a named call and a detached async
  worker. No freed node is read, and the module is deleted once.
- The last importer's delete releases a chain of never-escaped providers.
  Each is deleted once, without recursion.
- A finalizer in a delete at once releases a provider. The outer loop, not
  the destructor, deletes it.
- Seam `TracerPause`: a pinned pending provider loses its last pin during
  marking, and the snapshot marks it. The end step queues it as a global
  single-node entry, the sample records `DeletingQueued`, and it becomes
  claimable with the groups.
- A waiter has a global single-node target and no `Pending` target. Seam: a
  host finalizer latch holds a claimant, which the waiter observes until
  `Done`. With the entry still queued, the waiter claims and runs it.
- Best effort, because S1 §13 has no seam inside a claim: a waiter reads a
  global entry between its claim and `DeletingRunning`, and another waiter
  reads it while the claimant lowers the running count and removes its
  running link. Each waits for `Done` on the release lock and returns.
- Seam, a host finalizer on a latch: a claim with no function slot blocks
  in a last-share finalizer. A `~VM` that waits for `Done` and a public
  collect call that waits on the running list do not return until the
  finalizer returns.
- Best effort, under ASan, in a loop: a waiter drops the last hold on a
  global single-node entry right after its claimant publishes `Done`. The
  claimant removes its running link with no use of freed memory.
- Thread B claims a ready store close whose host-info finalizer is deferred
  and sets a flag. Thread A runs a public collect call that waits for that
  close. When the call returns, the flag is set.
- A claim runs a chain of 1000 host-info finalizers. Each finalizer drops
  a new last share, which the gate defers. A waiter for the claimed node
  gets `Done` before the chain ends. The claimant's drain runs the rest.
- A pressure caller has a queued delete whose finalizer waits on a latch.
  The caller claims a global single-node entry. A waiter for that node gets
  `Done` while the latch stays closed.
- A module is deleted at once on its own thread. Its destructor drops the
  last callback share, which the gate defers. A second thread waits for
  `Done` and then sees that the callback finalizer ran.
- An instantiation imports two functions from one provider. The import count
  rises by one and drops by one at the importer's death. A count at its
  maximum fails the instantiation with no edge left.

Imports and pins:

- An import admission races the provider's owner release across two stores.
  The importer does not find the provider, or holds a pin that the release
  sees. Each module is deleted once.
- Best effort: an import races an owner release and a module collection. The
  pin and edge appear in one critical section (§3), and the provider is never
  condemned while the importer lives.

Named calls, stores, and registrations:

- After `VM::asyncExecute`, the VM replaces its active module before the
  worker starts. The worker runs the function that the launch resolved.
- A queued async call of a re-export runs after the defining provider is
  released. The provider is freed only after the worker ends and the
  exporter is released.
- A named-module async launch races the module's release in a shared store.
  The launch does not find the module, or pins it.
- Two VMs share a store. One runs `WasmEdge_VMExecuteRegistered` while the
  other releases the module before export resolution. The call misses the
  module or completes on a live one. The same holds for a re-export.
- Two VMs share a store. VM A runs `WasmEdge_VMExecuteRegistered` on module
  M, and VM B releases M during the call. Seam: a host function of M on a
  latch. A drops the last pin after its diagnostic reads. M stays pending
  with `Unseen` set, and no delete at once runs on A. The next threshold
  check condemns M. In a second run, M re-exports a function of a released
  provider P. P is freed only after M.
- Best effort: `WasmEdge_VMGetFunctionTypeRegistered` races a release by
  another VM on the shared store. It returns the type or null and reads no
  freed module.
- A module kept alive by an import pin, per the raw registration rule, is
  released while a registration links it into a second store. The
  registration fails, or the release removes its link. No store keeps a link
  to a pending module.
- M is released while another thread re-registers M's name for N. N's
  registration stays.
- A store is destroyed during the release of a linked module. Nothing reads
  the destroyed store.
- VM B re-registers a name, then VM A deletes its own module of that name.
  B's entry stays.
- A finalizer that `WasmEdge_VMDeleteRegisteredModule` drains registers a new
  module under the deleted name. The new registration stays.
- VMs A and B share a store and each register a module. Seam: a host function
  holds B's invocation on a latch while A runs `WasmEdge_VMCleanup`. A's
  registration is gone, and B's stays. B's held invocation and a later named
  call on B work.
- Two VMs share a borrowed store. The peer registers "peer" and has a
  pinned invocation while VM A runs cleanup. The peer's entry and its call
  survive. After that, A completes a WASI built-in call and a call to a newly
  registered named module.
- Best effort: a store and its registry race a release and a teardown for a
  module. No callback reads a freed store, and no teardown
  reads a freed module.
- Best effort: `StoreManager::reset()` races the release of a linked
  module M, and N then registers under M's name. In some runs the reset
  comes before the unlink snapshot of M, and in others between that
  snapshot and its callback. N's entry stays, and no callback reads a
  freed store. Best-effort race: no seam between the snapshot and the
  callback.
- The test-binary `operator new` fails a registration's name entry for a
  module. No link and no entry remain. A separate test
  covers a duplicate name.

### §4 Marking modules and graph stability

What marking keeps:

- A funcref in a struct field, an array element, or an exception payload
  keeps its module alive, with the enabled gap tests of S1 §12.
- An embedder table with no module keeps the module of a stored function
  alive.
- An active module collection does not condemn a module released after its
  first handshake. The next collection decides.
- An object collection between two module collections leaves no stale module
  marks.
- A plain delete of the only importer removes a provider edge during marking.
  The provider stays for this cycle.
- A released module with an async pin and a queued worker is in the cohort.
  The collection keeps it, and the worker runs it.
- Best effort, because no seam holds the window between the first cut and
  the scan of one registry (Overview §6): a native host root receives the
  only funcref to a pending module in that window. The test holds the
  collection at `PreCycle` and the host function on a latch, and then opens
  both. The module survives in every order.
- A host function reached by a cross-module call releases its `CallingFrame`
  module in its pre-host hook. The module lives until the post-host hook
  ends.
- A host function reached by a tail call uses its `CallingFrame` module after
  the caller's frame is gone, during a module collection. The module lives.
- As a stand-in bug, the test plants a funcref to a queued group member in a
  root while another thread starts the group's finalization. The marker drops
  the node and enqueues nothing.
- Seam: the test-binary `operator new` fails the heap part, so a module gets
  no node. It then registers a table and stores M's funcref, and M is
  released. Object and module collections keep M. A plain delete of the
  unmanaged module, or `terminate()`, unregisters the table, and the next
  collection frees M.
- A table of a module with no node registers at its first heap reference. It
  joins the unmanaged-owner record, and its `ModInst` stays the same.
- A first heap reference store into a table runs on another thread, which
  ends before an explicit adoption of the table. The table ends with one
  registration, under the adopting owner, and its `ModInst` names that
  owner.

Graph stability. In each case the marker reads no freed memory:

- A `std::unique_ptr` module is deleted during a module collection. Its
  containers' unregister waits for the marker's claims.
- A derived host module's derived destructor runs while the marker visits
  its table.
- Best effort, because no seam holds a claimant between its visit claim and
  its entry lock (Overview §6): a container unregisters while a claimant is
  in that window and the marker starts its completion check. Marking ends
  after the edges are shaded, with no deadlock.
- A standalone funcref is cleared from a table during marking, then
  `WasmEdge_FunctionInstanceDelete` deletes the function. The slot becomes a
  tombstone, and a later module collection frees it.
- A core instantiation fails after it pushed a frame, during a module
  collection by another executor. The frame is popped before the release.
- A module collection starts between a destructor's host finalizer and the
  free of its function slots. The node is freed after that cycle.
- An `elem.drop` during module marking. The marker does not read the cleared
  storage, and the dropped references are shaded.
- A module is destroyed during a module collection while its funcref is in a
  scanned table. The marker reads the node id from the slot header after the
  destructor ran. The slot is reused after the sweep.
- A marker looks up a function slot between its logical invalidation and
  physical retirement. It sees the slot as live or `Deferred`. The word of an
  earlier function of the same slot finds nothing in both states.
- A function slot destructor pauses while the deferring cycle ends, and
  another thread asks for a slot. The slot is reused only after the
  destructor returns.
- A Wasm C API host function's callback finalizer blocks its slot destructor
  across two module collections. The slot is `Retiring` after the first, and
  the second marker never finds it. The slot is freed after the destructor
  returns.
- A plain delete of a module with a host function runs the host destructor
  exactly once, at the delete. The slot is reused only after a module collection
  that started after the delete finds no reference to it.
- Seam `TracerPause`: a plain delete during an active module collection. The
  tombstone survives that collection, and the next one frees it.
- Best effort: a plain delete runs while the tombstone sweep frees other
  tombstones. The new tombstone is on the list after the splice, and the
  sweep holds the phase gate during no free.
- Best effort: a sweep walks many retained tombstones while a publisher and
  an invalidator run. Each wait of the publisher on the phase gate stays
  bounded by one batch.

Slot accounting:

- A claim leaves a counted slot `Deferred` and fully exits before the
  deferring cycle ends. Its node is disposed. The running count stays above
  zero until that cycle ends, and the slot is freed once.
- A unit test runs the birth comparison helper at 8 bits through a
  rollover. A match defers an older tombstone by one cut, and the tombstone
  stays unconsidered.
- A plain delete stalls in its host destructor, with no pending node. A
  cut runs as an object collection, and the tombstone count is 0. After the
  destructor returns, the count is the number of its slots, and the next
  cut runs as a module collection. Seam: a host finalizer latch in the
  plain delete.
- A unit test runs the per-entry check of the sweep at 8 bits. The header
  has the destructor-returned bit, a clear mark bit, a clear
  `Unconsidered` bit, and a matching birth, as after an earlier cycle
  checked it. The check keeps the entry, sets `Unconsidered`, and reports
  one raise of the unconsidered count.
- A table reference keeps one tombstone across three module collections.
  At the three cuts the unconsidered count is 1, then 0, then 0, and the
  tombstone count is 1 at each. The test clears the table and collects.
  Both counts are then 0.
- Best effort: a counted slot's destructor returns after the cycle bit, while
  another thread reserves function slots in a loop. The reused slot never shows
  `CountedDeferred`, and the running count ends at exactly 0.

### §5 Retirement and cycle completion

- F imports P's table and writes into it, both are released, and a
  collection runs. Both finalizers run. A debug build deletes each module
  once, and `~ModuleInstance` sees no dependents.
- A strongly connected group of three, each with an import dependent at owner
  release and one table reference that closes the cycle. The public collect
  call frees each once.
- Two sweeps, with the first group paused before finalization. The second
  sweep's condemned provider has no pin from the first group. Each module is
  deleted once.
- The next collection does not scan a condemned group whose finalizer has
  not run.
- R, the only importer of a pending P, releases its owner while another
  thread starts a module collection. Over many runs, no outside pin into a
  condemned group remains, and a debug build deletes each module once.
- A condemned importer holds the last pin on a pending provider outside the
  group, which an unrelated funcref keeps. Retirement calls
  `releaseDependentLocked()`, does not retake the release lock, and keeps
  the provider.
- Seam: a replaced global `operator new` in the test binary, not a production
  hook, fails the group reservation on every cut. The public collect call
  returns the error, the pressure loop returns `RefHeapFull`, and `~VM`
  returns with its modules pending.
- A module request with an empty pending list and a zero tombstone count, for
  the public call and the first pressure round, also with a full function
  partition and no released owner. Each returns after one cycle with an
  empty cut and reads no funcref table. `~VM` in the same state has no
  `Pending` target, so it runs no cycle (§6).
- With an empty pending list and one tombstone, the cut runs as a module
  collection, and the request completes there. The empty cohort allocates
  nothing, so a replaced `operator new` that fails every allocation does not
  fail the cut.
- In the tree of commits 6 and 7, with the module gate closed, a module
  request with a pending node, and one with a tombstone, each complete after
  one object collection.
- Seam: a replaced `operator new` fails the group reservation of a cut that
  a module requester and an object requester share. Step 4.2 writes the
  `System` sample of the module request. The object request completes by
  the normal rule.
- Seam: `TracerPause` holds marking while a latched thread drops the last
  pin of a pinned provider with no owner, and the snapshot marks it. The end
  step makes it a global `DeletingQueued` entry, the sample records
  `DeletingQueued`, and it becomes claimable at step 4.1.
- Seam: `TracerPause` holds marking while a latched async worker drops the
  last async pin of an escaped member with no owner, and an external table
  holds a funcref to it. The end step reads `Escaped` and puts it back to
  `Pending`. A call through the table works.
- Seam, a host finalizer on a latch: a claimed node-less record with no
  function slot runs when shutdown starts. Shutdown waits until its claimant
  lowers the all-claims count. Best effort: shutdown starts after a claimed
  module returns its last function slot, but before it lowers the
  all-claims count. Shutdown waits for it.
- The public collect call with structs and no pending module returns after
  one object collection, with a sample.
- Best effort: a waiter is delayed after completion, before its unlink,
  while a second qualifying cycle runs. Its result is the first sample.
- Two requests hold the same node before condemnation (see §1).
- Best effort, under ASan: shutdown starts while a mutator-driven cycle is in
  its end step, before step 4.4. Shutdown returns only after the coordinator
  lowered its count.
- Best effort: shutdown starts while a coordinator takes the token, with
  workers and on the no-worker path. Shutdown never sees a zero count while
  a token holder runs.
- Seam, a host finalizer on a latch: a caller thread claims a group, then
  shutdown starts. The group finishes with no token, and shutdown waits for
  it. A request that needs a later cycle returns the shutdown outcome.
- Best effort, because S1 §13 has no seam at the end step: pending triggers
  arrive during each end step. The token release starts no cycle. The
  outermost driver runs the next cycle after the waiters wake and the count
  drops, with no recursion.
- Best effort, because S1 §13 has no seam at the end step: two cycles end
  back to back, and a second thread waits for the token while the first
  cycle runs step 4. Completions are published in sequence order, and a
  waiter of the first never takes the second's result.
- Best effort: a waiter unlinks its request on shutdown between the end
  step's sample and its flag. The end step does not read the record.
- Best effort, because S1 §13 has no seam at the end step: a request arrives
  in the `Completing` phase, before step 4.2 publishes `CompletedSeq`, with a
  `Condemned` node of a `Staged` group in its target set. The request counts
  it as in progress, waits for that `CompletedSeq`, reads the live group
  state, and finalizes the group. A fast release of the node in the gap does
  nothing, and pressure waits until the phase word shows that cycle
  complete.

### §6 Finalization and requests

- A public collect call waits on a group whose claimant is between end
  step 2 and end step 3 of §3. The call reads `Done` and returns with no
  claim and no wait. Best-effort race: no seam, many runs, with the
  claimant on another thread.
- The same race, but the claimant also passes end step 3 before the call
  takes the queue mutex. The call sees `Claimed` with no running link,
  finds `Done` under the release lock, and returns. Best-effort race.
- A shutdown sets `QueueClosed` while a public collect call holds a `Ready`
  group in its sample. The call claims nothing, does not wait, and returns
  the deferred status. Best-effort race, in a subprocess.
- Thread T1 runs a public collect call from a host callback. The call
  condemns a group, returns the deferred status, and leaves the group
  `Ready`. T1 then waits on a latch. The pending list and the tombstone
  count are empty. The main thread runs a public collect call at lock
  depth zero. Its object collection qualifies, and the call claims and
  finalizes the group. In a second run, a third thread claims the group
  first and holds its finalizer on a latch. The main call waits for
  `Done`. Seam: a latch in a host callback and in a host finalizer.
`~VM` and its modules:

- `~VM` runs the finalizer of an escaped WASI-like host module before it
  returns.
- `~VM` finalizes one module before it returns. A second module that another
  VM references finalizes only after that VM is destroyed.
- `~VM` waits for a group of its modules that another thread finalizes, also
  when a joined or earlier cycle condemned one module of `~VM`.
- `~VM` waits for a group during a later cycle on another thread. The group
  and the nodes that `~VM` holds stay readable.
- A module that only an unreleased `execute` result of the VM reaches is
  finalized before `~VM` returns. A module that a live `Async` handle
  reaches stays until the handle is deleted.
- `cleanup` released an escaped module that a collection kept pending. Once
  unreferenced, it is finalized before `~VM` returns. `~VM` does not wait for
  a provider that the cascade released.
- An async worker releases the last async pin of a module released during
  the call. The module stays pending until the next collection. `~VM`
  returns after the worker ends and the module is finalized.
- `VM::asyncExecute` pins a module, and the VM replaces it. A public collect
  call reaches the module through its pin and puts it back on the pending list
  with `Unseen` clear. Then the worker ends and releases the last pin. The
  release sets `Unseen`, raises `UnconsideredPending`, and sets the pending
  trigger. With the count threshold at 1 and a background worker, a collection
  condemns the module, with no other release or runtime entry. Seam: a host
  function on a latch holds the worker while the public collect call runs.
- The same with an escaped module, but the worker releases its last pin
  while the public collect call marks, after its cut took the module into
  the cohort. The end step puts the module back on the pending list with
  `Unseen` set, raises `UnconsideredPending`, and sets the pending trigger
  at its step 4.5. A collection then condemns the module, with no other
  release or runtime entry.
  Seams: the same latch, and `TracerPause` to hold the marking while the
  worker ends.
- The two cases above with thread creation refused, so no collector worker
  runs. The module stays pending while the main thread makes no runtime
  call. The first poll of its next public entry runs the collection that
  condemns the module.
- A release on thread T under a VM mutex puts a delete at once on T's list.
  Another thread runs `~VM` after T's nested call returned. `~VM` counts the
  queued node as deferred and returns with no wait for it (§6). T's outer
  drain runs the delete later. Seam: a host function on a latch holds T's
  outer call until `~VM` returns.

Finalizers that call the runtime:

- A finalizer executes a function and releases another module. The same or a
  later drain frees it, with no deadlock.
- The public call has two targets. Its claim of the first target runs a
  finalizer that releases a provider, a thread-owned delete on the
  caller's list. Another thread claimed the second target. The caller
  waits for it with that entry on its list, with no deadlock. The provider
  is `Done` when the call returns. Seam: a host finalizer latch in the
  claim of the second target.
- Best effort, because S1 §13 has no seam at the end step: the public call
  has targets T and P, and T imports P. In the sample, T is a global
  single-node entry and P is pending. The caller claims T, whose destructor
  drops the last pin on P. The call does not wait for P, reports it as
  pending and not as deferred, and P is `Done` after the boundary drain of
  the call.
- A plain destruction outside the API releases a chain of providers whose
  finalizers release more modules. Then the public call runs. Step 0
  drains the whole chain before the request. Every module of the chain is
  `Done` when the call returns, as the documented scope says. One thread,
  no seam.
- A finalizer gets the deferred status from the public collect call.
  Eligible modules are finalized before the outer drain returns, with no
  deadlock.
- Seam, a host finalizer on a latch: the last share drop of a claim runs a
  host info finalizer in its exit segment, before the claim sets `Done`.
  The finalizer calls the public collect call, then creates a host function
  while the function partition is full. The finalizer runs as `Finalizing`.
  The public call returns the deferred status, and the reservation returns
  `RefHeapFull` with no wait for the outer claim. Then the claim sets
  `Done`, with no deadlock.
- In separate tests, a finalizer calls `WasmEdge_VMCleanup`, calls
  `WasmEdge_VMDelete` on a second VM, or waits on an async handle. Each call
  returns without a wait. In a release build the cleanup and the delete log
  an error, and a death test checks the debug assertion of each. The wait
  on the handle logs nothing and asserts nothing (§6).
  The second VM stays valid. `Async::get` returns `WrongVMWorkflow`,
  `waitFor` and `waitUntil` return false, and the C calls match.
- A finalizer runs C++ `~VM` on a second VM, or on the VM whose drain runs
  it. A death test checks the `std::abort()` in every build.
- Seam, a host finalizer on a latch: a finalizer launches on the same VM and
  on another VM while their cleanup runs. Both launches return
  `WrongVMWorkflow` with no deadlock.
- Seam, a host finalizer on a latch while the test checks that its thread is
  `Finalizing`: the finalizer invokes a function of a live VM, another thread
  launches an async run on it, and the main thread waits for the handle.
  Both finish with no deadlock.
- Two threads each run a finalizer that calls the public collect call and
  allocates under pressure. Both return.
- A finalizer enters the VM whose `~VM` drains it. The call returns an error,
  and `~VM` returns.
- `VM::cleanup` fast-deletes a never-escaped module whose host finalizer
  calls the same VM. The delete runs after the mutex drops.
- An async worker's pressure collection condemns a group whose finalizer
  calls the worker's own VM. Another thread runs the finalizer, which
  finishes after the worker ends.
- Runtime A holds a VM mutex while plugin copy B allocates under pressure and
  releases a module on that thread. B runs no finalizer and no fast delete
  under A's mutex.
- A manually attached library publishes and releases a module with a
  finalizer and is unloaded while another copy keeps a funcref. The code
  stays mapped, and the finalizer runs later.

Drains at the boundary of an embedder call:

- In the drain of a synchronous `WasmEdge_VMExecute` that returns a struct, a
  host finalizer releases every root of the VM and collects. The commit comes
  after the drain, so the struct lives until the caller releases it.
- A callback under VM A's mutex destroys VM B. With no async workers this
  works. With a queued worker of B, a debug build asserts.
- A callback under VM A's mutex destroys VM B, which leaves deletes on the
  thread's list. They run after A's entry point drops its mutex, and no
  finalizer runs under it.
- A host callback under a VM mutex deletes a standalone function with host
  data. Its destruction runs after the entry point drops the mutex.
- A host callback in `VM::execute` gets the deferred status from the public
  collect call with an eligible module. The finalizer runs after `execute`
  drops its mutex. After many calls and the final unlocked drain, groups and
  nodes are freed.
- A host callback in an executor call enters a VM, whose cleanup queues a
  delete at once, then calls the public collect call. The nested call
  drained its list at its own boundary, so the collect call does not wait
  for itself.
- Two threads each queue a delete under a VM mutex, then call the public
  collect call from a host callback with no VM mutex. Both return.
- Seam: a subprocess resource limit fails the worker start. A host callback
  in a locked VM calls the public collect call. Its thread drives the cycle
  at once, and the call returns the deferred status. The matrix: no pending
  module runs an object collection, and a pending module or a tombstone runs
  a module collection.
- With no race and no seam, a host callback of VM A calls
  `WasmEdge_VMCleanup` on A. The call logs an error, A is unchanged, the
  invocation finishes, and a death test checks the debug assertion.
- A callback in VM A cleans up VM B while a worker of B reenters A. In a
  release build the cleanup logs an error and changes nothing, with no
  deadlock. A death test checks the debug assertion (§6).

The public collect call:

- The call contends with another collection and a `table.grow`. It returns
  after a cycle that started after its request retired its groups.
- The call does not wait for a release after its request, and reports how
  many nodes of its set stayed pending.
- A held node's group becomes `Done` before the call takes its group hold,
  or a held node becomes `Done` while another cycle starts. The call reads
  the node and its group, and returns.
- Best effort: another thread claims, frees, and reuses a node-less entry of
  the call's sample, and new entries arrive after the cutoff. The call
  returns without a wait for the new entries.
- Seam, a host finalizer on a latch: a node-less finalizer below the cutoff
  already runs at the request. The public call waits for it. `~VM` and the
  pressure loop do not.
- Best effort: a group is queued between the cut and the sample. The call
  takes it from its sample, not from the cutoff.
- `~VM` with a global single-node target and no `Pending` target runs no
  cycle, claims the queued entry, and runs it. Best effort: another thread
  claims the entry first, before it publishes `DeletingRunning`. `~VM`
  waits for `Done`.
- Best effort, because S1 §13 has no seam at the end step: `~VM` with no
  `Pending` target samples between step 3 and step 4.1 and finds its target
  as a `Staged` global entry. It waits for that `CompletedSeq`, then claims
  or observes the entry.
- Seam: a replaced `operator new` fails every allocation after instantiation
  and registration. `cleanup` and `~VM` release the modules, record every
  node, and return.
- Seam: a replaced `operator new` fails the sample allocation of `~VM`,
  with both a pending node and a running claim among its targets. The
  releases happen, and `~VM` returns.
- Best effort: a public request during marking targets a cohort member that
  becomes a group at that cut. The call waits for that group.
- Best effort: `~VM` runs during marking, and its only target is a cohort
  member of that cycle. In one run the cycle condemns the member. `~VM`
  runs a later cycle and waits for that group. In a second run a root keeps
  the member reachable, and the end step puts it back on the pending list.
  The root drops before `~VM` runs its own cycle, and that cut condemns the
  member.
- Best effort: a worker hands a single-node delete to the queue between the
  cutoff read and the request link. The call returns only after that node
  is `Done`. A node-less standalone function in the same gap does not delay
  the call.
- Seam: a replaced `operator new` fails the sample allocation of the public
  call on its second sizing pass, while another thread releases modules.
  The call returns the allocation error and leaves no node hold. A later
  public call frees all the nodes.

Cleanup and launches:

- A VM cleanup runs while a one-shot async run of the VM waits to start. The
  run finishes first, and a launch during the cleanup waits for it.
- VM A calls VM B through a callback, and B launches on A while A's cleanup
  waits. The launch fails at once, also across two attached copies.
- Best effort: a guest `atomic.wait` compares and enqueues while a stop of
  its producer walks the registry, for `NotEqual`, a stop, and a guest
  notify.

### §7 Triggers and pressure

Thresholds:

- A pending module below both thresholds, with the GC proposal off and no
  allocation, stays pending until the public collect call frees it.
- The count threshold is 1. A table holds the last funcref of a pending module
  and the last reference to a tombstone, and a module collection keeps both.
  The test clears the table, with no release. A numeric loop then runs, and the
  module epoch does not change. The public collect call finalizes the module
  and frees the tombstone.
- A pending module with no function slot and a large memory reaches the
  memory threshold and starts a collection.
- The count threshold is 1, and a background worker runs. A module
  collection reaches a pending P1 and condemns nothing. Then P1 leaves the
  pending list by a delete at once, and P2 is released, so the list length
  stays the same. P2 is finalized with no explicit collect.

Function-slot pressure:

- A reservation fails with a released module pending. The synchronous
  collection frees it, and the retry succeeds.
- A reservation fails with condemned groups queued and an empty pending
  list. It finalizes them, and the retry succeeds.
- Exhaustion with an empty pending list because an active cycle owns the
  cohort. The reservation waits for the cycle, finalizes its groups, and the
  retry succeeds.
- Pressure through core instantiation and host function registration holds
  no module lock during recovery.
- A guest imports two functions of `wasmedge_image`, and that plugin is not
  installed. With one free function slot too few, the instantiation fails with
  `RefHeapFull` before any other effect. With enough slots it succeeds, and a
  call of each import fails with `HostFuncError`. After the owner release and a
  module collection, every slot is free again.
- A full function partition, with pending modules that the last collection
  reached. A slot request fails with `RefHeapFull`, and the modules stay
  usable. The test clears the table that kept them, with no release, and
  asks again. The pressure loop runs a qualifying collection that condemns
  and finalizes them, and the reservation succeeds.
- Pressure while every pending module stays reachable. The loop runs at most
  one module collection and returns `RefHeapFull` with the four numbers of
  §7.
- A full function partition whose only free capacity is unreferenced
  tombstones, with no pending module. The loop runs a module collection that
  frees them, and the retry succeeds.
- Best effort, because S1 §13 has no seam at the end step: a `Completing`
  cycle with a group of zero functions. Pressure waits until the phase word
  shows that cycle complete, then returns `RefHeapFull` without a wait for
  the group's finalization.
- Best effort: a module collection starts between the retry of step 4 and
  the queue mutex section of step 6. The module epoch differs, so the loop
  starts another round and does not return `RefHeapFull`.
- Best effort: other threads run fast object and module collections while
  one thread runs pressure. After a module cut that follows step 4, the
  loop never reports exhaustion.
- Best effort: thread B makes a claimable entry right after thread A reads
  the progress generation again in step 6. A either succeeds or returns
  `RefHeapFull`, and an immediate retry by A succeeds.
- A long object collection that started before the failure runs on another
  thread, with no function work. The cut of step 3 waits for its token and
  then runs a module collection. Pressure returns `RefHeapFull` at
  exhaustion after one round, not at the round cap.
- Best effort, at seam `PressureRetry`: another thread starts a long object
  collection after the qualifying cut of the first round, with no function
  work. Steps 5 and 6 do not wait for it. Pressure returns `RefHeapFull` at
  exhaustion, not at the round cap, and the debug log names the cycle as
  ignored.
- Two adjacent module collections, each with one group, publish while
  pressure wakes from step 2. Pressure claims both groups or only the
  first. It never claims a group linked after its new cutoff.
- Best effort: the check of step 2 races an end step that a new cut follows
  at once. The wait always ends.
- Best effort: a standalone free publishes its slot after the retry of
  step 4 and before its progress event. The final retry of step 6 succeeds.
- Another thread takes each freed slot first. The loop retries and succeeds
  once no thread competes. The loop returns `RefHeapFull` only for a reason
  of step 6, and logs that reason at debug level.
- Seam: `PressureRetry`, where the test releases one module before each
  retry. The request is larger than each round frees, and every round makes
  progress. The loop stops at the round cap and returns `RefHeapFull`.
- Thread A runs pressure with a full function partition. Thread B runs the
  public collect call in a loop over a reachable pending module. A returns
  `RefHeapFull` in bounded time and logs the round cap as its reason.
- A full function partition, in three cases. A cycle frees only structs,
  and the loop returns `RefHeapFull` at exhaustion after one round. A cycle
  frees a tombstone with no node, and the retry succeeds. A cycle condemns
  a group with no function, and the loop returns `RefHeapFull` at
  exhaustion after one round.
- Seam, a host finalizer on a latch: the destructor of a node-less release
  returns after the cut of a round. Its slots leave the running count and
  become tombstones. The next round runs a module collection that frees
  them, and the retry succeeds.
- Seam, a host finalizer on a latch: the destructor of a plain delete pauses
  across a full module collection, its sweep included. After it returns, the
  tombstone is unconsidered. The pressure loop runs another module
  collection, which frees it, and the retry succeeds.
- Seam `TracerPause`: a plain delete runs just after the cut, and its
  destructor returns before the sweep. The sweep keeps the tombstone, which
  stays unconsidered. The pressure loop runs another module collection,
  which frees it, and the retry succeeds.
- An async worker's callbacks, alone in the runtime, release modules and
  trigger collections many times. Reservations return `RefHeapFull` with no
  deadlock. The worker's end does not drain the backlog. The next entry at
  lock depth zero on another thread, or the public collect call, drains it.

Waits and wakes of the pressure loop:

- `WasmEdge_FunctionInstanceDelete` of a function that was never published, on
  another thread, frees a slot during the step 5 wait. The wait ends, and the
  retry succeeds.
- The free of an unpublished standalone function that a worker hands to the
  global queue wakes a pressure loop on another thread.
- A slot whose destructor outlives its cycle counts as pressure while
  `Retiring`. Its free wakes the waiter.
- A group whose destructor leaves its slots `Deferred` lowers the stored
  count of its work item at once. The running count stays, and the waiter
  waits for the end of the active cycle.
- Seam `TracerPause`, and a host finalizer on a latch: a global
  single-node entry with N function slots is claimed while a module cycle
  runs, so its slots become `Deferred`. A pressure failure report, taken
  while the destructor blocks, shows N slots in progress and never 2N. It
  shows 0 after both completion bits of each slot are set.
- A group finishes between the check and the wait at `PressureRetry`. The
  loop wakes and retries.
- A global entry is queued between a round's drain and its retry. The waiter
  wakes and claims it.
- Seam `PressureRetry`, and a host finalizer on a latch: thread B blocks in
  the finalizer of a counted group. At thread A's retry of step 4, a worker
  hands the global queue a node-less entry with one function slot, which
  alone fits the batch. Step 5 sees the claimable entry and does not wait. The
  next round claims it, and the retry succeeds while B still blocks.
- Seam, a host finalizer on a latch: thread B blocks in a counted finalizer.
  Thread A claims a counted node-less deletion in step 1, and its slot
  becomes a tombstone, not free. Step 5 sees the unconsidered tombstone and
  does not wait for B. The next round runs a module collection that frees
  the tombstone, and the retry succeeds while B still blocks.
- Seam, a host finalizer on a latch: thread B blocks in a counted finalizer,
  and thread A runs the pressure loop. Thread C releases the owner of a
  module whose group alone fits A's batch. A's next round condemns and
  finalizes the group, and the retry succeeds while B still blocks. The
  overlap with A's wait of step 5 is best effort. The outcome is the same
  in both orders.
- Best effort: while thread B blocks in a counted finalizer, the destructor
  of a plain delete on thread C returns after A reads the generation in
  step 4. A's wait in step 5 ends at C's progress event, and the next round
  collects the tombstone.
- Best effort: a delete is sampled between its `Claimed` bit and
  `DeletingRunning`. The waiter waits for it.
- A delete queued on another thread's list during a round is reported. The
  waiter does not wait for it.
- Best effort, with `SweepPause` holding the sweep: a rollback returns a
  block, then a same-class allocation and a sweep follow. The allocation does
  not take the block, and the sweep returns it.

Retries by the VM:

- `VM::instantiate` hits function-slot pressure, and the freed module's
  finalizer calls the same VM. The VM drops its mutex for the recovery, with
  no deadlock.
- A marked reservation failure under a VM mutex. The entry point recovers
  and reruns the instantiation once. A second marked failure returns plain
  `RefHeapFull`, after at most four reservation attempts.
- A marked reservation failure while a host finalizer on another thread
  holds a claimed group with function slots. The recovery does not wait for
  that group. It runs one module collection and returns, and the rerun
  returns plain `RefHeapFull`. After the finalizer ends, a new call
  succeeds. Seam: a host finalizer latch.
- A named core module, through `VM::registerModule`, and a named component,
  through `ComponentVM::registerComponent`, each hit a marked reservation
  failure. The VM recovers and reruns once, with no second validation or
  JIT attach, and the start function runs once. The name is visible only
  after the rerun succeeds.
- A finalizer that the recovery of a named registration runs registers the
  same name in the shared store through `StoreManager`. The rerun returns
  `ModuleNameConflict`, and the start function never runs.
- The same test for a named component through
  `ComponentVM::registerComponent`, with a finalizer that registers a
  component of the same name. The rerun returns
  `ComponentRegistrationConflict`, not `ModuleNameConflict`, and no start
  function of the unit runs.
- An injected failure of the ownership record of a named registration,
  through the replaceable global `operator new`. The call returns the error,
  the start function never runs, and the name is never visible.
- A store link failure after the start function of a named registration.
  The start function ran once, the name is never visible, and the VM frees
  the record. If the start function made the instance escape, the instance
  waits for the collector.

Reservations, filters, and releases in the pressure loop:

- Seam, a host finalizer on a latch: thread B holds an instantiation batch
  while its start function blocks. Thread A runs pressure at exhaustion. A
  returns `RefHeapFull` without a wait for B, and its report gives B's
  reserved slots apart. After B fails and returns the batch, a retry by A
  succeeds.
- Thread B returns an unused batch while thread A waits in step 5 for
  counted work. The return is a progress event, A wakes, and its retry
  succeeds.
- A start function at lock depth zero calls a host function that creates a
  standalone function under pressure, while its outer instantiation holds a
  batch. The inner reservation does not wait for that batch and returns
  `RefHeapFull` or succeeds.
- Seam, a host finalizer on a latch: thread B claims an older store close
  with no function slot and blocks in its callback. A later group with
  function slots is queued. Thread A's pressure skips the close, claims the
  group, and succeeds with no wait for B. On one thread, a queued close with
  no function slot stays queued after the round.
- A module owner release that adds a node to the pending list after the cut
  of the first round. The next round sees `UnconsideredPending` above zero,
  runs another collection, and the retry succeeds.
- A module owner release adds a node to the pending list, and its last pin
  drop deletes it at once before any cut. `UnconsideredPending` is zero
  again. A later pressure failure with an empty pending list and no
  tombstone runs one collection, not one per round, and returns
  `RefHeapFull`. One thread, no seam.
- A `releaseRef` that makes a pending module unreachable between the first
  qualifying cut and the exhaustion decision. Pressure can return
  `RefHeapFull`, and an immediate retry by the caller succeeds.

### §8 Exceptions

- An exception caught with `catch_ref` in a loop is freed with its payload
  vectors, and memory does not grow.
- Under exception-slot pressure, `catch_ref` in another module catches an
  ordinary `throw` with a released module's tag. The collection keeps the
  tag's module and the payload.
- A reused exnref from `throw_ref` crosses a compiled-to-interpreter unwind
  during a collection. The exception and its tag's module survive.
- A host callback during an unwind enters a second executor that throws and
  catches. The outer unwind record stays intact.
- A `catch_all_ref` in C keeps an exception whose tag module M was released.
  M is freed after the exnref is gone.
- A mixed-mode unwind drops compiled frames while the pending exception
  record is the only reference to an exception and its tag's module. A
  collection keeps both.
- A mixed-mode unwind drops the last frame of the importer that pins the
  tag's provider. A collection condemns the importer before the catch, and
  the provider is released. The provider lives until the handler gets the
  values, also with a payload funcref.
- A compiled `catch_ref` with no other root for its payload and new exnref,
  and a safepoint right after the dispatch. Both survive.
- A `kCatchPop` takes a pressure collection between its payload write and
  its exnref write. The collection reads only null or written slots.
- A `kCatchPop` whose exnref allocation fails traps with `RefHeapFull`. No
  handler runs, and the record is clear.
- One injected payload allocation failure, once in the reservation and
  once in the constructor, through an interpreted and a compiled catch.
  Each traps with `RefHeapFull` and `AllocationFailed` in turn. An outer
  registration's pending exception survives. Synchronous, no seam.
- Seam `PressureRetry`: a compiled `catch_all_ref` with a one-slot reference
  buffer catches an exception whose tag comes from a released module. The
  collection at the exnref allocation keeps the exception, its payload, and
  the tag's module.
- Seam `PressureRetry`: a compiled typed `catch_ref` with an `i32`, a
  `v128`, a funcref, and a struct reference in its payload. Numbers arrive
  in the output buffer and references in their slots, and the collection
  keeps every reference.
- A `throw_ref` of an exnref caught by `catch_ref` allocates no exception slot
  and yields the same reference word.
- The S1 test of the compiled catch and rethrow (S1 §13 §6) runs again
  from S2 commit 3, with exceptions that the collector owns.
- With the exception partition full and no pending module, a `catch_ref`
  runs an object collection, and the retry succeeds.
- A never-escaped module catches its own exception with `catch_ref` and
  drops the reference. Its owner release deletes it at once, and its node
  entry is reused. The next sweep destroys the exception slot with no read
  of its tag or node, under AddressSanitizer. The stale id resolves to no
  node.
- On one thread with no seam, an exception of a C++-owned module escapes to
  a global of another module. The owner is plainly deleted, then the guest
  runs `throw_ref` on the exception, in the interpreter and in compiled code.
  It traps and reads no freed tag, under AddressSanitizer.

### §9 Compiled code and lazy JIT

Tail calls, in AOT and JIT where stated. In each case the test removes the
other references to the module and a collection runs while the callee runs.
The module lives until the call returns through it.

- In AOT and JIT, LLVM declines a cross-module `tail` hint. X calls A's `f` with
  no parameters, and `f` tail-calls B's `g` with 16 `i64` parameters. So `g`
  needs stack arguments that `f` lacks. On x86_64 and aarch64, a compiler test
  in `test/llvm` disassembles the code of `f` that each configuration made. It
  finds a call, not a jump, at the call of `g`. On other targets, the test log
  says that the lowering was not checked. A has no other owner. It survives a
  module collection while `g` loops, `g` returns through `f`, and a later
  collection frees A.
- The declined chain of the previous test also traps in `g`, in a second case.
  A then leaves the kept list, and a later collection frees it.
- In AOT and JIT, A's local `return_call` to `g` with another prototype runs
  the `tail` fallback, and `g` tail-calls B with `musttail`. A module
  collection runs while B loops.
- In AOT and JIT, two functions with different parameter types tail-call each
  other a million times through `return_call_indirect`, first in one module and
  then across two. The types fit the argument registers, so the baseline passes
  on the same target. S2 passes too, and the kept list has at most one item per
  module. A host function that the loop calls reads the address of a local at
  the first and the last iteration of one function. The two addresses are
  equal. A declined hint in the loop adds a frame in each pass, so each call
  site of the loop honored its hint. On x86_64 and aarch64, the disassembly
  of each site also shows a jump.
- For AOT and JIT on each target, the test log records whether the tests of
  this list saw an honored hint and a declined hint.
- Seam: the test-binary replacement of `operator new` fails the growth of the
  kept list at a cross-module tail call. Only the table entry holds the
  callee. The call traps with `AllocationFailed` and never enters the callee.
  The list is back at the length of the entry. The entry is cleared, and a
  collection frees the callee's module. In a second case the growth succeeds,
  and the chain returns normally.
- In AOT and JIT, a chain mixes an honored hint, a declined hint, and an
  executor fallback to an interpreted callee. The only reference to a struct
  is the argument of each tail call. A module collection runs at each entry
  poll. The struct survives, and every native frame returns into a live
  module, under AddressSanitizer.
- An outer entry keeps A on the kept list under a declined hint. A host
  function that the chain calls invokes C. C adds itself to the kept list
  under a declined hint and traps. The host function ignores the error and
  returns. A module collection frees C but not A, and the outer chain returns
  through A.
- One entry tail-calls through 1000 distinct released modules in a cycle,
  many times. The kept list holds 1000 items and keeps each module. After the
  entry returns, a collection frees all of them.
- In AOT and JIT, X calls A's `f` through a table, `f` calls a local numeric
  `g`, and `g` tail-calls B. A module collection runs while B loops, and `f`
  resumes in A.
- In AOT and JIT, a module with a cross-module tail call has an inline
  `call_indirect` fast path to a local function that tail-calls B. A module
  collection runs while B loops.
- In AOT and JIT, a function tail-calls a numeric function of another module
  through `return_call_indirect` and through `return_call_ref`. For
  `return_call_indirect`, another thread overwrites the table slot. For
  `return_call_ref`, the test drops the last spare root of the funcref. A
  module collection runs while the callee loops, and the callee's module
  lives until the call returns.
- An importer tail-calls a never-escaped provider through a numeric import.
  A collection condemns the importer, and the running provider is released.
  The provider lives until the call ends.
- The imported `return_call` fast path with a compiled callee takes the
  direct branch. Another thread releases the owners of the importer and of
  the provider, and a module collection runs while the callee loops. The
  provider lives until the call returns.

Fallbacks and exceptional returns:

- A `call_indirect` to an interpreted callee takes the executor fallback,
  and another thread clears the entry and releases the callee's module. The
  callee runs on a live module.
- Best effort: a `call_indirect` falls back while another thread overwrites
  the entry after the symbol probe. The call runs one of the two functions
  on a live module.
- In AOT and JIT, a direct foreign compiled call and a `musttail` chain each
  throw with an imported tag. The tag's module escapes, no result check runs
  on the exceptional edge, and a later collection keeps the exception.
- In AOT and JIT, module A calls a `() -> ()` function of module B by its
  direct symbol. B throws a tag that module C provides, and only B's frame
  pins C. The exceptional edge in A runs the transfer check, so C escapes.
  Another thread releases B and C while the unwind runs, and a collection
  keeps the tag. ASan reports nothing. Best-effort race: no seam.
- In AOT, JIT, and the interpreter, a guest passes a funcref of its own
  module to a standalone host function and to a host function of a module
  with no node. Each host function returns a funcref of a third module.
  The check runs on each call, so the guest module and the third module
  escape. A debug build asserts that no compare treats two zero ids as one
  node. The module with no node is built while the test-binary replacement
  of `operator new` fails the heap part, as in §10. Then the heap starts.

Arguments and spans at a miss:

- Under lazy JIT, a start function calls a local function, and through an
  imported table a function that its active segment wrote. Another thread
  calls through that table before `registerInstance`. Every call runs
  interpreted and returns the right result. A miss after the binding
  compiles. Best-effort race for the other thread: no seam.
- Under lazy JIT, two threads call a function of a new module in a loop,
  one by its export name and one through a table, while the VM runs
  `registerInstance`. Each call either runs interpreted or compiles
  through the installed record. No TSan job can run this test, so a review
  check covers the atomic access to the record pointer. Best-effort race: no
  seam.
- The `operator new` replacement fails each allocation of
  `registerInstance` in turn. The registration succeeds, the name is
  visible, and every call runs interpreted. A later instantiation of the
  same module binds and compiles. Seam: `operator new` fails a chosen
  allocation.
- Under lazy JIT, the VM instantiates one AST module, and a provider table
  holds a funcref of that instance. The VM instantiates the AST module
  again, so the first instance stays only through the table. Both
  instances compile on a miss through one shared JIT state. Then the test
  clears the table, and the first instance is deleted. The second one
  still calls its compiled code. In a second run the VM deletes the second
  instance first, and a call through the table still works. The code goes
  only after both instances go. ASan reports nothing. Synchronous, no seam.
- Under lazy JIT, A and B are two instances of one AST module. They have
  different values in their globals and memories. A calls `f` locally,
  so the shared cache holds its address. Then B calls `f` locally for the
  first time, once by `call` and once by `return_call`. Each call hits the
  cache and returns the values of B, not of A. Synchronous, no seam.
- The `operator new` replacement fails a chosen allocation of the miss of B
  on `f`. B's call takes the fallback or traps, and the cache stays empty.
  Then A misses, compiles, and publishes. Later calls of A and B hit the
  cache and run the compiled code. Seam: `operator new` fails a chosen
  allocation.
- Best effort, because no seam holds the window between the load and the
  store of the cache. A and B miss on `f` at the same time. The
  `operator new` replacement fails one allocation of B's miss. The cache
  ends with A's address, never null, and each later call hits it.
- Best effort, because no seam holds the materialization: in lazy JIT, the
  only argument of a call is the only reference to a struct, at a compiled
  miss of a local call and of a local `return_call` with an empty cache, at
  `proxyCallIndirect`, and at `proxyCallRef`. Another thread forces a
  collection while the caller materializes the callee in its `NativeScope`.
  The callee reads the struct.
- Compiler tests check the three spans of a materializing site and the one
  span of each resolved direct path. They also check that a compiled miss
  pushes its miss record before `kFuncGetFuncSymbol` and pops it on both
  edges. On the compiled edge, no call comes between the pop and the callee.
  A call that can collect in the first or third span fails a test. A first
  span that ends before the root holds the reference also fails. The C++
  side uses the no-safepoint depth of Overview §6. These static checks and debug
  assertions need no seam.
- Best effort, because no seam holds the materialization: in lazy JIT, two
  modules that share one engine miss at the same time on two threads. Both
  calls run the compiled code, with no deadlock.

### §10 Host modules, `unique_ptr` modules, and the C API

- A plain C++ delete of an unregistered module works. A debug build asserts
  on a plain delete of a module with an import pin.
- `addHostFunc` on a registered host module fails with `WrongVMWorkflow`. So do
  the C API adds of a function, a table, a memory, and a global. The caller then
  adds each refused object to a module that is not registered, and it works.
  Each refused add returns an error and leaves the caller the owner. The
  function is standalone, and a table already holds its reference, so
  `Published` is set. Its type and `Published` stay after the refusal. The
  table and the global have no module and hold a struct, and a collection
  between the refusal and the second add keeps the struct. In a second run,
  the test-binary replacement of `operator new` fails the first add of each
  object instead, with the same checks. LSan reports no leak.
- Two executors retain one struct. A release by value on one returns `true`
  and leaves the other's root, and a second release returns `false`. One
  executor that retains a struct twice can release it twice, each time with
  `true`, and the third returns `false`.
- An exnref is null through the plain getter and retained through the
  `*Retained` getter. A funcref from the `*Retained` getter keeps its module
  after another thread overwrites the slot.
- A host callback in an outer `execute` makes a nested `*Retained` call,
  uses and releases the result, and collects. The nested result stays valid
  until its release, and the outer result reaches the outer caller.
- A compiled guest returns a struct as `externref` through
  `extern.convert_any`, and the host releases it per value. Repeated calls
  with a short output buffer do not grow the host roots.
- On one thread with no seam, a plainly deleted module's funcref stays in the
  table of a live module, and no module is pending. A call through it traps. The
  tombstone count is above zero, so each cut selects a module collection (§5).
  Each one keeps the tombstone, because the table holds it, and its slot is not
  reused. After the entry is cleared, the next module collection frees it, the
  tombstone count is zero again, and the slot is reused with a higher
  generation.
- The baseline test `StaleReference` (`test/runtime/ReferenceTest.cpp`) deletes
  a host function whose reference a table holds. In S2 the table keeps the slot
  as a tombstone. So the call through the element still traps, but the next
  function gets another slot, and the test asserts that.
- A tombstone keeps its type, each case apart from the dispatch trap.
  `ref.test`, `ref.cast`, `ref.eq`, a table type check, and typed host
  argument validation see a function of its type. `call_ref`, a tail call,
  `getFuncInst()`, a conversion to a function context, and a conversion to
  a `wasm_func_t` trap or give null. A `*Retained` getter returns it.
- Best effort: a table roots a funcref. One thread runs `ref.test` and
  `WasmEdge_TableInstanceSetData` with it, while another thread plainly
  deletes its module. Every type result stays true, and no call runs.
- `operator new` fails the type table's registration of a standalone host
  function. The factory fails, and the function slot reservation returns.
- A standalone host function is published in a table before adoption.
  Adoption keeps its `TypeId`, and `ref.test` gives the same result before
  and after.
- A table and a struct hold the reference of a standalone host function. The
  host deletes the function, and its finalizer runs once. A call through each
  copy traps, and `ref.test` still succeeds. After both copies go, a module
  collection frees the slot. A function that was never published frees its
  slot at the delete.
- The same delete runs in a host callback under a VM mutex. A call through the
  table then traps in that callback, and the finalizer runs after the entry
  point drops the mutex.
- The same delete runs under a VM mutex, so its destructor waits on the
  deferred-delete list while three module collections run. A call through the
  table traps in each of them, and no sweep frees the slot. After the entry
  point drops the mutex, the destructor runs once. A later sweep frees the slot,
  and only then can a new reservation get it.
- A plain delete with no pending node and no tombstone before it. When its
  destructor returns, the tombstone count and the progress generation rise.
  The next cut selects a module collection with an empty cohort, which
  allocates no group record. It or a later one frees the tombstone.
- A function-pressure loop with only tombstones as free capacity (see §7).
- A `std::unique_ptr` owner and a `throw_ref` of its escaped exception (see
  §8).
- The test-binary replacement of `operator new` fails the heap part, so a
  module has no node. `WasmEdge_ModuleInstanceDelete` deletes it at once,
  with no leak. Store registration and adoption into VM ownership return an
  error.

### §11 The Wasm C API

Instances and stores:

- A Wasm C API instantiation with no start function puts a new function into
  an imported table through an active element segment, and a later data
  segment fails. The function stays callable, and its import shims live.
- A failed `wasm.h` instantiation whose start function stores its funcref in
  an imported table and traps. A later call through the table into an
  imported host function works.
- A successful, non-escaped `wasm.h` instance with an imported host function
  is deleted at once, as is a shim that loses its last importer edge, with
  no assertion. The `wasm.h` store is deleted before a failed and a
  successful instance are finalized, and finalization does not touch it.
- The baseline tests `FailedInstantiationReleasesImports` and
  `FailedInstantiationReentersFinalizer`
  (`test/api/APIWasmCRegressionTest.cpp`) expect a later failed
  instantiation to release the first failed module, which `FailedMod`
  kept. In S2 the first module escaped through the argument of its start
  callback, so it waits for a module collection. Each test runs the public
  collect call after the later failure. The collection frees the first
  module and its shims, and the drain of the collect call runs the import
  finalizer. In the second
  test that finalizer fails a nested instantiation, and the function that
  the nested start function stored in the table stays callable.
- A Wasm C API store is deleted while its module's funcref lives in another
  store's table. A call through it to a host callback with a reference
  argument traps without running the callback. When the last holder, an
  alias in another module, drops, the callback environment is finalized
  once.
- `wasm_store_delete` with leftover `wasm_instance_t` wrappers and two
  mutually importing instances. The delete destroys the wrappers, and a
  collection frees both modules and the backing block.
- On one thread with no seam, a callback closes its own store through an
  executor with no VM mutex, then makes another API call before it
  returns. The delete returns at once. The close runs after the callback
  and the outer call end.
- On one thread with no seam, a callback closes its own store inside
  `wasm_func_call`, once when the call returns normally and once when it
  traps. The function has a reference and a numeric result, and the test
  preseeds both slots. Each call returns the "store closed" trap, whose
  message reads and whose delete does nothing. After the normal return,
  the reference result is null, and the numeric result keeps its value.
  After the trap, both preseeded slots stay unchanged. In a third case,
  the callback self-closes, and the test-binary replacement of
  `operator new` fails the reference result conversion. The call returns
  the "store closed" trap, both slots stay unchanged, and ASan reports no
  error. A start function closes its store during `wasm_instance_new`,
  which returns null and stores the "store closed"
  trap in `*trap`. Each close runs after the outer operation ends, and the
  operation reads no freed state.
- Seam, the host-function seam of S1 §13: a callback under the mutex of VM A
  deletes store S, while a callback of S on another thread blocks on a latch
  and then invokes A. Both finish, and S closes after both.
- The test preseeds the reference and numeric result slots of a
  `wasm_func_call`. In one case a callback closes its own store. In the
  other, with the host-function seam of S1 §13, another admitted operation
  closes the store. In each case the reference slots hold null, the
  numeric slots hold their values, and no other caller storage changes.
- On one thread with no seam, no other wrapper keeps a store, and a start
  callback deletes it. `Instance::make` finishes with the store object
  alive, and the close runs after it.
- On one thread with no seam, `wasm_func_call` calls a host function whose
  callback deletes its own store and returns a funcref. The C adapter
  converts the result before its commit. Under ASan, the result is a valid
  reference or null. The same test runs through the C++ `Func::call`.
- On one thread with no seam, a callback closes its own store and then
  calls, in separate cases, `wasm_trap_message`, `wasm_trap_trace`, and
  `wasm_trap_origin` on a trap of that store, and `wasm_instance_exports`
  on an instance of that store. Each staging succeeds, and each adapter
  commits with the close pending. The calls give empty vectors and null.
  ASan reports no double free, and LSan reports no leak of message bytes,
  frames, or a backing array. The close destroys the export views once.
- On one thread with no seam, a callback closes its own store and then
  calls `wasm_memory_data` on a memory wrapper of that store. It gets
  null, and the close runs after the callback.
- C++ only, on one thread with no seam: a callback closes its own store
  and then calls `Global::get` on an i32 global and on a funcref global.
  It gets the i32 value and a funcref `Val` with a null `Ref`. Then a
  second thread makes the same C++ calls and is refused. The test orders
  them as the refused-entry test of "Host callbacks" does. The calls give
  0 and a funcref `Val` with a null `Ref`. The refused calls run while an
  admitted operation of the callback thread still holds the wrapper. ASan
  reports no read of the wrapper after the refusal.

Views, references, and wrappers:

- While a Wasm C API store is open:
  - An exported function view keeps its module alive after the
    `wasm_instance_t` is deleted, and a later copy of the view works.
  - A `wasm_ref_t` from `make_funcref` of a failed instantiation keeps its
    module alive, and a call through it works while the module is pending.
  - The same holds for a view that a failed start function gave the host, after
    a later failed instantiation in the store, and for a view that a later call
    into the failed module returned. These are the baseline tests
    `FailedStartCallbackKeepsModule` and `FailedModuleViewFromCallKeepsModule`
    of commit `52102868f`.
  - The baseline tests `ReleasedFuncLeavesTable` and
    `ReleasedInstanceLeavesTable` store a function in a table and delete its
    last handle or its instance. At `e4284a28a` the element then reads as null.
    In S2 the table keeps the function and its module. So `wasm_table_get`
    returns the function, and a call through it works, also after a new function
    or instance exists.
  - A tag view of an instance outlives its `wasm_instance_t`. After a module
    collection, `wasm_extern_type` on the view and an import of it into a new
    instance read live memory. ASan reports nothing.
  - A host-created table, imported through a real temporary shim, holds its
    importer's funcref. After the table wrapper and instance are deleted,
    one collection frees the importer, the shim, and the table's module.
- On one thread with no seam, the test-binary replacement of `operator new`
  fails the pin holder of the second view of `wasm_instance_exports` on an
  instance with three function exports. The call returns an empty vector.
  The first view is unlinked and its pin is released, so the module's
  async pin count returns to its value before the call. A second case runs
  the same failure after a callback closed the store, and the close runs
  once. ASan and LSan report no error. The unit test of the narrow
  lifetime word covers the pin overflow (§1).
- On one thread with no seam, `wasm_instance_new` gets two wrapper imports:
  a view whose exporter's owner was released, and a funcref wrapper from a
  table read whose defining module's owner was released. Each instantiation
  fails with the pending-provider error, and `wasm_func_call` through each
  wrapper works.
- Each copy from `wasm_ref_copy` and `wasm_val_copy` of one funcref adds one
  root, and its delete removes it. After the delete of the source, a call
  through the copy works. The test-binary replacement of `operator new` fails,
  in separate cases, the wrapper allocation and the root add of a copy. The copy
  returns null, the root count does not change, and the source works. A store
  close with a source and a copy made in a callback releases both roots, and
  LSan reports no leak. A guest struct returned as `externref` becomes a null
  reference with no root.
- For a function, a table, a memory, a global, a foreign object, a trap, an
  instance, a module, a tag view, and a `wasm_ref_t`, a `*_copy` call
  returns a new pointer that `*_same` finds equal to its source. The delete
  of the source leaves the copy valid. Host info set through the copy does not
  show through the source, except for a foreign object, where it does. Each
  finalizer runs once. The
  `WASM_DECLARE_REF_BASE_TEST` cases of `test/api/APIWasmCUnitTest.cpp`
  pass. ASan reports nothing.
- With the host-function seam of S1 §13, `wasm_func_call` commits a
  normal result, and another admitted operation closes the store right
  after the commit section, before the call frees its unused failure trap.
  ASan reports no double free, and the close does not see the trap. The
  test runs through `commitC` and `commitCpp`.
- On one thread with no seam, the test-binary replacement of `operator new`
  fails, in separate cases, the failure trap allocation, the staging
  allocation, and the second result conversion of `wasm_func_call`. The
  first two return the "out of memory" trap before the guest runs. The
  third returns the failure trap after the guest effects. In each case the
  result is never null, `results` is unchanged, and no wrapper or root
  leaks.
- On one thread with no seam, a funcref global holds a non-null funcref.
  The test-binary replacement of `operator new` fails, in separate cases,
  the root add and the wrapper allocation of a read. `wasm_global_get`
  leaves a preseeded `*out` unchanged. C++ `Global::get` returns a funcref
  `Val` with a null `Ref`. No root leaks.
- On one thread with no seam, a callback closes its own store. Then the
  test-binary replacement of `operator new` fails the wrapper allocation
  of a `wasm_global_get` on a non-null funcref global of that store.
  `*out` keeps its preseeded sentinel, and no root leaks. C++
  `Global::get` in the same state returns a funcref `Val` with a null
  `Ref`. With no allocation failure, the same C call writes a funcref
  `wasm_val_t` with a null reference.
- On one thread with no seam, the public `*_same` calls compare equal for
  a `wasm_ref_copy` of a funcref, a second read of one funcref, and a
  foreign reference read through a box in another store. A host-info
  change does not change the result.
- Seams `TracerPause` and the host-function latch of S1 §13: a callback
  converts a result while marking runs and a close of its store is
  pending. The root and the wrapper stay consistent, and the close
  releases both.
- Best effort under TSan: two alias wrappers of one funcref global, an
  exported view and a view from a second `wasm_instance_exports` call, set
  and get it on two threads. Each read gives a written funcref or null,
  and TSan reports no race on the reference word. The same test on an i32
  global orders the accesses with a mutex, as the documentation requires.
- On one thread with no seam, a memory wrapper and an alias wrapper of the
  same memory grow it in turn. After each grow, `wasm_memory_data_size`
  and `wasm_memory_size` through the other alias report the new size.
- Best effort: two threads make calls on one block at once, with
  reentrant conversion in their callbacks. The retained roots and the
  manager stay consistent. In a debug build, a second thread that calls
  `wasm_module_new` on a store while another instantiates in it asserts.

Host objects and host info:

- On one thread with no seam, the box of a host object of store A stays in a
  guest table of store B, and A closes with the last handle. A conversion back
  gives a null reference and reads no freed memory.
- On one thread with no seam, a `wasm_foreign_new` object with no
  `set_host_info` call is boxed into a guest table and read back. The read gives
  a wrapper with null host info, and `wasm_ref_same` with the source is true.
  After the delete of both wrappers, the same entry reads as null.
- An extern box from `WasmEdge_ValueGenExternRef` converts in `wasm.h` to a
  null reference with no read. A `wasm_foreign_t` externref read in a second
  store is usable after the close of the first.
- On one thread with no seam, `WasmEdge_ValueGetExternRef` of a box with
  the Wasm C API tag returns null, before and after the last handle is gone. A
  `wasm.h` conversion of a default-tag box gives null.
- On one thread with no seam, an `externref` table of store B holds four
  values. They are a guest null, a guest struct from `extern.convert_any`, a
  box from `WasmEdge_ValueGenExternRef`, and a box whose last handle is gone.
  `wasm_table_get` gives null for each. An `externref` global with each value
  overwrites a preseeded `*out` of `wasm_global_get` with a null reference.
- On one thread with no seam, a function, a table, a memory, and a global
  wrapper each fail a conversion to `externref`, in the source store too.
  `wasm_table_set` and `wasm_table_grow` return false, `wasm_global_set` leaves
  the value, `wasm_table_new` and `wasm_global_new` return null, and
  `wasm_func_call` returns a `FuncSigMismatch` trap before the guest runs. A
  callback that returns such a wrapper as `externref` fails with
  `HostFuncError`, and the call traps. No trap names `RefHeapFull`. A
  non-nullable `externref` table keeps its old entry. For two function wrappers,
  each `wasm_table_set` on an `externref` table returns false, and the entries
  stay null. The baseline test `GlobalKeepsReleasedRef` sets an `externref`
  global to the wrapper of another global. In S2 each such set leaves the value
  unchanged, and the test asserts that. The finalizer of its host object then
  runs at the delete of the first global wrapper, not at the refused set. The
  baseline test `PassedRefIsFinalized` passes with no change.
- On one thread with no seam, a guest table holds the box of a `wasm_foreign_t`
  with a counting host-info finalizer. The delete of the last handle runs the
  finalizer once, before store close. The finalizer reads the table and gets
  null, and so does a read after it. The baseline test
  `ReleasedForeignLeavesTable` passes with no change.
- On one thread with no seam, `wasm_global_set` stores a `wasm_foreign_t` with a
  counting host-info finalizer in an `externref` global, and the test deletes
  the handle. The finalizer has not run, and `wasm_global_get` gives the object
  with its host info. The test deletes the wrapper of that read. A refused set
  changes nothing. In separate cases, a set to null, the delete of the global
  wrapper, and the store close each run the finalizer once. In another case the
  handle is of a second store, which closes before the read. The read still
  gives the object, and ASan reports no error. The same runs with
  `wasm_global_new` in place of the first set.
- On one thread with no seam, G2 is a copy of global wrapper G1. The test sets
  object Y through G1 and deletes its wrapper of Y. A read through G2 gives Y,
  and the test deletes the wrapper of that read. After the delete of G1, the
  finalizer of Y has run once, and a read through G2 gives null. In a second
  case G2 is made after the set. Then a read through G2 still gives Y after the
  delete of G1. The test deletes the wrapper of that read, and the finalizer
  runs once at the delete of G2.
- On one thread with no seam, `wasm_global_set` stores a function of module M in
  a mutable `funcref` global. A guest overwrites it with null. After the owner
  release of M and the delete of every other wrapper of M, a module collection
  frees M while the global wrapper lives.
- On one thread with no seam, the example of "Host objects and host info" runs.
  After the set through C, the wrappers W and C, the wrapper from the earlier
  read, and a new read all give H2. The finalizer of H1 ran once, before the
  setter returned. The finalizer of H2 runs once, at the delete of the last
  wrapper, and the table entry then reads as null.
- On one thread with no seam, a guest of A passes the box of F to a host
  function of B. The callback keeps a `wasm_ref_copy` W3 of its argument. The
  test deletes every wrapper of F in A, and A closes. The finalizer has not run,
  and W3 still gives the host info. B boxes W3, and the box round-trips through
  a guest to a wrapper equal to W3. The delete of the last wrapper runs the
  finalizer once. The later close of B runs no finalizer.
- On one thread with no seam, the test-binary replacement of `operator new`
  fails the wrapper allocation of a read of a boxed host object. The read drops
  its handle. A later read of the same box succeeds, and the finalizer runs once
  at the last handle.
- On one thread with no seam, one host object is boxed in two stores. Both
  guests hold the same box, and the count of live extern boxes rises by one.
  After the last handle is deleted, the count is back, and each guest entry
  reads as null.
- On one thread with no seam, a test-binary allocator hands out the last freed
  block first. The test boxes and deletes a host object, and makes a new one. It
  reads both foreign object addresses through the private header of S1 §10. If
  they differ, the test skips. The old guest entry still reads as null, also
  after the new object is boxed, and the new object compares unequal to every
  other live object.
- On one thread with no seam, the test-binary replacement of `operator new`
  fails the foreign object of `wasm_foreign_new`. The call returns null, and
  LSan reports no leak.
- A `wasm.h` host info finalizer set after the link runs once, at the last
  release or at store close for a wrapper still open.
- Best effort under TSan: a host object has host info P. Thread A reads its box
  in a loop and deletes each wrapper that it gets. Thread B deletes the only
  other handle. Each read gives null, or a wrapper whose host info is P. After
  the first null, every read gives null. The finalizer of P runs once, after the
  last wrapper is gone.
- A unit test calls the new `RefHeap` function on a live box with a function
  that returns false. The result is null, and the box stays. With a wrong tag or
  an ended generation, the function is not called.
- Best effort under TSan: two threads set and read the host info of one host
  object through two copies. Each host-info finalizer runs once.
- On one thread with no seam, the object partition is full of extern boxes, so
  the box construction inside `RefHeap::boxExtern` fails for the first boxing of
  a `wasm_foreign_t` with a counting host-info finalizer. The conversion fails,
  and the wrapper stays valid. After one other box is released, the same wrapper
  boxes, and the box round-trips through a guest. The finalizer runs once, at
  the last handle.
- Best effort: two threads box one `wasm_foreign_t` for the first time at
  once. The guest sees one box, and LSan reports no leak.
- On one thread with no seam, a C callback and a C++ callback each make a host
  object with a counting finalizer, return it, and keep no handle. The guest
  stores the result in a table. After the call, a read of the table gives the
  object with its host info. The finalizer runs once, at the close of the store
  of the callback. For a callback that returns one object 1000 times, the handle
  count, read through the private header of S1 §10, rises by one.
- On one thread with no seam, the test-binary replacement of `operator new`
  fails the insertion of a returned host object into the set of the block. The
  call traps with the "allocation failed" message, no result is written, and the
  finalizer runs once. In a second case the callback returns two objects, and
  the second insertion fails. The finalizer of the second object runs at once,
  and that of the first runs at the store close. ASan and LSan report no error.
- On one thread with no seam, a callback closes its own store and gets
  the "store closed" trap. It calls
  `wasm_trap_set_host_info_with_finalizer` on that trap with a counting
  finalizer. Then `wasm_trap_get_host_info` returns null. The counter is 1
  when the outermost call returns, and stays 1 after the trap delete and the
  close. A second run gets the "out of memory" trap from a call through an
  attached runtime copy, with the same result.
- On one thread with no seam, a function wrapper W gets host info A with
  finalizer fA. W2 is a copy of W, and then W gets host info B. fA has not run,
  W2 returns A, and W returns B. The delete of W2 runs fA once. In a second case
  with no copy, the setter runs fA before it returns.
- On one thread with no seam, W is a `wasm_foreign_t` with host info A, and W2
  comes from a read of its box in a second store. Then W gets host info B. The
  setter runs fA once before it returns, and W and W2 both return B. The
  finalizer of B runs once, at the delete of the last of the two.
- On one thread with no seam, `wasm_func_call` gets a `wasm.h` funcref wrapper
  as an `externref` argument. It returns a `FuncSigMismatch` trap before the
  guest runs, and adds no box, root, or pin. After the wrapper delete and its
  module's owner release, a module collection frees the module.

Host callbacks:

- Seam, the host-function seam of S1 §13: a source-bound callback runs on a
  second thread through another VM and blocks on a latch. The first thread
  closes the source store, and the delete returns at once. A call that
  starts while the close is pending traps with `HostFuncError` and does
  not run the callback. The close runs only after the latch opens and the
  call cleans up its wrappers, on the thread that ends the call.
- Seam, the host-function seam of S1 §13: a callback of record R1 is
  admitted and blocks on a latch, and another thread starts to close the
  store. A third thread retries a new top-level call until it traps, which
  shows the cut. Then the latch opens. The callback enters a callback of
  record R2 of the same store, creates an owned wrapper, and returns a new host
  object. All succeed. Close destroys the wrapper and drops the handle of the
  returned object.
- On one thread with no seam, a callback calls itself through another VM
  while `Closing` is clear. Both calls run.
- Best effort, with a second thread that forces collections in a loop: a
  callback reached through an executor with no outer Wasm C API admission
  returns a funcref of its own store and closes that store. The close runs
  at the end of the callback admission. The caller reads a valid result
  and calls it.
- On one thread with no seam, a host finalizer closes a second store. The
  close runs after the finalizer returns, and its own finalizers run after
  the close unit returns.
- On one thread with no seam, a callback closes its own store. The cleanup
  before the last admission release drops the last share of a host info,
  whose finalizer makes a Wasm C API call on another store. The thread is
  at lock depth zero, so the gate runs the finalizer at once, and it
  returns before the ready close starts. The close runs once.
- The same test on an async worker, and again under a VM mutex. The gate
  defers the finalizer. The finalizer and the close each run once, in
  either order, and ASan reports no error.
- A callback deletes its own store, signals thread B, and waits. B calls
  `wasm_global_get` on a wrapper of that store and gets the refused
  result, with its output unchanged. Then B signals back. The callback
  returns, and the close runs once. ASan reports no error.
- A callback deletes its own store, signals thread B, and waits. B calls
  `wasm_foreign_set_host_info_with_finalizer` on a wrapper of that store
  with a counting finalizer and is refused. The finalizer runs once, and
  `wasm_foreign_get_host_info` on the same wrapper gives null. B is at lock
  depth zero, so the gate runs the finalizer on B before the setter
  returns. The callback still holds the wrapper through its admitted
  operation. ASan reports no error.
- The same refusal on an async worker, and again under a VM mutex. The gate
  defers the finalizer, and it runs once later as `Finalizing`. The finalizer
  calls `WasmEdge_AsyncWait` and, in a release build, `WasmEdge_VMCleanup`.
  The wait returns at once, and the cleanup logs an error and changes
  nothing. A death test checks the debug assertion of the cleanup (§6).
- On an async worker, where the gate defers, and on one thread with no other
  seam: the test-binary replacement of `operator new` fails the new record of
  `wasm_foreign_set_host_info_with_finalizer` on a wrapper that holds info A.
  The counting finalizer of the new info runs once before the setter returns,
  and `wasm_foreign_get_host_info` still gives A. The finalizer calls
  `WasmEdge_AsyncWait` on a pending handle and, in a release build,
  `WasmEdge_VMCleanup`. It also runs under a VM mutex. The wait returns at
  once, the cleanup logs an error and changes nothing, and the setter
  returns. A death test checks the debug assertion of the cleanup (§6).
  In a second case the set succeeds and
  replaces A. The last drop of A is deferred, and its finalizer runs once at the
  next drain. LSan reports no leaked record.
- On one thread with no seam, a callback of `wasm_func_call` closes its own
  store. Then the test-binary replacement of `operator new` fails the new
  record of a nested `wasm_foreign_set_host_info_with_finalizer`. The counting
  finalizer runs once before the setter returns. The close stays pending. The
  callback then reads its argument wrappers and returns, and the close runs
  once after the outer call releases. ASan reports no error.
- On one thread with no seam, a callback creates a trap in its own store,
  closes the store, and returns the trap. The call traps, the close runs
  after the cleanup, and ASan reports no error.
- On one thread with no seam, an instance in store B imports host function
  f of store A. A closes, and a call through B reaches f. The call returns
  a trap that B owns, with the `HostFuncError` message, and f never runs.
  The trap delete frees it, and ASan and LSan report no leak.
- On one thread with no seam, an instance in store A imports host function
  f of store B. `wasm_func_call` on A reaches f, which closes B and
  returns a trap of B. The call returns a trap that A owns, with the
  message of the trap of B. The close of B runs after `run` consumed the
  trap, and ASan reports no error.
- On one thread with no seam, a callback closes its own store, and the
  guest calls the same callback again. The callback runs twice, and the
  call returns the "store closed" trap.
- On one thread with no seam, a host function takes two funcref arguments. The
  test-binary replacement of `operator new` fails the second argument wrapper,
  for a C callback and for a C++ callback. The callback never runs. The first
  wrapper is deleted and its root released, and `wasm_func_call` returns a trap
  with the "allocation failed" message. With a pending close from an outer
  callback, the call returns the "store closed" trap. ASan and LSan report no
  error.
- On one thread with no seam, C++ `Func::call` gets a result vector that holds a
  funcref wrapper of the destination store with a counting host-info finalizer.
  In one case the vector has the length of the signature, and in another it is
  shorter. The finalizer reads the vector. It runs once, after the commit,
  and sees every entry hold a new result. The call finishes.
  With a self-close in the callback, the reference results are null. The
  commit displaces the old entry, and its finalizer runs once, at the drop
  before the release. ASan reports no error.
- On one thread with no seam, C++ `Func::call` gets a result vector whose only
  old entry holds the last share of a funcref wrapper of the destination store.
  Its host-info finalizer calls `wasm_store_delete` on that store. The call
  returns no trap. The finalizer runs once, after the commit, and sees the new
  results. The close stays pending until the release and then runs on the
  calling thread. The release clears the new reference results first. The
  caller destroys the vector at scope exit without reading or clearing any
  entry. ASan and LSan report no error.
- On one thread with no seam, C++ `Func::call` gets a vector longer than the
  signature. Its entries hold funcref wrappers of the destination store and of
  an open second store, within and beyond the result count. The callback
  closes the destination store and then traps. In a second case the callback
  closes it and returns normally. In each case every entry beyond the result
  count is unchanged. Within the result count, the entries of the destination
  store are null. On the trap, the entries of the second store within the
  result count are unchanged and stay usable. On the normal return, the commit
  displaces them, each finalizer of theirs runs once at the drop before the
  release, and the entries hold the close results. Then the caller gives up
  each entry of the destination store beyond the result count with
  `release_ref().release()`. It destroys the vector at scope exit. Each
  finalizer runs once. The entries of the second store beyond the result count
  stay usable. ASan and LSan report no error.
- Two threads run C++ `Func::call` on one store. The callback of B blocks on
  a latch. The only old entry of A holds the last share of a funcref wrapper
  of the store, and its host-info finalizer calls `wasm_store_delete`. A
  returns no trap. Its release clears its new reference results while the
  admission of B keeps the close pending. The caller of A destroys its vector
  at scope exit without reading or clearing any entry. Then B finishes, and
  the close runs on the thread of B. ASan and LSan report no error.
- On one thread with no seam, C++ `Func::call` on store A returns a funcref.
  The host-info finalizer of a displaced old entry resets the new result entry.
  It puts a new funcref wrapper of an open store B in that entry and closes A.
  A test-binary allocator that hands out the last freed block first gives the
  wrapper of B the address of the freed wrapper of A. The clear keeps the
  entry of B, and a later call through it succeeds. ASan reports no error.
- On one thread with no seam, C++ `Func::call` returns two funcref results
  into a vector with one extra entry. The host-info finalizer of a displaced
  old entry swaps the two results and closes the store. The clear gives up
  both. In a second case the finalizer moves one result to the extra entry.
  The clear gives up the other, and the finalizer gives up the moved owner
  with `release_ref().release()`. ASan and LSan report no error.
- Two threads run C++ `Func::call` with a funcref result on one new store, in
  a loop. Only the host-info finalizer of a displaced old entry of A calls
  `wasm_store_delete`, once. Then it opens a latch. The callback of B waits on
  that latch, so B is an admitted release path with no close request of its
  own. Both releases see the pending close and race. Each release clears its
  own vector before it lowers the count. The close runs once, and ASan reports
  no error. This test is best-effort.
- On one thread with no seam, C++ `Func::call` on store A gets a mixed vector.
  Within the result count it holds a funcref wrapper of A and one of an open
  store B. Beyond the result count it holds a wrapper of A. The callback closes
  A and then traps. The call returns the "store closed" trap. The entry of A
  within the result count is null, and the entry of B is usable. The caller
  gives up the extra entry. In a second case another thread holds an admission
  on A and closes A, and the call is refused with the same results. In both
  cases, the result count also covers a null entry and the "store closed" trap
  of an earlier call, held as a `Ref`. Both stay unchanged. ASan and LSan report
  no error.
- On one thread with no seam, a host callback of store A blocks on a latch and
  holds the last admission of A. A second thread closes A, so the close is
  pending. A third thread calls C++ `Func::call` on A with a vector that holds
  a funcref wrapper of A within the result count. The call is refused, and it
  returns with that entry null while the latch is still closed. Then the latch
  opens, and the close runs at the release. ASan and LSan report no error.
- On one thread with no seam, a callback of C++ `Func::call` makes a nested
  `Func::call` with a funcref result, a nested `Table::get`, and a nested
  `Instance::exports`. It moves each result into a longer-lived owner, closes
  its own store, and gives each owner up with `release()` or
  `release_ref().release()`. It returns a number, and the outer call returns
  the "store closed" trap. Each wrapper is destroyed once, in the close. ASan
  and LSan report no error.
- With no seam, a host callback on thread B blocks on a latch and holds the
  last admission of store A. Thread C holds an `own<Func>` and
  a `Val` with a funcref of A. It deletes A, so the close stays pending. Then
  it gives up both owners with `release()` and `release_ref().release()`,
  before the latch opens. The close runs on thread B. Each wrapper is
  destroyed once, in the close. ASan and LSan report no error.
- On one thread with no seam, C++ `Func::call` on store A gets a vector with
  a wrapper of store B beyond the result count. A host callback of B, which
  the guest reaches through an import, closes B. The call never reads that
  entry. After the call the caller gives it up with `release_ref().release()`.
  ASan reports no error.
- On one thread with no seam, a host callback of C++ `Func::call` calls
  `release()` on the result vector, which holds only numbers, and frees the
  array. The commit installs a new backing array with the results. In a
  second case the host-info finalizer of a displaced entry calls `release()`
  on the vector after the commit and then closes the store. The release finds
  an invalid vector and clears nothing. The finalizer gives up the released
  entries and frees the array. ASan and LSan report no error.
- On one thread with no seam, C++ `Func::call` calls a function with no
  results, and in a second case one funcref result. Within the result count
  the vector holds a funcref wrapper of the destination store. Beyond it, the
  vector holds 100000 funcref wrappers of a third store C. The callback closes
  C, which frees those wrappers at once, and then closes the destination
  store. The call returns the "store closed" trap, and every entry beyond the
  result count is unchanged. ASan reports no read of a freed wrapper, so the
  release and the clear read no entry beyond the result count. The caller
  gives up each entry. ASan and LSan report no error.
- On one thread with no seam, a host callback of C++ `Func::call` replaces the
  result vector during the invocation. In one case it grows a short vector to
  the full length with funcref wrappers in it. In another it shrinks a full
  vector. The call commits through the path that the new shape needs, and the
  test-binary replacement of `operator new` counts no allocation in the
  commit section. Each displaced old entry is dropped once. ASan reports no
  error.
- In a build with assertions, on one thread with no seam, a call of C++
  `Func::call` gets a short result vector. The test-binary replacement of
  `operator new[]` fails its staged result array. The call returns the "out of
  memory" trap before the guest runs, the vector is unchanged, and no
  assertion fires. A separate case fails the array for old entries in the
  same way.
  In a third case the vector holds a funcref wrapper of the destination store
  and one of an open second store. The replacement waits on a latch in that
  allocation, a second thread calls `wasm_store_delete` on the destination
  store, and then the allocation fails. The close stays pending until the call
  releases, and the call returns the "store closed" trap. The clear gives up
  the entry of the destination store, and the entry of the second store stays
  usable. ASan and LSan report no
  error.
- On one thread with no seam, C++ `Func::call` passes one vector as both the
  arguments and the results. The guest returns its funcref argument. The old
  entry has a counting host-info finalizer and holds its only share. The call
  returns no trap. The result entry holds a new wrapper that compares equal to
  the argument, and the finalizer runs once, after the commit. A later call
  through the result succeeds. ASan reports no error.
- On one thread with no seam, `wasm_func_call` calls a function with an i32 and
  a funcref result. With a result vector of size 1, it writes only the i32.
  With a null `results` and with a null `data`, it writes nothing. The
  test-binary replacement of `operator new` fails the next wrapper allocation,
  and each call still succeeds, because it builds no funcref wrapper. With a
  self-close, the size-1 case writes the i32. LSan reports no leak.
- On one thread with no seam, a call on store A passes a `wasm_foreign_t`
  wrapper of store B with host info H, and the guest stores the externref in a
  table of A. A read of the entry gives H. The test deletes the wrapper of that
  read. A close of B then runs the finalizer of H once, and the entry reads as
  null. In another run, a host-info replacement through the wrapper of B runs
  the finalizer of H, and the entry gives the new host info. In a third run, A
  closes first. A copy of the box in a guest of a third store still gives H
  while the wrapper of B lives. The same runs for `wasm_table_set` on A with
  the wrapper of B. For a callback of A that returns the wrapper of B, the entry
  still gives H after the close of B, and the close of A runs the finalizer.
- Best effort, with a second thread that forces collections in a loop: a host
  callback of a running guest fails the record allocation of
  `wasm_foreign_set_host_info_with_finalizer`, and the inline finalizer waits
  on a latch. A public collect call on the second thread returns during the
  wait. After the latch, the guest reads its references, and ASan reports no
  error.
- On a one-shot worker of VM A, which holds the mutex of A, a host function
  fails the record allocation of `wasm_foreign_set_host_info_with_finalizer`.
  The inline finalizer calls `WasmEdge_VMExecute` on A and on VM B. Each
  returns `WrongVMWorkflow` at once, the setter returns, and the run finishes.
  In a release build the finalizer also calls `VM::getFunctionList` and
  `VM::getActiveModule` on A. They return an empty vector and a null
  pointer with no wait. A death test checks the debug assertion of each
  getter (§11).
- On a one-shot worker of core VM A, which holds the mutex of A, a host
  function fails the record allocation of a host-info set. The inline
  finalizer calls a direct `ComponentExecutor::invoke` on a store with no
  entry. It returns `WrongVMWorkflow` and takes no entry mutex. Best effort:
  a second thread holds an entry of that store whose host callback waits
  for the mutex of A, and the run still finishes.
  The same finalizer at lock depth zero, with no VM mutex held, executes B.
- On a one-shot worker of core VM A, which holds the mutex of A, a host
  function fails the record allocation of a host-info set. The inline
  finalizer drops the last `OwnerPtr` of a component unit U. The drop
  returns at once and takes no entry mutex. The worker deletes U once at
  its completion step 4, after it drops the mutex of A. In a second run,
  on the thread of a synchronous `WasmEdge_VMExecute` of A, U is deleted
  at the deferred-delete drain when the execute returns. Neither run puts
  U on the global queue. ASan reports nothing.
- On one thread with no seam, a callback closes its own store and then calls
  `wasm_global_get` and `wasm_func_call` on wrappers of that store, each as
  nested work. Both give the close results. Then the callback reads its
  argument wrappers and returns. A counting host-info finalizer on a wrapper of
  the store has not run when the callback returns, and it runs once after the
  outer `wasm_func_call` returns. ASan reports no error.
- Best effort: two threads box the same new pointer through
  `WasmEdge_ValueGenExternRef` at once, many times. Each pair gets one box,
  and the count of live extern boxes in the heap rises by one per pointer.
- On one thread with no seam, a callback of store A calls `wasm_func_call` on a
  host function of store B, whose callback calls `wasm_func_call` on a host
  function of A. Each call returns its values. In a second case the outer
  callback of A first closes A, so the close is pending. The call on B is a
  first admission on B and runs. The call on A inside it is nested work and
  runs. The close runs once when the outer call on A releases. In a third
  case the callback of B closes B. That close runs when the call on B
  releases, before the outer call on A returns. ASan reports no error.
- On one thread with no seam, with two attached runtime copies X and Y, a
  callback of store A, admitted through `wasm_func_call` of X, closes A. The
  close is pending. The callback then calls `wasm_global_get` through Y on a
  wrapper of A. The call runs as nested work and returns the value. The close
  runs once when the outer call through X releases. That call returns the
  "store closed" trap of X. Through Y, `wasm_trap_message` reads its message,
  `wasm_trap_copy` returns the same pointer, and `wasm_trap_delete` frees
  nothing. ASan reports no error.
- In a debug build, a copy of the same build that did not attach gets a wrapper
  of store A through `wasm_global_get`. The admission assert fires (death test).

### §12 Components

- A unit with two core modules is released while a module collection
  traces it. The node stays live until the last part goes, and the
  collection sees the node live or `Dead`. ASan reports nothing.
  Best-effort race: no seam.
- A component's second core module needs function slots under pressure.
  The first core module's start function runs once, with or without a
  retry by `ComponentVM::instantiate`.
- On one thread, the batch count of a unit is one less than its parts need,
  through a test component whose last part needs one more slot. The
  instantiation fails with an error not marked as retryable.
- A failed component instantiation leaves a partial core module's funcref
  in a table of an earlier sibling. The unit is deleted at once, and LSan
  reports no leak.
- In one core part, an active segment publishes a function into a sibling's
  table. Then the start function allocates structs until `RefHeapFull`.
  The error is not marked as retryable, and the unit is deleted at once.
- A unit imports a lifted function of a provider unit. The provider's owner
  is released first. The importer still calls the function, and the
  provider is deleted after the importer. A module collection between the
  two deletes reaches the provider's node as a registered node outside the
  cohort (§4), not through the importer. The provider's core reference
  globals survive it. The importer's node holds no module-graph edge to
  the provider.
- A unit whose core module holds a struct in a global is live during a
  collection. The struct stays. After the unit is released, the next
  collection frees it.
- A task on its own OS thread fails a function-slot reservation under
  pressure while its resumer holds the entry mutex. Queued groups have a
  finalizer that enters the locked store. The task claims no group and runs
  no finalizer. It retries once and returns `RefHeapFull`, or it succeeds
  after another thread finalizes. Best-effort race: no seam.
- A host function on a task thread drops the last owner of a core module
  of another VM. The delete goes to the global queue. The next runtime
  entry at lock depth zero on another thread runs it.
- A task parks in a canonical built-in with a struct and a funcref on its
  value stack. A collection runs, and both stay. Another thread resumes the
  task, and it uses both. In a second run, a release of the unit aborts the
  parked task, and a collection runs during the unwind. ASan reports
  nothing. Best-effort race: no seam.
- A `ComponentVM` is destroyed with a queued component launch. The worker
  returns a termination error without running, and the destructor waits for
  the worker count.
- A cancel stops a component call whose guest loop runs on a task thread.
  The call returns `Terminated`, the store is not poisoned, and a later call
  works. The same with `ComponentVM::stop`.
- Two `ComponentVM` objects share a component store. VM A instantiates a
  provider with a suspended async activation, and a unit of VM B imports
  it. VM A is destroyed. Its destructor aborts the suspended task before
  its executors go. VM B then calls a provider function that calls a
  canonical built-in, such as `resource.new`, on a new task. The built-in
  runs on VM B's executor. ASan reports nothing.
- A canonical built-in of a unit is called through `getCoreFunction` with
  no component entry on the thread. It returns `ComponentCannotEnter`.
- A host function runs inside an entry of unit A and calls a canonical
  built-in of a live unit B through `getCoreFunction`. B's store is not
  in the entry's store set. The call returns `ComponentCannotEnter`, and
  B's tasks and handles do not change. The same with a built-in of a
  store in the set, called on a thread that does not run its stack.
- VM A's suspended task in a provider store is the callee of a suspended
  async call from an importer store. VM B enters the importer store while
  VM A is destroyed. The teardown waits for VM B's entry, aborts both
  tasks, and VM B's next call works. Best-effort race: no seam.
- A root thread of VM A ends normally, and in a second run a store delete
  aborts its task, each racing `~ComponentVM` of VM A. The teardown never
  reads a freed thread or store, and the unit owner is deleted once. ASan
  reports nothing. Best-effort race: no seam.
- VM A starts a task in a store-bound nested instance that is its own
  execution root, and the task parks. The owner of the unit is released.
  The unit stays until `~ComponentVM` of A aborts the task. The release of
  the registry's owner hold then deletes the unit owner once, and the
  nested root goes through its owner's `std::unique_ptr`. ASan reports
  nothing.
- A component start function spawns a task that parks, and then the final
  name registration fails because the name exists. The executor withdraws
  the unit, aborts the task, and deletes the unit once. The registry keeps
  no root. The same for a later section that fails after the task parked.
  ASan reports nothing.
- An embedder resets the owner that `ComponentExecutor::instantiateComponent`
  returned, while a task of the unit is parked. The unit stays until the
  task ends, and in a second run until the executor is destroyed. Then it
  is deleted once. ASan reports nothing.
- A directly constructed `ComponentExecutor` starts a task in a provider
  that a unit of a second executor imports, and the task parks. The first
  executor is destroyed while the provider lives. Its destructor aborts
  the task, and a later entry of the second executor on the provider
  works. ASan reports nothing.
- Executor A starts a task in store R, and executor B starts an unrelated
  task in R that parks. An entry of B resumes A's task, so the count of R in
  the registry of B rises to two, and the task ends in that entry. At the
  end of that entry, R leaves the registry of A, and A's owner hold is
  released. The count of B falls to one. B's task stays parked and keeps
  B's hold.
- Executor A starts a task in provider P, and the task parks. An entry of
  executor B resumes it, and P joins the registry of B. The task calls
  `thread.suspend` and parks in a member frame of B. The entry of B ends,
  and B started no task in P. `~ComponentVM` of B aborts the task before
  its executors go, and a later entry of A on P works. In a second run,
  `~ComponentVM` of A comes first and aborts the task. ASan reports
  nothing.
- The test-binary replacement of `operator new` fails the slot reservation
  of a resume by another executor. The entry traps the store with
  `ComponentTrap`, the stack is not resumed, and no registry count
  changes. ASan reports nothing.
- A nested instance of a store definition has a core start function that
  spawns a task, and the task parks before the nested instantiation
  returns. A later section of the outer unit fails. The fresh root leaves
  the registry, the task is aborted, and the unit is deleted once. In a
  second run the outer unit succeeds, and `~ComponentExecutor` aborts the
  task. ASan and TSan report nothing.
- An embedder launches a core function of a unit through a direct core
  handle with `Executor::asyncInvoke`. The `ComponentVM` releases the unit
  while the worker is queued. The worker runs, and the worker deletes the
  unit once before its completion point. In a second run the release
  comes after the handle is `Done` and before the worker completes. ASan
  reports nothing. Best-effort race: no seam.
- An embedder launches a core function of a unit through a direct core
  handle with `Executor::asyncInvoke`, with a funcref of the unit as an
  argument. The result reservation fails at step 3, and in a second run the
  thread start fails at step 5. Each handle is `Done` with its error. The
  launch drops the argument root and the owner hold once each, the root
  first. The owner count returns to its value before the launch. The
  embedder then releases the unit, and it is deleted once. ASan reports
  nothing. Seam: `operator new`, and a subprocess with a thread limit.
- An embedder launches a core function of a unit through a direct core
  handle with `Executor::asyncInvoke`. It passes a funcref of the same
  unit as an argument, and the function returns only an i32. The
  `ComponentVM` releases the unit right after the launch returns.
  The worker deletes the unit once at completion step 4, after step 3
  dropped the argument root. A collection that runs on another thread
  during the worker finds no root into the deleted unit. ASan reports
  nothing. Best-effort race: no seam.
- An embedder launches a core function of a unit that returns a funcref of the
  unit, through a direct core handle with `Executor::asyncInvoke`. It keeps the
  unit owner, waits until the worker completes, reads the result from the
  handle, and calls it. Then it deletes the handle and releases the owner. The
  unit is deleted once, at that release. ASan reports nothing.
- A plugin component instance in a `ComponentVM` runs a host function that
  spawns a task, and the task parks in the plugin root. `cleanup` releases the
  plugin instance. The root stays until the task ends, and in a second run until
  the executor is destroyed. Then it is deleted once. ASan reports nothing.
- In a fresh process, `operator new` fails the controller allocation, as
  in S1 §13. A plugin factory creates a component instance. `ComponentVM`
  registers no plugin instance and logs the error. `registerComponent` of
  an embedder's host-created instance returns `RuntimeInitFailed` and
  links nothing. Its `terminate()` deletes it in place. ASan reports
  nothing.
- With the heap part present, the test-binary `operator new` replacement
  fails the lock block allocation at the first publication of a host-created
  instance. `registerComponent` returns `AllocationFailed` and links nothing.
  A plugin instance in `ComponentVM` is logged and deleted. The embedder's
  instance takes no lock in `terminate()`. ASan reports nothing.
- A plugin returns a derived instance whose destructor records the lock depth
  and tries each entry mutex of the stores its root linked. The instance is
  deleted outermost, by a cascade from an importer, inside an entry, and in
  fallback mode. Each run sees no lock held and every `try_lock` succeeds.
  The destructor runs once, after `detach()`. ASan reports nothing.
- An embedder registers a derived host-created instance P with
  `registerComponent`. It instantiates a unit U that imports a function
  of P, then releases P with `terminate()`. U's import is the only hold
  on P. The embedder launches a core function of U with
  `Executor::asyncInvoke` and releases the owner of U. The worker deletes
  U at completion step 4, and the cascade detaches P. The destructor of
  P records its thread and the lock state. It runs on the worker, with no
  teardown or entry lock held, and before `~Executor` of the launch
  returns. ASan reports nothing.
- An embedder registers host-created root H with `registerComponent`. No thread
  of H is registered and no unit depends on H. H owns a stream whose reader end
  guest G in a sibling store holds. The embedder calls `terminate()`. The delete
  of H locks G's store through the stream link, and `detach()` moves the stream
  into G's store. G then reads the drop of the writer. In a debug build, a plain
  delete of H instead aborts at the `Dead` assert (a death test). ASan reports
  nothing.
- Host-created root H owns a stream and holds its writer end in its host table.
  Guest G in another store holds the reader end. H is released with
  `terminate()`. `detach()` drops H's writer end in step 4 and then moves the
  stream into G's store in step 6. The test asserts that the stream never names
  H as a holder after step 4, and that G sees the writer drop. ASan reports
  nothing.
- A direct `ComponentExecutor` has a registered task parked in a store. The
  inline finalizer of a failed host-info set runs under a core VM mutex and
  destroys that executor. The process aborts before any lock, in every build
  (a death test). A second run destroys the executor outside the finalizer,
  and its teardown aborts the task.
- No core VM has an async worker. A host function of a synchronous
  `WasmEdge_VMExecute` on core VM A holds the mutex of A and destroys a
  direct `ComponentExecutor` that has a registered task parked in a
  store. No `Finalizing` state and no component entry exist. The process
  aborts before any lock, in every build (a death test). A second run
  destroys an executor with an empty registry from the same callback. It
  returns, and the execute finishes.
- A `ComponentVM` owns its component store. It registers a plugin instance,
  runs `cleanup`, which resets the store and registers fresh plugins, and
  then releases the fresh plugin while the store is still open. The unlink
  callback erases the entry. A stale callback from before the reset erases
  nothing. ASan reports nothing.
- An importer keeps instance I alive as a dependent. The owner of I is released,
  so `unlinkAllStores()` takes its snapshot. Before the callback runs, the
  embedder unregisters I and destroys the borrowed component store. The callback
  finds the flag clear and touches no store. ASan reports nothing. Best-effort
  race: no seam.
- A caller task in store S has a subtask in provider P. The teardown of P aborts
  the subtask, and the subtask handle in S keeps the task. A later walk from S
  skips the aborted task and reads no freed store. In a second run, a walk from
  S follows a parked subtask while the owner of P is released. P is deleted
  once, after the walk drops its hold. ASan reports nothing. Best-effort race:
  no seam.
- A plugin with an attached runtime copy provides a component host function. A
  guest call into it, on the entry thread and in a second run on a resumed task
  thread, calls `ComponentExecutor::invoke` through the copy. The nested entry
  fails with `ComponentCannotEnter` before any wait. A built-in that the
  callback calls through the copy passes the store check. In a third run, units
  of two attached copies that share a stream are released at once, and both
  deletes end. TSan reports nothing. Best-effort race: no seam.
- VM B enters a store and resumes a stack that VM A started, while VM A is
  destroyed. The stack spawns a task. When the spawn comes after the cut, the
  entry ends with `Terminated`, the store is not poisoned, and the task never
  runs. In each run the teardown aborts the stack. ASan reports nothing.
  Best-effort race: no seam.
- The test-binary replacement of `operator new` fails the registry insertion
  of `newRootThread` for an async call, an implicit task, a spawn, and
  `thread.new-indirect`. The first three trap the store with
  `ComponentTrap`, and `thread.new-indirect` returns -1. In a second run,
  best effort with no seam, each start comes after the cut of the teardown
  of its executor. Each latches `Terminated`, `thread.new-indirect` unwinds
  the guest call, and no store is poisoned. In both runs the store drops
  the task that each of the first three callers created at its next drain.
  `thread.new-indirect` created no task.
  ASan reports nothing.
- Importer I imports provider R and a sibling provider Q. VM A's
  suspended task in R is the callee of an async call from I, and that call
  also has a suspended subtask in Q. VM B enters Q directly while VM A is
  destroyed. The lock set of the teardown contains Q. It waits for VM B's
  entry and then cancels the subtask. TSan reports nothing. Best-effort
  race: no seam.
- VM B instantiates units that add provider edges to a store root of VM A,
  while VM A is destroyed. The pass reads `Providers` only under the
  root's entry mutex, and each root that it finds stays alive until the
  teardown drops its holds. ASan and TSan report nothing. Best-effort
  race: no seam.
- Host code on a synchronous task thread destroys the `ComponentVM` that
  drives the entry, while the resumer holds the entry mutexes. The process
  aborts with a log line before any wait (death test). The same for
  `cleanup`.
- An async activation parks in a canonical built-in. Its handle completes
  and is deleted. A later call on another `ComponentVM` resumes the task,
  and a cancel of that call stops the task's core loop. ASan reports
  nothing.
- A suspended activation waits for a pipe with no data, with no deadline.
  A handle cancel, `ComponentVM::stop`, and `~ComponentVM` with the
  admitted worker each end the wait within the stop slice. The store is
  not poisoned.
- A synchronous `ComponentVM::execute` calls a host function that waits
  for a pipe with no data before any core call runs. `ComponentVM::stop`
  on another thread ends the call with `Terminated` within the stop slice.
  The store is not poisoned, and a later call works. A direct
  `ComponentExecutor::invoke` with no caller stop state keeps waiting
  until the pipe gets data.
- An async activation parks in a canonical built-in. A direct
  `ComponentExecutor::invoke` resumes the task, and its core loop runs.
  `Executor::stop` of that executor's core executor ends the loop with
  `Terminated`. The same for a task that resumes into `atomic.wait`, which
  the stop wakes. A pipe wait of the direct entry keeps waiting.
- `ComponentVM::registerComponent` from bytes runs a start task that waits
  for a pipe with no data. `ComponentVM::stop` on another thread ends the
  registration with `Terminated` within the stop slice, and the name is
  never visible. The same for the path and AST overloads.
- A named component registration hits a marked reservation failure, and a
  finalizer that its recovery runs calls `ComponentVM::stop`. The rerun
  returns `Terminated` at its first poll, and the name is never visible.
  Synchronous, no seam.
- A host function waits through `waitUntil` on a predicate that nothing
  sets, with no other task. The call returns `ComponentAsyncDeadlock`, or
  `ComponentCannotBlockSync` in a synchronous call, at once, with no
  slice. If `ComponentVM::stop` ran after the call started and before it
  reached the wait, the call returns `Terminated`, and the store is not
  poisoned.
- A registered resumer waits in the scheduler poll, and a parked task
  holds the sole reference to a struct on its value stack. A collection on
  another thread completes, and the struct stays. Best-effort race: no
  seam.
- A unit's core module stores a funcref of its own function in a struct and
  keeps the struct in a global. Another part calls it through `call_ref`.
  The node keeps `Escaped` clear. The unit is released during a module
  collection that traced the struct, and it is deleted at once. ASan
  reports nothing, and the next collection frees the struct. Best-effort
  race: no seam.
- A component imports a definition from the store that has its own core
  module. It instantiates the definition twice, after a sibling core module
  whose start function runs. The batch counts the imported functions twice,
  and the start function runs once, also after a retry.
- A nested component instantiates a core module that its instance
  arguments supply. The batch counts its functions, and every part takes
  its slots from the pool.
- One definition is instantiated with an enclosing environment, and one
  store definition is instantiated as its own execution root. Each has a
  core module. Both join the owner's node and pool, and the node publishes
  `Done` only after the owner's last part goes.
- Unit B imports a function that a nested instance of unit A defines. A's
  owner is released first. B still calls the function, and A's whole tree
  is deleted after B.
- One canonical built-in is exported through two synthesized instances. It
  holds one slot in the unit node, with its canonical `TypeId`. Both
  instances call it. Its module link and type index come from the first
  synthesized instance and do not change.
- On one thread with no seam, a unit has a core instance with a start
  function before an import of store definition D1 under name N. The start
  function calls a host function that unregisters N and registers D2 under
  N. The walk instantiates D1 from the binding table, the batch count
  matches, and D2 is not used.
- On one thread with no seam, a unit instantiates store definition D1. The
  caller then unregisters D1, drops its own share, and registers D2 under the
  same name. The unit still runs a nested export whose types come from D1. D1
  is freed when the unit is deleted, and ASan and LSan report nothing. A
  best-effort run unregisters and registers the name on a second thread in a
  loop while units bind it.
- On one thread with no seam, an embedder takes a core function of the
  active unit through `getActiveComponent` and `getCoreFunction`, and calls
  it with `Executor::invoke`. It reads a funcref of the unit from a core
  table into a host root, and releases the root. The node keeps `Escaped`
  clear, `ComponentVM::cleanup` deletes the unit at once, and ASan reports
  nothing.
- On one thread with no seam, an embedder gets a core module of the active
  unit through `getCoreModuleInstance`. `Executor::registerModule` refuses
  it, and an instantiation that names it as a provider fails. The unit node
  has no import pin, and `ComponentVM::cleanup` deletes the unit at once.
- On one thread with no seam, a unit function returns a struct to the
  embedder through a direct call. The embedder passes the struct into a
  second direct call, which stores a funcref of the unit in it. The
  embedder releases its root, and `ComponentVM::cleanup` deletes the unit
  at once. A module collection after the delete finds no stale field, and
  ASan reports nothing. An outside object passed in is a break of the
  rule, and no test covers it.
- A unit stores its own funcref in a struct, and then drops the struct. A host
  function of another module holds the whole word of the struct as an `i64`
  argument on the value stack. The unit is deleted at once. The test
  instantiates modules until one gets a function in the old slot, a bounded
  number of times. That module escapes, loses its last reference, and is
  released. A module collection traces the struct through the false root. The
  stale funcref field names no slot, so the collection condemns the new module.
  No assertion fires, and ASan reports nothing. After the host function returns,
  a later collection frees the struct. Synchronous, no seam.
- A host function waits through `waitUntil`, and its predicate capture
  holds the last share of a host object. The task is aborted while it
  waits. `clearWait` drops the capture once, and the destructor records
  its thread and lock depth and does nothing else. A second run checks
  that the predicate runs on the pumping thread at a raised lock depth.
- A host function posts a spawn body whose capture holds the last share of
  a host object. The destructor of that object records its thread and its
  lock depth, and does nothing else. The unit owner is released while the
  spawned task is parked. The teardown drops the capture once, in place,
  and the unit delete completes at once. ASan reports nothing.
- Unit B imports a function of nested instance N of unit A. N comes from a
  store definition, so it is its own execution root, distinct from the
  owner of A. Another thread runs an entry of the owner of A. B's
  instantiation locks only the roots of its provider edges, the
  `EntryRoot` of the owner of A does not change, and the other entry ends.
  B's teardown releases the owner hold after the provider edge. ASan
  reports nothing. Best-effort race: no seam.
- VM B runs an entry in provider P, and its host function waits on a test
  latch. VM A starts to instantiate unit U, which imports `x` bound to P.
  The pre-link pass binds P, and `runEntry` waits for P's entry mutex. The
  test rebinds `x` to Q and opens the latch. The walk uses P from the
  binding table. Q's root never enters `EntryStores`, and `x` names Q
  after the instantiation.
- VM B calls `asyncExecute` on registered instance P while VM A
  unregisters P and terminates its owner. The call either returns
  `WrongInstanceAddress` or completes, and P is deleted once, after the
  call. The same with VM B instantiating an importer of P, which returns
  `ComponentUnknownImport` or keeps P until its own teardown. ASan reports
  nothing. Best-effort race: no seam.
- VM A and VM B share provider P. A host function of VM B's entry in P calls
  `getActiveComponent` of VM A. At the same time, VM A runs `cleanup`, which
  releases the last importer of P. In other runs VM A runs
  `unregisterComponent`. The getter returns, VM B's entry ends, and then VM A's
  teardown runs. Nothing deadlocks. Best-effort race: no seam.
- Importer I imports sibling providers P and Q. P creates a stream, I
  lowers one end into Q, and the owner of I is released. VM A enters P and
  writes to the stream in a loop. VM B enters Q and reads, drops, or
  forwards its end. Each lock set contains P and Q through the stream
  link, so the entries run one after the other. TSan reports nothing.
  Best-effort race: no seam.
- Provider R has a parked task whose caller is in importer I, and I has
  another callee parked in sibling provider Q. A direct entry on R traps.
  `runEntry` locks I and Q before its body runs. The abort cancels the
  callee in Q under Q's entry mutex while VM B enters Q in a loop. In a
  second run, the last owner of I is released, and its destructor aborts
  under a set that contains Q. TSan reports nothing. Best-effort race: no
  seam.
- Importer I calls sibling providers R and Q, so one stack holds tasks of
  I, R, and Q. `~ComponentVM` tears down registry root R while VM B enters
  Q in a loop. The walk locks Q before it reads the tasks of Q. TSan
  reports nothing. Best-effort race: no seam.
- VM V executes a function of a unit that imports provider P. On another
  thread, an entry of VM W in P calls a host function. It waits on a test
  latch and then calls `loadWasm` of V. The test opens the latch while the
  execute of V waits for P. The load returns, W's entry ends, and the
  execute completes. In a second run, the host function calls
  `registerComponent` of V, which returns `ComponentCannotEnter`. Nothing
  deadlocks. Best-effort race: no seam.
- VM V instantiates unit U, which imports provider P. On another thread,
  an entry of VM W in P calls a host function that waits on a test latch.
  The test opens the latch while V's instantiation holds the VM mutex of V
  and waits for P. The host function then calls `instantiate`, `execute`,
  and `registerComponent` with bytes on V. Each returns
  `ComponentCannotEnter` at once. W's entry ends, and V's instantiation
  completes. Best-effort race: no seam.
- A spawned host task waits in `waitReadable` on a pipe with no data, and
  stays parked after its entry ends. The `ComponentExecutor` that started
  it is destroyed, and its registry teardown aborts the task. The wait
  returns `ComponentAsyncAborted`. The body then calls `waitReadable` again,
  `spawn`, and `execute` of a `ComponentVM`, and returns success. The
  wait and the spawn fail at once, the spawn body never runs, and the
  execute returns `ComponentCannotEnter`. The task ends as aborted, and the
  teardown completes. ASan reports nothing.
- A guest task G of store S calls a synchronous import of provider P from
  its core code, so P's task shares G's stack. A host function of P parks
  in `waitReadable`. The teardown of P aborts the stack. P's task unwinds,
  and the lowered call returns an error to G's core frame. A counting
  post-host hook sees no call in any frame of the stack, and G's frames
  unwind with no further guest instruction. ASan reports nothing.
- An aborted host body captured the last `OwnerPtr` of a host-created
  instance H, and it returns. The destructor does not wait. In one run the
  teardown runs outside an entry, and the aborting thread deletes H once
  after it drops its locks. In a second run the teardown runs in an
  entry, and H is deleted once by the in-entry rules. In both runs
  `getInstance` returns the same instance after the abort. ASan reports
  nothing.
- Provider P holds the reader end of a stream that unit U writes. A
  spawned host task of P waits for the stream with a predicate and stays
  parked after P's entry ends. A direct entry on U writes to the stream,
  which makes the predicate true. The entry locks P as a neighbor and ends
  without running P's task. A built-in of P that a host function of U
  calls through a direct core handle returns `ComponentCannotEnter`. The
  next entry on P runs the task.
- A host task in an entry on U waits, with only a predicate, for neighbor
  P to read its stream. The pump reports `ComponentAsyncDeadlock` at once,
  and the entry ends. In a second run the task also waits on a pipe with
  a deadline of 100 milliseconds. A direct entry on P, started after U's
  task waits, blocks until the deadline ends U's entry, then reads the
  data. Nothing deadlocks. Best-effort race: no seam.
- VM V runs `cleanup` while a synchronous `execute` of V runs a guest loop
  on another thread. The cleanup waits until the execute returns, and the
  statistics of the execute stay intact until then. TSan reports nothing.
  Best-effort race: no seam.
- In a shared component store, the last owner of instance I, named `n`,
  is released on one thread. Another thread unregisters `n` through the
  store and registers instance J under `n`. After both, `n` names J. ASan
  and TSan report nothing. Best-effort race: no seam.
- On one thread with no seam, importer B holds a dependency on registered
  instance I, named `n`. The owner of I is released. Then
  `registerInstance(I)` under `n` and under a new name both return
  `WrongInstanceAddress` and leave no entry. `acquireInstance` misses both
  names. B's teardown deletes I once, and ASan reports nothing.
- In a shared component store, importer B keeps instance I alive. The owner
  of I is released on one thread. Another thread unregisters `n` through the
  store and registers I again under `n`. Either the registration fails, or it
  linked before the swap and the callback removes it. After both, no entry
  names I, and B's teardown deletes I once. ASan and TSan report nothing.
  Best-effort race: no seam.
- On one thread with no seam, VMs A and B share a borrowed component store.
  VM A registers instance I as `n`. A direct `StoreManager` call
  unregisters `n`, and VM B registers J under `n`. VM A's
  `unregisterComponent("n")` keeps J's entry and releases I. VM A's
  `unregisterComponent` of a name that it never registered returns
  `WrongVMWorkflow`. Then VM A runs `cleanup`. `n` still names J, and a
  named execute of `n` on VM B works.
- Unit U imports provider P and passes a stream end to P, which keeps it in
  its table. The owner of U is released on the embedder thread while
  another `ComponentVM` enters P. The teardown takes the entry mutexes of U
  and P in address order and moves the stream to P. ASan and TSan report
  nothing. Best-effort race: no seam.
- Importer I imports sibling providers P1 and P2. P1 creates a stream. I
  lifts an end from P1 and lowers it into P2, and P2 keeps it. The owners
  of I and of P1 are released while VM B enters P2. The lock set of P1's
  teardown contains P2 through the stream link, so `releaseStreams()`
  moves the stream to P2 under P2's entry mutex. In a second run, P2's
  unit goes first, and its `releaseHandles()` drops the end under P1's
  entry mutex. ASan and TSan report nothing. Best-effort race: no seam.
- On one thread with no seam, a host function on a task thread releases
  the last owner of a unit of another `ComponentVM`. The delete waits on
  the list of the entry root, and `runEntry` runs it after it drops its
  locks.
- On one thread with no seam, unit U has a store-bound nested instance
  that is its own execution root, and no task runs. The last owner of U is
  released outside any entry. The pass adds the nested root with no hold,
  the teardown ends, and U is deleted once. ASan reports nothing.
- Importer I lifts a stream end from provider P1 and lowers it into
  sibling provider P2, which keeps it, and then I goes. The last owners of
  P1 and P2 are released on two threads at once. The delete with the lower
  address runs first, and the other delete waits and then finds the stream
  moved to its own store. Each unit is deleted once, and nothing hangs.
  ASan and TSan report nothing. Best-effort race: no seam.
- The owner of P1 is released while VM B's entry in P2 drops the end that
  P2 holds. In other runs the entry moves the end to a third store, and in
  other runs the owner of P2 is also released. The pass never reads a freed
  holder, and each unit is deleted once. ASan and TSan report nothing.
  Best-effort race: no seam.
- An importer uses `stream.forward` to join the writer of stream S1, owned
  by P1, to the reader of stream S2, owned by P2. The owner of P1 is
  released while VM B enters P2. The lock set of P1's teardown contains P2
  through the `Peer` field of S1, and `unlinkPeer` writes S2 under P2's
  entry mutex. The same with `future.forward`, and with the end of S2 moved
  to another handle table before the release. TSan reports nothing.
  Best-effort race: no seam.
- The pass of unit A holds a temporary hold on unit C, which a stream
  links to A at a higher address. Another thread releases the last owner
  of C during the pass, so A's drop sets C to zero. C goes on the list of
  A's thread and runs after A leaves the table. In other runs a third
  thread claims C first and waits for A. In other runs A yields to a
  lower unit before it drops the hold. Each unit is deleted once, and
  nothing hangs. ASan and TSan report nothing. Best-effort race: no seam.
- On one thread with no seam, an entry releases the last owners of units
  L and H, which a stream links, and both lock sets leave `LockedStores`.
  The test picks the roles by address, so L is lower. Both go on the list
  of the entry root, and `runEntry` runs L, then H. In a second run,
  another thread has already claimed H. Its pass finds L at zero, claims
  the `Queued` L, and runs it first. In a third run, a foreign thread
  claims L from the entry list and finishes its delete before `runEntry`
  drains. The drain finds only H. Each unit is deleted once, and nothing
  hangs. ASan reports nothing.
- Caller closure with I live. Importer I calls provider P through a lifted call.
  `liftCall` (`lib/executor/component/component_task.cpp`) starts a root thread
  in I, so VM A's executor registers I, and the stack is rooted in I. The callee
  frame of P runs on that stack as a nested frame, and P owns no thread. The
  call parks in P. VM B invokes P, and its `runEntry` pass starts at P and
  reaches I through the abort link. The test asserts that I has its owner bit
  and a dependent count of one, the registry hold. The count is two while the
  pass holds its temporary hold. P has its owner bit and a dependent count of
  one, the import hold of I. The pass locks I as a neighbor. B's entry runs no
  task of I, and the stack stays parked. ASan and TSan report nothing.
- Zero count through a stream link. P creates a stream and returns its reader
  end to I, so I's table holds the end and P owns the stream. The root thread of
  that call ended, and its entry drained it, so no registry holds I. An entry on
  an unrelated store X runs a test host function that releases the last owner of
  I. I's lock set leaves the `LockedStores` of that entry, so I goes `Queued` on
  the list of X. The test asserts that I has no owner bit and a dependent count
  of zero. P has its owner bit and a dependent count of one, the import hold of
  I. The host function waits on a latch. On a second thread, VM B invokes P. Its
  pass starts at the live P and reaches I through the stream link. The hold
  fails, so the pass claims I, runs its delete, and starts again. The delete of
  I releases P's dependent, and P's owner bit keeps P. Then the latch opens, and
  the entry on X skips I. Each unit is deleted once, and nothing hangs. ASan
  reports nothing.
- The same stream topology, with no VM B entry, and the owner of P is released
  before I. No lookup, registry, call, or temporary hold keeps P. Just before
  the drop, the test asserts that P has no owner bit and a dependent count of
  one, I's import hold. The host function on X does not wait. I goes `Queued` on
  the list of X, and `runEntry` drains I after X's entry drops its locks. The
  delete of I releases P's last dependent, which runs as a cascade under I's
  lock set. Each unit is deleted once, and ASan reports nothing.
- On one thread with no seam, an entry on store S aborts a parked host
  task of unit U. The task runs on a root thread in U's store. So U keeps
  the registry hold of that thread and its embedder owner until the entry
  drains the thread. The host body holds the only `OwnerPtr` of a second
  unit V. V has no thread, no importer, and no link to a store of the
  entry, so the entry holds no hold on V. The unwind of the host body
  drops that `OwnerPtr`, and V reaches zero on the aborting stack. The
  drop links V as `Queued` on the list of the entry root. V is not
  deleted in place. `runEntry` deletes V after the abort walk ends and it
  drops its locks. V is deleted once, and ASan reports nothing.
- A host function of a core `VM` holds that VM's mutex. It drops the last
  owner of unit U, which a stream links to store P. A foreign
  `ComponentVM` entry in P runs a host function that waits for the core VM
  mutex. The drop queues U on its thread and returns at once. The core VM
  call deletes U at its public boundary after it drops the mutex. In a
  second run, the host function runs a component entry under the core VM
  mutex, and a host function of that entry drops the owner. `runEntry`
  moves U from the entry list to the list of its thread and claims
  nothing. The same boundary deletes U. Nothing
  hangs. Best-effort race: no seam.
- On VM A, a top-level instantiation binds provider P. A stream links P
  to unit Z, whose last owner another thread releases. Z's delete is
  `Running` and waits for an entry mutex that a test host function holds
  on a latch. The pre-body pass of the instantiation finds Z at zero and
  waits under VM A's unique mutex, with no body started. After the latch
  opens, Z ends and the instantiation completes. In a second run, Z is
  `Queued` on a thread that waits on the latch. The pass claims Z and
  runs it under the VM mutex. Nothing hangs. Best-effort race: no seam.
- On one thread with no seam, a host function in an entry drops the only
  `OwnerPtr` of unit U. U has no thread and no link to a store of the
  entry, so the entry holds no hold on U, and step 1 is inconclusive. U
  goes `Queued` on the list of the entry root and is not run in place. No
  other thread sees a `Running` record for U before the entry drains it.
  ASan reports nothing.
- A defensive test drives the zero transition of the teardown table
  directly, through its own interface, with units that the test owns. A
  conclusive step 1 with no neighbor record links the unit as `Running`
  for the dropper. When a neighbor in the scratch list has a `Queued`
  record, step 2 links the unit as `Queued` on the entry list instead.
- Importer I calls provider P, which traps. The abort of the entry on P
  ends the root thread of I's stack, and I is only a neighbor of that
  entry. No later entry runs I. The test releases the last owner of I
  after the entry returns. I is deleted at once, before the executor is
  destroyed, because the abort drained the thread and the registry let go
  of I.
- An async host function in store H receives a stream reader end that guest G
  lifts. P owns the stream and is a sibling provider of G with no edge to H.
  Before the body runs, `lowerHostValue` moves the end into H's host table. The
  host function waits on a deadline, and G's entry ends. The test asserts that
  the end is in H's host table with H as its holder, `InTransit` clear, and that
  H's transit list is empty. An entry of VM B on P then starts. Its pass reaches
  H through the stream links of P and locks H as a neighbor. A second thread
  resumes the host task in an entry on H and waits for H's entry mutex until B's
  entry ends. Then the host function returns the end as a result.
  `liftHostValue` puts it on H's transit list, and `lowerStream` writes G's root
  as the holder in the same entry. In a second run, the host task is aborted
  before it returns. The teardown of H drops the end from its host table with
  `onDrop`, and the writer in P sees the drop. ASan and TSan report nothing.
  Best-effort race: no seam.
- Guest G calls a function of shared provider P with a record of two stream
  reader ends. The lift of the first end succeeds and puts it on P's transit
  list. The second handle names no stream, so the lift fails. The step drops the
  first end with `onDrop` before the call returns the error, and the writer sees
  the drop. P stays alive, and the test asserts that its transit list is empty
  and that no stream migrates into P later. In a second run, a host function in
  H returns two ends, and `checkHostValue` rejects the second. The first end
  leaves H's transit list with `onDrop` in the same way. ASan reports nothing.
- A host function in store H writes a stream value that carries a reader end
  into a stream that guest G reads. The end is on the buffer list of H's writer
  buffer with H as its holder. G reads it, the source slot is empty, and the end
  moves into G's table. In a second run, a second task of H writes on the same
  handle while the first write waits. G calls the first task with an async
  lower and does not read yet. The second write fails with `ComponentCopyBusy`.
  A third task of H calls `spawnStreamWrite` on the handle and gets
  `ComponentCopyBusy`. It spawns no task, and the handle stays in the table.
  A fourth task calls `dropStreamHandle` on the handle and gets
  `ComponentStreamDropBusy`. The
  buffer, the event, and the handle of the first write do not change. Then G
  cancels the first task with a synchronous `subtask.cancel`. The host thread
  waits in `waitUntil`, whose park predicate also holds on `PendingCancel`. So
  the pump resumes it at its next turn, and `checkWake` delivers the
  cancellation. The write returns `Cancelled`, not `ComponentAsyncAborted`, and
  H stays live. The write drops the unread end with `onDrop`, and the writer of
  that end sees the drop. A new write on the handle then starts with an empty
  buffer. The aborted run of R below covers the drop by the waiter itself. ASan
  reports nothing.
- A host function in store H calls `spawnStreamWrite` on a writer end that is
  not busy. Before the first turn of the helper, a second task of H starts a
  write on the same handle, and that write waits for guest G. The helper's
  write then gets `ComponentCopyBusy`. The entry of H runs to its end, and the
  scheduler drains. H has no latched trap, and `isPoisoned()` on H is false.
  The handle stays in the table, and the first write keeps its buffer and its
  event. In a later entry, G reads, and the first write returns its count. A
  later call into H succeeds. ASan reports nothing.
- A host function in store H calls `spawnStreamWrite` on an idle writer end.
  Before it returns, it drops that end and creates a new stream, whose writer
  gets the same host handle index. The helper takes its first turn and writes
  nothing. The new writer handle stays live, its reader gets no event, and no
  trap is latched. In a second run, the writer end stays. The host function
  instead drops a reader end that the value names and reuses that index. The
  helper lifts nothing, and both handles stay live. ASan reports nothing.
- A host function in store R reads stream values from a stream that guest G
  writes, and it waits in `copyHostBuffer`. G writes a value that carries a
  reader end. The end moves into R's reader buffer, with R as its holder and
  `Buffered` set, before R collects. The test releases its last owner of R. R
  stays alive, because the executor registry holds its unit. Then the test
  destroys the executor that started the host task. The abort resumes the
  waiter, and the drop of R's reader end drops the buffered end. Its writer
  sees the drop. The registry then drops its hold, and R is deleted once. In a
  second run, the owner stays, and a trap in an entry on R aborts the host task,
  with the same result. ASan reports nothing.
- A host task in store R parks in `copyHostBuffer` on a reader end. No handle of
  R was freed before, so its free lists are empty. A test-binary replacement of
  `operator new` then fails every allocation. The test releases its last owner
  of R and then destroys the executor, whose registry holds R's unit. The
  registry teardown resumes the waiter with `Aborted`, and its drop is the first
  free-list insertion of the host table. Then the last hold goes and R is
  deleted. The failure stays on until the delete ends. The writer sees the drop.
  In a second run under the same failure, a failed step removes the first handle
  of a guest table through `removeSlot`. In a third run, an add of a handle
  fails with `AllocationFailed`, and the table and the holder do not change.
  ASan reports nothing.
- Host H1 writes three values that each carry a reader end to host H2, which
  reads one value. H1's first slot is then empty. The first end is in
  H2's host table with H2 as its holder. The other two ends are on H1's buffer
  list. Then H1's write is cancelled. It drops only the
  two unread ends, and the end in H2 stays live. ASan reports nothing.
- A host function in H reads from a stream until `readStream` returns `Dropped`,
  so its reader end is done. It returns that end as a result. `liftHostValue`
  fails with `ComponentStreamLiftAfterDrop`, the call fails, and the end stays
  in H's host table until the teardown of H drops it. In a second run, H
  collects the value of a future and then writes the done future reader end into
  a second stream. The write fails with `ComponentFutureLiftAfterSuccess` before
  it touches the buffer. A third run returns the done end as an embedder value,
  and the host-table branch of `lowerStream` refuses it in the same way. ASan
  reports nothing.
- Root O owns a carrying stream C. Host H holds the writer end of C, and guest G
  holds the reader end. P owns a carried stream D. H writes a reader end of D
  into C and waits. The teardown of O starts first. `releaseStreams()` moves C
  with its buffer, and the end of D keeps H as its holder. In a later entry on
  H, H's write returns `Dropped` and drops the end of D with `onDrop`. The
  writer of D sees the drop once, and G's read sees `Dropped` with no value. In
  a second run, the teardown of H starts while G and C survive. The drop of H's
  writer end of C drops the end of D and clears its slot. G's read sees
  `Dropped` with no value, and the writer of D sees the drop once. ASan reports
  nothing.
- A host function in store H writes two values to guest G. Each value is a
  record of a reader end and a string. The `realloc` of G returns an
  out-of-bounds pointer on its second call. So the store of the second value
  fails after the first end got a handle in G's table. The test asserts that the
  copy reports no progress and that G's table has no handle for the first end.
  The test reads the first element range of G's buffer and records the index
  that it holds. In each run, `isPoisoned()` on G is true when the copy returns.
  A later invocation of G fails with `ComponentCannotEnter` before G runs. Both
  writers see the drops, and H's transit list is empty. In one run, G's read
  starts the copy while H's write waits. H's store stays alive, its write
  returns `Dropped` in a later entry, and a new write of H on another stream
  then succeeds. In another run, H's write starts the copy and gets the error.
  The same body then writes a value with a new reader end on the same handle.
  That write fails with `ComponentStreamWriteAfterDrop`. The new end stays in
  H's host table, and H sends it on another stream. In that run G is a neighbor,
  and its parked read task never runs again. Before the later invocation, the
  test cancels that task, so G has no live guest activation. G stays poisoned,
  and the invocation still fails. In a third run, a guest-to-guest call lowers
  the same record type as an argument with the same `realloc` failure. The
  callee never starts, and its store is poisoned. ASan reports nothing.
- A guest-to-guest call passes a list of records of a `u32`, a reader end, and
  a string. The second `realloc` of the callee calls a host function that stops
  the VM, so the lower ends with `Terminated`. The callee never starts and its
  store is not poisoned. The test asserts that the word at offset 4 of the
  range holds the index of the removed handle. The `realloc` is a bump
  allocator that the test resets. The next call passes a list of records of a
  `u8` and a `u64`, and a new reader end as a flat argument. So offset 4 is
  padding that this lower does not write, and the new end reuses the index. The
  callee loads the same word from offset 4 and drops that handle. Only the
  writer of the new end sees that drop. The writer of the first end saw one
  drop, at the failed call. ASan reports nothing.
- Guest W writes two stream values that each carry a reader end, and guest R
  in another store reads them. W's write waits first. R's read starts the copy,
  and R's `realloc` fails on the second value. R traps and is poisoned. W stays
  alive, and in its next entry its write collects `Dropped` with a progress of
  zero. A new write of W on that end fails because the end is done. The test
  asserts two facts separately. The bytes of W's write buffer still hold the
  two old handle indexes. W's handle table has no handle at either index,
  because `liftStream` removed both and the rollback does not restore them. The
  writers of both carried ends see the drop once. In a second run, W collects
  `Dropped` and then calls `stream.drop-readable` on the first carried index.
  The call fails with `ComponentUnknownHandle`, and W traps. ASan reports
  nothing in either run.
- Guest W holds the writer end of stream S1, and guest R holds the reader end
  of stream S2. An importer holds the other two ends and forwards them with
  `stream.forward`. So W's end now links to R's end on another stream object.
  W writes stream values that each carry a reader end, and R reads them.
  R's `realloc` fails on the second value of the copy. The test asserts that
  only W's writer end on S1 and R's reader end on S2 lose their peers. W's end
  collects `Dropped` with a progress of zero, and R's end is done. The reader
  role of S1 and the writer role of S2 stay gone and get no event. Both
  buffers are retired, and the carried ends are dropped once. A second run uses
  `future.forward` and one payload, a record of a reader end and a string. The
  lower of the first field installs a handle in R's table, and the `realloc`
  for the string fails. The same asserts hold for the two future ends, and
  R's table has no handle for the carried end. ASan reports nothing.
- Host H reads up to two stream values and waits. Guest W writes one value
  that carries a reader end, and that copy succeeds. Before H collects, W
  writes a second value with an unknown handle index, so the load fails and W
  traps. In a later entry, H's read returns `Dropped` with exactly the first
  value. Its end is live in H's host table, and its writer sees no drop. A
  further read of H fails with `ComponentStreamReadAfterDrop`. ASan reports
  nothing.
- Root G holds a nested instance N with its own handle table. A call lowers a
  record of two reader ends into N, and the table growth for the second end
  fails. The first end had the index of a live handle of G. After the call, N
  has no handle at that index, G's handle is live, and both ends are dropped
  once. In a second run, one copy moves a value with two reader ends into the
  buffer of host reader H. At the collect, the host-table add of the second end
  fails. H has no handle for either end, its other handles stay live, and each
  writer sees one drop. ASan reports nothing.
- Guest W writes two stream values that each carry a reader end, and guest R
  reads them. The `realloc` of R calls a host function on its second call,
  after the first element wrote its handle index. That host function calls
  `ComponentVM::stop`, so the `realloc` returns `Terminated`. The entry ends
  on the orderly path. `isPoisoned()` on R is true, and a fresh entry into R
  fails with `ComponentCannotEnter`. In a second run, the host function
  cancels the handle of the entry instead, with the same result. ASan
  reports nothing.
- A thread of guest R calls guest W, and that call suspends on the stack of R.
  R also has a pending read from host H. In a later entry on R, another thread
  of W calls a host function of H. That function writes a value, the store into
  R's buffer fails, and the function ignores the error. The calling thread then
  names the suspended W thread in `thread.yield-then-resume`. That thread never
  resumes, because its stack has a frame of the trapped R. The entry ends with
  the trap, and the abort unwinds the stack. ASan reports nothing.
- Guest R has a pending read, and one of its threads waits in a host function
  on a pipe with no deadline. A host task fails a copy into R's buffer. The
  entry returns the trap under a watchdog, and nothing writes to the pipe. In a
  second run, R calls guest C, and the host function that waits on the pipe runs
  under C. The pump for C ends in the same way. In a third run, the failure
  is `Terminated` from a stop inside the `realloc` of R.
- The start function of guest R parks with a pending read, and a host task fails
  a copy into R's buffer with `Terminated`. The instantiation fails, and the
  implicit stack ends before `runImplicitTask` returns. The run repeats for a
  resource destructor that parks in the same way. ASan reports nothing.
- A host task returns a reader end, and the `onReturn` call fails while it
  lowers that end into the caller. The host result step drops the end with
  `onDrop`, and H's transit list is empty at the end of the step. In the parked
  host test above, the debug assert of an empty transit list passes at the end
  of the host argument step. It also passes at the end of the host result
  step.
- The replacement fails the Nth allocation after its flag is set. A host task
  returns a record with two reader ends, and `onReturn` lowers it into guest
  G. The failure hits the table growth for the second end, after the first end
  got a handle in G's table. `onReturn` returns `AllocationFailed`, and G traps.
  G's table has no handle for either end, each end is dropped once, and the
  host writers see `Dropped` on their next write. The run repeats for
  `lowerHostValue` with two ends in host arguments, and for `stream.new` and
  `newHostStream` when the second add fails. The process does not end, and
  ASan reports nothing.
- VM A's executor tears down while R and a lock-only neighbor N share a stream.
  N has a root thread that VM B's executor started, which already ended, and a
  closed stream. The abort ends no thread of N. After the teardown, N still
  lists the ended thread and the closed stream, and B's registry still holds N's
  unit with a count of one. The next entry of B on N drains both, and B releases
  its hold. ASan reports nothing.
- The flag that fails every allocation is set. Then an abort in an entry on R
  ends root threads in two neighbors N1 and N2. VM A's and VM B's executors
  started them. Each registry count reaches zero. The drain moves both records
  onto the entry's adopted list, and `runEntry` releases both holds after it
  unlocks. Both units are deleted once while the flag stays set. In a second
  run, the replacement lets the record of a new root pass and fails the next
  allocation, in `newThread`. The rollback lowers the count to zero and moves
  the record to the entry's adopted list, and `runEntry` releases the hold. ASan
  reports nothing.
- The replacement fails the Nth allocation after its flag is set. For each
  N from one to the count of allocations in `newThread`, a run creates a
  root thread. This covers the `OwnedThreads` slot, the `Thread`, the
  `StackThreads` slot, the stack body, and the activation reserves of the task
  and of the thread table. Each run returns
  `ComponentTrap`, starts no OS thread, lists no thread in the store, and
  lowers the registry count once. A nested thread gets the same runs
  through `liftCall`. After each failed nested run, the caller thread is
  `Running` and is the innermost thread of its stack. After a run with no
  failure, the caller is `Blocked` and the new thread is innermost. ASan
  reports nothing.
- The replacement fails every allocation after its flag is set. The test sets
  the flag after `newThread` succeeds and before the first turn of the task.
  The turn runs `onEnter`, which registers the thread in the task and in the
  thread table with no allocation. The instance of the task has an empty
  thread table before this run, so the reserve covers the entry of index
  zero. In a second run, `thread.new-indirect` registers its new root thread
  with the flag set. In a third run, the task is
  aborted at its entry gate before its first turn, and the store drops the
  thread and the task at its next drain. No run ends the process. ASan reports
  nothing.
- A guest calls a host function with no results that spawns two bodies. It
  builds both bodies first, sets the flag, and passes them to
  `CallingFrame::spawn` as its last action. A probe run counts the allocations
  from the flag to the end of `startSpawnedTasks`. This count covers the growth
  of `Spawns`, the task, the `OwnedTasks` slot, the callable, and `newThread`.
  For each N up to that count, a run lets the first N allocations after the flag
  pass and fails every later one. Each body is destroyed once, whether it ran or
  not. After a trap, the next drain drops each task that has no thread.
  One N passes every reservation of `newThread` and fails the next allocation.
  So that run reaches `pushWaiting` in `startSpawnedTasks` with failing
  allocations. Each run either traps the store with `ComponentTrap` before the
  thread is published, or queues the thread with no allocation, and the task
  runs at the next scheduler drain. No run ends the process. ASan reports
  nothing.
- A guest makes a synchronous call into provider P. The callee starts a thread
  with `thread.new-indirect`, queues it with `thread.resume-later`, and yields
  until that thread ends. Then the callee returns, and `drainEndedTask` runs.
  Inside the same entry, the caller makes a second call into P that waits, so
  the scheduler scans P's `Waiting` list. After the entry, P lists no thread and
  no task of the first call, and the registry holds no record of P. ASan
  reports nothing.
- In a child process, the test lowers `RLIMIT_NPROC` to the current thread
  count, so the host refuses the next OS thread. `newRootThread` returns
  `ComponentTrap`. The store lists no thread, and the registry count
  drops once, with no second drop at the next drain. A guest task then calls
  `thread.new-indirect` many times, and each call returns -1. The test raises
  the limit again, and a call on the same task and instance starts a thread
  that runs. The debug asserts on the reservation counts hold when the task and
  the instance are deleted. The test skips when
  the limit does not apply, for example as root.
- The test binary replaces `operator new` with one that fails the first
  allocation after a test flag is set. With the flag set, the last owner
  of a unit whose set has three roots is released. The pass cannot grow
  its root list, so the delete runs in fallback mode, and the unit is
  deleted once. In a second run, `runEntry` with the flag set returns
  `AllocationFailed`, and the store is unchanged. No record stays in the
  table.
- The same replacement has a second flag that fails every allocation
  until the test clears it. The unit has a parked task with a caller in
  another store, a provider whose last dependent it holds, and a stream
  whose end another store holds. The test sets the flag and releases the
  last owner. The delete runs in fallback mode, aborts the task, deletes
  the provider as a cascade, and moves the stream, all with every
  allocation failing. The cascade destroys the provider's roots before the
  cleanup walk. The walk clears the fields of every block, `Dead` blocks
  included, and each block is freed after its last reference drops. The
  release returns, and no record stays in the table. ASan reports
  nothing.
- In fallback mode, the pass of unit U adds root A of a stream neighbor
  with a hold in one round. In the same round, a hold fails on a lower
  unit L, which another thread holds `Queued` behind a latch. The pass
  yields with A in its chain and A's block not locked. The walk unlocks
  each locked block once, drops the hold on A, and leaves every link,
  state, and unit pointer clear. Best-effort race: no seam.
- In a second fallback run, stream neighbor W of U has no owner bit. Its only
  dependent is a lookup hold that another thread drops during the body, and the
  temporary hold of the pass keeps W above zero. The walk drops that hold, so W
  goes on the teardown list of the thread. The thread runs W's delete only after
  it releases the fallback mutex. Each unit is deleted once, and ASan reports
  nothing.
- Two units at zero run their deletes in fallback mode on two threads.
  One yields to a lower unit while the other holds the fallback mutex.
  Neither reads a link or a state that the other set, and each unit is
  deleted once. TSan reports nothing. Best-effort race: no seam.
- One thread releases the last owner of unit U. At the same time, a
  pass on another thread finds U through a stream link and calls
  `tryAddDependent()`. The pass sees zero only after the record is in the
  table, and the dropper claims U in the same section. In a second run,
  the dropper holds a lower `Running` record, so U goes on its thread
  list. The foreign pass claims U and finishes it before the dropper
  drains. Each unit is deleted once. ASan and TSan report nothing.
  Best-effort race: no seam.
- A teardown holds the mutex of a nested root that is its own execution
  root while `OwnedCompInsts` destroys that root. The same with a
  cascaded provider. In a
  fourth run, the delete of unit U runs in fallback mode. Its set holds
  the block of nested root N of U, and the destructor body of U destroys
  N through `OwnedCompInsts`. The cleanup walk then finds N's block with
  `Dead` set. It clears the block's fields, reads no field of N, unlocks,
  and drops the reference. Each unlock uses a live block, and ASan
  reports nothing. No seam is needed.
- A lower pass L marks the delete of H through a stream link and keeps
  the mark. H locks its full set, sees a mark count above zero, unlocks,
  and waits. H frees nothing while the mark stays. After L lowers the
  mark, H runs and frees its roots. ASan reports nothing. Best-effort
  race: no seam.
- The teardown of importer I drops its last hold on provider P while a
  foreign pass reaches P through a stream link. The foreign pass blocks
  on a root of the held set. It never sees P at zero with a `Queued`
  record, and it never claims P. P is deleted once. TSan reports nothing.
  Best-effort race: no seam.
- The delete of H waits for the attempt of a lower unit L. L's delete
  ends, and the test creates units of the same size until one takes L's
  address and its delete joins the table while H's thread wakes. H stops
  waiting at once. Best-effort race: no seam. ASan reports nothing.
- A lower unit L marks H through a stream link. An unrelated unit U, at a
  lower address than H, is `Running` and waits for an entry mutex that a
  test host function holds on a latch. H's delete waits only until L
  leaves the table, and then runs while U still waits. In a second run,
  H is the failed new root of a `ComponentVM::instantiate`, so H waits
  under that VM mutex, and the test releases the latch only after H ends.
  Nothing hangs.

### §13 The commit plan

- The gap tests of S1 §12 run enabled in S2, in the funcref test of §4.
- On one thread with no seam, in the trees of commits 6 and 7: a public
  collect call with a `Pending` node, and one with a tombstone. Each runs
  an object collection that answers its module request, and the call
  returns with the node still pending or the tombstone still counted.

## 15. Left to the builder

- The layout of the node table, the form of the module mark, and how the
  marker tells a function slot from an exception slot or an extern box (the
  header `Kind`).
- Whether compiled call paths between modules exist beyond those in §9.
- The values of the thresholds that start a collection for pending modules,
  and the bound on the rounds of the pressure loop (§7).
- How the component instantiation counts its function slots from the AST.
- How the component executor passes the unit node to the core executor for
  each core module and canonical built-in (§12).
- The other `unique_ptr` resets that become owner releases (§3).
- The named queries besides `WasmEdge_VMGetFunctionTypeRegistered` that read
  a module after a store lookup (§3).
- Whether the container registry lock is one lock or one per node, within
  the lock order of §3.
- How the C++ and C API report the count of nodes that stayed pending (§6).
- The error code that admission returns for a pending provider (§3). One
  code serves the direct C++ route, the Wasm C API import (§11), the unit
  node, and `Executor::registerModule` (§12). The tests of §14 name it the
  pending-provider error.
- A key of its own for each Wasm C API wrapper in the allocation manager,
  separate from the identity field `inner` (§11). Today
  `lib/api/wasm_c.cpp` uses `inner` as that key.
