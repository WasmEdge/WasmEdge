# Design: stage 1, the process-wide collector on the reference heap

This document describes stage 1 (S1) of the port. It reads after the
overview, `2026-12-01-process-wide-gc-on-ref-heap-design.md`, and before the
stage 2 document, `2026-12-01-gc-stage2-module-lifetime-design.md`. The
decision record, `2026-12-01-gc-ref-heap-decisions.md`, lists each designer
call with a reference into these documents.

## 1. The controller and startup

This stage moves the collector of `gc-impl` onto `feat/ref-heap`, with
structs and arrays under it. Modules keep today's lifetime, with the gap of
§12 until S2. One process-wide controller runs the collector for every
executor. It starts with the global `RefHeap` in a heap part and a worker
part. Once published, the heap part lives until process exit.

### Always on

Every executor takes part in every collection, whatever its `Configure`.
Stack registration, barriers, and safepoints are always on. The GC proposal
flag only selects the modules that the executor accepts. A struct can reach
an executor with the flag off, as an externref, and in S2 any executor can
hold a funcref that keeps a module alive. A stop-the-world of every
executor is the accepted cost.

A process that never allocates a struct, an array, or (S2) an exception,
(S2) never puts a released module on the pending list, and (S2) never
leaves a tombstone (S2 §7, S2 §10), never collects. A released module
joins the pending list if it escaped, if it still has a pin, or if a
module collection is active (S2 §3). The process pays only for the
polls, the stack registration, and the reference store barrier. Numeric and
memory hot paths do not change.

### One controller

One `GC::Controller` owns one `GC::Allocator`. It is created with the global
`RefHeap` and lives until process exit. `RefHeap::getGlobal()` reaches it,
and the attach contract (§10) carries it to other runtime copies. The
`Executor` no longer owns a controller. `getController()` and
`getAllocator()` return the process-wide instances.

### The two handshakes

A stop-the-world parks the mutators (threads that run Wasm code or change
references) of every executor. Marking stays concurrent.

1. The first handshake fixes the snapshot. It takes the roots of each
   registered thread and scans the shared roots (host roots, scoped roots,
   the root containers of §4), as `snapshotSharedRootsInto` and
   `scanSharedRoots` do in `gc-impl` (`92c22d530:lib/gc/allocator.cpp`). In
   S2 it also takes the cohort snapshot of S2 §3.
2. The second checks termination and switches to sweeping. While the
   pending-unregister count of §4 is not zero, the mutators resume, and a
   later handshake checks again.

A pause lasts until every registered thread reaches its next poll. A thread in a
`NativeScope` (native code that does not touch Wasm references) does not delay
it. So a pause grows with the shared roots and the longest compiled stretch
between polls. "Short" is an objective, not a bound. The merge evidence of each
stage records pause times with a large shared table, several executors, and a
retried completion handshake (§13).

### Startup: the heap part

`RefHeap::tryGetGlobal()` (`lib/system/refheap.cpp`) stays `noexcept` and
creates no thread. Under its mutex, in order:

1. Create the heap. If a flat heap fails, try chunk mode, as the baseline
   does.
2. Create the controller, its allocator, and its registries, with no worker.
3. Register the process shutdown of §10, arm its guard, and record the
   process id for the guard. In a child process the guard does nothing.
   This holds also when no worker ever starts.
4. Publish the heap part with a release store.

A failure undoes the earlier steps in reverse order and publishes nothing.
The next call tries again. `getGlobalMode` calls `tryGetGlobal`. The
compiler (`lib/llvm/compiler.cpp`) and the AOT loader
(`Loader::checkHeapMode` in `lib/loader/loader.cpp`) call `getGlobalMode`
only for code that decodes heap offsets: a module with `call_indirect`, a
lazy JIT module, or a binary whose version word names a heap mode.
`include/aot/version.h` reads no heap. So mode queries do not start the
collector, a compile-only run never fails on a thread start, and other code
compiles and loads with no heap. The constructor
documentation tells an embedder to call the exported
`RefHeap::tryGetGlobal()` for the heap error. Then
`WasmEdge_RuntimeStartCollector()` tells whether workers run.

### Startup: the worker part

The new C API call `WasmEdge_RuntimeStartCollector()` returns a
`WasmEdge_Result`. It joins the symbol whitelist in S1 commit 3. First it
makes sure that the heap part exists through `RefHeap::tryGetGlobal()`. On
failure it returns `RuntimeInitFailed`, so it is a valid first call. Then
it calls the internal `Controller::tryStartWorkers()`. When the workers run,
also from an earlier attempt, it returns success. Otherwise it returns the
worker error. After the shutdown of §10, it returns
`RuntimeInitFailed`. An attached copy forwards it to the host copy.

Only unlocked public boundaries call `Controller::tryStartWorkers()`:
`WasmEdge_RuntimeStartCollector()`, the outermost public VM and executor
entry before it takes a VM mutex, and an async launch before admission. A
registration under a VM mutex or inside a host reentry does not try. A
`WasmEdge_RuntimeStartCollector()` call at a lock depth above zero or in a
host reentry does not take the worker-start mutex and starts nothing. If
the workers run, it returns success. Otherwise it returns
`WrongVMWorkflow`.
Workers are optional, so other boundaries log a failure and continue. With
no workers, a mutator runs the cycle, as in `gc-impl`.

| State | Meaning |
|---|---|
| `NotStarted` | No attempt ran yet |
| `Starting` | An attempt is in progress |
| `Running` | The workers run |
| `Failed` | An attempt failed. A later attempt retries |
| `ShutDown` | Final |

- A worker-start mutex serializes attempts, from `Starting` to `Running` or
  the rollback to `Failed`. An attempt in `ShutDown` returns the shutdown
  error. Only an unlocked `WasmEdge_RuntimeStartCollector()` and shutdown
  wait for the mutex. Other callers use a try-lock. If it fails, they skip.
  An attempt runs in a `NativeScope`, so a handshake never waits for it.
- The shutdown of §10 takes the mutex and sets `ShutDown`, so it waits for
  a pending attempt. It joins only the published workers.
- Each attempt has its own stop flag and handle vector, not the allocator's
  `Stop`. If a worker cannot start, the attempt stops and joins the started
  workers, as `Allocator::startWorkers` does in `gc-impl`
  (`92c22d530:lib/gc/allocator.cpp`). They only waited on the start latch,
  so no state stays. The call returns `RuntimeInitFailed`. The heap part
  stays published.
- In a build without exceptions, a failed thread start ends the process.

### Where a cycle runs

A mutator-driven cycle never depends on a worker, so a rollback cannot
interrupt it. A mutator can drive a cycle on its own thread under three
conditions. It is in the running state. Its roots are registered. It holds
no collector lock (entry, registry, or release lock, phase gate, queue
mutex). The collector never takes a VM mutex, so a held VM mutex does not
block a cycle.

A failed struct, array, or exception allocation runs a cycle at once. So
does the public collect call of S2 §6, also under a VM mutex and with no
worker. A threshold reached under a collector lock sets a pending trigger
for the next safepoint poll, so a long invocation cannot defer it without
bound. An owner of the exclusive token (restore, `table.grow`, a dump, a
caller-driven cycle) does not service the trigger at a safepoint. A
per-thread exclusive-owner flag records ownership.

A coordinator is admitted under the controller mutex by the steps of
"The active coordinators" in §10. So a coordinator that holds the token is
always counted.

Every token owner, a cycle, a `table.grow`, a restore, or a trap dump,
releases the token through one release path. The release never starts a
cycle inline. It frees the token and wakes the waiters. For a cycle,
the end step also lowers the active-coordinator count. After the release,
the outermost token-using driver of the thread checks the pending trigger.
At lock depth zero (§7) and outside a span with no safepoint, it runs the
cycle loop. The loop runs the next cycle while a trigger is pending and the
three conditions hold. There is no recursion. Otherwise, if workers run, it
wakes a worker. With no workers, the next poll, allocation, or token
release takes the trigger.

A synchronous requester runs no cycle loop after its own cycle. Examples
are a failed allocation, the public collect call, and a pressure round
(S2 §6, S2 §7). After its token release, it leaves the trigger set, wakes a
worker if workers run, and returns to consume its result. With no workers,
the next poll, allocation, or token release takes the trigger, also a later
poll of the same thread. So a synchronous request ends after its
qualifying cycle, and the controller keeps the pending trigger.

The check first reads `ShutDown` under the controller mutex. If the flag
is set, the check returns at once. It wakes no worker, does not enter the
loop, and leaves the trigger set. Each cycle of the loop asks for
coordinator admission (§10). A refused admission ends the loop. So the
check needs no token, no worker, and no count after the shutdown.

The deletes of S2 §6 never run while the thread holds a VM mutex or a
collector lock, with or without workers.

### Startup errors

| Failure | Error |
|---|---|
| The host supports no heap mode | `RefHeapUnsupported`, as in the baseline |
| The heap cannot be allocated | `RefHeapFull`, as in the baseline |
| The controller cannot be allocated | `RuntimeInitFailed`, a new error code |
| A worker cannot start | `RuntimeInitFailed` |
| The runtime library cannot pin itself (§10) | `RuntimeInitFailed` |

After a heap failure, `RefHeap::getGlobal()` returns null, and the next
`RefHeap::tryGetGlobal()` tries again. A caller reports the error of
`tryGetGlobal()` as its signature allows. A `WasmEdge_Result` or `Expect`
entry point returns it. A pointer or context entry point returns null, as
on a failed allocation today. This covers the create calls of tables,
globals, memories, functions, modules, VMs, and executors. A value entry
point returns a null reference, as `WasmEdge_ValueGenExternRef` does for a
pointer that it cannot box (`lib/api/wasmedge.cpp`,
`RefVariant::makeExtern`). Each such call documents that a null result can
mean a failed start. These platform failures (memory, address space,
threads) are not repairable by a collection, and the VM never retries them.

### Objects created before the heap part exists

A container can be visible and unregistered only while it holds no heap
reference (the invariant of §4). A path that creates a container, a
module, or a heap object first makes sure that the heap part exists (§10).
Otherwise it fails before it constructs anything. A public C++ constructor
cannot fail, and an embedder or a plugin can call one directly. It calls
`RefHeap::tryGetGlobal()`. With no heap part, the container stays
unregistered with its initial null, `i31ref`, or numeric values.
Precondition: a caller passes a non-null heap reference only under an
authority for it (§3). The heap part lives until process exit, so that
authority implies a published heap part. So with no heap part, every valid
initial value is null, `i31ref`, or numeric. A debug build asserts this.
For the same reason, the first store of a heap reference always finds the
published heap part. The first-use transaction asserts it in a debug build.
A release build does not check a forged value.

`isRegistered() == false` is legal for such a container. Setters of such
values and queries need no registration. The first store of a heap
reference or an import runs one first-use transaction under the registry
lock (§4). It keeps the existing owner, sets the type, registers, and
publishes the state with a release store. It never sets or changes
`ModInst`. `isRegistered()` reads the state with an acquire load. Racing
first uses end with one registration. The transaction allocates nothing.
So the store cannot fail, and the `void` setters such as
`GlobalInstance::setValue` (`include/runtime/instance/global.h`) keep their
signatures.

A `ModuleInstance` constructed before the heap part exists gets no node. It
is unmanaged, like a `unique_ptr` module of S2 §10:

- It is never pending and always a root.
- One process-wide unmanaged-owner record holds every container that such a
  module owns, also one that registers late. Every object and module cycle
  marks from it as a root (§4). A plain delete of the module unregisters
  its containers from the record.
- `ModuleInstance::terminate()` deletes it, because no node shares its
  ownership. The C module-delete call goes through `terminate()`. No owner
  release is refused, so no handle leaks.
- An adoption into VM ownership and a registration in a store return an
  error.

A plugin copy must not construct a container before its attach (§10). A
debug build asserts it.

In S2 a component instance follows the same rule, also a host-created one such
as a plugin instance from `PluginComponent::create` (`include/plugin/plugin.h`).
Its constructor needs no heap part. A path that publishes a component owner
hold, a store link, a registration, or an entry first calls
`RefHeap::tryGetGlobal()`, and fails with its error before it publishes
anything. The constructor also allocates no lock block. The first publication
allocates it and fails with `AllocationFailed` if it cannot. An instance that no
path published has no teardown record, and its `terminate()` deletes it in place
(S2 §12).

### Allocation failure reasons

The baseline returns `RefHeapFull` for four causes
(`lib/system/refheap.cpp`): an oversized request, a full partition or data
range, a failed `bad_alloc` of bookkeeping, and a failed page commit or
mapping. It returns `AllocationFailed` for a fifth cause: a constructor
that runs out of memory in a new object slot. `RefHeap::construct` runs such
a constructor through `tryConstruct` and frees the slot
(`include/runtime/refheap.h`). Only the second cause is repairable by a
collection or a finalization. So each `RefHeap` allocation returns an
internal reason:

| Reason | Cause | Effect |
|---|---|---|
| `Capacity` | No free slot, but the request fits its partition | Starts the pressure loop of S2 §7, an object collection, or a VM retry |
| `Impossible` | The request needs more slots than its partition holds in total | Fails at once |
| `System` | Any other cause | Fails at once |

The public error code stays `RefHeapFull` for all three, and
`AllocationFailed` for a constructor that runs out of memory, which is a
`System` reason. A struct or array allocation reports `RefHeapFull` after a
`Capacity` failure that a collection did not repair. `GCAllocationFailed`
goes.

- A batch requests the sum of the function slots of its core module or component
  unit. The batch of a core module outside a component also counts its possible
  stand-in functions (S2 §7). A component batch sums the core module
  instantiations and the canonical built-ins of every definition that the unit
  instantiates (S2 §12). It is reserved once, before any part instantiates, so
  no start function runs again.
- Published, reserved, `Deferred`, `Retiring`, and `Tombstone` slots count as
  used. So does a slot whose generations ran out (§2), for the rest of the
  process.
- A reservation rollback is a progress event of S2 §7 for other waiters.
- Function slots that another thread reserved and did not yet commit or roll
  back are not counted work. A waiter of the pressure loop does not wait
  for them. Their owner can run a start function for an unbounded time, and
  an allocation inside that start function must not wait for its own
  batch. The pressure report gives them apart (S2 §7).
- A failed node allocation, queue entry, or root reservation is `System`.
  So is a failed owner entry of a new slot. `ModuleInstance::addFunc` and
  `newException` return `RefHeapFull` for it
  (`include/runtime/instance/module.h`, `lib/executor/helper.cpp`).
- A heap that cannot be created at startup has no controller, so no
  pressure loop sees it.
- A registration never fails, because its record is embedded (§4).
- A failed `std::thread` start for an async launch returns the launch error
  of §7.
- In a build without exceptions, a failed memory allocation in a `noexcept`
  path ends the process, as today.

### What carries over from `gc-impl`, adapted to offsets

- `GC::Controller` (`include/gc/controller.h`, `lib/gc/controller.cpp`),
  with the per-thread mutator registry and the states `Running`,
  `NativeRunning`, and `Blocked`. Also `NativeScope`, the admission gate,
  the two handshakes, the table grow token against collect, and the
  shadow-frame chain.
- From `GC::Allocator` (`lib/gc/allocator.cpp`): marking and sweeping with
  the gray list, the background workers, termination by the second
  stop-the-world, and the parity flip. Also the barriers `writeBarrier`,
  `bulkWriteBarrier`, and the slot variants, and the root registries for
  tables, globals, element instances, exceptions, host and scoped roots.
- The interpreter integration: `pollGCSafepoint`, `autoCollect`, the value
  stack hooks in `StackManager`, and the barriers in `refInstr.cpp`,
  `variableInstr.cpp`, `TableInstance`, and `GlobalInstance`.
- The compiled-code integration (§6) and the host-root API (§8).
- The prerequisite refactor "route the instruction handlers through the
  stack manager" (`2d801a03b` on `gc-impl`), which `feat/ref-heap` lacks.

### What `RefHeap` replaces

- Object storage. The GC `Header`, the allocation with `operator new`,
  `ObjectIndex`, `GCInstance::RawData`, and `allocateRaw` go. A GC object is
  a `RefHeap` data slot of kind `Struct` or `Array`.
- The all-object list and the gray list link through `HeapHeader::AllNext` and
  `HeapHeader::GrayNext` as 32-bit slot offsets. Zero ends a list. Every other
  place that holds a reference holds its 64-bit word (§2).
- The color lives in `State`, which takes bytes 2 and 3 of the header, two of
  the three reserved bytes on `feat/ref-heap` (`include/runtime/refheap.h`).
  `State` is one `std::atomic<uint16_t>` (§2). The header keeps its size and the
  positions of its other fields, so the header positions that compiled code
  reads do not change. The colors are the two parity colors of `gc-impl` and
  gray. Byte 1 stays free.
- "Is this word a GC object" becomes a lock-free `RefHeap` query: is its low
  half a data-region offset at the start of a live `Struct` or `Array` slot, and
  is its high half the generation of that slot?
- The type comes from `TypeId` and the `CanonicalTypeTable`, not from
  `definingModule()` and `getInnerPtr()`. Tracing is precise. It follows
  only the reference fields that `getStructLayout()` and the field storage
  types give.
- The heap limit and the pressure signal come from `RefHeap`.
- The port keeps the layout rule of `e4284a28a` for the members of `RefHeap`
  and `Part`. A mutex, and the members that change under it, start on their own
  64-byte line (`kCacheLineSize`). The members that lookups read, and that do
  not change after the creation, share no line with them. Each new member of the
  port goes to the group of the lock that guards it. An atomic counter that
  allocations write, such as `DataUsage`, goes to the group of `DataMutex`.
- The coherent slot of `gc-impl` (`include/gc/coherent_slot.h`), with its
  128-bit path, its striped fallback, and its lock table. A reference is one
  64-bit word (`RefVariant` in `include/common/types.h`), so the 64-bit slot
  functions of §5 replace it.

### What goes, because there is one collector

- `setAllocator`, `claimForRegister`, `detachAllocator`, `AttachRefs`, and
  `hasForeignAllocator` on tables and globals, and `RegisteredRootsClaim`.
- `isManagedByController`, `rejectForeignManaged`, and the
  `IncompatibleImportType` checks on shared tables and globals in
  `import.cpp`.
- The module owner stamps (`getGCRootsOwnerId`, `stampGCRootsOwner`,
  `GCRootsGeneration`, `kSharedGCRootsOwner`),
  `attachRegisteredModuleRoots`, `claimCalleeModuleRoots`, and
  `admitsDirectCompiledCall`.
- `resolveCanHoldManagedNoTypeList`. A container registers by its value type
  alone (§4).
- The operation, launch, and handle leases, and the drain in
  `beginClosing`, which keep a per-executor allocator alive. Only the lease
  code that keeps a module alive for an async invocation (`ModulePin`)
  stays. A destroyed executor or VM still unregisters its threads, releases
  its host roots, and waits for its own async workers (§7).
- Their tests: most of `GCOwnershipTest.cpp`, and the raw C API mutation
  refusal tests.

The port also removes the two test hooks of `gc-impl` outside
`Allocator::Hooks`. No test hook goes into production code beyond those
(Overview §2):

- `Executor::setPreHostCallHook` (`include/executor/executor.h` of
  `gc-impl`). It holds a host call in the window of the per-executor
  root-ownership check, which goes above. Its tests in
  `GCOwnershipTest.cpp` go with that check.
- `GC::PhaseObserver`, with `GC::GCPhase`, `Allocator::setPhaseObserver`,
  and `Controller::setPhaseObserver`. A ported test that used it follows
  §13.

### Tests

- Create a module during a heap failure, recover the heap, and check each
  rule for an unmanaged module.
- Compile under a thread-start failure.

## 2. Allocation and publication

`struct.new`, `array.new*`, the compiled intrinsics, and (S2) `catch_ref`
allocate through the collector. The invariant: a slot has one point of
publication, set last, so no lookup and no marker sees unset fields. It is the
bitmap bit for a data slot and the `Generation` field for an object slot. Today
`structNew` and `arrayNew` in `refInstr.cpp` fill the fields after `makeData`
returns, and `allocateData` sets the live bit before it returns.

### The word and the header

A reference is one `uint64_t` (`RefVariant::Word`). Null is 0. An i31 value is
odd, with a zero high half. For an object, the low half is the tagged slot
offset, and the high half is the generation, which is never 0.
`RefHeap::getSlotOffset`, `getGeneration`, and `makeWord` convert between them.
In this document, "word" means the 64-bit value, and "slot offset" means its low
half.

Each allocation in a slot gets another generation, and each lookup of a word
compares it. So the word of a freed object finds no later object in the slot,
except after a wrap in a data block (see "The generation of a data slot").

The header has 32 bytes:

| Bytes | Field | Use |
|---|---|---|
| 0 | `Kind` | The kind of the object |
| 1 | Reserved | None |
| 2 to 3 | `State` | The 16-bit state word (see "Atomic header fields") |
| 4 to 7 | `SelfOffset` | The slot offset of the slot itself |
| 8 to 11 | `TypeId` | The canonical type id. In a free object slot, the link of the free list |
| 12 to 15 | `Length` | The length of an array. In an object slot, its last generation, also while the slot is free, reserved, or (S2) a tombstone |
| 16 to 19 | `RefCount` | The owner count of a `SharedHeapPtr` |
| 20 to 23 | `AllNext` | The slot offset of the next object of the all-object list. (S2) In a function slot, the link of the deferred-free, the retiring, or the tombstone list |
| 24 to 27 | `GrayNext` | The slot offset of the next gray object. (S2) In a function slot, the node index, the backward link of the retiring list, or the birth of a tombstone |
| 28 to 31 | `Generation` | The generation of the live object, or 0 while the slot is not live |

A function slot is never on the all-object list or the gray list, so its S2 uses
of `AllNext` and `GrayNext` are free (S2 §1, S2 §4).

The limits of `feat/ref-heap` apply: 16,777,216 functions, 33,554,432 extern
boxes, and an object offset that counts units of 2 bytes. The partition code
follows `RefHeap::getSlotStride` and `RefHeap::getPartSize`.

### Data slot steps

The data partition holds structs and arrays.

1. The constructor inputs stay in roots (the value stack, or the shadow
   frame in compiled code), where a pressure collection sees them. The
   handler pops them only after step 4.
2. A new `RefHeap` call reserves the slot for the allocating thread and gives it
   a generation, so the whole word is known here. The collector writes `TypeId`,
   `Length`, and the color, and zeroes the reference fields.
3. The constructor writes the fields. No safepoint lies between step 2 and
   step 4.
4. Publication runs under the phase gate (§5). In one critical section, it reads
   the phase, picks the birth color, and links the slot into the all-object list
   under its mutex. Last, it sets the bitmap bit with a `fetch_or` with release
   order.

Step 3 skips the barrier. So in S2, publication runs the escape check of
S2 §2 on each written reference field before the live bit. Otherwise a
struct that M builds with its own funcref leaves M without `Escaped`. This
covers `struct.new`, every `array.new*` form with its bulk initializers,
and an exception payload (not the tag) for `throw` or `catch_ref`. It runs
only for types with a funcref or exnref field.

### Reservation and the publication point

A reservation leaves the `LiveBits` bit clear. `allocateData` finds a free small
slot by inverting the `LiveBits` word. So each small slot block gets a second
bitmap, `ReservedBits`, under `DataMutex`. A small slot reservation sets its
reserved bit and raises `Used` under `DataMutex`. The search skips a slot with
either bit set. A large slot reservation takes its blocks out of the free runs.
The reservation constructs the header with placement new, as `allocateData` does
today, and writes the new generation into it. After step 4, the commit clears
the reserved bit under `DataMutex`.

`findDataSlot` acquires the bitmap word, checks the bit, and only then compares
`Generation`. So neither it nor `decodeRef` sees a reserved slot. No supported
data slot reader checks `Generation` alone. The compiled header check reads
`Generation` only on function slots. A debug check that reads `Generation`
acquires it. One 64-bit word of `LiveBits` covers 64 slots, so a publication can
race a neighbor's free. Every bit change is an atomic read-modify-write
(`fetch_or` to publish, `fetch_and` to free), as in the baseline. So no update
loses another slot's bit.

### The generation of a data slot

Each 64 KiB block has one counter, `Block::Generation`, the last generation of
the slots that start in the block.

- A reservation raises the counter under `DataMutex` and writes the result to
  `Generation` of the header with release order. A slot that spans blocks uses
  the counter of its first block.
- The counter goes from `UINT32_MAX` to 1 and skips 0.
- A rollback does not lower the counter. That generation is not used.
- Nothing resets the counter: not the return of a block to the free runs, a new
  size class, or a page reset. It is part of the block metadata.
- The counter never takes a block out of use. The port removes the two rules of
  `feat/ref-heap` that retire a data block at its last generation: the early
  exit of `releaseData`, and the generation test that takes a block off its
  partial list in `allocateData` (`lib/system/refheap.cpp`). With a collector,
  short-lived objects use the same blocks again and again, so these rules would
  lose heap space in a long-running process.

The wrap is safe inside the runtime. The sweep frees a slot only after marking
proves that no root, frame, or container holds its word. So only a copy that the
collector does not know can be stale. That is a `WasmEdge_Value` in host memory
with no root, and its use is already a caller error (§8). It can match a new
object only at the same slot, and only after an exact multiple of 2^32 - 1
allocations in that block.

### Block lists

The partial set of a class becomes an intrusive list through the block
metadata array. It replaces the shared spare node `SpareClass`, so a list
move allocates nothing. Under `DataMutex` a block is on exactly one list,
by its state. A slot is occupied while its live bit or its reserved bit is
set. The port has no `PendingFree` chain (see "Data slot rollback and
frees").

| State | Condition | Transitions |
|---|---|---|
| `Partial` | Has a free slot | The only blocks that the search takes |
| `Reserved full` | Every slot is occupied, some reserved | A reservation of the last free slot moves the block here. A rollback or sweep free that frees a slot moves it to `Partial`. A commit of the last reserved slot moves it to `Full` |
| `Full` | Every slot is live, none reserved | A sweep free that frees a slot moves it to `Partial` |
| `Returned` | No slot is occupied, after a rollback, a sweep free, or a large reservation rollback | Leaves every list of its class, keeps its class, and joins the list of returned runs. The search never takes it |

A sweep applies these rules to each touched block, after its frees and
`releasePending`. A block with a reserved slot never moves to `Returned`,
so its reservation can still commit or roll back. Every sweep drains the
returned runs, rolled-back large slots included, into the free runs for
the pressure path (S2 §7). The intrusive free-run index links through the
block metadata. It replaces `FreeRuns`, `RunStarts`, `reserveRun`,
`SpareRun`, and `SpareStart` (`lib/system/refheap.cpp`), so inserting a
returned run cannot fail. Only a `Returned` block is reset.

### Data slot rollback and frees

A constructor can fail between step 2 and step 4. `RefHeap::freeData` ignores a
slot with a clear bitmap bit, so a matching new call returns the reservation by
its handle. Under `DataMutex` it checks that the slot is reserved and not live,
clears its reserved bit, and lowers `Used`. `HeapHeader` is trivially
destructible, so no destructor runs. The bitmap bit was never set, so the marker
rejects the slot and the rollback needs no phase gate. The generation of the
reservation stays used up, so its word never finds an object before a wrap.

A freed data block can come back with another size class or in a large slot
(`releaseData`, `takeBlocks`, `setupBlocks`). `retireData` ends the header of
each freed data slot and gives the pages of a large slot back to the system, or
zeroes the slot. If the reset leaves the range of a large slot without pages
(`Allocator::ResetResult::Decommitted`), `retireData` does not give the slot
back. It chains the slot on `DecommittedHead` through the `Used` field of its
first block. The bitmap bit is clear and the header has ended, so no marker and
no search sees the slot. The blocks keep their size class, so the slot stays
occupied. `releasePending` then calls `Allocator::recommit_chunk` on each
chained slot and gives back a slot whose pages return. A slot that still fails
stays chained, and the walk continues with the next one. The port keeps this
chain when it moves the block metadata to intrusive lists. A large slot is on no
class list, so the chain never shares a link with a list of §2. So a data slot
header lives only from its reservation to its free. Only after that can the
block be reclassified or reset. Only the sweeper frees data slots, reclassifies
blocks, and calls `releasePending`. The sweeper never runs while marking is
active. So a reader that holds a root never sees its slot freed (§3), and no
marker sees a class change.

A free clears the bitmap bit with release order. Then `retireData` ends the
header, and the slot becomes free under the `RefHeap` lock. A reservation of a
reused slot finds the bit clear and constructs a new header. A free allocates
nothing. Today a free whose release bookkeeping cannot allocate
(`reserveRelease`, `lib/system/refheap.cpp`) chains the slot on `PendingFree`.
The intrusive class lists and the free-run index above replace each allocation
of that bookkeeping. So the port removes `PendingFree` and its path in
`freeData`, and keeps `releasePending` only for the `DecommittedHead` chain.

Every sweep runs `releasePending`, also one that finds no white slot. A slot
on `DecommittedHead` keeps its space until a sweep commits its pages again.
The port removes the call of `releasePending` from `allocateData`. The
class word of a block and the bitmap words become atomic (§5).

### The object partition

The object partition holds functions, exceptions, and extern boxes, with no
bitmap. Each slot has its own generation counter in `Length`. Today
`allocateObject` pops a free slot or bumps `Top` under the partition mutex, and
raises `Length`. `setLive` stores the generation in `Generation`, and a fresh
slot then publishes `Top`, both with release order. `findPart` compares
`Generation` with the word after an acquire load. `freeObject` stores 0 in
`Generation`, sets `Kind` to `Free`, zeroes the body, and pushes the slot. In
the port:

- `Generation` is the one point of publication. A reserved slot has a
  `Generation` of 0 and the state `Reserved`. The marker's query for a readable
  function slot (S2 §4) and `findPart` refuse it.
- A reservation raises `Length` and writes `Kind`, `TypeId`, (S2) the node index
  of S2 §1, and the state word under the partition mutex. It leaves `Generation`
  at 0. A standalone host function writes its canonical `TypeId` after the
  reservation, before construction (S2 §10). Then the owner constructs the
  object. Commit stores `Generation` last, from `Length`, with release order.
- A reservation gives its whole word before publication, because a
  `FunctionInstance` stores its own word (`HeapOffset`, 64 bits).
- A reused slot keeps `Length`. Only the first carve sets it to 0.
- A rollback or a free stores 0 in `Generation` with release order and keeps
  `Length`. If `Length` is `UINT32_MAX`, the slot does not go back on the free
  list and is not used again.
- An exception commits under the phase gate with its birth color, as a
  struct does. A function commits where its module's instantiation
  consumes the reservation, with no phase gate, because the marker finds a
  function only through a reference.
- A rollback, used or not, returns the slot to the free list under the partition
  mutex, unless its generations ran out. The generation of the reservation stays
  used up.
- A constructor can throw, for example the deep copy of a
  `FunctionInstance`. Today `RefHeap::construct` catches the failure through
  `tryConstruct`, frees the slot, and returns `AllocationFailed`
  (`include/runtime/refheap.h`). In the port that path rolls back the
  reservation in place of the free. The slot was never published, so the
  rollback needs no phase gate and no deferred free.
- A function slot reaches the free list only through the paths of S2 §4. The
  deferred free frees under the phase gate, which ends the marker's interest.
  The sweep frees other slots and tombstones with only the `RefHeap` locks,
  after marking ends. So no marker inspects the header fields that a reuse
  resets.

### Atomic header fields

On `feat/ref-heap`, bytes 1 to 3 of the header are plain reserved bytes,
`initHeader` assigns most other fields as plain fields, and the free of a small
data slot clears the whole slot with `memset`. The free of a large data slot
resets its pages, and uses `memset` only if the reset returns `Unchanged`. In
the port, `State` in bytes 2 and 3 is one `std::atomic<uint16_t>`, the state
word, for every slot kind. A data, exception, or extern box slot keeps its color
there, and a function slot keeps its flags. Every access has the full 16 bits,
so no two accesses overlap with different widths. (S2) `GrayNext` becomes a
`std::atomic<uint32_t>`, because it holds the node index in a function slot. In
S1 it stays plain, under the phase gate. Compiled code accesses neither field. A
`static_assert` checks their size, alignment, offsets, and `is_always_lock_free`
on 32-bit and 64-bit hosts. Object partition slots have one fixed size.
Placement new constructs the `HeapHeader` at the first carve, and it is never
`memset` again. A free resets the atomic fields with atomic stores and zeroes
only the body. A function slot has no color, so it uses the state word for its
flags, in fixed bits: `Reserved`, `Published`, `Deferred`, `Retiring`,
`Tombstone`, the tombstone mark bit, `Unconsidered`, and the two completion bits
of S2 §4. `CountedDeferred` of S2 §4 is a bit there too. No side storage is
needed.

`TypeId` stays a plain field. A reservation writes it before the release store
of `Generation`, and nothing changes it until the free. (S2) So the rooted type
lookup of S2 §10 reads it with no gate and with no test of `Generation` or
`Tombstone`. That is safe only in S2, where a reference in a container keeps the
slot from reuse.

S1 has no such lookup and no tombstones, and it keeps the type test of
`feat/ref-heap`. `Matcher::matchRef` (`include/runtime/matcher.h`) resolves a
function reference with `RefVariant::getFuncInst()`, which compares the
generation. If the function is gone, the result is null and the reference
matches no type. So a stale funcref never gives the type of a later function in
the slot. If the function is live, `Matcher::getFuncTypeId` takes its
`FunctionInstance`, not a word. It returns the canonical type id that the module
of the function holds for its type index, or the id that a host function with no
module keeps itself. It does not read `TypeId` of the slot header.

### Birth color and lists

The gray-list mutex is the phase gate. The all-object list mutex nests
inside it (`Allocator::markGray` in `92c22d530:lib/gc/allocator.cpp`).
`CurrentMark` is the color that the active or next cycle gives a reached
object. The other parity color means unmarked. A cycle keeps `CurrentMark`
from its first handshake to the end of its sweep, where the parity flip
swaps it. At startup it is the first parity color.

| Phase | Birth color | List |
|---|---|---|
| Marking, from the first handshake to the switch to sweeping | Gray | The gray list, in the same critical section, as in `gc-impl` |
| Sweeping | `CurrentMark`, so the running sweep keeps it | The new all-object list, not the one that the sweeper detached |
| Idle, also before the first cycle, and `Completing` (§5), which follows the parity flip | The other color than `CurrentMark` | Unmarked for the next cycle, which frees it unless marking reaches it |

The gray list exists only while marking, and `GrayNext` belongs to its mutex.
The list is empty at the switch to sweeping, because the termination check runs
under that mutex. `AllNext` belongs to the all-object list mutex, except on the
list that the sweeper detached (§5). The two lists hold slot offsets and contain
only allocated slots. So an internal accessor gives the header for a slot offset
with no generation check. It has only these users:

- The code of the all-object list and the gray list.
- `RefHeap::sweepFree`, which gets the slot offset of a white slot from the
  detached all-object list (§5). Only the sweeper calls it.
- (S2) The code of the deferred-free, retiring, and tombstone lists of S2 §4.
  The slots on these lists have a `Generation` of 0, so a generation check
  refuses each of them.

### Ownership

`ModuleInstance::newData` and `OwnedDataSlots` stop holding structs and
arrays. The reservation handle gives up ownership to the collector. In S2
exceptions follow the same protocol in the object region, and
`OwnedExceptionInsts` goes. An exception allocation counts toward the
allocation trigger.

### Tests

- Roll back several reservations that filled their blocks, with allocator
  failure injected.
- Roll back a large reservation, then recover the data partition under
  pressure.
- Roll back the last slot of a full block during marking, then allocate a
  different size class.
- Make two reservations in one block, commit one, and roll back the other.
  A third allocation never takes the reserved slot.
- A block that is freed and comes back with another size class.
- A block that becomes part of a large slot.
- A large slot whose pages are reset.
- A large slot whose reset returns `Decommitted`. A sweep with the recommit
  still failing keeps the slot chained, and a later sweep with a working
  recommit gives its blocks back. The test uses the existing `Pages` member
  through `RefHeapTestAccess`, as `test/runtime/RefHeapTest.cpp` does. The
  baseline tests there that reclaim a chained slot through an allocation run
  a sweep instead.
- A sweep frees slots of several size classes and a large slot while the
  test-binary replacement of `operator new` fails every allocation. Each
  slot is free after the sweep, and the next allocation of each class
  reuses one.
- The next allocation in a block whose counter is at `UINT32_MAX` uses the same
  block and gets generation 1, and the word of the freed object finds nothing.
  Do it with a live neighbor slot, whose word still finds only its own object.
- The counter of a data block survives a return to the free runs and a new size
  class.
- A large array that starts in a block with a high counter uses the counter of
  its first block, also after a wrap.
- A rolled-back data or object reservation uses up its generation, and its word
  never finds an object.
- A rolled-back reservation of a function slot in its last generation does not
  bring the slot back.

## 3. Roots and resolved pointers

A root is a location that the collector enumerates and reads as live
references. The invariant: every reference that a mutator or a registry
holds is in a scanned root, or a barrier shades it.

### The root locations

The port removes the conservative native stack scan of `gc-impl`, so a
missed root fails a test. Runtime C++ code that holds a reference across a
call that can collect keeps it in a location below. A `DataView` or a raw
slot pointer is never a root.

| Location | Holds | Scanned while |
|---|---|---|
| Value stack of a registration | Operands, locals, constructor inputs, host arguments until the host function returns | The registration is active |
| Shadow frames | Live references of compiled code across calls and polls, the reference buffer of the compiled catch (S2 §8), entry frames (S2 §9) | The frame is on the chain |
| Unwind record | Tag, tag node, payload, word of the exception reference (S2 §8) | From the throw to a clear point |
| Auxiliary roots | Per-registration sources, such as the pending exception payload | The registration is active |
| Host-call result roots | Host function results, as operation roots of the call (see Host callback results) | From the reservation to the push |
| Scoped roots | References that native code holds across a scope, constructor inputs of native callers, a restore plan | Their scope |
| Host roots and producer bags | Retained results and getter values (§8) | Until released |
| Operation roots | Results of a synchronous call until the commit (§7, S2 §6) | The call |
| Async handle bags | Async results (§7) | Until the handle is deleted |
| Registered containers | Table, global, and element entries (§4) | Per the table of §4 |

- Auxiliary roots are per registration. Each keeps its source alive until
  it unregisters, and restores the previous one on reset. In `gc-impl` one
  `AuxRoots` pointer per thread (not restored by `Registration::reset()`)
  and one payload from `Executor::pendingExnRoots()` let a nested executor
  overwrite the outer state.
- S1: Each registration owns its pending exception record (payload and the word
  of the exception reference). `PendingExn` points to the current one. S2 adds
  the node id of the tag's module and the lifetime rules (S2 §8).
- Host roots and scoped roots are per process. `releaseAllRefs` on an
  executor or a VM releases only the roots that it retained.
- In S1 the Wasm C API store keeps no references (`feat/ref-heap` at
  `e4284a28a`), and its references are no host roots. S1 frees only structs
  and arrays, and a Wasm C API reference names a function or an extern box. A
  stale function reference traps or reads as null. (S2) S2 §11 adds the
  `retained` set of the store, a new registry of host roots.
- S1: The compiled catch roots its payload, which can hold a struct, with
  the shadow frame over the reference buffer of S2 §8. S2 adds the new
  exnref to that frame.
- S1: Every exception instance registers as a root, because its payload can
  hold a struct or an array. S2 drops this, because marking reaches
  exceptions as objects.

A hand-off moves a reference to the next location with no safepoint between,
or writes the destination first. §2, §6, and S2 §9 give the hand-offs of
constructors and compiled code. S2 §8 gives the exception hand-offs.

### Typed and untyped locations

Two root locations are untyped: the value stack and the host call argument span
on it. `pushShadowFrame` in `gc-impl` spills every reference local and every
`Int64x2Ty` operand, because a reference and a `v128` shared that LLVM type
there. Compiled code now carries a reference as an `i64`, `RefTy` in
`lib/llvm/compiler/context.h`, the same LLVM type as an `i64` number. So the
LLVM type no longer tells a reference. The compiler keeps the Wasm value type of
each operand next to its operand stack, and the port spills only reference
locals and reference operands, each into an 8-byte shadow slot. Numbers, `v128`
included, are not spilled, so a call site with no live reference pushes no
frame, as in `gc-impl`. (S2) S2 §9 adds frames with no slot at some call sites,
for the callee field. A shadow slot holds only references, but the marker still
checks its word by the candidate rule below.

A value stack slot stays a 16-byte `ValVariant`, because it can also hold a
`v128` value. A reference in it is the 64-bit word in bytes 0 to 7, where every
member of the untagged union starts.

- Every write into a value stack slot writes all 16 bytes, and a value
  zero-fills its unused bytes, a reference its bytes 8 to 15. This covers
  pushes, slot reuse, argument and result copies, initial locals, and in-place
  changes.
- One audited write path. `StackManager` exposes only whole-slot writes of a
  zero-filled `ValVariant`, and only they write a stack slot. A handler never
  calls `emplace` on a stack slot. `ValVariant` has no tag, and
  `Variant::emplace` constructs only the selected member
  (`include/common/variant.h`). So an `emplace` of a reference over a wider
  value leaves bytes 8 to 15, and the candidate rule misses the reference.
  `readField` (`lib/executor/engine/refInstr.cpp`) already starts from a zero
  `uint128_t`. A type map costs a write on every push.
- The write width. A typed whole-slot write takes its width from the C++ static
  type of the value. `uint32_t` and `float` give 4 bytes, `uint64_t`, `double`,
  and `RefVariant` give 8, and `uint128_t` gives 16. The write builds the slot
  from a zero `uint128_t`, as `readField` does. An untyped `ValVariant` write is
  allowed only in two cases. One is a slot-to-slot copy. The other is an
  argument, result, or proxy copy-back, where the caller passes the `ValType`
  from the `FuncType` or the tag type.
- The builder audits every handler that changes a slot in place. These are
  the reference operators (`ref.is_null`, `ref.eq`, `ref.test`,
  `i31.get_*`, `struct.get`, `array.get`, `br_on_*`), the vector operators,
  and the branch and return stack rewrites. The intrinsic and proxy
  copy-back buffers and the argument and result copies are also audited.
  In a debug build `StackManager` records the index and the write width of
  each slot that an instruction writes. A slot-to-slot copy records the
  width of its source. After the instruction it tests that each of those
  live slots is zero above its width.
- The candidate rule. A reference carries no type word, so the collector accepts
  a value stack slot by its value only. The slot passes if bytes 8 to 15 are
  zero and bytes 0 to 7 hold a word that the marker accepts (§5). A shadow slot
  passes if it holds such a word. Otherwise the collector ignores the slot.

A numeric value on the value stack can pass the checks only if its low 64 bits
equal the whole word of a live object, such as an `i64` with that value. An
`i32` cannot, because the high half of its slot is 0 and no object has
generation 0. A value that passes retains its target until the slot is reused.
The design accepts this rare false root, because nothing moves, and the
documentation states it. The stale exception rule of S2 §1 does not need the
absence of false roots, because of its generation check. A false root can also
keep an object whose funcref field holds the word of a freed function. That word
names no slot, also after the slot is reused. S2 §12, "The closed flag", shows
that the marker stays safe then.

### Compiled code locations

Compiled code keeps its references in shadow frames, scanned by the candidate
rule. Numeric values stay on the unscanned native stack. The reference buffer of
the compiled catch (S2 §8) holds one 8-byte shadow slot per reference output
that the clause exposes. A typed catch exposes the payload of its tag.
`catch_all_ref` exposes only the exnref, in one slot. In S1 the exnref is
module-owned and goes in the same buffer, and the S1 registration root keeps the
exception and its payload. The unwind record protects the hidden payload until
the exnref is published, and then the exception object does. The mixed output
buffer of `kCatchPop` is not a root. The catch copies the references to the
reference buffer before any safepoint.

### The callee across the entry poll

`runCallRefOp` (`lib/executor/engine/controlInstr.cpp`) pops the funcref
before `enterFunction`, and `runCallIndirectOp` copies the entry to a C++
local, also in their tail forms. The `gc-impl` poll opens `enterFunction`,
so it can miss the only callee reference. In the port the entry poll runs
after the callee frame push, in all these forms, for host and Wasm callees.
No safepoint lies between the pop or table read and the push. The frame
then roots the callee's module (S2 §4), and the arguments are on the value
stack.

For a compiled callee, this entry poll is the poll at the start of the
compiled function: `checkStop`, then `checkSafepoint`, with the reference
parameters in its shadow frame. `enterFunction` does not poll before a
compiled callee. Until that poll, the arguments stay on the value stack of
the registration, which the root scan reads.

### Root reservations

Scoped roots, producer bags, operation roots, and async handle bags can
allocate. So an operation first reserves room for every root that it can
add, by a count known in advance (the results of the function type, or the
values that the call returns). A failed reservation fails the call with no
root and no output write. After success, no insert can fail. The reserved
records belong to the one operation. No other thread and no reentrant
finalizer can take them, and spare capacity of a shared bag never counts.
An uncommitted record is in no bag. `releaseAllRefs` and the counts do not
see it, and the operation drops it on failure.

- A call that returns retained results reserves, before it invokes
  anything, its operation roots, its final producer roots, and the records
  of any reference conversion of its C wrapper. On failure it returns the
  error with no invocation and no write to the caller's buffer. It copies to
  the buffer after the drain of S2 §6.
- An async launch reserves the handle's result bag for every result of the
  function type. A failure is a launch error, so an async result never needs
  a fallback bag.
- A launch that resolves its target late (a named S1 call, or a one-shot
  run that parses in the worker) reserves in the worker. It does this after
  it resolves the function and before it calls it. A failure is the
  handle's error. For a one-shot run, the effects of the start function
  stay, as for an `execute` error after an instantiation today.
- A `*Retained` getter and `WasmEdge_AsyncGetRetained` reserve before they
  read.

### The publication cut

A thread in a `NativeScope` keeps running during a handshake. So it can change a
shared root registry during the scan: the host roots, the scoped roots, the
async result bags, the container registries, or (S2) the store's `retained` set
of the Wasm C API. The publication cut makes this safe:

1. The phase word is atomic. It holds the phase (idle, marking, sweeping,
   or `Completing` of §5) and the cycle kind (object or module
   collection). Every phase store takes the phase gate and is sequentially
   consistent. It is one `std::atomic<uint64_t>`, and a `static_assert`
   requires `is_always_lock_free`. Its high `kCycleSeqBits = 56` bits hold
   the `CycleSeq` of the latest cut (S2 §5). Its low 8 bits hold the phase
   and the kind. One helper packs and unpacks the word. A cut stores the
   new sequence and the marking phase in one store. Every later phase store
   keeps the sequence.
2. Every insert and removal takes the registry's own mutex. Under it, the
   operation loads the phase word with a sequentially consistent load, and
   shades before it drops the mutex. The registry lock comes before the
   phase gate in §11, so the shade can take the gate.
3. The first cut. At the first handshake, the coordinator takes the release
   lock (S2) and then the phase gate. In that critical section it takes the
   cohort and the module roots of S2 §3 (S2), and stores the marking phase
   with its cycle kind. Then it drops both and scans each registry under its
   mutex. The phase store is sequenced before each scan takes its mutex.
4. During marking, an insert shades the inserted value, and a removal
   shades the removed value. Outside marking, neither shades. In a module
   collection, a shaded funcref also marks its module (S2 §4).

A handoff between two registries inserts into the destination first: a scoped
root that becomes a host root, `releaseAllRefs`, (S2) the close of a Wasm C API
store, and the delivery of an async result. S2 has no second cut. The cohort,
the root set, the cycle kind, and the edge barrier of S2 §4 all start at the
same store. The other phase changes are the switch to sweeping in the second
handshake and the stores of the end step (§5). A thread that stores into a
container or an object, such as a C API setter of §8, runs as a registered
mutator. The handshake parks it.

Correctness. An operation under the registry mutex before the scan is in
the scan. One after the scan follows the phase store and shades. One
between the cut and its scan shades redundantly. An operation can load
marking and then lose the gate race to the switch to sweeping. Its shade
then sees sweeping and declines. The snapshot property of §5 makes this
safe. Every value held after the first cut was reachable at the cut or born
after it. When the termination check passes, both kinds are marked. A shade
that wins the gate first puts its value on the gray list, so the check
fails and marking continues.

### Roots that a registration owns

The value stack, the shadow chain, the unwind record, and the auxiliary
roots belong to one registration. The coordinator reads them while the
thread is parked or in a `NativeScope`. A thread changes them only in the
running state: a native proxy that fills a result buffer, the hand-off of
an unwind record, and a nested entry, also through an attached copy, that
installs or restores a registration. A host callback is the exception (see
Host callback results). Entering a `NativeScope` publishes them with a
release store of the thread state, which the coordinator acquires before it
scans. To change them, the thread first returns to the running state,
which waits during a handshake, as in `gc-impl`. A reference that native
code keeps across the scope goes into a scoped root, under the publication
cut.

### Host callback results

`HostFunctionBase::run` receives a writable result span and runs in a
`NativeScope`. The runtime cannot see each write or move the callback to the
running state. So, as in `gc-impl`
(`runHostFunctionNative` in `92c22d530:lib/executor/helper.cpp`), with
one change: before the callback runs, the executor reserves one operation
root for each reference result, by the function type. A failed reservation
fails the call before the callback runs.

1. The result span is a private buffer of the call. The collector does not
   scan it while the callback runs.
2. Until the callback returns, each reference that it writes stays live
   through a source that the callback keeps. This is a call argument on the
   caller's value stack, a host root or retained result that the callback
   owns, or a nested call result in its producer's bag (S2 §6). A host
   function can also write a reference result early. It does this only
   with one primitive, `writeResultRoot(i, ref)`, while it still holds the
   source. The primitive first runs the escape check of S2 §2 on the
   reference. Then it writes the reserved root `i` under the publication
   cut. That result then needs no other source. `wasm_hostfunc_t::run` does
   this for every reference result (S2 §11). The root is the authoritative
   value of slot `i`. The runtime ignores the span slot `i` after the call.
3. After a successful return, still in the `NativeScope`, the runtime
   publishes the results. It reads only the reference slots, by the
   function type. For each slot that `writeResultRoot` did not write, it
   runs the escape check of S2 §2 and then writes the reserved root. For a
   slot already written, it skips both and does not read the span slot.
   Then it runs the post-host hook and leaves the `NativeScope`.
4. In the running state, it pushes the results and drops their reserved
   roots, with no safepoint between. For each reference result, it pushes
   the value of its reserved root, not the span slot.
5. On an error return, the span can be partly written. The runtime
   publishes nothing, drops the reserved roots, discards the buffer, and
   pushes nothing.

The host function documentation states two breaks of rule 2. One callback
writes a reference and drops its only source. Another writes a borrowed
reference and releases its owner.

An object that a thread makes in a `NativeScope` gets the birth color of
the phase (see "Birth color and lists") and no root. In the idle phase and in
`Completing` it is white, so the next cycle frees it. In the other phases the
birth color saves it from the running cycle only. No scan finds it until the code stores it in
a root, and a C++ local is not a root. A C++ host function that makes an object
first enters the running state with a nested registration
(`GC::Controller::registerStack`), makes the object there, and calls
`CallingFrame::writeResultRoot` for it at once. The host function
documentation states this rule.

### The authority interval

A collection can start after the return and before step 3, so rule 2 needs
the source until step 3. A host root that the thread releases inside a host
callback is not dropped at once:

- The release allocates nothing. It marks the record in its registry with
  the identity of the thread's innermost running callback, the address of
  its frame record, unique while it runs.
- A marked record no longer counts as a root of its producer. A later
  release, a count, and a public lookup do not see it. The collector still
  scans it.
- Step 4 of that callback, or step 5 on an error, drops every record marked
  with its identity. An outer callback drops at exit any that a deeper one
  left. A producer destroyed in the meantime skips a marked record.

So a callback can root a value, write it as a result, release its root, and
return. At its publication, each result of an outer callback needs its own
authority. A root that a deeper callback dropped does not count, also when
it holds the same value. A release inside the callback that owns the
result span stays allowed, deferred to that callback's exit. A release of
that root in a deeper callback is a contract violation. A source that
another thread controls is not enough, because that thread can release it
at any time. The documentation tells the callback to root such a value
first, for example with a `*Retained` getter.

### Resolved pointers

A resolved pointer is a `DataView` or a raw slot pointer that a mutator gets
from a reference. The mutator holds it only while the reference stays in a root.
It holds none across a safepoint, a `NativeScope`, or a call that can reach one,
unless the reference is rooted for the whole span. A handshake starts only at a
safepoint or in a `NativeScope`, so between two such points the root keeps the
reference. A store that replaced it shaded it. The generation does not replace
this rule, because a lookup compares it only once.

- Interpreter handlers resolve and use a slot within one instruction, while
  the operand is on the value stack.
- Compiled code keeps every live reference in its shadow frame across calls
  and polls, and spills references only there. Proxies resolve and use a
  slot within one call.
- Native code in a `NativeScope` keeps references as words in scoped roots, not
  as `DataView`s.
- A `*Retained` C API getter is the read-and-root operation. It runs as a
  registered mutator in the running state, in a no-safepoint region. A
  getter reached from a native callback leaves its `NativeScope` for it.
  The getter reads the bits under the table guard and drops the guard.
  Then it installs the host root under the registry mutex. Only then can
  it reach a safepoint. The thread acknowledges no handshake in between,
  so the value cannot be lost. The entry lock and the registry mutex never
  nest. The caller never holds the guard across the getter. A concurrent
  replacement during marking shades the old value, so the value survives
  this cycle, and the host root holds it for the next.

### New roots and pins need an authority

The collector cannot revive an object after the termination check. So a new
root or pin comes only from a value that an authority still holds:

- A value read from a root location or a container, with no safepoint
  before the new root, as in a `*Retained` getter, a result commit, and the
  Wasm C API reads of S2 §11.
- A transfer between roots with the destination written first, as in
  `WasmEdge_AsyncGetRetained` from the handle's bag, and the publication
  cut.
- A pin from an existing owner, an existing pin, or a store lookup under the
  store lock (S2, S2 §3).

A borrowed value is not an authority. A plain getter returns a borrowed funcref,
valid only while the caller owns its module (S2 §10). Its use in a setter, an
invocation, or a launch after the owner release breaks the embedder rule of S2
§2. The target can already be freed. The generation then rejects a later lookup,
but a free that races the use stays undefined. A failed getter creates no root.
A guarded host read also returns a borrowed value (§4, "Readers of a table's
backing store").

### Tests

- An in-place conversion of a reference to an `i32` during marking.
- A popped reference slot that a numeric push reuses.
- An `i32` on the value stack that equals the slot offset of an unreachable
  struct does not keep it. An `i64` that equals the whole word does.
- A 128-bit value with the whole word in bytes 0 to 7 and a nonzero byte above
  them does not keep the struct.
- (S2) Pop the only funcref of a released module in `call_ref` and in
  `return_call_ref`. Force a module collection at the callee's entry poll.
  The call runs, and the module is reclaimed after it returns.
- Run both catch clause kinds under exception allocation pressure.
- Run two callbacks at the same depth on two threads. Destroy the producer
  of a marked root inside a nested call.

## 4. Containers

A container is a table, a global, or an element instance. A data instance
shares the entry lock rules. The invariant: no visible managed heap edge
bypasses registration. A scanned container stays registered from the end
of its constructor until it unregisters. No edge that it holds is lost
while marking is active.

### Registration

Every table, global, and element instance registers at creation (by
instantiation, a host module, or the C API), with its owner module or no
owner. A container built by a public C++ constructor before the heap part
existed registers at its first heap reference or import (the first-use
transaction of §1), or at an explicit adoption. A first-use registration
never sets or changes `ModInst`. It registers under the existing owner, or
under the unmanaged-owner record of §1 for a node-less module. Only
construction by the owner module and explicit adoption set `ModInst` and
the registry link.

- The record is embedded in the container and links into an intrusive list
  of the registry. So registration allocates nothing and cannot fail, also
  in a `noexcept` constructor.
- In S1 only containers whose value type can hold a struct or an array
  register. In S2 every container registers.
- Registration runs once, at the end of the constructor that the caller
  called. Today the module-owned constructors of `TableInstance` and
  `GlobalInstance` call the standalone one and set `ModInst` later
  (`include/runtime/instance/table.h`, `global.h`). In the port they call a
  private constructor that does not register, set the owner and the
  canonical type, and then register. So a module-owned container is never a
  standalone root, and its type never resolves without its owner. A test
  builds a table whose initializer is a funcref of its own module, also
  with a delete at once.

### Which value types count

One shared predicate decides which containers count, from the static value
type after the `CanonicalTypeTable` resolves a typed reference:

| Static value type | Can hold a struct or array | Can name a module (S2) |
|---|---|---|
| `anyref`, `eqref`, `structref`, `arrayref` | Yes | No |
| `(ref null? $t)` with `$t` a struct or array type | Yes | No |
| `externref` | Yes, through `extern.convert_any` | No |
| `i31ref` | No | No |
| `funcref`, `(ref null? $t)` with `$t` a function type | No | Yes |
| `exnref` | No in S1. In S2, an exception payload can hold one | Yes, through the tag |
| `nullref`, `nullfuncref`, `nullexternref`, `nullexnref` | No | No |

In S2 an `exnref` container also counts as one that can hold a struct or an
array. An object collection does not scan a container in the function row
(the anti-goal of Overview §2). Unit tests check each row. The predicate
also filters the shade at constructor publication, adoption, and
unregistration.

A typed reference in a `TableType` or a `GlobalType` names a local type
index, not a canonical id. So the creator resolves the canonical id once,
and the record stores the predicate's result. A module container resolves
the index through its module during instantiation, as matching does
through `ModuleInstance::getCanonicalTypeId` (`include/runtime/matcher.h`).
A host container with no module takes only an abstract heap type.
`WasmEdge_TableInstanceCreate` and its size-limit form already return null
for a typed value type in the base tree. `WasmEdge_GlobalInstanceCreate`,
`WasmEdge_TableInstanceCreateWithInit`, and
`WasmEdge_TableInstanceCreateWithInitAndSizeLimit` will too. In the base
tree these three accept a nullable typed value type with a null value
(`lib/api/wasmedge.cpp`). Each call checks the type before it constructs
the container, so the C API never reaches the assertion below. The C++
constructors with no module get a new debug assertion for it. Today the
one-argument table constructor asserts only a nullable reference type
(`include/runtime/instance/table.h`). No public call
takes a canonical id, and the change notes state this. The creator
registers an imported container, and adoption keeps the stored result, so
no importer or adopter resolves the type.

### The edges of a container

- A table: its live entries and its stored `InitValue`, which the
  one-argument grow (`include/runtime/instance/table.h`) copies into new
  entries. `gc-impl` scans it too (`lib/gc/allocator.cpp` on `92c22d530`).
- A global: its value.
- An element instance: its references, until `elem.drop` clears them.

### Publication by a constructor

`GlobalInstance` sets `Value` directly, and `TableInstance` stores
`InitValue` and fills entries from it, with no setter. So a container
registers under the phase gate after its constructor wrote its initial
values. During marking, registration shades every initial reference, as a
new object is born gray. In S2 it also runs the escape check of S2 §2 on
each initial reference, in any phase. Until registration, the initial
values stay in their source roots: the value stack, a constant expression
result, or a host root.

### Adoption

`addHostTable()` or `addHostGlobal()` can adopt a host container with no
owner:

1. Under the registry lock, adoption sets `ModInst`, and the record moves in
   place, with its visit mark, to the list of the new owner. A first-use
   registration takes the same lock, so it sees the final owner.
   In the same critical section, under the phase gate, adoption reads the
   phase and the visit mark.
2. Under the phase gate of step 1, adoption raises the pending-unregister
   count (see Unregistration during marking). It does so when marking is
   active, the container is not visited, and the predicate says this cycle
   scans it.
3. It drops the registry lock.
4. As a registered mutator in the running state, it reads and shades each
   edge of the container, the `InitValue` of a table included, then lowers
   the count. It holds the entry lock in shared mode for
   an element instance, and no lock for a table or a global (see Readers of
   a table's backing store). A concurrent store shades the old value by its
   own barrier, so no stable snapshot is needed.

Adoption runs no escape check. Every value in a container with no owner
already escaped (S2 §2) at publication or at a later write (the barrier, a
setter, a grow with an initial value, or a bulk operation).

Adoption must come before any use of the container on another thread, as
for a function (S2 §2). A use is a getter, a setter, a grow, or a store
that registers the container at first use. Adoption writes `ModInst` with
no atomic, and the C API setters read it with no lock through
`Matcher::matchRef` (`lib/api/wasmedge.cpp`). So a use that is ordered
before adoption sees no owner. A use that is ordered after it sees the new
owner, also in its escape check (S2 §2). The C API documentation of
`WasmEdge_ModuleInstanceAddTable` and `WasmEdge_ModuleInstanceAddGlobal`
will state this rule.

### Bulk writes

The builder puts each bulk helper, interpreted or compiled, in one class:

- Relocation: the slots move unchanged and no barrier runs, as in a table
  grow that moves the buffer and the grows of restore. The move holds the
  exclusive token or the exclusive entry lock.
- Removal: `elem.drop`, `TableInstance::shrinkTable`, and
  `ElementInstance::clear` run the bulk deletion barrier on the removed
  references before they clear them or lower the size. So a visit never
  reads storage that is being freed. Every table shrink, in restore or not,
  takes the exclusive token as a grow does and keeps the buffer.
- Overwrite: `table.fill`, `table.copy`, `table.init`, `table.set`,
  `array.copy`, `array.fill`, `array.init_elem`, `array.init_data` for
  references, and the C and C++ setters. Each slot uses the coherent
  exchange and the deletion barrier of §6. In S2 the escape check of S2 §2
  runs on the new value before publication, unless S2 §2 lets that path
  skip it. If the source and destination of `table.copy` or `array.copy` are
  the same table or array, the copy runs from the last element to the first
  when the destination offset is higher, and forward otherwise. The test
  compares the instance or the slot, so two imports or wrappers of one table
  count as the same. Each step is one coherent load and one exchange. A
  zero-length copy does the bounds checks only.

No helper copies reference slots with `memcpy` or `memmove` from a source
span. Restore writes inside the reader window of §9, under the exclusive
token, with no marking. So `TableInstance::setRefRestore` and its global
form skip the shade but run the escape check of S2 §2. A test restores a
foreign funcref and then releases its owner with no module collection
between.

### Entry locks

An entry lock is a reader-writer lock in each container that keeps its
backing storage and its size stable. Every table grow, also one that keeps
the buffer (§11), and `elem.drop`
(`include/runtime/instance/elem.h`) take it in exclusive mode, and the
marker in shared mode. So a reader in a `NativeScope` never reads `LiveSize`
or the limit during the plain writes of a grow (see Table metadata). A
reader never holds it across an allocation. A
thread holds at most one entry lock, so the locks need no order.

A table and a global need no entry lock in the running state (see the next
subsection). Element and data instances do, because `elem.drop` and
`data.drop` are not a stop-the-world. So `table.init` holds the source
element lock and writes the destination table with no table lock.
`table.copy`, between two tables or within one, takes no entry lock.
`array.init_elem` and `array.new_elem` hold only the element lock, because
an array has no entry lock. A reader in a `NativeScope` copies the values
of one container out before it takes another entry lock. A path that needs
two containers from a `NativeScope` first returns to the running state.

### Readers of a table's backing store

A coherent load protects the value, not the buffer address. A grow is a
stop-the-world. So every reader of a table buffer either runs as a
registered mutator outside a `NativeScope`, with no safepoint between its
bounds check, size read, and access, or holds the entry lock in shared
mode. A reader in a `NativeScope` always holds the lock. This covers the C
and C++ getters and setters, host readers, both sides of bulk operations,
initializer reads, and the coredump. It extends the `gc-impl` exclusive
token for table grow against collect. For the marker, the visit claims of
S2 §4 keep the container alive.

The guard keeps the buffer stable, not the value. So a guarded host read returns
borrowed bits, not an authority (§3). The only allowed uses are a null test, a
compare of the word, and an i31 decode. A type check, such as
`Matcher::matchRef` (`include/runtime/matcher.h`), needs a rooted value. To
check the type, keep, store, or pass the value into an invocation, the caller
uses the `*Retained` getter (§3) with no guard held.

### Table metadata

A grow updates `LiveSize` and the minimum of `TabType` with plain writes
(`include/runtime/instance/table.h`). Compiled code reads `LiveSize` through
`getSizePtr`. A reader in the running state sees both values from before
the grow or both from after. A C or C++ size query runs as a registered
mutator in the running state and copies the values. A reader in a
`NativeScope` takes the entry lock in shared mode. A returned table type
context is a borrowed view whose limits race a grow, as today. Its
documentation tells the caller to synchronize externally.

### `table.grow` from Wasm

Today `runTableGrowOp` (`lib/executor/engine/tableInstr.cpp`) and
`proxyTableGrow` (`lib/executor/engine/proxy.cpp`) read the size before
`growTable`, which returns a `bool`, so two growers can both return N. In
the port `growTable` reads the old size under the exclusive token and
returns it, or a failure. Both callers return that value. The grow can wait
for the token during a snapshot, so the initializer stays rooted. The
interpreter keeps it on the value stack until the grow returns, not in a
C++ local. The proxy puts it in a scoped root before its first wait and
drops the root after the grow returns or fails.

An allocation under the exclusive token keeps every mutator parked. So
`growTable` allocates the larger buffer before it takes the exclusive token, for
the size that it reads plus the delta. It reads the size and the capacity with
plain reads, as a registered mutator in the running state (see "Table
metadata"). Only a grow writes them, under the token, so no write races these
reads. Under the token it reads both again. If the capacity or the new buffer is
too small, it releases the token, frees any new buffer, and tries again. Under
the token it only moves the slots and swaps the buffers. It frees the old buffer
after the token release. No reader holds the old buffer then, because the swap
ran with every reader parked. Step 2 of a restore grows each table through
`growTable`, so it allocates outside the token too.

A grow by zero is a size read. It returns the size with no token and no
allocation, by the rules of "Table metadata". So it sees the size from before or
after a concurrent grow, and it succeeds also after the shutdown of §10. A grow
past a limit fails before it allocates, and the limits are checked again under
the token. If the capacity is enough, the grow allocates nothing. The new
capacity follows the geometric rule of today. The grow tries again only after
another grow of the same table succeeded. Each of those raises the size toward
the maximum, so contention alone never fails a grow.

After the shutdown of §10, a grow by a nonzero delta refuses before it takes the
token, and the table stays unchanged. Wasm `table.grow` then returns -1, and the
C API returns its grow error, `TableOutOfBounds`.

Tests grow one table from an interpreted and a compiled caller at once, and
check both returned sizes and the final size. A zero grow returns the size, and
a grow past the maximum allocates nothing. Another test grows with a
struct initializer whose only root is the operand while a collection runs.

### Readers of element and data segments

Today `ElementInstance::getRefs()` returns a raw span that `clear()` empties. A
guest `elem.drop` races `array.new_elem`, `array.init_elem`
(`lib/executor/engine/refInstr.cpp`), `table.init`
(`lib/executor/engine/tableInstr.cpp`), and its proxy
(`lib/executor/engine/proxy.cpp`). In the port each reader takes the entry lock
in shared mode, checks `Dropped` and the bounds, copies the references out, and
keeps no span after it drops the lock. `array.new_elem` keeps the trap order of
today: the segment check comes before the allocation (`arrayNewElem` in
`lib/executor/engine/refInstr.cpp`). So it first takes the lock, checks
`Dropped` and the bounds, and drops the lock with no allocation. A failed check
traps with `TableOutOfBounds`, as today. Then it reserves its array, because the
reservation can collect. Then it takes the lock again, checks again, copies into
the reserved slot, and publishes the slot before its next safepoint. If the
reservation fails, it returns the allocation error with no second check. That
error is ordered after the first check, so it stands also when a drop came
later. The second check uses the effective length, which is zero after a
drop, as the first check does. If it fails, it rolls back the reservation
and traps with the same error. So a drop between the two checks traps a
nonzero-length access, and a zero-length access at offset zero succeeds.
`table.init` stores into the destination table under
the source lock, with the barrier on each store.

A dropped segment is empty, not invalid. The bounds check uses length zero,
so a zero-length access at source offset zero succeeds, subject to the
destination bounds. The Wasm specification requires this for `table.init`,
`array.init_elem`, and `array.new_elem`. Tests cover it in the interpreter
and in compiled code.

`initTable` (`lib/executor/instantiate/elem.cpp`) reads each active segment
under the source entry lock and drops it under that lock in exclusive mode.
Active data segments use the data segment lock the same way. As today, the start
function runs after all active segments (`lib/executor/instantiate/module.cpp`).
So before later segments finish, another thread can call a function that an
earlier segment put into an imported table, and run `table.init`,
`array.new_elem`, or `elem.drop`, as in the baseline. The design guarantees only
this: all state that instantiation wrote before that segment store is visible to
a caller that loads the reference. The table store is the exchange of the slot
primitive, with acquire and release order (§5). In the port the interpreter and
compiled table loads read with the matching acquire load (§5, §6). The baseline
reads the entry with a plain load. State written later (later segments, data
segments after it, the start function) has no order guarantee. Active data
application writes a memory with plain, non-atomic copies, as the baseline does
(`initMemory` in `lib/executor/instantiate/data.cpp`). For a shared memory, this
gives an exclusion interval. It starts with the instantiation and ends when it
returns on the instantiating thread. In it, no other thread, guest or native,
can grow that memory. No other thread can read, write, or run an atomic access
on a byte that an active segment writes. This holds for every user of an
imported memory, not only for early calls into the module. A thread that uses
those bytes later needs a happens-before edge from that return. Examples are a
join, a mutex, or a release store and an acquire load. The runtime gives no such
edge. A guest-visible publication, such as a function in a table, does not
signal ready data. The return ends the interval on success and on an error. A
failed instantiation can have written earlier segments, and the same interval
covers those bytes. The interval protects only the memories that an active
segment of the module writes, imported ones included. The documentation of
instantiation names this event and these memories. A non-shared memory has no
concurrent-access contract in Wasm. So an early call on another thread that
reads or writes a non-shared memory of a module still in data application is
outside the contract. The embedder must not run such a call before the
instantiation returns. The documentation states this. A call in progress keeps
its module through its frame. A failed instantiation does not wait for it.

The acquire load orders only earlier writes, so each state that the
instantiation writes after `buildContext()` has its own rule:

| Later write | Rule for an early caller |
|---|---|
| Table entry of a later segment | The slot primitive (§5). The caller sees the old or the new entry |
| Element segment drop | The source entry lock |
| Data segment drop | The data segment lock |
| Bytes of an active data segment | In a shared memory, they are non-atomic byte writes (`MemoryInstance::setBytes`), as those of a baseline `memory.init`. They have no order and can tear, so the exclusion interval above covers each access and grow. The data segment lock does not change this. For a non-shared memory, the embedder excludes the call |
| Table or memory grow by the start function | The exclusive token for a table (§4). For a memory, the rules of a later grow |
| Global or object field written by the start function | As for any guest write. A reference uses the slot primitive. The embedder orders numeric writes |
| `StartIdx` | Only the instantiating thread reads it |
| `InstantiateFinalized` | Atomic, with release and acquire order |
| Store name link, lazy JIT record | The store lock, and the publication rules of S2 §9 |

The lists of the module, its exports, and the type ids are complete before
`buildContext()` ends, and nothing writes them later. A field that a later
change writes after that point needs a row here.

Today `instantiate` for element segments
(`lib/executor/instantiate/elem.cpp`) pops each result into a native
`InitVals` vector, and a later initializer can collect. In the port each
result goes into a scoped root range of the instantiation as it is popped,
until `addElem` registered the element instance. A test makes an early
struct initializer whose only holder is that range, and allocates in a
later initializer under pressure.

Today `arrayNewData` (`lib/executor/engine/refInstr.cpp`) takes a source
pointer before it allocates, while `DataInstance::clear()`
(`include/runtime/instance/data.h`) can empty the vector. In the port each
data instance has an entry lock. A reader takes the lock in shared mode,
checks `Dropped` and the bounds, copies, and drops the lock.
`array.new_data` checks under the lock before it reserves, with
`MemoryOutOfBounds` as today, and checks again after, by the rule of
`array.new_elem` above.
This covers `array.new_data`, `array.init_data`, `memory.init`, active data
segments, and the coredump, which reads only the `Dropped` flags.
`data.drop` takes the lock in exclusive mode.

### Unregistration during marking

A container can unregister before the marker visits it. For example, a
module M copies a reference from its own table into an already scanned
table. That store shades only the old value. A plain delete then destroys
M, and its table closes before its visit, so the copied reference is lost.
So unregistration applies the snapshot deletion barrier to the whole
container, `InitValue` included. In S1 this covers object references. In
S2 it also covers funcrefs, which mark their modules, pending ones too. One
sequence covers the registry lock, the entry lock, the phase gate, and the
visit mark:

1. Under the registry lock and the phase gate, the container closes to new
   visit claims and reads its visit mark for this cycle. The marker sets
   that mark at a claim under the same lock, so a claimed container counts
   as visited. When marking is active, the container is not visited, and
   the predicate says this cycle scans it, the container raises the
   pending-unregister count, still under the registry lock. A funcref table
   in an object collection raises nothing and reads nothing.
2. With no lock held, it waits until every claim is released. A claimant
   needs no lock that the unregistering thread holds. A visit is complete at
   the release of its claim.
3. If step 1 raised the count, it takes the entry lock, shades every edge,
   releases the lock, and lowers the count.
4. It leaves the registry.

The coordinator reads the count under the phase gate, where it switches
from marking to sweeping. So no unregistration sees marking active after
the coordinator found the count zero. If the count is not zero, the
coordinator does not switch. It ends the handshake, and the mutators
resume. The unregistering thread, in a `NativeScope` that the handshake
never parks, finishes its shades into the gray list. The coordinator waits
for the count to reach zero, drains the gray list, and runs the termination
check again.

Step 1 is the linearization point for later cycles. From step 1 on, the
container is out of every later cut. A cut that finds it closing skips it
and claims nothing. After step 1, only the unregistering thread reads or
writes its entries, as destruction already requires. So none of its values
can enter a later snapshot. A count that cycle C raised blocks only the
switch to sweeping of C. A move between owners never closes the container.
It stays the in-place move of "Adoption".

### Who keeps a container alive during a call

Visit claims protect only the marker. Other callers use a raw context with
no pin, so each entry point states who keeps the container alive:

- C and C++ calls that take a table, global, element, or memory context,
  the `*Retained` getters and the setters included. The caller holds the
  owner of the container's module, an import of it, or a `wasm.h` view, or
  owns the standalone container. This is today's borrowed contract, and
  each call documents it. A `*Retained` getter roots the value, not the
  container.
- Named queries resolve and read under the store lock (S2 §3), with no
  caller-held owner. A pointer that they return stays borrowed.
- Compiled code and the interpreter reach containers through the context of
  a module with a frame on the stack. S2 §2 keeps that module alive.
- Before a plain C++ destruction of a module or a container, the destroying
  thread makes sure that no other thread is in a call with its raw context
  (S2 §10).

### Roots and scanning by collection kind

An object collection collects only objects. A module collection also
collects modules (S2).

| Container | S1 | S2, object collection | S2, module collection |
|---|---|---|---|
| Owned, can hold a struct or an array | Root | Root | Scanned through its marked owner |
| Owned, exnref-typed | Not registered | Root | Scanned through its marked owner |
| Owned, function-typed | Not registered | Not scanned | Scanned through its marked owner |
| No owner, can hold a struct or an array | Root | Root | Root |
| No owner, function-typed | Not registered | Not scanned | Root |
| No owner, exnref-typed | Not registered | Root | Root |
| Owned by an unmanaged module (§1), can hold a struct or an array | Root | Root | Root, through the unmanaged-owner record |
| Owned by an unmanaged module, exnref-typed | Not registered | Root | Root, through the unmanaged-owner record |
| Owned by an unmanaged module, function-typed | Not registered | Not scanned | Root, through the unmanaged-owner record |

- In an object collection every module counts as live, so owned containers
  as roots still find object cycles through live modules. It reads no
  funcref table, never reads a tombstone mark, and never frees a tombstone
  of S2 §4.
- Only a module collection frees a tombstone, because only it scans every
  location that can hold a funcref. When the body destructor of a plain delete
  returns, its tombstones join a process-wide tombstone count under the phase
  gate (S2 §4). A tombstone whose destructor still runs is not counted. The free
  of a tombstone lowers the count. If the pending list is not empty or the count
  is above zero, the cut selects a module collection. An empty cohort is a
  normal case: the epoch advances, and the reservation is zero sized, so the cut
  allocates no group record or queue entry and cannot fail (S2 §5). The
  function-bearing roots and containers are then scanned.
- In a module collection an owned container is not a root, because as a
  root it keeps its released module alive through its own table. The
  containers of an unreached pending module are not scanned, and the sweep
  frees an object that only they hold. A container with no owner is a
  root, function-typed ones too, so a module cycle through a standalone
  funcref table is found.
- An unmanaged module has no node for the marker. So every cycle marks from
  the unmanaged-owner record of §1 as a root and scans its containers by
  the predicate. A plain delete of the module removes its containers from
  the record by the sequence of Unregistration during marking.

### Alignment

A coherent slot is one 64-bit word and needs 8-byte alignment, also on a 32-bit
host. `RefVariant` holds one `uint64_t`, and a `static_assert` in
`include/common/types.h` checks that its size and its alignment are 8.

- A table buffer comes from `std::malloc`, aligned to `max_align_t`, at least 8
  on every supported host. Each entry is 8 bytes. A grow of a published table
  always allocates a separate buffer (see "`table.grow` from Wasm"). It never
  calls `std::realloc` on the live buffer, as `reserveRefs`
  (`include/runtime/instance/table.h`) does today.
- An element instance keeps its entries in a `std::vector<RefVariant>`
  (`include/runtime/instance/elem.h`), 8 bytes each.
- `makeFieldLayout` (`lib/system/typetable.cpp`) aligns each struct field to its
  size, and a reference field is 8 bytes. An array element of a reference type
  is 8 bytes too. The payload follows the 32-byte `HeapHeader`, which is 16-byte
  aligned. So every reference field is 8-byte aligned.
- A reference global keeps its word in bytes 0 to 7 of the `ValVariant` member
  `Value` of `GlobalInstance` (`include/runtime/instance/global.h`), which is
  16-byte aligned. An exception payload value is a `ValVariant` too
  (`include/runtime/instance/exception.h`), with the word in the same place.
- The word of a slot is a plain `uint64_t` object (§5). Each slot function takes
  a `uint64_t *` that names that object, never a cast of other storage:
  - A table entry is the `Word` member of a `RefVariant`
    (`include/common/types.h`) in the table buffer. `std::malloc`
    creates objects implicitly (P0593R6, a defect
    report that GCC, Clang, and MSVC apply in C++17 mode). A new entry
    starts as a `RefVariant` by placement new before its first store.
  - An element entry is the `Word` member of a `RefVariant` in the
    `std::vector<RefVariant>`.
  - A reference global keeps the `RefVariant` alternative of its
    `ValVariant` active from construction. The slot functions use its
    `Word` member. No path assigns a whole `ValVariant` to a reference
    global after publication, because that is a plain 16-byte write.
  - A struct or array reference field starts as a `uint64_t` by placement new at
    its offset in the constructor, before publication. A reused slot starts new
    objects the same way.
  - An exception payload is an array of `ValVariant` that the constructor
    starts with `std::uninitialized_copy`, never `memcpy` into raw storage.
- A typed raw span, such as `TableInstance::getRefs` or
  `ElementInstance::getRefs`, gives ordinary reads. §8 allows them only
  where every writer is excluded, so they never race an atomic access.
- Shadow frame slots and the reference buffer of the compiled catch are 8-byte
  words, 8-byte aligned.
- `static_assert` and debug checks cover them in every CI build.

## 5. Marking and sweeping

Marking finds every live struct, array, and (S2) exception slot, and
sweeping frees the rest. Invariant: the marker reads only live slots or
slots that it validates under the phase gate. A slot that is white after
the second handshake has no reference anywhere.

### Candidates and validation

The marker accepts only a word whose slot offset `RefHeap` reports as the start
of a live slot and whose generation is the one of that slot. The slot is a data
slot of kind `Struct` or `Array`, or (S2) an exception slot. A reserved slot is
not live. The marker never marks i31 values (odd) or extern boxes.

- A candidate lookup gets a word that nothing proves live: the word of an
  untyped stack slot or a shadow slot (§3), or a raw value from a conservative
  path. Only the marker makes one, during marking, under the phase gate.
- A rooted lookup gets a word that a root, a frame, an owned container, or a
  caller-held authority keeps live (§3). It takes no gate. It also compares the
  generation, as on `feat/ref-heap`. Lookups by a handler, a proxy, a getter, or
  the C API are rooted. So are public calls that take a raw reference value,
  such as the C getters of a `WasmEdge_Value` (§8). The use of a stale or forged
  value is a caller error. The compare rejects most of these values, but it does
  not pin the slot, so a free that races the use is undefined behavior.
- The debug check of a rooted lookup. A debug build takes the gate and
  reads the phase. If the phase is marking, `Completing`, or idle, it runs
  the full candidate check below. No data or tombstone slot is freed in
  those phases, because sweep steps 1 to 4 end before `Completing`. In the
  sweeping phase it skips the check and logs nothing, because the sweeper
  frees data slots with only the `RefHeap` locks.

A candidate lookup reads atomic metadata, in this order:

1. The class word of the block, with an acquire load.
2. The bitmap word of the slot, with an acquire load.
3. After a set bit only, `Generation`, with an acquire load.
4. After an equal generation only, `Kind` and `TypeId`, which §2 wrote before
   the bit. These two fields are plain, not atomic. The read is safe after the
   acquire of the bit, because no free runs during the lookup.

It stops and rejects the candidate in four cases:

- The block is free.
- The slot offset is not a slot start of its class.
- The bit is clear.
- The high half of the word differs from `Generation`.

Only the sweeper frees a struct or array slot or changes a data block
(§2), and it never runs during marking. So live data slots only grow
during marking.

### The phase gate

The phase gate of `gc-impl` stays: the gray-list mutex of
`Allocator::markGray`. `findDataSlot` does not pin a slot, so the gate
keeps a validation from racing a free.

- Under the gate: the validation (`RefHeap::findDataSlot`, which includes the
  generation, and the kind check), the color change, and the push onto the gray
  list.
- Every phase store takes the gate: the start of marking, the switch to
  sweeping, and the stores of `Completing` and idle in the end step.
  `Completing` lasts from its store to the store of idle.
- A shade that sees the sweeping phase or the abort flag of §10 declines.
- Inside the gate, a shade takes only the all-object list mutex.

### Work in flight and termination

An empty gray list does not end marking, because a tracer can hold a
popped item with unshaded edges or an open visit claim. `gc-impl` counts
`ActiveTracers` under the gray-list mutex and ends only with `GrayHead`
empty and `ActiveTracers` zero (`92c22d530:lib/gc/allocator.cpp`). The
port extends this:

- A pop from the object or (S2) the node gray list and a visit claim of §4
  each raise `ActiveTracers` under the gate. Each lowers it under the gate
  after it shades every edge.
- The termination check reads both gray lists, the count, and the
  pending-unregister count under the gate. With both lists empty and both
  counts zero, it switches to sweeping.

### Tracing objects

Tracing an object reads its `TypeId` and visits only the reference fields, each
by one relaxed 64-bit atomic load of its word (§5). An edge, a shade call, and a
shade batch carry the whole word (`RefVariant::getOffset()` in
`include/common/types.h`). Only the push onto a list keeps the slot offset alone
(§2).

In S2, tracing an exception visits its payload and marks the module of its
tag. The payload of `ExceptionInstance`
(`include/runtime/instance/exception.h`) is an untyped vector, and the
marker must not read the tag. So at creation, while the thrower holds the
tag, the exception stores a reference map of its payload, one bit per
reference value. The unwind record of S2 §8 copies it with the payload.
The marker and the publication and transfer checks visit only the values
that the map names. In S1 the exception registers as a root and uses the
map too.

### The slot access rule

This rule is part of the shared ABI, for every copy and for compiled code.

- A reference is one 64-bit word in ordinary storage, 8-byte aligned. The word
  holds a slot offset and a generation, or the tagged i31 value (`RefVariant` in
  `include/common/types.h`). It holds no type. A non-null reference gets its
  type from its slot offset: `Matcher::getHeapTypeCode`
  (`include/runtime/matcher.h`) reads the i31 tag, the header of a data slot, or
  the object partition that `RefHeap::getObjectKind`
  (`include/runtime/refheap.h`) gives. A null reference gets its type from where
  it is used.
- A reference slot is a word that another thread can read: a table entry,
  an element entry, a reference global, or a reference field of a struct
  or an array. §4 "Alignment" gives where each word sits.
- Every access to a reference slot is coherent, one 64-bit atomic operation. No
  access is plain, none takes a lock, and none is split into two 32-bit halves,
  also on a 32-bit host.
- A reference store is a coherent exchange. It returns the old value for
  the deletion barrier (§6). A mutator exchange has acquire and release
  order, and a mutator load has acquire order.
- The marker reads a word with a relaxed coherent load. So it never races
  a plain write.
- The value stack, shadow frames, proxy buffers, and the reference buffer
  of the compiled catch hold no reference slot. Only the owner thread
  touches them outside a handshake, so their accesses are plain.

### The slot primitives

- In C++ a slot is a plain 64-bit object, never a `std::atomic` and never a cast
  to one. §4 "Alignment" names the object of each slot. Only the slot functions
  access it (`include/runtime/refslot.h`). With GCC and Clang they use the
  `__atomic` builtins, `__atomic_exchange_n` and `__atomic_load_n`, on the word.
  With MSVC they use the matching intrinsics, `_InterlockedExchange64` and
  `__iso_volatile_load64` with the fence of the load order. Both are defined on
  ordinary objects, and ThreadSanitizer models them.
- A `static_assert` on `std::atomic<uint64_t>::is_always_lock_free` checks in
  every build that the 64-bit primitives are lock-free. They are on every target
  that `feat/ref-heap` supports, armv7 included. A target that fails the check
  is not supported.
- The same check covers the S2 lifetime word and the module epoch. The armv7 CI
  job proves it there.
- Compiled code accesses a reference slot inline only with `load atomic i64` and
  `atomicrmw xchg i64`, with alignment 8, never with a plain load or store. A
  mutator load has acquire order. LLVM lowers both inline on every supported
  target, with no libcall, so AOT and JIT code need no new target feature. On
  armv7 this needs the v7 feature of the host, which the compiler already
  passes. The armv7 CI job confirms it with the "no library call" test of §13.
- The compiler tests check that the emitted code has no plain access to a
  reference slot.

### Sweeping

The sweep runs after the mutators resume, as in `gc-impl`
(`Allocator::runSweepAndSwap`). The phase declines every shade during it.

1. Under the all-object list mutex, the sweeper detaches the whole list and
   leaves an empty one for slots born during the sweep.
2. With no lock, it walks the detached list, which only it owns. It frees each
   white slot by its slot offset with `RefHeap::sweepFree`, which takes only the
   `RefHeap` locks and which only the sweeper calls, and chains the survivors.
   At the end of the walk it calls `RefHeap::finishSweep` once.
3. Under the all-object list mutex, it splices the survivors in front of the new
   list, and drops the mutex.
4. In a module collection (S2), the tombstone sweep runs. The tombstones
   of S2 §4 are on an intrusive tombstone list that the phase gate owns.
   Under the gate, in one short section, the sweeper detaches the list. It
   walks the detached list with no gate, and takes the gate once for each
   batch of entries, whose size the builder picks. Under the gate it checks
   the mark, the birth, and the flags of each entry of the batch. It unlinks
   and clears an unmarked entry born before this cycle, and clears the mark
   of a kept one. It frees the unlinked entries of the batch, with no
   destructor, after it drops the gate, with only the `RefHeap` locks. After
   the walk, under the gate, it splices the kept entries back. A concurrent
   plain delete adds to the live list under the gate. Marking ended and the
   end step still holds the token, so no marker reads a freed tombstone.
5. The end step. Under the phase gate, it flips the parity and stores
   `Completing`. In S1 it then stores idle under the gate. In S2 the
   request part of S2 §5 follows, for both cycle kinds. Idle is then
   stored under the gate inside the release lock, in the order of §11.

The deletion barrier keeps a snapshot. Every reference that a mutator can
load after the first handshake was reachable then or is to a later object,
and both are marked. So after the second handshake nothing holds or can
load a white slot, and by §3 no mutator holds a pointer into it.

## 6. Barriers, compiled code, dispatch, and faults

Invariant: no overwritten reference goes unshaded during marking. Every
thread that runs compiled code can join a stop-the-world. No fault or jump
leaves a root, a pin, or per-thread state inconsistent.

### The deletion barrier

The barrier runs on every reference store during marking, funcrefs
included in S2. Without it, an object or a module can lose its last
reference during marking while a scanned slot points to it.

- The barrier shades the old value that the coherent exchange (§5)
  returns, with no safepoint in between. It never reads the slot in a
  separate step. So of two writers on one slot, the first installs `Y` and
  shades `X`, and the second installs `Z` and shades `Y`.
- "Before publication" names only the escape check of S2 §2. The deletion
  barrier shades after the exchange.
- A bulk operation (`table.copy`, `table.fill`, `table.init`, `array.copy`,
  `array.fill`, and the element forms) does this per element, in its copy
  order, so overlapping ranges are covered.
- Outside marking a store is the same coherent exchange, and the thread
  drops the old value. The thread reads the phase after its last
  safepoint, and a handshake needs the next one, so the phase cannot
  change in between.
- A module edge (S2) changes only under the release lock and the node lock,
  with the edge barrier of S2 §4, so it needs no exchange.

### Compiled stores, loads, and polls

- Compiled `global.set` and `table.set` of a reference type are plain inline
  `i64` stores on `feat/ref-heap` (`Table__set` in
  `lib/llvm/compiler/function_compiler.cpp`). They go back to the
  `kCoherentRefStore` intrinsic, which runs the coherent exchange and the
  barrier in C++. The generated `table.set` keeps its inline bounds check on the
  widened `i64` offset and passes that same offset to the intrinsic. The
  intrinsic asserts that the offset is below the table size.
- Compiled `global.get` and `table.get` of a reference type are plain inline
  `i64` loads on `feat/ref-heap`. They stay inline and become `load atomic i64`
  with acquire order and alignment 8 (§5). The `kCoherentRefLoad` intrinsic of
  `gc-impl` does not carry over.
- Struct and array access already uses intrinsics, so their barriers sit in the
  C++ proxies. The proxies keep the type check of `feat/ref-heap` (`ca71f6b03`):
  the access traps if the canonical type of the object does not match the type
  of the instruction.
- Every generated load of a table entry is a coherent load. This includes the
  inline read in the same-module fast path of `compileIndirectCallOp` before it
  decides to fall back. That path has no safepoint between its bounds check and
  its read. A `table.grow` is a stop-the-world, so the buffer stays stable by
  the rule of `gc-impl`. The inline decode of the entry
  (`compileFuncSlotDecode`) stays as on `feat/ref-heap`. It compares the
  generation and refuses 0.
- These carry over, and the compiler always emits them, whatever the GC
  proposal flag:
  - the intrinsic `kGCSafepoint`
  - the `ShadowHead` and `GCStopFlag` fields of the execution context
  - the shadow frames around calls
  - the polls at function entry and loop headers
  - the `gc.capable` marker

### Per-registration state

In S1 four fields of the execution context belong to the current
registration: the stop state pointer of §7, the shadow head, the unwind
record pointer of §3, and the pending tag address. The base
`ExecutionContext.PendingExnTagAddr` points into the thread-local
`PendingExn` (`lib/executor/helper.cpp`). Now it points into the unwind
record.

1. A nested entry restores the fields before it returns (rule 3), so each
   field has the same value after a call as before it. Compiled code loads
   the shadow head pointer and the address of the poll word
   (`GCStopFlag`) once at function entry, and the pending tag address at
   each use. It loads the stop state pointer again at each stop check that
   a call can precede. It does not read the unwind record pointer.
2. A nested entry saves the four fields and installs its own.
3. On a normal return, a trap, or an unwind, it restores them in reverse
   order: the pending tag address and the unwind record pointer, then the
   stop state, then the shadow head, reset to the checkpoint of the entry.
4. Every attached copy shares the per-thread record (§10), so a nested
   entry through another copy saves and restores the same fields.

### Admission of compiled code

In every build, compiled code runs only with a current version and the
marker. Otherwise:

- A universal Wasm file (Wasm with an AOT section) runs in the
  interpreter, with a warning.
- A native shared library fails to load with the existing AOT version
  error, and the embedder compiles it again.
- JIT code always has the marker.

A failed admission leaves the AST unchanged, so the interpreter fallback
runs no compiled code. `Loader::loadExecutable`
(`lib/loader/ast/module.cpp`) works in two parts:

1. It runs every fallible check first: the symbol counts, the intrinsics
   symbol, the `gc.capable` marker, and then the compare-and-swap of the
   intrinsics table ("Per-thread dispatch and faults").
2. Only after all of them pass does it install the type, code, and
   intrinsics symbols. No step after the first `setSymbol` can fail.

So a universal file that fails a check falls back with a warning, and all
its `CodeSegment` symbols stay null. A native library fails with the AOT
version error.

The version word names the heap mode only for code that decodes heap
offsets (`include/aot/version.h`). `kFlatModeVersion` or `kChunkModeVersion`
joins `kBinaryVersion` only when the code has the inline fast path of
`call_indirect` (`compileFuncSlotDecode`), and always under lazy JIT, whose
bodies come later. S1 and S2 add no other inline decode. A new one also
sets `DecodesHeapOffsets` (`lib/llvm/compiler/context.h`), and the compiler
gets the heap mode for its modules, as `hasCallIndirect` does in
`lib/llvm/compiler.cpp`.

Each stage bumps `AOT::kBinaryVersion` once, for all of its changes, and
keeps the two mode flags:

| Stage | Changes to compiled code and the intrinsic table |
|---|---|
| S1 | Coherent loads and stores of `global.get`, `global.set`, `table.get`, and `table.set`, the stop ABI of §7, the polls and the `gc.capable` marker, the shadow frame of the compiled catch, and the 8-byte shadow slots of §3 |
| S2 | The callee field of the shadow frame, entry frames, the tail-call rules, and the new transfer intrinsic of S2 §9 |

The S1 value is 5. `feat/ref-heap` kept 4 for the 64-bit reference. The S1 value
appears only in the S1 draft, which is never released (§12). Another change that
the builder finds joins the bump of its stage.

### Arguments and results of compiled code

A shadow frame protects only the values that it holds. So:

- A proxy gets its arguments in a buffer and pushes them to the value
  stack of its registration before any safepoint.
- At a lazy miss or a fallback call site, every argument is in the shadow
  argument slots of the callee or on the value stack before the thread
  enters a `NativeScope`. A scoped root of the callee reference does not
  protect them. `proxyCallIndirect` and `proxyCallRef`
  (`lib/executor/engine/proxy.cpp`) push the arguments before they
  materialize the callee.
- `callFromCompiled` (`lib/executor/engine/proxy.cpp`) pops the results of
  the executor into the raw buffer of the caller. No safepoint comes
  before compiled code loads them, and the next poll of the caller spills
  the live references to its shadow frame. On the exceptional edge,
  `callFromCompiled` writes no results, and nothing scans the
  placeholders.
- The callee of a return call spills its reference parameters, which are SSA
  values, to its shadow frame at its entry poll. The overwritten frame
  keeps the module of the callee (S2 §9).
- On the return edge, the transfer intrinsic of S2 §9 reaches no
  safepoint, so results stay in SSA values until the next poll of the
  receiving code spills them.

### Wire types of intrinsics

`faa6d5038` separates the C++ wrapper types from the wire types of the proxies
(`ProxyWire` in `lib/executor/engine/proxy.cpp`). A matching size does not give
a matching calling convention on armv7. Every intrinsic that S1 or S2 adds or
changes follows the same rule:

- A reference crosses as `uint64_t` (`i64`), a `ValType` as `uint64_t` (`i64`),
  a flag as `uint32_t` (`i32`), and an index or a count as `uint32_t`. A table
  element offset crosses as `uint64_t` (`i64`), as in `proxyTableInit` today.
  The compiler widens it to `i64` before its bounds check, also for a 32-bit
  table index and on armv7. A buffer crosses as a pointer. No intrinsic takes or
  returns `RefVariant`, `ValType`, `bool`, or an aggregate by value.
- An intrinsic returns `void` or one scalar word. An intrinsic with more
  than one output writes them into caller buffers.
- An error goes through `Fault::emitFault` in `ProxyHelper`, as today, and
  never through the return value.

The signatures:

| Intrinsic | Stage | Parameters | Return |
|---|---|---|---|
| `kCoherentRefStore` | S1 | the module instance of the code (a pointer), `uint32_t` kind (global or table), `uint32_t` index, `uint64_t` element offset (zero for a global), `uint64_t` reference | `void` |
| `kGCSafepoint` | S1 | none | `void` |
| `kCatchPop` | S1 | the parameters of today, plus a `uint64_t *` reference buffer (S2 §8) | `void` |
| The transfer intrinsic of S2 §9 | S2 | `uint32_t` callee node index, `const uint64_t *` reference slots, `uint32_t` count, `uint32_t` mode | `void` |

The builder can rename these and split `kCoherentRefStore` by kind, within
the rule. One table in the compiler lists the wire type of each parameter
and result, and the proxy instantiation checks its own signature against
it with a `static_assert`.

### Alignment at native and generated boundaries

Each boundary states the alignment that it proves, and a coherent access
never assumes more.

- A reference word is 8-byte aligned in tables, element instances, struct and
  array payloads, the reference buffer of the compiled catch, and shadow frames
  (§4).
- In globals, exception payloads, and proxy buffers, the word is bytes 0 to 7 of
  a 16-byte `ValVariant` cell. A proxy buffer holds one cell per value,
  `LLVM::kValSize` bytes apart (`lib/llvm/compiler/context.h`).
- A compiler spill of a reference uses an `alloca` of `i64` with an explicit
  alignment of 8.
- The LLVM alignment operand of a coherent access is 8.
- A checked build asserts the struct field positions and the alignment of
  the compiled catch and shadow buffers.

### Per-thread dispatch and faults

Two runtime copies break compiled code today, and the attach of §10 does
not fix it:

- `Loader::loadExecutable` (`lib/loader/ast/module.cpp`) writes the
  intrinsics table of the loading copy into the executable. `ProxyHelper`
  (`lib/executor/engine/proxy.cpp`) reads the `static thread_local`
  `Executor::This` and `CurrentStack` of that copy. So code of copy A
  called from copy B sees the empty thread state of A. `dlopen` of one
  file returns one handle, so two copies overwrite each other's table.
- `lib/system/fault.cpp` keeps a `thread_local` handler chain and a
  per-copy count that sets `SIG_DFL` at its last use, so one copy can
  remove the handler of the other.

So compiled dispatch and faults are per thread, not per copy. The shared
block of §10 publishes one dispatch record of the host copy: its
intrinsics table, an accessor of one per-thread state, and the fault entry
points. Every copy writes the host table into an executable that it loads:

1. The write is a compare-and-swap with acquire and release order on the
   pointer-sized, aligned slot of the image, from null to the host table.
2. A copy that finds the host table there succeeds without a write. A copy
   that finds another value refuses to load the executable.
3. The loader returns the executable only after that step. It installs no
   symbol into the AST before the step ("Admission of compiled code").
4. A module that uses the executable is published with release order, so
   the first execution on any thread sees the table.

Attached copies bind the one host table, so each of them admits an image
that another one admitted. An independent copy has its own table. It
shares with other copies only process resources: library handles, the
fault dispositions of "Signal handlers", and the platform loader. A native
shared library has one image in the process, because a second `dlopen` or
`LoadLibrary` of the file returns the same handle. So the first copy that
admits it binds the image to its table until the image is unmapped. A
later load by an independent copy finds another table. It fails with the
AOT version error of "Admission of compiled code", and the documentation
states this. The embedder loads the file in the copy that bound it, or
compiles it again to another file. A universal Wasm file and JIT code map
a new image for each load, so they never meet this refusal.

The per-thread state holds the current executor, stack, and execution
context, the unwind record pointer, the stack trace buffer, and the fault
handler chain. Every executor sets and restores it through the accessor in
place of its own thread-local values. The executor classes and the
per-thread state are in the layout digest of §10.

Tests:

- Copy B calls compiled code that copy A loaded, with no frame of A on the
  thread. It traps there through an intrinsic and a native memory fault.
- Compiled faults run on two independent copies at once.
- Copy A, its attached copy B, and an independent copy C load one native
  shared library at once, on three threads. Either A and B admit it and C
  fails with the AOT version error, or C admits it and A and B fail. A
  call in each admitting copy traps through an intrinsic. A universal Wasm
  file of the same module loads in all three. Best-effort race, no seam.
- A fault occurs on a thread with no target.

### Signal handlers

Only the host installs the signal or vectored handlers, once, with its
count in the shared block. Copies that do not attach have separate blocks,
counts, and install locks, and each chains to the one before. The process
handler is still one.

- A copy installs its handler at its first compiled entry and never
  uninstalls it.
- Attached copies share one install lock in the host shared block, so
  their first compiled entries and installs are ordered.
- Before each install attempt of a signal, a copy writes the current
  action as its saved action of that signal. The record never changes after
  that install succeeds. If the install returns a different previous
  action, the copy logs an error and keeps its
  record. Its new handler stays installed, and the install counts as a
  success. This shows a broken precondition (below). It is an unsupported
  interleaving, not an admission failure. The copy still
  admits compiled code,
  because its own faults work. Only the handler that the race lost gets no
  forwarded fault.
- Install failure. Under the install lock, each fault signal has its own
  `Installed` bit. First the copy writes the saved action of that signal
  from `sigaction(sig, nullptr, &old)`. Then it calls
  `sigaction(sig, &new, &prev)`, and on success it sets the bit. If an
  install fails, the signals already installed stay installed, with valid
  saved records. So forwarding works, no chain goes stale, and nothing is
  restored. The compiled entry fails with an error, and the interpreter is
  not affected. The next compiled entry retries only the signals whose bit
  is clear. It writes the saved action of each again first, so an install
  by another copy in between becomes its predecessor. Until all the bits
  are set, no compiled entry is admitted. If
  `AddVectoredExceptionHandler` returns null on Windows, the entry fails,
  and the next entry retries.
- Independent copies must not run an install attempt while another copy
  runs one, or while other code changes a fault disposition. An install
  attempt is a first compiled entry, or an entry that retries a clear
  `Installed` bit. No lock enforces this precondition. The embedding
  documentation states this contract and one safe order: one thread installs
  the handlers of the embedder, then runs one compiled function in each
  independent copy, and only then starts other threads.
- The chain order of independent copies can differ by signal, for example
  after a retry, and this is supported. Each copy claims a fault only with
  its own active flag and code ranges.
- A handler with no recovery target of its own on the thread forwards to
  the saved action. This also fixes an embedder thread that faults, which
  today reaches `assuming(localHandler != nullptr)` in `Fault::emitFault`
  (`lib/system/fault.cpp`).
- A copy that installed a handler is never unloaded, so every saved
  handler stays mapped.

Forwarding on POSIX:

- A saved `SA_SIGINFO` handler gets the signal, the `siginfo_t`, and the
  context. A saved plain handler gets the signal.
- Saved `SIG_DFL`, kernel fault: restore `SIG_DFL` and return. The fault
  repeats and ends the process.
- Saved `SIG_DFL`, other signal: restore it and raise the signal again,
  which ends the process.
- Saved `SIG_IGN`, other signal (any `si_code` outside the fault list
  below): ignore it.
- Saved `SIG_IGN`, kernel fault: treat it as `SIG_DFL`, because ignoring
  it repeats the fault forever.
- The saved mask, `SA_ONSTACK`, and `SA_RESETHAND` are not reproduced.

From its first install, the runtime owns the disposition of the fault
signals. An embedder that installs a handler later must chain to the
action that it replaced. The documentation states this and what is not
reproduced.

On Windows each copy adds one vectored handler and never removes it. With
no target, it returns `EXCEPTION_CONTINUE_SEARCH`, which chains by itself.

The handler jumps only for a guest fault on a thread that has a recovery
target and runs outside a `NativeScope`. A guest fault needs two facts:

- The `si_code` is a kernel fault code for that signal, from a fixed list
  (for example `SEGV_MAPERR`, `SEGV_ACCERR`, `BUS_ADRERR`, `FPE_INTDIV`).
  On Windows the exception code is one of `EXCEPTION_ACCESS_VIOLATION`,
  `EXCEPTION_INT_DIVIDE_BY_ZERO`, `EXCEPTION_INT_OVERFLOW`, and
  `EXCEPTION_STACK_OVERFLOW`.
  macOS gives a sent `SIGSEGV` or `SIGBUS` the code of a fault, so there
  the `si_addr` must not be null too. A signal that arrives after a page
  fault of the thread, with no system call between, still has the address
  of that page fault. In guest code it then counts as a guest fault.
- The interrupted program counter, never `si_addr`, is in a guest code
  range: compiled Wasm code, or a runtime function marked as a guest
  memory access. The classifier reads it from the machine context on POSIX
  and the context record on Windows. A `RaiseException` has its address
  outside guest code, so this test rejects it.

All else goes to the prior disposition: `SI_USER`, `SI_QUEUE`, `SI_TKILL`,
any platform code, and any other fault on the thread, such as one in a
host callback. A test faults in a host callback while an outer compiled
target exists.

Stack probes. Compiled code calls no stack probe helper, because every
compiled function has the `no-stack-arg-probe` attribute
(`lib/llvm/compiler/context.cpp`). So no probe PC is in a guest code range.
A stack overflow is not a guest fault when its PC is in a probe helper of
the C runtime or in a host callback. The same holds for a runtime function
that is not marked as a guest memory access. Such a fault forwards, and so
it can end the process, as today. A host
callback is excluded twice: its PC is outside every guest range, and its
native transition clears the active flag. The documentation states that a
guest recursion can end the process when the stack runs out in a runtime
helper.

Link-time symbols bound the runtime functions that access guest memory. A
table in the shared block holds the code ranges of compiled and lazy JIT
code, in chunks that are never freed:

- Each record has an atomic start, an atomic end, and an atomic 64-bit
  sequence. An odd sequence means retired. The sequence only grows, so it
  does not wrap. One mutex serializes registrations and retirements.
- A retirement adds one to the sequence, which makes it odd.
- A registration reuses a retired record, or appends one. An append first
  builds the record with an odd sequence. A new chunk has all its records
  built that way before its pointer is stored with release order. Only then
  does the append publish the count with release order. In both cases the
  registration then writes the start and the end with release order. Last,
  it adds one to the sequence with release order, which makes it even.
  So the table grows only to the peak number of live ranges.
- The handler loads the count and each chunk pointer with acquire order and
  no lock. For each record below the count, it loads the sequence, the
  start, the end, and the sequence again, in that order, with acquire order.
  It skips the record if the sequence is odd or the two loads differ. This
  never skips the range of the faulting code, because that code is live.
  The handler never reads the code itself.
- The handler scans every record below the count. So its cost scales with
  the peak number of ranges that were live at once in that copy. A burst of
  lazy compilation raises it for the process lifetime. A fault that
  forwards through independent copies pays the scan of each copy.
- Library pins (§10) keep the block mapped while a handler can run.
- Every atomic object that the handler reads is lock-free. This covers the
  count, the chunk pointers, and the start, end, and 64-bit sequence of a
  record. It also covers the count of the record-allocation array, the
  shadow head, the active flag, and the S2 callee field. A `static_assert`
  beside each declaration checks `is_always_lock_free` and the natural
  alignment of its type. So no access calls a helper that takes a lock. A
  target that fails is not supported. The armv7 job, a 32-bit build with
  LLVM on, compiles these checks.

The owner of eager code ranges is the `Executable`: the `AOTSection`, the
shared-library executable, or the eager JIT executable. One image can
serve many ASTs and instances, because each `Symbol` holds a
`shared_ptr<const Executable>` (`include/common/symbol.h`).

- The `Executable` registers its ranges after it maps them and makes them
  executable. It does so before `load` returns success, so before any
  `Symbol` exists.
- If a load fails after the registration, `unload()` retires those records
  before it unmaps.
- When the last `Symbol` or the last AST share is released, the destructor
  runs. It retires the records before it unmaps.
- An `Executable` whose admission fails has no owner outside the loader.
  After the loader drops its last temporary owner, its records retire. This
  happens before the loader returns its error or finishes the interpreter
  fallback.
- The refusing copy registers ranges only in its own table. Its transient
  record never claims a fault, because the active flag of that copy is
  clear while another copy's code runs. This also holds for a
  shared-library handle that another copy already admitted. The refusal
  drops only its own reference to the handle, so it unmaps no code that
  another copy uses.
- No instance registers or retires a record. Lazy JIT code follows its own
  rule (S2 §9).

In the signal context the handler does only three things:

1. It reads the per-thread state through the TLS accessor ("Thread-local
   access"). A null state means no target, and the fault forwards. Then it
   checks the active flag of its copy and finds the target, with no lock
   and no allocation. The TLS destructor clears the target first at thread
   exit (see "Alternate
   signal stacks").
2. It writes the trap code and the interrupted program counter into the
   per-thread state. Then it copies the guest shadow chain into the
   preallocated per-thread diagnostic buffer ("Trap diagnostics").
3. It leaves the signal context for the fault target, in the way that
   "Stack exhaustion on POSIX" gives for the platform.

The handler walks no machine frames. The shadow chain is runtime data,
not machine frames.

The trap code is the `ErrCode` that recovery returns, as
`Fault::emitFault` passes it today (`lib/system/fault.cpp`). The handler
picks it with no allocation, in this order:

- Stack exhaustion, by the trap code rule of "Stack exhaustion on POSIX",
  or `EXCEPTION_STACK_OVERFLOW`: `CallStackExhausted`.
- `SIGSEGV` or `SIGBUS` with a kernel fault code, or
  `EXCEPTION_ACCESS_VIOLATION`: `MemoryOutOfBounds`.
- `SIGFPE` with `FPE_INTDIV`, or `EXCEPTION_INT_DIVIDE_BY_ZERO`:
  `DivideByZero`.
- `SIGFPE` with `FPE_INTOVF`, or `EXCEPTION_INT_OVERFLOW`:
  `IntegerOverflow`.

Compiled code checks a zero divisor and the signed overflow of a division
before the instruction (`lib/llvm/compiler/numericInstr.cpp`). So the two
arithmetic rows are a fallback that correct compiled code never reaches.
Any other code of an accepted signal is not a guest fault and forwards.

Thread registration. At the first compiled entry of a thread, the thread
registers with the per-thread dispatch record. At that registration it
records its native stack range and its stack guard range, and it reads
the installed alternate stack. Only a compiled entry needs this
registration, the handlers, and an alternate stack. An interpreted call
sets no fault target and checks the bounds of each guest memory access, as
today. So interpreter-only use and the interpreted fallback never register.
A failed install or a small alternate stack never refuses them.

Stack exhaustion on POSIX. The handler runs on the alternate stack. It
chooses the PC-only capture in two cases. In the first case, the fault
address is in the stack guard range of the thread. In the second case,
the interrupted stack pointer is within a fixed margin of the stack
limit. This choice only picks the capture. The guest fault test above
still reads the program counter. The trap code has a narrower rule. The
fault is a stack exhaustion only if the fault address is in the stack
guard range, or if the second case holds and the fault address is within
the same margin of the interrupted stack pointer. Any other fault keeps
the code of its signal. So a guest memory fault at a deep stack gets the
PC-only capture and still returns `MemoryOutOfBounds`. The fault target
uses `_setjmp`, as `master` does. It saves no signal mask, because that costs a
system call at each compiled entry. So the handler itself gives the target
the signal mask of the interrupted code and leaves the alternate stack, in
a way that depends on the platform:

- Linux: the handler sets the mask of the interrupted context
  (`uc_sigmask`) with `pthread_sigmask`, which is async-signal-safe, and
  then calls `_longjmp`. The kernel finds the alternate stack by the
  stack pointer, so the jump leaves it.
- macOS: `_longjmp` restores neither the mask nor the alternate stack
  state, and only the return of a handler clears that state. So the
  handler does not jump. It saves the interrupted mask in the target and
  puts a full mask in the saved context. It sets the saved context to call
  a resume function with the target and the trap code, on the stack of the
  handler below its frame, and returns. The return clears the alternate
  stack state, and the resume function jumps to the target. After the
  jump, `Fault::recover` sets the saved mask. No signal arrives before
  that, so no signal frame lands on the stack of the resume function. On
  arm64 the handler sets the saved program counter with
  `__darwin_arm_thread_state64_set_pc_fptr`, which signs it where pointer
  authentication needs that.

A jump of `Fault::emitFault` comes from normal code and does not change
the mask. So the target runs with the mask of the code that faulted, not
the mask at the entry. The two differ only if a host function of the guest
call changed the mask. The alternate stack stays installed, and it is free
for the next fault.

Stack exhaustion on Windows. The handler records the overflow and jumps.
After the jump, the recovery point of the runtime entry calls
`_resetstkoflw` on the normal stack. If that call fails, the thread marks
itself. Then each later compiled entry on that thread fails with an error.

Alternate signal stacks. The handlers use `SA_ONSTACK`. At registration,
the per-thread dispatch record installs a runtime-owned alternate stack,
unless the thread already has one. An embedder stack is kept. If it is
smaller than the runtime minimum, each compiled entry on that thread fails
with an error. The runtime does not try a limited handler. If the install
fails, that compiled entry fails with an error. If the embedder replaces or
disables the alternate stack after the first compiled entry on a thread,
that is a precondition violation. The documentation states this. At
thread exit the TLS destructor clears the TLS target, disables the
runtime stack, and frees it, in that order. On Windows, the first compiled
entry calls `SetThreadStackGuarantee`. If that call fails, the entry fails
with an error, and the next compiled entry on the thread retries. Today the
handler sets only
`SA_SIGINFO` (`lib/system/fault.cpp`).

Each copy has its own per-thread active flag. Each native transition, a
host call included, saves the previous fault eligibility and fault target
of its copy in its scope record. Then it clears the flag. On return it
restores the saved values, so an inner return to a still-native caller
leaves the flag clear. Trap recovery restores the values saved at the
matching entry. This holds for nested callbacks, nested runtime calls,
and attached copies that share one dispatch record. An independent copy
has its own record. Take one thread with A, then a host call, then B.
The flag of A is clear while B runs, and A never claims a fault. Each
copy has its own helpers and code ranges. Where attached copies share a
helper address, the active flag decides.

The shadow copy never reads out of bounds. The handler copies at most a
fixed number of records, which the builder picks. Take a record at address
`A`. Before the copy reads any field of it, the copy checks that `A` is
aligned. It also checks that every byte of the record header lies in one
of two places. One is the native stack range that the thread recorded at
registration. The other is one entry of the per-thread record-allocation
array. No order between records is needed.

- The record-allocation array has a fixed capacity. It is preallocated at
  thread registration, and only its own thread writes it.
- An addition writes the entry, then runs `atomic_signal_fence`, then
  raises the count. A removal lowers the count before the free.
- Entries follow the order of the chain. A pop removes the entry of its
  record, and the chain pops in LIFO order. So removals are LIFO. A debug
  build asserts that a removal names the last entry. A fault target restores
  the count with its checkpoint, before the storage of any abandoned record
  is reused.
- If the array is full, the record goes unregistered. Its check then
  fails, and the trap uses the PC-only capture.
- In S1 the header is `Prev`, `Count`, and `Slots`, a `uint64_t *`, and it names
  no module. The S1 copy reads only `Prev` and records one entry per record.
  (S2) The copy also reads the callee field of S2 §9, a node index. It never
  follows `Slots`.
- A push writes the whole header first, the S2 callee field included. Then it
  publishes the record with a release store of the head. A pop only stores the
  head. Those stores are atomic, so a handler on the same thread never reaches a
  partly written header. A tail call overwrites the callee field with one atomic
  32-bit store, so a handler reads the old or the new index. A compiler test
  reads this order in the optimized IR.

The copy stops at the record limit or the size of the buffer. A record
that fails a check stops the copy, and the trap falls back to the PC-only
capture.
Symbolization runs after recovery.

Thread-local access. The handler reaches the per-thread state only through
one TLS accessor, `Dispatch::getOwn` in `lib/system/dispatch.cpp`. The
accessor reads one pointer to the state, and no TLS wrapper or initializer
runs. With a `pthread_key_t` it first reads an atomic flag that tells whether
the key exists. The thread writes the pointer at registration, in normal
code. On each platform:

- ELF: a `pthread_key_t`, as on Mach-O. An initial-exec `thread_local`
  needs static TLS, which a copy that the program loads late often does not
  get, and another model can allocate at the first access of a thread.
- Mach-O: a `pthread_key_t` that the copy creates at load, read with
  `pthread_getspecific`, which reads a slot of the thread and allocates
  nothing. A Mach-O `thread_local` goes through `tlv_get_addr`, which can
  allocate at the first access of a thread. So the handler reads none.
- PE: a `thread_local` pointer. The loader allocates the TLS of a DLL for
  each thread, also after `LoadLibrary`, so a read allocates nothing. The
  vectored handler is not a signal context, but after a stack overflow it
  has little stack. So the same rule holds.

A thread that never registered reads null, also on its first fault in a
copy loaded at run time. The lock-free checks above cover the fields, not
the accessor. A test of §13 checks the accessor.

### Jumps that skip destructors

`Fault::emitFault` (`lib/system/fault.cpp`) uses `longjmp`, so no C++
destructor runs between the fault and its `PREPARE_FAULT` target. Rules:

- `ProxyHelper` calls `emitFault` only after the proxy body returned. A
  jump then skips only compiled frames and the `ProxyHelper` frame, which
  hold no runtime object.
- A native fault in compiled code skips only compiled frames.
- A proxy or a runtime function that can fault on a guest memory access
  holds no root, pin, lock, reservation, or `NativeScope` across that
  access. The builder audits each one.
- Each fault target records a checkpoint at creation: the shadow chain
  head, the depth of the scoped roots, the unwind record pointer, and the
  count of the record-allocation array. (S2) It also records the length of
  the kept list of S2 §9. After a jump, it restores all of them before it
  uses any.
- The thread is in the running state at each jump, so the target does not
  record or restore that state. The handler jumps only for a guest fault on
  an active record, and `ProxyHelper` calls `emitFault` after the proxy
  body left its `NativeScope`. If `emitFault` runs on a record that is not
  active, it first calls the leave function of the target
  (`Fault::setLeaveNative`). That function makes the thread run again and
  drops the shadow frames that the jump skips.
- The pointer names the record of the enclosing registration. The current
  record holds a guest exception that the trap discards (S2 §8), so the
  target clears it and never restores it.
- A debug build checks at the target that no other root or pin of the
  thread is above its checkpoint.

A test faults in nested compiled code while an outer registration has a
filled unwind record. The outer record survives, and the inner exception
is gone.

### Pre-host and post-host hooks

Today `HostFuncHandler` (`include/executor/executor.h`) copies each hook
under a shared lock and calls the copy inside `enterFunction`. So one call
can run an old pre-host hook and a new post-host hook. In the port:

- The frame of the host function, with its `CallingFrame` record (S2 §4),
  is pushed before the pre-host hook and popped after the post-host hook.
  So both hooks have the roots of the host function.
- Each hook runs in the `NativeScope` of the host call, with the same
  boundary depth, so a hook that enters the runtime is a callback.
- The copy of a hook can be the last owner of its captured state, and an
  async worker can drop it. The destruction gate of S2 §3 does not cover
  hook captures. So the documentation of `setPreHost` and `setPostHost`
  requires captured state that any thread that runs Wasm can destroy
  safely.
- Today `setPreHost` and `setPostHost` assign the stored `std::function` under
  the hook mutex, so the last old capture can die under it. The snapshot copies
  the `std::function` under the shared lock, which runs the copy constructor of
  the capture there. In the port the handler stores each hook as a
  `std::shared_ptr<const std::function<void(void *)>>` with its data. A snapshot
  copies only the `shared_ptr` under the shared lock. Outside the lock, the
  executor copies the `std::function` from the snapshot and calls that copy. So
  each call still runs its own copy of the callable, as today, and a mutable
  capture keeps the semantics of today. The copy and its failure behave as the
  copy of today, and only its place moves out of the lock. A setter swaps the
  `shared_ptr` under the lock and releases the old one after it drops the lock.
  So no capture code runs under the hook mutex, and a capture destructor can
  call a setter.
- The executor drops each hook copy inside the `NativeScope` of the host
  call, as soon as that hook returns. So no copy lives across the host
  function body, and a call that parks in it holds no copy. The boundary
  depth stays saved and cleared, as for a callback. If an error comes
  before the frame push, the executor drops the copies in a `NativeScope`
  with the same saved state.
- The post-host hook runs after an error return too, as today
  (`Executor::enterFunction`, `lib/executor/helper.cpp`), with one
  exception. No frame of a component stack that an abort resumed runs a
  post-host hook. The executor reads the `Aborting` flag of the current
  root stack (S2 §12) when the host function returns. If it is set, it
  takes no snapshot of the post-host hook. The flag covers every frame of
  the stack, also an outer core frame whose own task was not aborted. So
  an abort runs no hook body and releases no hook capture.
- A capture destructor is host code, with the rules of a hook body. The
  forbidden-call checks of S2 §6 apply to it. On a worker, its deletes go
  through the gate to the global queue (S2 §6). A wait in it that needs the
  current worker is a contract violation, as in a hook.

### Trap diagnostics

Today `collectLiveModules` (`lib/executor/helper.cpp`) runs after a
compiled fault. It collects raw module pointers, with no pin, from the
stores of the frame modules after it drops their locks. In the port:

1. Before the jump, the fault path copies the shadow chain into the
   preallocated diagnostic buffer of the per-thread state, with no
   allocation. The signal handler does this in the signal context. A trap
   raised in normal code does it before its jump, as `Fault::emitFault`
   (`lib/system/fault.cpp`) captures its trace today. On stack exhaustion
   the handler records only the program counter.
2. For each record it copies one entry, after the bounds check of
   "Signal handlers". In S1 the entry marks one compiled frame and names no
   module. (S2) The entry also holds the node index of the callee field.
   A record exists only where S1 pushed a shadow frame: a call site with a
   live reference, a poll, or a compiled catch (§3, §6). So the S1 trace lists
   those records and not every compiled activation. S1 adds no separate
   diagnostic frame. The handler reads no node table and no generation.
3. After the jump, formatting reads only that buffer. After recovery, the
   diagnostics symbolize only against the modules of the executor frames,
   which stay alive while the frames do.
4. In S1 a record prints as a compiled frame with no symbol, and the
   interrupted program counter symbolizes against the code ranges of the
   executor frame modules. (S2) A record whose node index equals the node
   index of a module of an executor frame symbolizes against that module.
   Both nodes were live at the fault, and two live nodes never share an
   index, so the match needs no generation. The core modules of one
   component unit share a node (S2 §12), so the index cannot tell them
   apart. A record whose matched module is in a unit prints its node index
   with no symbol. Any other record that matches no module prints its node
   index, with no symbol.

The jump ends the shadow records of the frames that it skips, so the
diagnostics never read the shadow chain after it. They no longer scan
stores.
In S2 `collectLiveModules` uses only modules that a protection keeps
alive, recorded while that protection holds.

Tests:

- (S2) A fault in a foreign compiled callee at the end of a `musttail`
  chain.
- A fault in compiled code while another VM releases a linked module and
  destroys its store.
- In an S1 tree and in an S2 tree, compiled code of one module calls a
  compiled function of another module through `call_indirect`. Neither
  side has a live reference at the call, and the callee faults. The S1
  trace has no compiled record and symbolizes the program counter. The S2
  trace has one record per shadow frame: the entry frame and the frame of
  the call site, which names the callee module. It also names each callee
  module that an executor frame keeps alive.
- (S2) A component unit has core modules A and B with overlapping local
  function indexes. An executor frame runs A, and compiled code of B
  faults. The record of B prints the node index with no symbol, and never
  a function name of A.

## 7. Async invocations and stop

An async invocation runs a Wasm call on a worker thread and gives the
caller an `Async` handle. Its producer is the VM or the executor whose
public entry starts it. The collector keeps the allocator alive, and in S2
the async pin keeps the module alive, or an owner hold keeps the unit of a
component function alive. Nothing keeps the producer or its
store alive. Invariant: no producer is torn down while one of its workers
lives.

### Admission and the launch order

Each VM and each executor counts its outstanding async workers. The launch
mutex of the producer is a leaf lock and its one gate. It guards
`Closing`, `CleanupPending`, the worker count, and the stop generation, a
counter that a producer-wide stop raises.

Admission is one critical section of the launch mutex. It reads `Closing`
and `CleanupPending` and raises the count. It records the current stop
generation in the stop state and sets the producer pointer of the control
block. `Closing` means that the destructor of the producer started. For
`CleanupPending`, see "VM cleanup and S2 workers".

Admission creates an admission token, which the launch owns until the
worker takes it at thread start. The token lowers the count once, under
the launch mutex, and notifies a waiting teardown or cleanup.

A teardown after an admission always raises the generation above the
recorded one, also for a thread that starts later. The worker checks its
stop state before its first instruction. If it is stopped, it returns a
termination error without running and completes normally.

The control block holds the completion state, the error, the mutex, the
stop state, and the result bag. The payload holds the input bytes, the
parameters, the argument roots, the result reservations, and the pin. Each
launch step names what it acquires:

1. Create the control block. If its allocation fails, a C launch returns
   null, and the C++ `Async` holds the error inline ("The handle"). Then
   create the payload: copy the input bytes and the parameters, and
   install the argument roots as scoped roots of the launch. All this
   precedes admission and any wait for `CleanupPending` or a VM lock. A
   lack of memory fails the launch.
2. Run admission. If `Closing` is set, or admission refuses the launch
   for `CleanupPending`, the launch fails.
3. If the launch kind resolves at launch (see the table below), resolve the
   target, take its pin, and reserve the result roots. The pin is the module pin
   in S1. In S2 it is the async pin of S2 §3, taken inside the store lookup for
   a named target. For a core function of a component unit it is an owner hold
   on the unit owner instead (S2 §12). A failure (no such export, a pending
   module, a count overflow, or a failed reservation) fails the launch.
4. If step 3 waited for a lock, check the stop generation and `Closing`
   after the lock is taken. If either is set, fail with the stop error and
   start no thread. A later stop reaches the first check of the worker.
5. Start the thread. A failure fails the launch.
6. Return the ready handle, which shares the control block with the
   worker. A worker that finishes before step 6 writes its results into
   the block, and the handle reads them under the control block mutex.

If a launch fails after the control block exists, it drops the payload in
this order: the result reservations, the argument roots, the input data, and
then the pin. This is the order of completion steps 3 and 4, so no root of a
launch outlives its pin. If admission ran, the admission token then lowers
the count.
The control block becomes `Done` with the error, and the launch returns
it. So a teardown never waits for a worker that does not exist. The copied
parameters stay scoped roots of the launch until the worker pushes them on
its value stack.

Launch kinds. Every launch runs admission at the launch. The kinds differ
in where they do the work of step 3:

| Launch kind | Resolve, pin, and reserve | A failure there |
|---|---|---|
| A named S1 VM call (`VM::asyncExecute`) | On the worker, under the shared lock of the VM, before the call | A worker error that the handle reports |
| A one-shot run (`VM::asyncRunWasmFile`), in S1 and S2 | On the worker, after it loads and instantiates | A worker error that the handle reports. The effects of the start function stay |
| A component call (`ComponentVM::asyncExecute`), in S1 and S2 | On the worker, under the shared lock of the `ComponentVM`, before the call | A worker error that the handle reports |
| An executor launch (`Executor::asyncInvoke`), and every other S2 launch (S2 §3) | At the launch, in step 3 | A launch error |

So the only launch errors of a one-shot run are a failed step 1, an
admission refusal, `Closing`, and a failed thread start.

`ComponentVM` is a producer like `VM`. `~ComponentVM` and its cleanup run
the teardown and cleanup steps of this section before they release a unit.
Each top-level `ComponentVM` call, synchronous or async, creates its own
stop state, and its entry records that state. A direct `ComponentExecutor`
call gets an entry state of its core executor. A stop of that executor
reaches its core calls, also on a resumed task, but not its scheduler
waits. A stop
or a cancel of a component call reaches core code on a task thread
through the stop state of the entry. It reaches a scheduler that waits for
a handle or a deadline within one stop slice (S2 §12, "Tasks and
threads").

The component producer lands in S1 (§12, commit 3), with the entry stop
state, its switch at each task resume, and the stop slice. In S1,
`ComponentVM::stop`, a handle cancel, and teardown behave as in S2. But
`~ComponentVM` does not abort or join task threads in S1, so a parked task
can outlive its executor, as today. S2 adds the registry abort (S2 §12,
S2 §13).

`Executor::asyncInvoke` keeps the module pin of `gc-impl`
(`AsyncInvokeKeepAlive::ModulePin`) from the launch to the end of the
worker. It stays after the removal of the per-executor leases (§1). In
S1 an active-module replacement waits for a running named worker, and a
queued one finds the current module.

Launch errors. The C++ `Async` and the C handle pointer have no separate
error return. So a failed launch returns a `Done` handle, or null as in
step 1. `WasmEdge_AsyncGet` returns the launch error as its result. The
documentation states both.

### Completion

A worker has one completion point: the decrement of the count of its
producer. Before it, the worker in order:

1. Stores its results in the handle.
2. Sets `Done` and clears the producer pointer of the control block,
   under the control block mutex. A launch error handle is published the
   same way. So teardown needs no list of control blocks.
3. Retires its stop state and its wait registry entries. Then it drops
   its argument roots, its share of the result bag, and the launch
   payload. A live handle keeps its own share of the result bag.
4. Releases its pin: the module pin in S1, the async pin in S2, or the
   owner hold of a component unit (S2 §12). That hold does not cover a
   reference result. The embedder keeps the unit owner alive while the
   handle or a retained root holds one (S2 §12). Step 3 comes first, so
   no root of the worker outlives its pin.

The decrement is the last access of the worker to the launch state. After
the completion point, the worker only unregisters its thread, and never
runs a destructor or a finalizer. In S2, a pin release that makes a
module eligible for a delete leaves it pending (S2 §3). So at a zero count
no delete is in progress on a worker.

A thread that holds an admission token counts as a thread with an invocation
of that producer on its stack, for every rule of "VM cleanup and S2 workers".
This covers a launch from admission to its rollback or to the thread start. It
covers a worker from its start to the decrement, also after its guest code
unwound. So host code that runs there, such as the destructor of a capture of
a component unit, cannot wait for its own worker. The per-thread state of §6
records the producer.

### Teardown

`~VM` and `~Executor` do these steps before they tear down the store and
the modules:

1. Set `Closing` and raise the stop generation of the producer in one step
   under the launch mutex.
2. Drop the launch mutex, then wake only the `atomic.wait` waiters of its
   own invocations. Each waiter entry records its invocation.
3. Wait outside every VM mutex, in a `NativeScope`, until the count is
   zero, by the wait idiom of §11.

A woken invocation returns a termination error. The destructor keeps
waiting for a host function that never returns. A stop does not reach a
nested invocation of another producer ("Stop semantics"). So the
destructor also waits for one that blocks in `atomic.wait` or host code,
until a stop of its producer wakes it. The documentation states this.

Lock depth counts the VM mutexes and other long locks that a thread holds.
To destroy a VM or an executor that has async workers at a lock depth
above zero is not supported. The documentation states it, and a debug
build asserts on it. To destroy one with no async workers under a lock is
supported, and `~VM` does this before its synchronous drain (S2 §6).
(S2) A `~ComponentVM` or a `cleanup` inside a component entry, also on a task
thread that an entry resumed, is an exception: it aborts the process
before any wait (S2 §12, "Tasks and threads"). A `~ComponentExecutor` or
`~ComponentVM` with a registered task store also aborts when the long-lock
count of §10 is above zero (S2 §12, "The executor of a task").

### Stop semantics

Each invocation has its own stop state: its stop flag, its start
generation (the stop generation of the producer at its start), and the
address of the generation of the producer.

- A handle cancel sets the flag of its own invocation only.
- `Executor::stop` and `VM::stop` raise the generation. This stops every
  invocation that started before the raise, and no later one.
- A poll reads the flag and the generation and consumes nothing.

Ownership. A VM call runs on the own executor of the VM, with the VM as
producer. So `VM::stop` and `Executor::stop` on that executor raise the
same generation. A host function that enters another executor or VM
starts a nested invocation of that producer, with its own stop state. A
guest `atomic.wait` registers with the producer that the current stop
state names. A stop or a cancel targets only its own producer. So a nested
invocation of another producer runs until it returns, as today. The outer
invocation sees its own stop at its next poll. The documentation states
this.

The stop ABI (S1). The execution context holds the address of the current
stop state. Compiled code and the interpreter read it at function entry
and loop back edges, and a native wait reads it in its predicate. A check
reads the flag and compares the generation of the producer with the start
generation. A host function or a nested executor call saves the outer
context before a nested invocation and restores it after. On a component
task thread, the task installs the state of its `Thread` object instead of a
saved pointer (S2 §12, "Tasks and threads"). A call between
compiled code and the interpreter keeps the same state. The AOT version
changes in S1 (§6).

### Waits in `atomic.wait`

In S1 each producer keeps a wait registry under a producer wait mutex: the
memories that its invocations wait on, with a count for each. The stop
state is part of the wait predicate, with the order of `wakeAllBlocked`
(`92c22d530:lib/gc/controller.cpp`). Three locks take part, in this lock
order: the wait mutex, the waiter list mutex of a memory (the list mutex),
and the own waiter mutex of each waiter.

1. The waiter adds its memory to the registry under the wait mutex.
2. It adds its entry to the waiter list of the memory under the list
   mutex.
3. Each entry has a wait state that only its waiter mutex guards:
   `Parked`, `Notified`, or `Left`. Under its waiter mutex, the waiter
   reads the state. If it is `Notified`, the wait returns 0. Otherwise, if
   its stop state is set or its timeout passed, it sets `Left` and leaves.
   Otherwise it parks, and it repeats this step at each wake.
4. To leave, it drops the waiter mutex, removes its entry under the list
   mutex, and lowers the count of its memory under the wait mutex. It
   never holds two of these locks at once.
5. A stop publishes its state first (the flag or the generation, with
   sequentially consistent order). Then it holds the wait mutex for the
   whole walk. For each memory of the registry, it walks the waiter list
   under the list mutex. For each entry that it stops, it takes the waiter
   mutex and notifies under it. The walk changes no wait state. The woken
   waiter repeats step 3 and sets `Left` itself. It stops an entry by its own
   flag, or by an older start generation when the entry's stop state names
   the generation address of this producer. The producer identity comes
   from the stop state that the waiter installed, not from the registry.
   So an entry of another producer on the same memory stays parked.

A woken waiter that a guest
`memory.atomic.notify` did not notify and no stop applies to parks again.
So a later invocation never sees a spurious successful wake.
`Executor::stop` uses the same walk. The interpreter and compiled code
share the wait in `MemoryInstance`, so one protocol covers both.

The wait keeps its linearization. `atomicWait`
(`include/executor/engine/atomic.ipp`) compares the value and inserts the
waiter under `WaiterMapMutex`, which notify takes too. The port keeps both
steps under that mutex, the list mutex of step 2. On `NotEqual` the waiter
leaves by step 4. A stop wake is not a notify, so it consumes no
notification of another waiter.

A notify and a stop have one winner for each waiter. The winner makes the
one transition out of `Parked`, under the waiter mutex:

- A guest notify selects entries under the list mutex, in list order. For
  each entry, it takes the waiter mutex. If the state is `Parked` and the
  installed stop state shows no stop, it sets `Notified`, drops the waiter
  mutex, notifies, and counts the entry. Otherwise it skips the entry,
  which does not count. So it skips an entry that a stop, a timeout, or an
  earlier notify already decided, also while that entry is still in the
  list.
- A stop publishes its state before its walk (step 5). A notify that reads the
  stop state after that publication skips the entry.
- The linearization point of a waiter is its one transition out of `Parked`,
  under its waiter mutex. A stop takes effect on a waiter at that point, not at
  the publication of its state. A stop can publish after a notify read the stop
  state and before the notify sets `Notified`. Then the notify wins. The wait
  returns 0 (`ok`), the invocation sees the stop at its next poll, and the stop
  walk finds the entry `Notified` and changes nothing.
- A passed deadline does not make a `Parked` entry ineligible. A timeout wins
  only when the waiter itself sets `Left`. So a notify that moves an entry out
  of `Parked` after its deadline passed counts it, and the wait returns 0.
- A waiter sets `Left` only from `Parked`, under its waiter mutex, and
  before it unlinks. So a notify never counts a waiter that decided to
  leave, and a count of 1 reaches the next eligible waiter.
- Today `atomicWait` checks the stop token before `Notified`, and
  `atomicNotify` (`lib/executor/engine/threadInstr.cpp`) sets `Notified` on
  each entry that it selects, also on an entry that already left its wait
  or was already notified. The port replaces the flag with the wait state
  in both.

### The handle

The `Async` handle owns the results and can outlive its worker and its
producer:

- `invoke` takes the destination of its result roots as a parameter.
- For a synchronous call, the destination is the operation-scoped roots of
  the call. Every public call commits its own results to the bag of the
  producer before it returns. A call that is a boundary of an embedder
  call drains between the copy and the commit. An inner call does not
  drain (S2 §3, S2 §6).
- For an async call, the worker passes the bag of the handle. The results
  are rooted once, with no transfer and no window.
- The results stay valid until the handle is deleted
  (`WasmEdge_AsyncDelete`, or the destructor of `Async`), whatever `Get`
  copied. Repeated, partial, and truncated reads return the same
  references. To keep a reference longer, a caller stores it in its own
  container.

The inline-error `Async`. If launch step 1 fails, the C++ `Async` holds
the error inline and has no control block. It is valid and ready at once,
and no producer exists. `get` returns the error. `wait` returns at once,
and `waitFor` and `waitUntil` return true at once. `cancel` does nothing.
A move transfers the error and leaves the source empty, with `valid()`
false. The destructor frees no shared state. A default-constructed or
moved-from `Async` is empty.

Cancellation goes through the shared control block, not through a stop
function that calls the producer. The block also holds the producer
pointer, a `Done` flag, and a pointer to the stop state.

- A cancel takes the mutex. With `Done` set or a null producer pointer, it
  does nothing, so a completed handle never stops a later invocation.
  Otherwise it sets the stop flag of its invocation under the mutex.
- Completion step 2 clears the producer pointer under the same mutex, and
  teardown waits for every worker to pass it. So a cancel either completes
  before the teardown or does nothing.
- Lock order: the control block mutex, then the waiter locks. No path
  takes a control block mutex while it holds a waiter lock.

`Done` is readiness, not the end of the worker:

- `Get`, `wait`, a `waitFor` that returns ready, and
  `WasmEdge_AsyncGetRetained` guarantee only that the results are stored.
  The worker can still hold its pin, its stop state, its wait entries, and
  its share of the count. `Get` works again later.
- A delete of the handle guarantees nothing about the worker. The handle
  drops its share of the launch state, and the worker drops its share in
  completion step 3, before the count decrement.
- After `~VM` or `~Executor` sees a zero count, every worker of that
  producer completed, and a worker without a handle dropped its result
  roots.

These calls block on the worker:

- `Async::get`, `wait`, and `waitFor` (`include/common/async.h`), and the
  public C++ `Async::waitUntil`.
- `WasmEdge_AsyncGet`, `WasmEdge_AsyncWait`, `WasmEdge_AsyncWaitFor`,
  `WasmEdge_AsyncGetRetained`, and `WasmEdge_AsyncGetReturnsLength`, which
  calls `Async::get` (`lib/api/wasmedge.cpp`).

The audit of each public entry:

- A registered thread waits by the wait idiom of §11, so a worker that
  needs a handshake does not wait for it.
- `WasmEdge_AsyncGetRetained` reserves its output roots, waits, returns to
  the running state, and then adds its roots from the bag of the handle.
  The caller keeps the handle alive for the call, as today.
- A call that takes retained inputs and can wait for a VM lock moves those
  inputs into its operation roots at entry, before any wait.
- A wait on a handle while the thread holds a lock that the worker needs
  deadlocks, as today. In S1 a VM worker takes the shared lock of the VM
  to resolve its target. So a wait under the mutex of that VM is not
  supported, and a debug build asserts on it. In S2 two kinds of worker
  still take a VM mutex. A one-shot worker holds the mutex of its VM for
  the run ("One-shot runs"). A component worker takes the shared lock of
  its `ComponentVM` to resolve its target ("Launch kinds", and S2 §12,
  "Tasks and threads"). So in S2 the rule and the debug assertion stay for
  the handles of these two kinds.

### VM cleanup and S2 workers

`VM::unsafeCleanup` (`lib/vm/vm.cpp`) resets the statistics, the
built-in and plugin modules, and the lazy JIT state. If the VM owns the
store, it also resets the store. On a borrowed store it unlinks only its own
registrations (S2 §3, "Named deletion"). In S1 the shared
lock of the worker keeps cleanup out. In S2 a named core worker takes no
VM mutex, and a component worker holds the shared lock only to resolve its
target (S2 §12).
So each call that resets this state under the exclusive VM mutex first
waits for the worker count, outside the VM mutex. `cleanup` is one of
them. One-shot launches count too, and the count drops only at the
completion point, not at `Done`.

A cleanup does these steps:

1. Take the cleanup mutex, which serializes cleanup callers and is taken
   first.
2. Set `CleanupPending` under the launch mutex.
3. Wait outside the VM mutex until the count is zero, by the wait idiom of
   §11.
4. Take the VM mutex and run.
5. Clear `CleanupPending` under the launch mutex, and drop the cleanup
   mutex.
6. Only then run any deferred host destruction.

A launch that finds `CleanupPending` set fails at once with
`WrongVMWorkflow` in these cases:

- This VM has an invocation anywhere on the invocation stack of the
  thread. The per-thread state of §6 records this for every copy: a worker
  of the VM, a callback inside one of its invocations, or a call through
  another VM that such a callback entered.
- The thread runs finalizers.
- The thread has a lock depth above zero.

Otherwise it waits in a `NativeScope` until the flag clears, by the wait
idiom of §11.

`VM::cleanup()` and `WasmEdge_VMCleanup` stay `void`. A cleanup is an
unsupported call at a lock depth above zero (the thread holds any VM
mutex). It is also unsupported on a finalizer thread, or on a thread that
has this VM on its invocation stack. The cleanup checks this first,
before `CleanupPending` and the cleanup mutex. It changes nothing, logs an
error, returns at once without a wait, and asserts in a debug build. A
one-shot worker gets the VM mutex while the cleanup waits, and finishes.
So a live worker never sees its statistics or its cost cleared.

Calls from a finalizer. The per-thread record marks a thread while it runs
finalizers (S2 §6). These calls are unsupported on a marked thread, or on
a thread with that VM or executor on its invocation stack:

- A cleanup, as above.
- `WasmEdge_VMDelete` and `WasmEdge_ExecutorDelete` log an error, assert
  in a debug build, and do not delete. The handle stays valid.
- `~VM` and `~Executor` cannot refuse, so their precondition is that they
  never run on such a thread. A violation logs an error and calls
  `std::abort()` in every build, because a return frees state that
  admitted workers use.
- On a marked thread, a wait on an `Async` handle returns at once.
  `Async::get` returns `WrongVMWorkflow`, `waitFor` and `waitUntil`
  return false, and the C calls return the same results. An inline-error
  `Async` waits for nothing, so it keeps its rule of "The handle" here.

An invocation and a launch from a finalizer are allowed, except a launch
that finds `CleanupPending` set. The rule of §11 that no cycle of waits
exists covers these rules.

Tests:

- `WasmEdge_VMCleanup` from a host callback inside an invocation of the
  same VM. In a release build the call returns, the VM is unchanged, and
  the invocation finishes. A death test checks the debug assertion. The
  call is synchronous, so no seam is needed.
- A finalizer runs an invocation on a VM, and launches an async invocation
  and drops the handle. Both succeed. Seam: a host finalizer blocks on a
  latch and holds the finalizing thread.
- Launch from the callback of a worker while cleanup waits for that
  worker.
- (S2) A worker of `ComponentVM::asyncExecute` drops the last owner hold of its
  unit after `Done`. The destructor of a spawn capture of that unit calls
  `cleanup` of the same VM. In a release build the call logs an error and
  returns at once, and the worker ends. A debug build asserts.
- Run two cleanups with a concurrent launch.
- Run cleanup with cost and time accounting enabled while an async
  invocation runs.

### One-shot runs

A one-shot run is `VM::asyncRunWasmFile`. Its worker calls
`VM::runWasmFile` (`lib/vm/vm.cpp`), which loads, validates, instantiates,
runs the start function, executes, and changes the state of the VM.

- It owns its input. In S1 the byte-span overload copies the bytes into a
  buffer of the worker before the launch returns. The path overload copies
  its string, as today. The AST overloads already copy, because the
  `Async` tuple decays the `const AST::Module &` to a value
  (`include/common/async.h`). The C API documentation
  (`include/api/wasmedge/wasmedge_vm.h`) states each rule.
- It resolves on the worker after instantiation (see "Launch kinds").
- The worker takes the VM mutex for the run, as a synchronous call does.
- A worker never drains (S2 §6). Groups that the run makes eligible stay
  queued for another thread.
- It checks its stop state between the phases of the run.
- `Get` waits for the whole run. In both stages, a wait on its handle
  under the mutex of the same VM deadlocks, and a debug build asserts.

#### Why

- In `gc-impl` the drain kept the VM and the executor alive for their
  workers. `VM::asyncExecute` (`lib/vm/vm.cpp`) starts a worker that uses
  `*this` and parameter copies.
- `gc-impl` woke all blocked mutators through `beginClosing` and
  `wakeAllBlocked` on its own controller, not per producer.
- `Executor::atomicNotifyAll()` follows one `WaitingMemory` pointer, which
  each wait overwrites (`lib/executor/engine/threadInstr.cpp`).
- `Executor::stop` (`include/executor/executor.h`) sets the executor-wide
  stop token and calls `atomicNotifyAll()`, which takes the waiter locks.
  This gives the lock order of the control block.
- `Executor::stop` sets one bit, and `Executor::enterFunction`
  (`lib/executor/helper.cpp`) consumes it with `exchange(0)`. So one call
  can consume the stop of another, and a late stop can hit a later call.
- The executor puts the address of `StopToken` in the execution context
  (`lib/executor/helper.cpp`) for the compiled stop check.
- `Async` (`include/common/async.h`) keeps a stop function that calls the
  producer. `WasmEdge_AsyncGet` can read the stored result many times.
- `Executor::invoke` in `gc-impl` retains managed results in the root bag
  of the producer.
- Lock depth: a callback under the mutex of VM A destroys VM B. A worker
  of B can wait for that mutex while the callback waits for it in `~VM`.
  `NativeScope` does not break that wait. A destructor cannot fail, and a
  producer kept alive for a later drain changes the C++ object model.
- `Statistics::clear` (`include/common/statistics.h`) resets the time
  records, the instruction count, and the accumulated cost.
- `VM::asyncRunWasmFile` with a byte span (`lib/vm/vm.cpp`) copies the
  `Span`, not the bytes.

## 8. C API references

The host can hold a reference that the C API hands out after it is freed,
unless something keeps it alive. So, as in `gc-impl`, a struct or array
reference reaches the host retained, owned by an `Async` handle, or as
null. A retained reference is a host root, which the host owns and
releases.

### Host roots

The host-root API of `gc-impl` carries over: `retainResult`, `releaseRef`,
`releaseRefs`, `releaseAllRefs`, the scoped roots behind `BoundaryRoots`,
and the exports `WasmEdge_{Executor,VM}ReleaseRef*`,
`WasmEdge_GlobalInstanceGetValueRetained`, and
`WasmEdge_TableInstanceGetDataRetained`.

In S2 every reference that reaches the host makes its module escape (S2
§2). The rules per reference kind and per path:

| Path | Struct or array | Exnref (S2) | Funcref (S2) |
|---|---|---|---|
| Plain getter | Null | Null | Borrowed |
| `*Retained` getter | Retained | Retained | Retained |
| `execute` result | Retained | Retained | Retained |
| Async result | Owned by the handle | Owned by the handle | Owned by the handle |

- Retained: a host root until `WasmEdge_{Executor,VM}ReleaseRef*`,
  `releaseAllRefs`, `~VM`, or `~Executor`. A retained funcref keeps its
  module alive, because a module collection marks the module of every
  funcref in a host root (S2 §4).
- Owned by the handle: see §7.
- `WasmEdge_TableInstanceGetData` and `WasmEdge_GlobalInstanceGetValue`
  are plain getters, and their `*Retained` variants return the real value.
  The change notes state this visible change. The `feat/ref-heap` tests
  that use the plain getters for these move to the `*Retained` variants.

### Retention by slot kind

The backing slot decides retention, not the public value type. A guest can
return a struct as `externref` through `extern.convert_any`, which leaves the
word as it is. So retention decodes the value and checks the slot kind, as
`Matcher::getHeapTypeCode` (`include/runtime/matcher.h`) does with the data slot
header and `RefHeap::getObjectKind`. The value is live there, so the header read
is safe. A release reads no slot and checks no kind. It only matches the word
("Release by value"), because its value can be stale. A struct, array, or
exception slot is retained and releasable, whatever the public type. A true
extern box is never retained, because no collection frees it.

### Release by value

A release by value consumes exactly one matching root of the releasing
producer.

- Each producer keeps its roots as a multiset. Roots of two producers on
  the same object are independent.
- With no matching root of that producer, the release does nothing and
  returns `false`. A borrowed value, a duplicate release, or a value of
  another producer gets this result only if no root of this producer has the
  same word.
- The match compares the whole 64-bit reference word with the words of the roots
  and reads no slot. The word holds no type, so a value that the caller passes
  with another `WasmEdge_Value` type, as after `extern.convert_any` or a cast,
  matches. A stale value never makes it dereference freed memory.
- The word includes the generation. So a stale value does not release the root
  of a later object in the same slot, except after a wrap in a data block (§2).
- Each API that retains returns one root that the caller owns. Two retains of
  one slot give two roots.
- A word does not identify a root. Two roots of one object have the same word.
  So a duplicate release can consume the root of another retain of that object.
  The documentation states the rule: to release a value that the caller did not
  retain from that producer is a caller error. The API cannot always detect it.
- The bulk release drops every root of the producer.
- The return types. In `gc-impl` every release call returns `void`. In the
  port:
  - The single release returns `bool`: `true` if it consumed a matching
    root, `false` if no root matched. This covers `releaseRef` of
    `Executor`, `GC::Allocator`, and `VM`, and `WasmEdge_ExecutorReleaseRef`
    and `WasmEdge_VMReleaseRef`.
  - The array form returns the number of roots that it consumed. Each
    element is one single release, so the number counts the elements that
    matched. `releaseRefs` returns `uint32_t`, and so do
    `WasmEdge_ExecutorReleaseRefs` and `WasmEdge_VMReleaseRefs`.
  - The release of all roots returns `void`, as in `gc-impl`. This covers
    `releaseAllRefs` and its C calls.
  - A no-match is not an error. No new `ErrCode` value exists for it.

### The public contract per entry point

- A plain getter of a non-nullable struct, array, or (S2) exception type
  returns a null reference of the nullable form of that type, and its
  documentation says so.
- A `*Retained` getter takes the producer, an executor or a VM, whose bag
  receives the root, as in `gc-impl`. With a null producer it returns an
  error.
- (S2) A `*Retained` getter returns a tombstone function reference
  (S2 §4) as it is. The tombstone keeps its type. Every use of its body
  traps or gives null.
- `execute` and `invoke` with an output buffer shorter than the results,
  or of zero length, retain only the references that they return.
- A new `WasmEdge_AsyncGetRetained` takes a producer and adds one root to
  its bag for each reference that it returns. With it a caller keeps a
  result after it deletes the handle.
- Every new entry point returns a `WasmEdge_Result`. A failed call retains
  nothing.
- The setters of reference containers (`WasmEdge_TableInstanceSetData`,
  `WasmEdge_GlobalInstanceSetValue`, and a table grow with an initial
  value) work from any thread. With one collector no container is foreign,
  so the refusal of `gc-impl` goes. The calling thread registers as a
  mutator for the call, which runs the barrier, the coherent store, and
  (S2) the escape check.
- The Wasm C API follows S2 §11.
- S2 resolves the target of a queued `asyncExecute` at the launch, not in
  the worker (S2 §3). The change notes say so.
- Component values carry no heap references. Resources cross as handles,
  so the component entry points need no retention. A C++ embedder that
  reaches a core part of a component instance directly follows the
  authority rule of S2 §12, "The unit is closed to references" (S2).

### Raw results that stay borrowed

Some calls return a raw pointer or a span. A borrowed value is one that
nothing roots for the caller (§3).

- `WasmEdge_ValueGetFuncRef` (`lib/api/wasmedge.cpp`) does not change. It
  returns a raw function context, borrowed under S2 §10, valid while the
  caller holds an authority for its module.
- `WasmEdge_ValueGetExternRef` (`lib/api/wasmedge.cpp`) and every other
  raw-pointer accessor return null for a box with the Wasm C API tag
  (S2 §11), also after the last handle of the host object is gone. A Wasm C API
  conversion of a default-tag box gives null, as before.
- `TableInstance::getRefs` (`include/runtime/instance/table.h`) returns a
  span over the table buffer. It is valid only in the running state
  before the next safepoint, or under a new `TableInstance::readLock()`
  guard. The guard holds the entry lock in shared mode. A C++ caller
  outside the runtime takes the guard. To keep the module alive is not
  enough.
- The guard keeps the buffer, not the values, because a running setter
  takes no entry lock. So the guard offers `load(Index)`, a coherent load
  of one entry. A plain read through the raw span also needs the caller to
  exclude every writer of the table.
- A caller must not hold the guard across any runtime entry, any wait, or
  a return to the running state. A debug build counts held guards per
  thread and asserts at each safepoint and at each `NativeScope` change.
- A value loaded under the guard is borrowed bits. The only allowed uses are a
  null test, a compare of the word, and an i31 decode. A type check, such as
  `Matcher::matchRef` (`include/runtime/matcher.h`), needs a rooted value. The
  `*Retained` getter is the read-and-root operation. It takes the guard itself,
  loads the word, and publishes the root before any safepoint, in the running
  state. The caller never holds the guard across it.
- A test reads through the guard while another thread writes the same
  entry.
- `ElementInstance::getRefs` follows §4, with the same guard.
- `GlobalInstance::getValue()` (`include/runtime/instance/global.h`) gives
  the address for the compiled context to a new internal accessor,
  `getValueAddr()`. The public form becomes one
  `ValVariant getValue() const noexcept`, which loads a reference global
  coherently and copies a numeric one. The two overloads that return
  references go. A caller that binds the result to a `const ValVariant &`
  still compiles. A caller that takes its address or assigns through it
  does not.
- A writable `TableInstance::getDataPtr()` becomes internal in the same
  way. The change notes state both source changes for C++ embedders.
- Other C++ accessors that return a reference by value return a borrowed
  copy.

Apart from the changes of §10, these calls keep their signatures. Their
documentation states the synchronization rule above.

### Authorities for a funcref target

Each call that runs or converts a funcref accepts these authorities. It
refuses a pending target only where it needs a new pin.

| Call | Accepted authority | Pending defining module (S2) |
|---|---|---|
| `WasmEdge_ExecutorInvoke`, `WasmEdge_VMExecute`, and the C++ invoke with a function context | Owner, import pin, exporter pin, or a retained funcref of the function | Runs for a retained funcref authority |
| Async launch | The same, and the launch takes a new async pin, or an owner hold for a function of a component unit (S2 §12) | Refused with an error |
| A funcref argument, a setter, or a grow with an initial value | The value comes from a retained getter, a result, or a live owner | Accepted for a retained value |
| `wasm_func_call` | The root of the wrapper, or the pin of the view | Runs |
| A view as an import of a new instance | A new import pin | Refused (S2 §11) |

A raw defining-function context does not prove that the pin of a
re-exporter is held. A call on a re-exported function relies on the
authority of the caller over the exporter, whose provider edge keeps the
defining module alive.

### Exported symbols

Each new C API function goes into `.github/scripts/whitelist.symbols` in
the commit that adds it: the release calls of `gc-impl` with the return
types of "Release by value", the `*Retained`
getters, `WasmEdge_AsyncGetRetained`, the attach entry point of §10, and
(S2) the public collect call.

#### Why

- `gc-impl` retains an object returned as `externref` in
  `Executor::invoke`, but `genRetainedRef` and
  `fillWasmEdge_ValueArrAndRelease` filter on the public type and skip
  `externref`. A short output buffer leaks its root until the bulk release.
- A grow can move the buffer behind `TableInstance::getRefs`, and a
  `NativeScope` does not stop a grow.
- The non-const overload of `GlobalInstance::getValue()` returns
  `ValVariant &`, and `lib/executor/instantiate/global.cpp` takes its
  address for the compiled context. An assignment through it bypasses the
  barrier, and a plain read races a coherent writer.

## 9. Snapshot, restore, and automatic dumps

A snapshot copies VM state into a coredump, a restore writes one back, and
an automatic dump captures the state at a trap. Invariant: none reads a
freed table buffer or a torn reference, and a restore commits or reports
which table or memory kept a larger size.

### Snapshot

`VM::snapshot` (`lib/vm/vm.cpp`) runs in S1 as a registered mutator in the
host reader window of `gc-impl`. The window holds the exclusive token, so
no grow or collection runs, and the token owner does not service a pending
trigger (§11). The snapshot reads table entries and reference globals with
coherent loads. It turns each reference into a durable index inside the
second window of step 3 below, so it keeps no reference after the window
and needs no scoped root.

Taking the reader window is an exclusive operation. It checks `ShutDown` under
the controller mutex (§10 "Late calls"). If the window is refused,
`VM::snapshot` returns `RuntimeInitFailed` before `collectModuleInstances` and
creates no file. A refusal of the second window of step 3 below first frees the
reservation, and then returns the same error. Explicit snapshot splits
`Coredump::generate` (`lib/executor/coredump.cpp`) as the automatic dump does.
Today it builds the sections from live instances and then serializes and writes
the file. In the port:

1. In a first window, the build step counts what it copies: sections,
   entries, globals, memory bytes, and index data. It allocates nothing.
   Then the window ends.
2. With no window and no token, it reserves owned buffers and flat index
   arrays for those counts, plus a margin that the builder picks.
3. In a second window, it counts again. If a count is above its
   reservation, it leaves the window, frees the reservation, and goes back
   to step 2, a bounded number of times. Then it returns
   `CoredumpAllocationFailed` with no file. Otherwise it copies every
   section into the reserved storage, with references as durable indexes.
   It allocates nothing in the window. The build step takes the held
   window as a parameter. No path builds sections without the window.
4. The window ends. The snapshot borrows no runtime data after this point.
   It builds an owned `AST::Module` from the buffers.
5. With no window and no token, the serializer runs on the owned module,
   and the snapshot writes the file. A shutdown after step 2 does not stop
   it, because this is late work (§10).

### Restore

Four phases, so no exclusive operation nests:

1. Preflight, with no effect. Resolve every dump entry to its destination
   instance and group the entries by instance. Today the plan and the
   commit loops of `lib/executor/restore.cpp` work per dump entry, so two
   entries that reach one imported instance write it twice. Consistent
   aliases (the same final size and contents) merge into one plan entry.
   Conflicting aliases fail with `Mismatch` (`CoredumpMismatch`) before
   any change. Check every target size against the table and memory
   limits and the configured table size limit. Build every
   reference to write. A `RestorePlan` holds them as scoped roots of the
   restoring thread until the writes end. Scoped roots are shared roots
   (see §3), so they stay rooted in a `NativeScope`.
   Each table and memory plan entry gets a fixed state field, with its
   original and target size. The states are `Unchanged`, `Grown`,
   `AtTarget`, and `Larger`. Step 2, its undo, and step 4 only update
   these fields in place. The plan also holds the `Committed` flag of
   "Restore failures". After preflight, restore makes no plan or
   bookkeeping allocation. Two kinds of allocation still happen. First,
   the fallible storage growth of step 2, such as `reserveRefs` and
   `growPage`, can fail. That failure is a step 2 grow failure, and the
   undo uses the state fields. Second, a best-effort log line can fail to
   allocate. Restore catches that failure and keeps its result. Restore
   serializes nothing.
   Preflight itself allocates the alias groups, the plan entries, and the
   scoped roots. `preflight` and `restore` stop being `noexcept`
   (`lib/executor/restore.cpp`). Preflight builds the plan in a local
   object inside one `try` block. If an allocation throws
   `std::bad_alloc` or a root reservation fails, the local plan's
   destructor drops its scoped roots and frees its entries before the
   restore returns. The restore then returns `CoredumpAllocationFailed`
   and changes no target. This result comes before the order of checks in
   "Restore failures", which applies only after preflight returns a plan.
2. Growth. Grow the memories, then the tables, in the baseline order, each
   as its own exclusive operation. `TableInstance::growTable` takes the
   exclusive token itself.
3. Commit point, in the reader window. Write entries, globals, and memory
   ranges, zero-fill each memory up to its dump size, shrink tables, clear
   data segments, and drop element segments.
   The table shrink uses an internal form that requires the held token. It
   lowers the size and keeps the buffer. Nothing here can fail.
4. Memory shrinks, each its own exclusive operation, after the window.

The dump size of each memory bounds the step 3 writes and zero fill. Step
3 zero-fills every byte below the dump size that no dump segment writes,
the gaps and the tail. Today the fill runs after the shrink
(`lib/executor/restore.cpp`). In the port it runs in step 3, so `Committed`
means that every byte below the dump size holds the dump contents. Pages
above the dump size of a memory that kept its larger size stay as they
were. Table and global writes,
imported ones included, use the restore setters of §4 ("Bulk writes").
These skip the shade, because no marking runs in the window, and in S2
they run the escape check. A dropped element segment runs the bulk
deletion barrier.

### Restore failures

- Preflight refuses a dump that needs a shared memory to shrink, as Wasm
  does.
- If a step 2 grow fails, restore undoes the earlier grows in reverse
  order, each its own exclusive operation. The result follows the order
  of checks below.
- A table grow undo lowers the size and keeps the buffer, so it cannot
  fail. It removes entries no thread saw, with the bulk deletion barrier.
  A shutdown during a restore is the one exception (§10).
- A memory grow undo is a shrink, which can fail.
  `MemoryInstance::shrinkPage()` (`include/runtime/instance/memory.h`)
  returns `false` for a shared memory or a failed `Allocator::shrink`.
- Preflight refuses only a shrink of a shared memory, so step 2 can grow a
  shared memory. Its undo never tries `shrinkPage`, which always refuses.
  The entry stays `Grown`, with its old bytes and zero new pages. So a
  later grow failure returns `RestorePartial` with no dump contents, by
  the order of checks below.
- Step 4 and the step 2 undo try every memory independently. Each ends at
  its target or its larger size. Above the dump size, a larger memory
  keeps the zero pages of the grow, or its earlier pages.
- Preflight allocates a `Committed` flag in the plan. Step 3 sets it while
  it holds the reader window, before it releases the window.
- `VM::restore` keeps its `Expect<void>` result. This is the one rule for
  the result of every failed restore: a refusal, a grow failure, a failed
  undo, a failed shrink, and a shutdown during rollback. The result
  depends only on the state fields, the `Committed` flag of the plan, and
  the error that stopped step 2. The checks run in this order:
  - If `Committed` is set, the restore returns `RestorePartial`. It wrote
    all of the dump contents. This covers a step 4 shrink that fails or is
    refused after the window. Each memory not shrunk stays `Larger`.
  - Otherwise, if any entry is `Grown` or `Larger`, the restore returns the
    new error code `RestorePartial`. It wrote no dump contents. This covers
    a refused window and a refused or failed undo. Each entry still `Grown`
    keeps its larger size. Its new table entries hold the table's own
    `InitValue`, as the one-argument grow writes them. Its new memory pages
    are zero. The table already traces `InitValue` as an edge (§4), so
    restore adds no root. A grow failure with residual growth, and a
    shutdown that refuses an undo, also end here.
  - Otherwise, if a step 2 grow failed on allocation, the restore returns the
    grow error, `CoredumpAllocationFailed`. The undo returned every entry to
    `Unchanged`, and the restore wrote nothing.
  - Otherwise, the restore returns `RuntimeInitFailed`, the late-call error
    of §10, and writes nothing. This covers a refusal at the restore check
    or at the first grow.
- The log reads the state fields and the `Committed` flag. It lists each
  entry with its kept size and whether its contents were written. Logging
  is best effort and never changes the result. With `Committed` set, only
  table and memory sizes differ from the dump. Without it, the instance
  keeps its earlier table entries, globals, memory bytes, and segment
  state, plus the larger sizes.
- A larger memory is a valid Wasm state, so the instance stays usable. A
  caller compares memory sizes with the dump. The documentation states
  this error.
- Every other step cannot fail or precedes the commit point.

### Consistency

- Both calls require quiesced writers: no other thread runs Wasm on, or
  writes to, the modules, shared tables, or memories involved. Restore
  also requires quiesced readers. A meaningful dump already needed this.
- No other thread can release or destroy the involved modules or their
  providers during the call. `VM::snapshot` and `VM::restore` provide this
  for every managed release. Their module set is the modules that the VM owns
  (`VM::collectModuleInstances`), and the VM mutex excludes a release of
  these. Each provider holds a pin of its importer, so a release of it by
  another VM defers its delete past the call. Two cases stay with the caller:
  a plain C++ destructor, whose preconditions already exclude a pin (S2 §10),
  and the module list of a direct `Coredump::generate` or
  `Coredump::restore`. The window excludes only grow and collection. The
  documentation of these calls states this.
- A raw pointer into a memory or table from before a restore is invalid after
  it, because the restore can grow or shrink the storage. The caller gets it
  again.
- Quiescence stays with the caller, because the VM mutex does not stop a
  thread that another VM or executor runs. A caller that cannot stop every
  thread that uses an imported table or memory must not make the call.
- Concurrent linear memory access against this rule is not supported. The
  window orders no Wasm memory store against the raw snapshot copy. It
  orders no guest access against the memory shrink and writes of a restore
  (`lib/executor/restore.cpp`).
- For table entries and reference globals, a concurrent writer can mix old
  and new references. It never causes a freed table buffer or a torn
  reference, because table grow is excluded and slot access is coherent.

### References that a dump cannot name

The port keeps the rules of today. `serializeRef` (`lib/executor/coredump.cpp`)
writes a function index only for a function of a module that
`collectModuleInstances` enumerates, and `kRefMissing` for any other non-null
reference. It finds a function by the whole word. So the word of a deleted
function gives `kRefMissing`, also when its slot has a new function, and never
the index of that function. Restore refuses `kRefMissing` with `Unsupported`
(`lib/executor/restore.cpp`), in the port at preflight with no effect. So these
table values do not round-trip: a function of a released module outside the set,
a struct, an array, an `exnref`, an `externref`. The snapshot keeps targets
alive while it reads, with no identity across runs.

### Automatic trap dumps

With coredumps on, the interpreter error path calls
`Coredump::generateCoredump` directly (`lib/executor/engine/engine.cpp`),
not `VM::snapshot`. The port runs it on the trapping thread in a stopping
window. That window takes the exclusive token and parks every running
mutator with a handshake, as a table grow does. The requesting thread
coordinates and counts as parked.

1. Copy frames, value stack, tables, globals, and memories into an owned
   buffer, with no callback. Read tables and reference globals with
   coherent loads and keep copies as scoped roots.
2. In the same window, copy all output data into a snapshot. Indexes become
   durable module and item indexes. A reference becomes a kind and an
   index, or null. Frame metadata becomes a function index, a PC offset,
   and local bytes. Memory bytes, global bytes, and needed type data are
   copied. Then the dump clears the scoped roots of step 1. The snapshot
   holds no reference, so no root of the dump stays past the window.
3. Resume the mutators and release the token through the release path of
   §1. Then the dump checks the pending trigger as §1 says, also when the
   trap returns directly to the host.
4. Serialize the snapshot and write the file. The serializer holds no
   module hold and no raw `ModuleInstance`, module context, or table buffer
   pointer. So file I/O stops no executor, and a module can go away.

Steps 1 and 2 need frames, memory copies, and index data. Today
`generateCoredump` and `generate` (`lib/executor/coredump.cpp`) allocate
them while they copy, and they are `noexcept`. The interpreter error path
discards their result. An allocation in the window keeps every mutator parked.
So in the port the window allocates nothing:

- First, the dump takes a short stopping window that only counts what
  steps 1 and 2 copy. It allocates nothing in that window.
- After that window, it reserves owned buffers, flat index arrays, and a
  scoped-root reservation (§3) for those counts, plus a margin that the
  builder picks.
- In the window of steps 1 and 2, it counts again. If a count is above its
  reservation, it leaves the window through step 3, frees the reservation,
  and reserves again, a bounded number of times. Then it logs a line and
  writes no file. Steps 1 and 2 write only into the reserved storage. An
  index lookup searches the flat arrays and inserts nothing.
- Every free of the reservation, on success or on failure, runs after the
  window ends.

In the port, also:

- The stopping window is a scoped guard. Every exit from steps 1 and 2
  resumes the mutators and releases the token through step 3.
- The reservation runs inside one `try` block, outside every window. On
  `std::bad_alloc`, the dump frees its partial reservation, logs a line as
  best effort, and writes no file. Steps 1 and 2 cannot throw.
- A failure in step 4 logs a line, as today.
- In each case the trap keeps its own error as the result. The dump result
  is only logged.
- An explicit snapshot uses the same count and reserve rule for its build
  step (see Snapshot). On an allocation failure of the reservation, it
  returns `CoredumpAllocationFailed` with no file.

The frames keep the dumped modules alive. In the window no Wasm code and no
table grow runs, and the memory copy has no concurrent guest writer. Every guest
thread is parked, so a guest `memory.grow` cannot run either. Native writers are
not parked. A native grow or shrink also runs outside the token:
`MemoryInstance::growPage` and `shrinkPage`, reached through a host function or
`WasmEdge_MemoryInstanceGrowPage`. A dump includes each memory and global in the
index space of each module on the trapping stack, imported ones too
(`IndexSpaces::addModule` in `lib/executor/coredump.cpp`). So with automatic
coredumps on, native code must not write, grow, or shrink a non-shared memory
in that scope. The scope is each invocation of a module that has the memory in
its index space, on a thread other than the writer. It lasts from the start of
the invocation until it returns, its dump included. Native code that an
invocation calls on its own thread never runs during a capture of that thread,
so it is outside the scope. The contract is process wide. It covers an
imported memory in every VM and store that shares it,
so a quiet host function set in one VM is not enough. A shared memory is out of
scope, because the dump omits it. The documentation of
`Configure::setEnableCoredump` (`include/common/configure.h`) states this
native-writer contract. The descriptions of the `--enable-coredump` and
`--coredump-for-wasmgdb` options (`include/driver/tool.h`) link to it, because
`lib/driver/runtimeTool.cpp` enables the dump through either option.
`Allocator::resize` and `Allocator::shrink` can move or
unmap the buffer. So a violation can crash the dump, not only mix values. A
restore grows and shrinks under the token, so this contract excludes it. A
numeric or `v128` global is a plain `ValVariant` with plain reads and writes, so
the contract also covers it. With automatic coredumps on, native code must not
write a numeric global in the same scope. The same documentation states this.

After the shutdown of §10, a trap skips the automatic dump and logs a
line. The trap still returns normally.

- The dump omits the bytes of a shared memory, which is meant for
  concurrent native and guest access. Its memory section entry stays, with
  its live type and the shared flag, so later memory indices stay stable.
  The data section has no segment for it.
- The omitted marker is a new custom section, `wasmedge.memories`. It holds
  a version, then the list of omitted memory indexes. The dump writes it in
  both output modes, and only when it omits a memory. So an empty or
  zero-sized memory has no marker. The versions of the other sections do
  not change. A new version constant goes beside `kTablesVersion`
  (`include/executor/coredump.h`).
- Restore reads the section in preflight. It refuses a marked memory with
  `Unsupported`, before any grow or write. An unknown version of the
  section is `Malformed`. A dump with no such section restores as before.
- An older WasmEdge restore ignores the section. It still refuses the
  memory in preflight with `Unsupported`, by its shared flag (`buildPlan`
  in `lib/executor/restore.cpp`). A reader that ignores custom sections,
  such as wasmgdb, sees the omitted memory as zero bytes. The coredump
  documentation states this.
- A host writer outside the contract can still change a reference slot
  during the dump: a table entry or a reference global. The dump reads
  these with coherent loads and is best effort, as documented. It can mix
  old and new values, but never reads a freed buffer or a torn reference.

Tests:

- Stall the output path. Other executors run.
- Stall the file write of an explicit snapshot. Another thread grows a
  shared table, and then a shutdown runs. The grow and the shutdown do not
  wait for the write, and the file holds the state of the window.
- Dump a shared then a non-shared memory. The shared one has an omitted
  entry, the other keeps its index. Restore fails at preflight with no
  effect.
- Trap while another executor grows and writes a shared table.
- Trap while another executor writes the shared memory in a loop.

The merge evidence records the pause with a 1 GiB memory. Trap
symbolization after a compiled fault is in §6.

#### Why

- `VM::snapshot` takes only its own VM mutex. `createWasmEdgeTables` reads a
  raw table span that another VM sharing the table can grow.
- `Coredump::restore` (`lib/executor/restore.cpp`) already plans, grows
  memories then tables, undoes grows on failure, then shrinks, writes,
  clears data segments, and drops element segments. It zero-fills up to
  `Instance.getSize()` after the shrink.
- The automatic dump reads frames, value stack, tables through `getRefs`,
  globals, and memories with no lock (`lib/executor/coredump.cpp`), and its
  caller guarantees no quiescence.

## 10. Runtime copies and plugins

A runtime copy is a separately linked copy of the runtime code, such as the
host library or a private static runtime in a plugin. Invariant: copies
that exchange runtime objects share one state block, one allocation domain,
and one ABI. A copy that cannot prove this is refused before it touches a
shared object.

### The shared state block

The block holds the heap, the canonical type table, the controller (the
collector), and the fault handler code-range table and install lock
(S1 §6). The install lock serializes every install attempt of the
copies that share this block, a retry included. Independent copies have
no shared lock (§6). Slot access takes no lock and has one path (§5),
so the block holds no slot-lock state and no path choice.

- Each copy has an identity token, such as its process-wide state address.

The controller owns one record per thread for all copies. It holds the
mutator registration and pointers to the auxiliary roots and unwind record
(S1 §3, S2 §8). It holds the lock depth (§7) and a long-lock count. The
count rises and falls with each VM mutex, core or component, the exclusive
token, and the host reader window that the thread holds. A worker's raise of
its lock depth for its whole run does not raise it. In S2 it also holds the
finalizing state, the deferred-delete list, the head of the teardown list
of the thread, and the head of the Wasm C API admission stack (S2 §3, S2 §6,
S2 §11, S2 §12). Copies reach
it through the controller, never their own `thread_local`. Example:
runtime A holds a VM mutex, and a plugin calls attached copy B on that
thread. B sees the raised lock depth, claims no group, and runs no fast
delete. A finalizer entering through B sees the thread is finalizing.

In S2 the record also holds the current component entry. It replaces the
thread-local `InEntry` flag of `ComponentExecutor` (S2 §12). A host callback
that enters through an attached copy sees the entry of its resumer, on the entry
thread and on a resumed task thread. So the nested-entry check of `runEntry` and
the store check of a built-in work across attached copies.

In S2 the heap part also holds the teardown table of S2 §12, with its
mutex, its attempt counter, and the fallback mutex. Attached copies use
the host table, so two copies never order deletes of the same stores with
separate tables. An independent copy has its own table, and it shares no
component object with the host.

Each copy has its own block, built by placement new in a static buffer and
never destroyed. The type table needs no thread or platform resource and
exists from first use. The heap part (heap, controller, workers, and in S2
the teardown table) comes from the fallible startup of S1 §1 at the first
use that needs it.

Two publications make the block visible:

- A release store sets the block pointer once, to the own or host block.
  Every entry point, `RefHeap::tryGetGlobal()` and the type table accessor
  too, reads it with an acquire load. So heap and type table come from one
  copy together.
- Once heap and controller exist, a release store under the init mutex
  sets the atomic heap part pointer. Readers use an acquire load. After a
  failed startup it stays null until a retry.

The anchor is the own static block address and never changes. The bound
block is the block in use: the anchor before an attach and in `Own`, the
host block after an attach.

The accessors move a copy to `Own`:

- `CanonicalTypeTable::getGlobal()` stays `noexcept` and returns a reference
  (`include/runtime/typetable.h`). In `Uninitialized` it moves the copy to
  `Own` under the init mutex. This cannot fail, so type registration as the
  first operation fails only as today. A failed allocation in
  `registerRecGroup` returns `TypeTableFull` and leaves the table unchanged
  (`lib/system/typetable.cpp`).
- `RefHeap::tryGetGlobal()`, and `getGlobal()` through it, move to `Own`
  the same way and create a missing heap part. That can fail with the S1 §1
  errors. The type table stays valid.
- So any earlier use, type registration too, makes a later attach fail.

The group map of the table keeps its hash seed (`KeyHash::Seed` in
`include/runtime/typetable.h`). So an attached copy, running its own table
code on the host table, hashes a key the same.

### The attach contract and state

One attach contract hands a copy the heap, type table, and collector
together, before it touches a shared object. It is a new exported entry
point with a new symbol name, for example
`wasmedge_plugin_runtime_attach_v1`. Its argument struct starts with a size
and version. An old copy lacks the name, so the loader never calls it with
the wrong calling convention. The minimal prefix is the size and the
version at offset 0. It stays the same in every attach revision. The
argument struct and the host block are checked in the order of step 1
below.

The old two-pointer hooks stay exported but always fail from S1. They are
`wasmedge_refheap_attach` in `include/runtime/refheap.h`, and
`wasmedge_plugin_refheap_attach`, which `EXPORT_GET_DESCRIPTOR` in
`include/plugin/plugin.h` defines in each C++ plugin. The macro keeps the
plugin hook, and that hook still forwards to the first one. A heap-only
copy bypasses the host mutator registry.
S1 removes both overloads of `RefHeap::attachGlobal` from headers and
exports (`include/runtime/refheap.h`, one-argument for the heap,
two-argument for heap and type table). It also removes
`CanonicalTypeTable::attachGlobal` (`include/runtime/typetable.h`,
`lib/system/typetable.cpp`). This breaks the C++ ABI, which S1 breaks
anyway.

Each copy keeps one attach state under one init mutex: `Uninitialized`,
`Initializing`, `Own` (it made its own shared state), or `Attached` (it
uses a host state). Lazy creation by `RefHeap::tryGetGlobal()` and an
attach take the same mutex, so they cannot race. An attach succeeds only
from `Uninitialized`, or idempotently from `Attached` to the same host.
Otherwise it fails.

For plugins and manual callers, the attach checks ABI compatibility itself.
It does so before it touches a C++ object of the host state or publishes
anything:

1. Precheck, no lock. Read the published host block with an acquire load.
   Size, version, and fingerprint are constant once published. Read the
   size first. It must cover the prefix that this revision reads: size,
   version, and fingerprint. Then check the version. Read the fingerprint
   only after both pass, and compare it. On any failure, refuse with a
   persistent reason, pin nothing, and publish nothing. So a failed manual
   attach leaves the library unloadable.
2. Pin the own library by its code address, no lock (see "Library pins and
   loader order").
3. Under the init mutex, check that the attach state allows an attach.
4. Under the init mutex, check again that the size covers every field
   that steps 5 to 7 read.
5. Compare the fingerprint, the layout digest, the Wasm C API layout digest,
   and the allocator addresses.
6. If the step 2 pin failed, fail.
7. Publish one pointer to the host state with a release store.

A failure leaves the state as it was. The attach also fails for a copy with
another identity. If the host heap part, read with the same acquire load,
is null after the host startup attempt, it also fails. It returns a
reason, so the loader can tell persistent from transient refusals.

A copy that is not a plugin, such as a library with its own static runtime,
gets no loader check. Its embedder calls its attach entry point with the
host state before it passes or takes a runtime object, as documented.
Copies that never exchange objects need nothing.

A new exported C function of the host copy returns its attach envelope, a
pointer to its shared state with the size and version prefix. If the state
does not exist, the function creates it, so it can fail with
`RuntimeInitFailed`. The embedder passes the envelope to the other copy,
and never builds one or reads the private host state. The builder picks
the name, which joins the symbol whitelist.

### The fingerprint and the layout digest

The build ABI fingerprint is a `constexpr` value that a header in `include/`
computes from the macros of the including translation unit. It describes
the code being compiled, not the linked runtime. It combines:

- The shared state layout stage (S1 or S2).
- The C++ standard library family and its ABI macros with values, such as
  libstdc++ with the C++11 ABI, libc++, or the MSVC runtime.
- The iterator debug level (for example `_ITERATOR_DEBUG_LEVEL` 0, 1, or 2)
  and the standard library debug-mode macros.
- The pointer size, architecture, and calling convention family (for
  example Windows x64 or System V).
- The compiler family and layout options: RTTI, exceptions, structure
  packing, and the MSVC member pointer and vtable layout options.
- A layout digest.
- A shared ABI version. When a class that crosses copies changes in a way
  the digest cannot see, such as a field meaning or a protocol order, it
  rises.

The layout digest is the compile-time `sizeof`, `alignof`, and member
offsets of:

- `ModuleInstance`, `FunctionInstance`, `TableInstance`, `GlobalInstance`,
  `MemoryInstance`, `ElementInstance`, `RefVariant`, and the shared state
  block.
- The heap classes `HeapHeader`, `RefHeap::Block`, and `RefHeap::Part`, with
  their generation fields. `RefVariant` enters through its size.
- The shared synchronization classes: `GC::Controller`, the per-thread record
  and mutator registration, the shadow frame, the execution context and stop
  state, the registry records embedded in containers, and the S2 module node.
- The component types that a plugin passes: `ComponentInstance`, the
  component `CallingFrame` (`include/runtime/component/callingframe.h`),
  the `Task` and `Thread` classes that its inline code uses, and the
  component `HostFunctionBase`. In S2 it also covers `ComponentExecutor`,
  through which a built-in of another copy dispatches, the component
  entry record, and the teardown table.
- `std::mutex`, `std::shared_mutex`, `std::condition_variable`, and the
  atomics these classes hold (size and alignment only).

In S2 the shared state block also has a Wasm C API layout digest, because
handles cross attached copies (S2 §11). It covers the admission record, the
backing block, the manager entry, the foreign object, and every wrapper class.
Today these types are private to `lib/api/wasm_c.cpp`. S2 moves them to a
private header in `lib/api/`. The code that creates or attaches the shared state
includes it and computes the digest at compile time, so a plugin does not see
it. A protocol change of these types raises the shared ABI version.

S2 raises the shared ABI version, because it changes the link, ownership,
and task and entry protocols of `ComponentInstance` (S2 §12). The digest
cannot see these changes.

`offsetof` on a non-standard-layout class is conditionally supported, and
GCC, Clang, and MSVC support it here. Each listed class befriends the
digest struct for its private members. The header suppresses the
`offsetof` warning locally. Other compilers are not supported for
attaching copies.

Who checks the fingerprint:

- The owner writes it into the shared state at creation, at a fixed
  position after size and version. The attaching copy compares it with its
  own compile-time value.
- A C++ plugin carries it in its descriptor, set with the probe by the
  default member initializer. The loader compares it with its own before
  it accepts a plugin on the equal-probe path and before any factory call.
  So a plugin that links the host runtime but builds `ModuleInstance` or
  `ComponentInstance` with another layout is refused. This covers the
  component factory of `PluginComponent::ComponentDescriptor`
  (`include/plugin/plugin.h`).
- A C plugin passes only C API handles, so the loader checks no descriptor
  fingerprint. A private runtime copy in it compares fingerprints in its
  attach. On the equal-probe path it uses the host copy, with no check.

The allocation domain. One copy can free what another allocated, such as
the vectors in a `ModuleInstance`. So copies must also share one C++
runtime and one `malloc`. The owner records the addresses its code resolves
for the global `operator new` and `operator delete`, their aligned and
sized forms, `malloc`, and `free`. The attaching copy fails on any
difference, such as a static C++ runtime, a separate CRT on Windows, or a
replacement `operator new`. One allocation domain is a documented
precondition. Another allocation path with matching addresses is
unsupported and undetected.

The MSVC runtime, also under `clang-cl`, is the exception. Each image links
its own `operator new` and `operator delete` from the static part of the
runtime library, and they call the allocation functions of the shared CRT.
So a plugin DLL and `wasmedge.dll` in one allocation domain have different
addresses for `operator new`. With the MSVC runtime the check therefore
compares only the CRT allocation functions: `malloc`, `free`, and their
aligned forms. A replacement `operator new` in one image is then not
detected. It is not supported, on the attach path and on the equal-probe
path, because one image can free what another allocated. An object that
crosses images carries no deleter of its image. The MSVC CI job proves
only the addresses, not that the C++ allocators of two images are
compatible. This rule holds on one condition, which the MSVC CI job must
prove: an ordinary C++ plugin that links the dynamic CRT has `operator new`
addresses that differ from those of `wasmedge.dll`, and CRT allocation
functions that equal them.

A C++ plugin on the equal-probe path does not attach, so the attach check
does not run for it. Its descriptor therefore gets one more field: an
allocation-domain function. A default member initializer in
`include/plugin/plugin.h` fills it, so the function compiles into the
plugin. It returns the same addresses, as the plugin code resolves them.
Before any factory call, the loader compares them with the record of the
host, on the equal-probe path and on the attach path. A difference is a
persistent refusal. The check covers the translation unit of the
descriptor. Other plugin code that resolves another allocator is outside
the documented precondition and is not detected. A C plugin passes only C
API handles, so it gets no such check.

### Plugin loading and probes

The C++ `PluginDescriptor` and the C `WasmEdge_PluginDescriptor` get two new
fields, both functions of the plugin runtime copy. A C++ descriptor also
gets the fingerprint and the allocation-domain function above, so it gets
four new fields in all:

- A probe. It returns the address of the process-wide state the copy uses
  now: its own static state before an attach, the host state after. It
  reads a static address and creates no state.
- An attach function, with the attach entry point contract.

The plugin code fills both. In C++, a default member initializer in
`include/plugin/plugin.h` compiles into the plugin and binds to the runtime
it calls, with no source change. In C, a new macro in `wasmedge_plugin.h`
names an exported C API function of the linked runtime. The loader decides
by the probe. It never looks up a symbol through the plugin handle, or a
plugin attach entry point by name.

The loader in `lib/plugin/plugin.cpp` decides at descriptor load, after the
version check and before any registration. Every independent copy must
attach:

- If the probe returns the host state, the plugin uses the host copy.
- Otherwise the loader calls the attach function and the probe again. If
  the attach succeeds and the probe now returns the host state, it
  accepts. So the attach binds the copy that the descriptor names.
- It refuses a null probe, or a different state with a null attach
  function.
- A plugin links exactly one runtime, and the token reflects only the copy
  its descriptor code binds to.
- A C descriptor plugin (`WasmEdge_Plugin_GetDescriptor`) follows the same
  rules.

The version check comes first. `WASMEDGE_API_VERSION` is the plugin API
version (see "ABI and compatibility"). The loader reads `APIVersion` at
its fixed offset after `Name` and `Description` in
`WasmEdge_PluginDescriptor` (`include/api/wasmedge/wasmedge_plugin.h`).
For an unsupported version, it reads nothing else. New fields go only at
the end of each descriptor. So no object from an old plugin factory
crosses the boundary.

Static initializers run at library load, before any check. Calling WasmEdge
from one is outside the documented compatibility guarantee. If one touches
the heap or collector, a copy with its own runtime records its own state.
Its attach then fails, and the loader refuses the plugin. A copy that
shares the host runtime has no state of its own.

Other registration paths. `Plugin::registerPlugin()` and the built-in
registration in `lib/plugin/plugin.cpp` bypass `loadFile()`. A built-in
plugin is part of the host and needs no check. `registerPlugin()` with a
descriptor runs all the checks of `loadFile()` in the same order. The
C-to-C++ descriptor adapter copies the probe and attach fields of the
plugin, never the default member initializers, which name the host copy.
A C descriptor has no fingerprint and no allocation-domain function. So
the adapted descriptor keeps the host defaults for both, and neither
check refuses a C plugin.

Reentry. In S1 the loader calls `GetDescriptor`, the probe, and the attach with
no registry mutex held. It takes the mutex only to insert the plugin, after a
second duplicate-name check. So a loader call from there does not deadlock.
Today `Plugin::addPluginOptions` (`lib/plugin/plugin.cpp`) calls the
`AddOptions` function of each descriptor under the shared registry lock. In the
port it copies the plugin pointers under the mutex and calls each function with
no mutex held. A static initializer runs in the platform loader lock and must
not call the plugin loader.

Loads of one file. The registry keeps an in-flight entry per file identity,
with its owner thread. Under the registry mutex, a load checks the cache,
then the in-flight entries:

- A cached result is final. Return it and open no handle.
- An entry of another thread: wait on a registry condition variable and
  return the result. A registered thread waits by the §11 wait idiom.
- An entry of the same thread is a recursive load, for example from its own
  attach. It fails at once with an error.
- No entry: add one, drop the mutex, open the library, and run the
  descriptor code. Then, under the mutex, write the final cache entry
  (accepted or refused), remove the in-flight entry, and wake the waiters.

The in-flight record holds every result, cached or retryable, and counts
its waiters. The last waiter to read it drops it, so waiters get retryable
failures too. Loads of different files do not wait for each other, so a
descriptor can load another plugin. A thread that owns an in-flight entry
never waits for an entry of another thread. That load fails with the same
error. So mutual loads on two threads cannot deadlock, and a cycle on one
thread ends at the recursive-load error.

A thread at a lock depth above zero (§7), or a `Finalizing` thread (S2), also
never waits for an entry of another thread. Its load fails with the same
error, as a transient failure that is not cached. `GetDescriptor`, the
probe, and the attach must not enter a VM or an executor. The plugin
documentation states this, as for static initializers.

The refusal cache keys a refused library by file identity: device and inode
on Linux and macOS, volume serial number and file index on Windows. A later
load of that file, by any path or link, returns the cached refusal and
opens no handle.

- Cached, persistent refusals: a version mismatch, a missing probe, a
  fingerprint, layout, or shared ABI version mismatch, a different
  allocation domain, and an attach that fails because the copy is already
  `Own` or attached elsewhere.
- Uncached, transient failures that a later load retries: a failed open, an
  identity mismatch, a failed pin, a failed start of the host heap part.
  A failed worker start refuses no plugin, because workers are optional
  (§1).
- Accepted libraries keep the path cache of today (`LoadedFiles` in
  `lib/plugin/plugin.cpp`) and also check the file identity, so an alias
  does not load twice.
- As documented, a file replaced in place keeps its identity and stays
  refused until restart. A file replaced by rename is checked again.

The file identity. The loader opens the library by path, as today, so
`$ORIGIN` and the dependency and name rules do not change. It reads the
identity by path before the load, and that of the mapped image after it.
On Linux with procfs, that is the device and inode of the mapping holding
the load address, from `/proc/self/maps`. Elsewhere it is the identity by
the loaded image path (`dladdr` or `GetModuleFileNameW`). If they differ,
the loader refuses and caches nothing. Off Linux with procfs the key is best
effort: a file replaced twice between reads, or a reused earlier image, can
defeat it. A miss costs one more handle and mapping, never an unchecked
plugin. The documentation states the guarantee per platform.

Test: load a plugin while host startup fails, let startup succeed, and load
the same file again.

### Library pins and loader order

The shared state belongs to the host runtime library, such as the own
`libwasmedge` of the process. It pins itself at first startup, as an
attaching copy does, so its exported block stays mapped while any attached
copy lives. A startup attempt pins before `RefHeap::tryGetGlobal()` takes
the init mutex, by the loader order below. So the pin comes before step 3
of the heap part startup (§1) arms the guard. If the pin fails, that
startup fails with `RuntimeInitFailed`, and the next call retries. A copy
in the executable has nothing to pin, so its pin always succeeds.

An attached copy can publish a host function, a vtable, or a module with a
finalizer that the collector can keep pending without bound. So the attach
pins the attaching library for the process lifetime by its own code
address: `dlopen` with `RTLD_NODELETE` on Linux and macOS,
`GetModuleHandleEx` with `GET_MODULE_HANDLE_EX_FLAG_PIN` on Windows. A
later embedder unload leaves the code mapped, and the documentation says
such a library is never unloaded. A copy linked statically into the
executable has nothing to pin.

A pin left by a failed step after step 2 costs a plugin nothing. It keeps
a manually attached library mapped, as documented. A test fails a manual
attach by its fingerprint and then unloads the library.

The loader lock comes before the init mutex. The pin takes the platform
loader lock, and a library initializer under it can start the heap, which
takes the init mutex. So neither the attach nor heap startup calls the
platform loader with the init mutex held.

The loader never unloads a plugin library, accepted or refused. A new call
detaches the native handle from the `SharedLibrary` without unloading it,
and nothing closes it. A refusal keeps the mapping for the process
lifetime, with what plugin initializers created, such as a private heap
and collector workers. This costs once per distinct image with all its
aliases. The design accepts and documents this cost for a directory scan. A
file that an update replaces by rename is a distinct image. So a process that
scans a directory again after each update grows once per refused update.
Such repeated scans are not supported. The embedder must bound the number of
distinct images that it loads, refused images included, and the
documentation states this.

Code that the embedder registers. A host function, finalizer, or callback
can live in a library that is not a runtime copy. The runtime pins only
plugin libraries and attaching copies. Any other library with code the
runtime can call must stay loaded until the runtime can no longer call it.
The embedder owns this rule, and every registration call documents it.

- No per-module completion event exists, because the aggregate counts of
  S2 §6 cannot name one module.
- The only signal is the last library destructor or finalizer that the
  runtime calls. A C++ library sees its own destructors. A C API library
  sees only its finalizers. The runtime can call its host function code
  until the module function slots are destroyed, after the module
  finalizer.
- So such a library stays loaded until exit, unless it counts the
  destruction of every object holding its code. A module reachable until
  exit never ends, so its library stays loaded.

### Shutdown

At exit the C++ runtime destroys library statics while private collector
workers can still run. So every runtime copy, the host too, first shuts
its collector down. No VM or executor teardown runs this process-level
controller transition. It keeps the closing steps of `beginClosing()` in
`gc-impl`:

1. Take the worker-start mutex of S1 §1, set the worker part to `ShutDown`,
   and drop the mutex. An attempt holds that mutex from `Starting` until it
   publishes `Running`, or until it rolls back to `Failed` and joins its
   threads. So the shutdown waits for it. An attempt that sees `ShutDown`
   at its start returns the shutdown error and starts nothing.
2. Set the `ShutDown` flag under the controller mutex, which stops
   coordinator admission (see "The active coordinators") and every new
   exclusive operation (see "Late calls").
3. Take the queue mutex, set `QueueClosed`, and notify the non-group drain
   wait point under it (see "Wait points").
4. Interrupt every collector acknowledgment wait, and wake only the
   mutators that a cycle parked, the exclusive-token waiters, and the
   coordinator (see "Wait points"). This step does not interrupt the
   handshake of a grow, a restore, or a dump that took the token before
   step 2. That operation keeps its parks until it ends and releases the
   token. Step 5 waits for that token release, not for the later steps of
   the operation.
5. Wait until the active-coordinator count is zero. Then wait until the
   all-claims count of S2 §3 for this controller equals the claim depth
   of the calling thread in this controller (see "Claims"). In S1 alone,
   with no S2 work, the count stays zero. Then wait, on the controller
   mutex and the shutdown condition variable, until the exclusive token is
   free. After step 2 no thread can take the token, so a free token stays
   free.
6. Join only the workers that an attempt published, never the current
   thread.

The token wait of step 5 has the length of the holder's handshake, as a
collection pause does (§1). It lasts until each registered running thread
reaches a poll, plus one entry-lock copy. It has no time bound. The token
release runs under the controller mutex and also notifies the shutdown
condition variable. A token holder runs no host code. The shutdown thread
waits in a `NativeScope`, so the handshake of the holder counts it as
parked. Work after the token release is a late call. It touches the
controller only through the pending trigger check of §1, which needs no
token, no worker, and no count. So step 5 can pass at the free token.
Examples of late work are the serialization and file write of an
automatic dump or an explicit snapshot, the result of a restore, and log
lines.

Late calls. A mutator that wakes from a park afterwards runs on without a
collector, which is safe at exit. A resumed mutator, or a static
destructor of another library, can call the runtime late. The shared
state still exists, and:

- A collection request does nothing.
- A new exclusive operation checks `ShutDown` under the controller mutex
  before it takes the token. If the flag is set, the operation refuses.
  So no thread takes the token after the shutdown.
  - A `table.grow` by a nonzero delta fails as a grow failure. A grow by
    zero takes no token and returns the size (§4).
  - A restore makes the same check before its preflight. If a restore
    passed this check before the shutdown, a later exclusive operation of
    it refuses too, and the restore stops with no undo. Its result follows
    "Restore failures" (§9): `RuntimeInitFailed` before any size change
    or content write, otherwise `RestorePartial`.
  - A `VM::snapshot` refuses to take the reader window and returns
    `RuntimeInitFailed` with no file (§9).
  - An automatic dump is skipped with a log line (§9).
- The barrier finds no active marking.
- An allocation that needs a collection reports `RefHeapFull`.
- A heap use that needs the collector to start, a worker-start attempt, and
  `WasmEdge_RuntimeStartCollector()` return `RuntimeInitFailed` and start
  nothing.
- Every other call works as before.

A late call that logs after spdlog destroys its logger is outside the
contract, as today.

Wait points. The collector has a closed list of wait points. Each is a
condition variable with its own mutex:

- Request completion, on the release lock.
- Group and `Deleting` completion, on the release lock, with the `Done`
  predicate of S2 §3.
- Pressure progress, on the progress mutex (§11, S2 §7).
- Non-group drain completion, on the queue mutex. The predicate: no queued
  or running node-less entry at or below the cutoff, or `QueueClosed`.
  The claim end step that removes a running link notifies it under the
  queue mutex (S2 §3), and so does step 3. On `QueueClosed` the call
  returns the deferred status of S2 §6.
- The exclusive token and the shutdown condition variable, on the
  controller mutex.

No wait uses a per-target condition variable, so the list is complete.
Each waiter checks its predicate, which includes `ShutDown` or
`QueueClosed`, under that mutex. After it stores `ShutDown`, the shutdown
takes each mutex in turn and calls `notify_all` under it, so no wake is
lost.

No cycle can start after the shutdown, so a wait that sees `ShutDown`
returns at once. The exceptions:

- The step 5 waits, whose predicates are counts and the free token.
- The abort waits for active tracers and pending-unregister counts.

Normal waits return:

- A coordinator that waits for the token wakes and refuses.
- A `table.grow`, a restore, a snapshot, or a dump that waits for the
  token wakes and refuses, as a late call does.
- The public collect call returns the deferred status of S2 §6.
- `~VM` returns with its groups queued, as on the deferred path of S2 §6,
  and drops its holds.
- The pressure loop of S2 §7 returns `RefHeapFull`.

The commit point. Before its first free, the sweeper takes the phase gate
and then the controller mutex, a leaf (§11). Under both, it checks
`ShutDown`. If the flag is clear, it sets the `Committed` flag of the cycle
in that one critical section. Step 2 stores `ShutDown` under the same
controller mutex, so the two sections exclude each other. This section is
the irrevocable decision. A shutdown that comes after it waits for the
cycle at step 5. A sweep with no white slot
commits the same way. So the cycle aborts or commits before the shutdown
waits for it. The sweep and the S2 §5 end step run no host code, wait for
no mutator, and take no long lock. So they end in bounded time. Step 5
waits for the coordinator on any thread. So the detached list, the parity,
retirement, and the completion bits are never left half done.

The active coordinators. The shutdown waits for every coordinator to exit,
not for a sequence. A coordinator, worker or mutator, admits itself under
the controller mutex:

1. Check `ShutDown`. If it is set, refuse.
2. If the token is free, take it, raise the active-coordinator count, and
   drop the mutex.
3. Otherwise another owner, such as a grow or a dump, holds the token.
   Drop the mutex, enter a `NativeScope`, and wait on the token condition
   variable by the wait idiom of §11. The wait releases the controller
   mutex. After each wake, go back to step 1.

So a coordinator that holds the token is always counted, and no thread
waits for the token under the controller mutex. Its last collector access,
after the end step wakes (S2 §5), lowers the count and notifies the
shutdown condition variable under the controller mutex. The token release
and the pending trigger check after it follow §1.

The abort. The cycle coordinator aborts, not the shutdown thread. That is a
worker, or a mutator that drives the cycle in its own call. It sees
`ShutDown` at its next acknowledgment wait, phase step, or commit check.

1. Under the phase gate, set the abort flag of the cycle. A shade or a
   raise of the pending-unregister count (§4) that sees the flag declines,
   as in the sweeping phase. Stop the tracers, which check `ShutDown`
   before each pop. Wait until `ActiveTracers` is zero, all visit claims
   are released, and the pending-unregister count is zero. In-flight items
   only finish their shades, which run no host code. A late adoption or
   unregistration lowers its count and appends nothing.
2. Under the phase gate, empty both gray lists and leave the colors. If the
   sweeper detached the all-object list, splice it back in front of the new
   list.
3. S2: under the release lock, put every cohort member back on the pending
   list and clear its cohort state. A function slot that this cycle marked
   `Deferred` keeps its state and is never freed, a bounded leak at exit
   that no wait depends on.
4. Complete every outstanding request with the deferred status of S2 §6,
   publish the idle phase under the phase gate, and call `notify_all` on
   every wait point under its mutex.

Claims. A group claim checks `QueueClosed` under the queue mutex, not the
phase gate flag. So it completes before `QueueClosed` is set, and its
destructor runs, or it claims nothing. A claimed group, and a claimed
global single-node entry, runs to its end on its thread and never needs
the exclusive token. The claims wait of step 5 also covers claims on caller
threads. The shutdown does not read the running count of S2 §7. Only a
request that needs a later cycle waits for the token or for
`CompletedSeq`. At `ShutDown` it returns with the shutdown outcome. Queued
and pending groups stay, and exit does not drain the queue (S2 §6).
`QueueClosed` affects only claims. An enqueue after it still links the
entry, and the queue keeps the intrusive owner. The entry stays at exit,
as queued work does (S2 §6). A late release caller links its work and
returns. A waiter for that work returns the deferred status of S2 §6. The
destruction gate paths of S2 §3, such as a delete at once, are explicit
host releases. They and the thread-owned drains still run on the
releasing thread after the shutdown, as today.

Exit from a claimant. A claimed finalizer can call `std::exit`. The guard
then runs the shutdown on the claimant thread. Its own claims never
return, because the process ends. The claim depth excludes them, so the
shutdown does not wait for itself. For claims on other threads, the wait
has no time bound, like a worker join. So a finalizer that blocks forever
blocks exit. Today exit does not wait for host code. The change notes
state this deliberate change. The token wait of step 5 has a like limit.
Some registered threads cannot reach a poll, such as a suspended thread or
one in a system call outside a `NativeScope`. Such a thread blocks exit
while an admitted exclusive operation runs. Exit does not abandon an
admitted operation. These limits hold where the guard runs the shutdown. A
Windows exit from a DLL build has none of them (see "Windows" below).

A thread keeps one claim depth for each controller. The guard of each
copy waits only for the claims of its own controller, minus the calling
thread's depth in that controller. Attached copies share one controller
and one shutdown, so a later guard finds it done. Independent copies have
separate controllers and guards. A claim in one copy can call into an
independent copy after that copy shut down. That is a late call there,
with the rules of "Late calls". A finalizer that waits for an exit handler,
or for a thread that is in `std::exit`, deadlocks the exit. One such case
is a thread that calls `std::exit` at a lock depth above zero (§7). It
holds a VM mutex or another long runtime lock. A claim on another thread
that enters that VM then blocks. Shutdown does not skip the claims wait.
Shutdown checks two values before the wait: the lock depth of the
shutdown thread, and the all-claims count. If the lock depth is above zero
and the count is above the claim depth, shutdown logs one warning.
The logger still exists then, because it is on the closed list below. The
API documentation states these limits.

The shutdown runs from a function-local static guard. C++ destroys it
before every static that existed at its construction. The worker-reachable
state is a closed list: the controller, the allocator, the heap, the type
table, and the logger. Before a copy publishes the controller with its
heap part, it touches each item so its function-local statics exist, then
builds the guard. Worker code takes no other function-local static and
calls only the C++ runtime and the C library.

`fork()`. The controller records the process id at its publication, with
the guard, not at worker start. The shutdown guard compares it with
`getpid()`. In a child the guard does nothing, even with no started
workers: it joins nothing, waits for nothing, and takes no collector lock.
The embedder fork contract: after `fork()` in a process that started the
collector, the child can only call async-signal-safe functions until
`exec`. The runtime is not usable in the child. The macOS codesign child
in `lib/llvm/codegen.cpp` calls `_exit` in place of `std::exit(256)`, so
no static destructor runs in it. Status 256 also reads as 0 in the
parent, and `_exit` with a status below 256 fixes this.

Windows. The guard of a copy in a DLL, such as `wasmedge.dll` or a plugin
DLL, is destroyed at `DLL_PROCESS_DETACH`. At process termination,
`ExitProcess` has ended every other thread before that point. So on Windows
the guard does nothing at process termination, as in a child after
`fork()`: it joins nothing, waits for nothing, and takes no collector lock.
A worker or a mutator that held a collector lock or a count is gone and
never releases it, so the steps above cannot run. A Windows exit therefore
abandons a running cycle, a claim, and an exclusive operation, and it waits
for no host code. A copy that is linked into an executable runs its guard
from `exit`, before `ExitProcess`, while the other threads still run. That
guard runs the shutdown as on POSIX.

The pin tells the two cases apart. A copy arms a guard only after its image
is pinned: the owner by "Library pins and loader order", an attaching copy
by step 2 of the attach. A pinned DLL is never unloaded. So the guard of a
DLL copy runs only at process termination, never at a `FreeLibrary`. At
arm time the guard records whether its image is the process executable,
from `GetModuleHandleW(nullptr)`. Copies that share one controller share
one shutdown, and the first guard that runs does it. If an executable copy
shares the controller of a DLL copy, its guard runs first, from `exit`,
and waits as on POSIX. The DLL guards then find the shutdown done. An exit
with no executable copy, or through `ExitProcess`, waits for nothing.

A refused library exits cleanly. A plugin built against an earlier
`feat/ref-heap` or release runtime starts no collector workers. A copy
built with S1 or later has the guard from the publication of its
controller. No other collector build was released.

Tests shut down during marking, during a sweep with no white slot, and
during a mutator-driven cycle, and check a clean exit. They run on POSIX.
On Windows, a test checks that an exit from a DLL build does not wait, and
a second test checks that the guard of an executable copy waits (§13).

### ABI and compatibility

A matching identity does not make the C++ objects of a plugin compatible,
so the plugin API version is a separate check. The baseline keeps version
6, the version of `master` and the 0.19.0 pre-releases, whose plugins
have another ABI and must be rebuilt (`include/api/wasmedge/wasmedge_plugin.h`).
S1 raises `WASMEDGE_API_VERSION`. S2 raises it again, because it moves the
`ModuleInstance` lifetime state into the node. Both descriptors carry it.
It also covers the new C descriptor layout, a plugin ABI of its own, apart
from C API link compatibility.

The plugin version gates descriptors only. A binary that links the public
C++ headers with no descriptor gets no check. The C++ API has no ABI
promise. So S1 and S2 deliberately change the layouts and inline code of
`ModuleInstance`, `FunctionInstance`, the containers, `VM`, and
`Executor`. The change notes say every C++ embedder and plugin must be
rebuilt. The C API
keeps its ABI and soname, because S1 and S2 only add functions and error
codes.

C++ source compatibility stays, except for:

- The removed attach calls above.
- `GlobalInstance::getValue()`, which returns by value.
- `TableInstance::getDataPtr()` and the address of a global value, which
  become internal.
- `TableInstance::growTable`, which returns the old size.
- The contracts of `getRefs` and `TableInstance::readLock()` (S1 §8).

No container class becomes `final` (see S2 §4).

#### Why

- A plugin built against older headers can construct a `ModuleInstance` with
  an old layout through inline code (`include/runtime/instance/module.h`).
- On the C path, `CAPIPluginRegister` (`lib/plugin/plugin.cpp`) reads the
  counts, names, and option data of the descriptor first. Only then
  `Plugin::unsafeRegisterPlugin` refuses a version mismatch.
- On ELF, a symbol lookup can find the export of a shared dependency while
  the plugin uses a private, hidden static copy. On Windows,
  `GetProcAddress` searches only the own exports of the DLL.
- Today `loadFile()` holds the registry mutex while it opens the library and
  calls the descriptor code, so a reentrant load deadlocks.
- Static initializers can start private runtime threads before the loader
  reads anything. The `GC::Allocator` of `gc-impl` starts workers in its
  constructor (`Allocator::startWorkers`), and an initializer can run a
  collection. Some refusal paths never call attach: a version mismatch, a
  duplicate C descriptor name, a missing probe. The loader keeps the handle
  only on success (`lib/plugin/plugin.cpp`). So a refused library is
  unloaded while such threads run.
- `SharedLibrary::~SharedLibrary` (`include/loader/shared_library.h`) calls
  `unload`, and a static registry is destroyed at exit while such threads
  run. A worker can wait in a handshake for a mutator that never polls
  again, so joining the workers alone can hang.

## 11. Locks and waits

One lock graph covers S1 and S2. It fixes the lock order and which locks a
thread can hold across a wait. Invariant: no cycle of lock waits exists,
and no handshake waits for a thread that waits for a lock a parked thread
holds.

### The lock order

A thread takes locks only in this order, top to bottom, and can skip any:

1. The store handle mutex (S2, S2 §3).
2. A store lock.
3. The link mutex of a module (S2).
4. The own mutex of a module, which `addHost*` and the export freeze take
   (S2, S2 §3).
5. The release lock (S2).
6. A container registry lock, or the mutex of a shared root registry
   (S1 §3). A thread holds at most one of them.
7. A node lock (S2, S2 §4).
8. The entry lock of a container.
9. The phase gate, which is the gray-list mutex.
10. The all-object list mutex.
11. The `RefHeap` locks. The mutex of the extern boxes comes before the mutex
    of a partition. No thread takes another lock, polls, or waits for a cycle
    under it.

Leaf locks, under which a thread takes no other lock:

- The finalization queue mutex (S2 §6).
- The progress mutex (S2 §7).
- The controller mutator registry mutex and its condition variable.
- The mutex of a foreign object and the block mutex of the Wasm C API (S2 §11).
  The first guards only the host info of that object. The block mutex guards
  only the wrapper list, the set of returned objects, the kept objects of global
  wrappers, and the admission state. The retained roots of a store use a shared
  root registry (level 6) with its own mutex. A section under the block mutex
  touches at most the result count of the signature in caller storage. The clear
  of C++ results also runs under the block mutex, in a release section or in the
  admission section that refuses the call. It reads one immutable field of at
  most that many wrappers.
- The init mutex of a runtime copy, taken after the platform loader lock and
  never before it (S1 §10).
- The plugin registry mutex (S1 §10).
- The teardown table mutex of components and its condition variable
  (S2 §12).
- The task registry mutex of a component executor (S2 §12). A first
  insertion allocates its record under it.
- The launch mutex of a producer (S1 §7).
- The install lock of the fault handlers (S1 §6, S1 §10).
- The controller mutex of the exclusive token, the active-coordinator
  count, and its shutdown condition variable (S1 §10).
- The mutex of the code range table (S1 §6). Under it, a registration
  only allocates a chunk of records.
- The pending mutex of the JIT code range plugin and the owner mutex of the
  JIT range owners (`lib/llvm/jit.cpp`). A thread takes them one at a time
  and drops each before it takes the table mutex. They can nest under the
  locks of the LLVM linking layer, which are outside the graph.

The worker-start mutex of S1 §1 is not a leaf. An attempt holds it while it
starts and joins threads, and shutdown takes it. A thread takes it with no
other lock held and takes no collector lock under it. Only the unlocked
public boundaries of S1 §1 try to start workers, so no thread takes it
under a VM mutex or in a host reentry. At a lock depth above zero or in a
host reentry, `WasmEdge_RuntimeStartCollector()` does not take it and
starts nothing. If the workers run, it returns success. Otherwise it
returns `WrongVMWorkflow`. Elsewhere, only
`WasmEdge_RuntimeStartCollector()` and shutdown wait for it. Other callers
use a try-lock and skip if another attempt holds it. An attempt runs in a
`NativeScope`, so a handshake never waits for it.

The collector never takes a VM mutex, which is outside the graph. A mutator
can drive a cycle under a VM mutex if it is running, its roots are
registered, and it holds no collector lock (entry, registry, or release
lock, phase gate, queue mutex). So a failed struct, array, or exception
allocation and the public collect call run their cycle at once, with no
worker. Only finalization (the deletes of S2 §6) never runs under a
VM mutex.

The producer locks of S1 §7 form their own chain, in which no lock above
nests: the control block mutex, the producer wait mutex, the waiter list
mutex of a memory, then a waiter mutex.

The lazy JIT locks of S2 §9 form another chain: the lock of a module
record, then the engine mutex. Neither is a leaf. Compilation, linking,
code-range publication, and error rollback stay under the engine mutex,
as in `compileOnDemand` (`lib/llvm/lazyjit.cpp`). The record lock guards
only the lifetime fields and the pending state lookup of its module.

A function whose name ends in `Locked`, such as `shadeLocked` or
`releaseDependentLocked`, requires the caller to hold the phase gate or the
release lock, and takes no lock. The plain form takes the lock and calls
the `Locked` form. A debug build asserts the ownership in every `Locked`
function.

### How each operation uses the graph

- A barrier store takes no lock for its exchange (S1 §5), then shades. A
  shade takes the phase gate, then the all-object list mutex. A path
  holding the phase gate calls `shadeLocked`.
- A thread holds at most one entry lock (S1 §4), so entry locks never nest.
- The first cut (S1 §3) and the module collection end step (S2 §5) take the
  release lock, then the phase gate, and wait for nothing under them.
- An insert or removal in a shared root registry shades under the registry
  mutex, which takes the phase gate.
- A `*Retained` getter drops the entry lock before it takes the registry
  mutex to install its host root, so the two never nest (S1 §3).
- Container constructor publication takes the registry lock, then the
  phase gate, and shades with `shadeLocked`.
- A visit claim takes the registry lock, then the phase gate to raise the
  in-flight work count (S1 §5), and drops both. The marker shades under the
  entry lock in shared mode, then takes the phase gate again to lower the
  count.
- Unregistration takes the registry lock and the phase gate in its first
  step, drops both before it waits for claims, and shades under the entry
  lock only (S1 §4).
- A collector worker takes only the phase gate to shade, and the node lock
  (S2) to read provider edges.
- The termination check reads the pending-unregister count and the gray
  list, and switches the phase, under the phase gate.
- Retirement (S2) holds the release lock and takes the registry lock, then
  the phase gate, to remove a registration, with no shade and no wait.
- A finalization claim takes the queue mutex alone. The S2 §5 end step
  drops the release lock and the phase gate before it takes the queue
  mutex.
- A pressure loop takes the progress mutex alone. A function slot free
  takes it after it drops the `RefHeap` locks.
- The pressure decision (S2 §7) drops the progress mutex. Then it reads the
  running work, the global queue, and the claims in flight in one queue
  mutex critical section. A claim takes its entry and raises the running
  count in one such section, so claims in flight need no count.
- A claim writes the atomic `Claimed` bit under the queue mutex with release
  order. The request sampler reads it with acquire order under the release
  lock, without the queue mutex.
- A nonzero table grow checks `ShutDown` and takes the exclusive token, a long
  lock, under the controller mutex (§10). It runs its handshake, then
  takes the entry lock in exclusive mode. The handshake does not wait
  for a reader that holds the entry lock in shared mode in a `NativeScope`.
  That reader only copies values out, so the grow waits briefly. It
  releases the entry lock before it leaves its `NativeScope`, so it never
  parks at the grow handshake with the lock held.

### Short locks and long locks

Every graph lock and every producer lock is short. No thread holds a short
lock across a safepoint poll, a park, a `NativeScope`, a wait for another
thread, or host code. So a registered thread can block on one while
running.

A long lock can be held across a poll: a VM mutex, the entry mutex of a
component store root, the exclusive token of a table grow or a collection,
the host reader window, and every host code lock.

- A registered thread waits for a long lock only in a `NativeScope`, where
  host code already runs, so a handshake never waits for it.
- The coordinator, the collector workers, and the sweep never take a long
  lock or wait for an acknowledgment under a short lock. A parked mutator
  holds no short lock, so it never blocks them.
- A cut allocates nothing while it holds the release lock or the phase
  gate, or while readers are parked at its handshake. In S2 the
  collector reserves the group record of a module collection before it takes
  the exclusive token (S2 §5). That reservation can run
  under a VM mutex of its caller.
- An automatic dump and a snapshot build allocate nothing through the
  global `operator new` while they hold the exclusive token or the reader
  window. They reserve their storage before they take it, and free it
  after they release it (§9).
- The exclusive token owner (a restore, a `table.grow`, a dump, or a
  caller-driven cycle) does not service a pending trigger at a safepoint.
  The token release never starts a cycle. After it, the outermost
  token-using driver of the thread checks the trigger, and a synchronous
  requester leaves it set (S1 §1).
- A `ComponentVM` mutex goes before the entry mutexes. Only a unique section
  waits for entry mutexes under it: a top-level instantiation or a named
  registration. It waits through its `runEntry`, through a teardown attempt that
  the pass of that entry waits for or claims, and through the delete of a failed
  new root. An execute drops the shared mutex before it enters. A unique section
  releases no unit owner of its own, except the failed new root. An entry point
  that runs an entry returns `ComponentCannotEnter` before it takes the mutex
  when its thread is in an entry (S2 §12, "Owner releases and the VM mutex").
- The component teardown fallback mutex goes after a `ComponentVM` mutex
  and before the entry mutexes. A thread takes it with no entry mutex
  held. A fallback pass keeps it across the rounds of its pass and takes
  entry mutexes under it. It clears its fallback state and drops the
  mutex before any wait on the teardown table and before it claims any
  queued delete (S2 §12).

The allocator contract. A replaced global `operator new` or `operator delete`,
or an installed `new_handler`, must call no WasmEdge API, on any thread. The
runtime can call it under any lock, so a call back can deadlock. For the same
reason, it must not wait for another thread that is in a WasmEdge call, or for
an event that such a call must reach first. That thread can need a lock that the
caller holds. Process exit waits for workers and claims (§10), so such a wait
can also block the exit. The documentation states this precondition, and the
runtime does not detect a violation. An allocation can still fail at any point.

A thread is in a `NativeScope`, entered with no short lock held, during a
host function call (from result buffer setup to result publication, S1 §3),
a finalizer, each wait below, the acquisition of a VM mutex or another long
lock, and a call into the platform loader.

### The waits

The wait idiom: enter a `NativeScope` with no short lock held, take the
predicate mutex, check the predicate and wait in a loop, drop the mutex,
then leave the `NativeScope`. Every notifier changes the predicate under the
same mutex, so no wakeup is lost. Every blocking wait on a short-lock
predicate uses it: request completion on the release lock, wait-list
completion, registry claim drains, and the waits of S1 §7 and S1 §10. The
waits that run this way:

- The wait of an unregistration for visit claims (S1 §4).
- A wait for the exclusive token or the host reader window (S1 §9).
- A teardown that waits for its async workers (S1 §7).
- A component teardown or entry pass that waits for a teardown attempt
  that its pass found at zero, or for the attempts that marked it, on the
  teardown table mutex. It holds no entry mutex and no fallback mutex. It
  holds a `ComponentVM` unique mutex only in a top-level instantiation or
  a named registration. There it waits in the pre-body pass of its entry,
  in a delete that this pass claims, or in the delete of a failed new root
  (S2 §12). A thread outside an entry whose long-lock count (§10) is
  above zero queues the delete that its own drop starts. It never claims
  or waits for it (S2 §12, branch (d)). The delete of a failed new root
  under a `ComponentVM` mutex is the one exception. A core async worker
  at completion step 4 holds no long lock, so it claims and runs its own
  delete.
- A wait on an `Async` handle (S1 §7).
- A plugin load that waits for another thread to load the same file
  (S1 §10). A thread at a lock depth above zero, or a `Finalizing`
  thread, never takes this wait (S1 §10 "Loads of one file").
- The shutdown wait for the token release (S1 §10 step 5). The shutdown
  waits for no later step of a token holder.
- A synchronous wait for a cycle, or for the `Done` of a group or node on
  the release lock (S2, S2 §§3, 6).
- The non-group drain of a public collect, on the queue mutex, with the
  predicate of the wait points of §10 (S2 §6).
- The pressure progress wait of S2 §7, on the progress mutex. Its
  predicate reads the phase word of §3, not `CompletedSeq`: the word's
  sequence is above the start sequence that step 2 read, or equals it with
  the phase `Idle`, or `ShutDown` is set. The end step stores `Idle` before
  it takes the progress mutex to notify (S2 §5, step 4.4). So a waiter that
  checks under the mutex cannot miss the wake.
- A wait on a VM mutex, and the retry of S2 §7 (S2).
- The `atomic.wait` of S1 §7, which parks under its waiter mutex. A stop
  takes that mutex only briefly.
- The stack handoff of a component task: `Thread::resumeStack`,
  `Thread::parkStack`, and the joins of a task OS thread
  (`include/runtime/component/thread.h`, S2 §12).
- The scheduler poll of a component entry: `Poll::wait` in
  `ComponentExecutor::pollWaiting`
  (`lib/executor/component/component_task.cpp`), on the embedder thread or
  inside a core task stack (S2 §12). It has no predicate mutex. Its
  `NativeScope` and its stop slice replace the idiom. The pump never
  blocks for a predicate-only wait. It calls a host wait predicate
  outside a `NativeScope`, and the predicate must not block (S2 §12,
  "Host captures in a teardown").

A store unlink callback (S2, S2 §3) takes the store handle mutex, then the
store lock, and runs no poll under them. A store teardown holds both across
its detach and takes the module link mutex inside them.

## 12. The release gate and the commit plan

In S1 a struct can outlive its module, so a struct field can hold the word of a
freed function or exception. The generation makes each use of it trap or read as
null. It never reaches a different live object. But a correct program fails
there until S2, so S1 alone does not fix the module-lifetime bug. And a release
between the stages publishes an AOT version and a shared layout that S2 replaces
at once. So S1 has an enforced release gate, and both stages merge together.

### Branches and gates

- S1 and S2 land on `beststeve/gc-ref-heap`. One pull request with both
  stages goes into `feat/ref-heap`. S1 is reviewed alone as a never-merged
  draft pull request.
- Every commit passes the per-commit matrix of Overview §6, so the branch
  bisects.
- The merge gate is the pull request into `feat/ref-heap`, which needs all
  of S2 and the enabled gap tests. The release gate is the build guard,
  which blocks every build tree from S1 commit 2 until the last S2 commit
  removes it, not only install and package targets.

### The build guard

From S1 commit 2, the root `CMakeLists.txt` fails the configure for every
build type and generator unless `WASMEDGE_GC_STAGE1_UNRELEASABLE=ON` is set.
The build type is no usable signal, because a multi-configuration generator
picks it after the configure. Nor is `WASMEDGE_BUILD_PACKAGE`, a generator
list with a default, not a switch.

- The option sets `CMAKE_SKIP_INSTALL_RULES` and skips the CPack setup, so
  no install or package target exists.
- One workflow file of the branch sets it, for every job of the branch CI. It
  only builds and runs tests, uploads nothing, and calls no reusable workflow.
  So its armv7 job builds and runs the tests in one job.
  Every other workflow, release workflows included, fails at configure.
- A step of that workflow fails if a file in `.github` other than its own
  workflow file names the option. It also parses its own workflow file as
  YAML. It fails if a step `uses:` an action outside an allow list of the
  checkout and toolchain setup actions, or if a job calls a reusable
  workflow. So an upload through any action fails, and the check reads no
  comment or pattern text of its own. Some existing jobs upload build tree
  files directly, so the missing package target is not enough.
- The last S2 commit removes the check and the option.
- S1 commit 1, the stack manager refactor, changes no behavior and adds no
  collector, so it needs no guard.

A developer can still copy a binary out of the build tree. So the option
adds the suffix `-gc-stage1-unreleasable` to the library version string,
the runtime logs a warning at first startup, and the option documentation
says such binaries are not for distribution.

S1 adds the gap tests, for a function and an exception reference, as disabled
tests with a comment pointing to S2. S2 commit 8, which turns on module
collections, enables them. They must pass in CI in the interpreter, AOT, and JIT
modes before the merge.

### The admission gate and the commit order

In commits 2 and 3 the controller keeps cycle admission closed, so no
collection runs. Structs and arrays are never freed in that span, a leak,
not a wrong free.

Commits 2 and 3 also keep the table grow, the container setters, the
snapshot, the restore, the automatic dump, and the compiled code of today,
with no polls or barriers. The reader window, the restore phases, and the
stopping window of §9 land in commit 2 as code only. No snapshot, restore,
or dump takes the token or runs a handshake before commit 4, so none waits
for compiled code that cannot poll. Commit 2 adds the
coherent mutations, the stop-the-world grow, and the barriers as code.
Commit 4 switches them in with the compiled polls, because a stop-the-world
grow waits for every thread to poll and old compiled code never polls. So
an intermediate tree keeps the table behavior and races of the baseline.

The stop path. Commit 3 adds the per-invocation stop state and still writes the
old stop token. Its compiled code keeps the baseline stop: a stop sets the
shared executor token, the first compiled check of any invocation of that
executor takes it with an exchange to zero, and only that invocation stops.
Commit 4 switches compiled code to the new check and removes the old token, so a
stop reaches every invocation that started before it (§7). Commit 3 supports
only compiled artifacts of the baseline `e4284a28a`. Older version 4 artifacts
of `feat/ref-heap`, those with 32-bit references included, and every version 4
artifact of `master` and 0.19.0 have another ABI that the version word cannot
show (Overview §6). The commit 3 test of the legacy stop parks its invocations
in guest loops with no host call, so their next poll is the legacy shared-bit
exchange. Each loop publishes its readiness in its own word of a shared memory
with an atomic store on loop entry, and reads its exit word with an atomic load
(Overview §6). The exact cancellation outcomes are tested in commit 4 only.

A commit 3 test traps with automatic coredumps on while another thread
runs a legacy compiled loop with no host call. The dump takes the baseline
path, waits for no thread, and writes its file.

Commit 4 opens the admission gate. The ported collector tests and the tests
that need the rules above land there, listed as deferred in the messages
of commits 2 and 3.

### The commits

1. The stack manager refactor from `gc-impl`, rebased (S1 §1).
2. The collector core on `RefHeap` slots, with its unit tests:
   - Allocator, controller, the 64-bit slot functions and their access rule with
     the lock-free `static_assert`, startup order of the global state,
     `RuntimeInitFailed` (S1 §1, S1 §5). No `GC::PhaseObserver` (S1 §1).
   - Reservation and its rollback call, publication, the generation rules of
     data and object slots, birth colors (S1 §2).
   - Root locations without conservative scan, roots and the pending
     exception payload per registration, the publication cut of shared
     registries (S1 §3).
   - Containers: shared type predicate, embedded registration records,
     adoption, edges, publication at registration, entry lock, readers of
     element instances and table buffers, unregistration (S1 §4).
   - The lock graph and the wait rule (S1 §11).
   - Marking, the exchange barrier, the sweep with its detached list
     (S1 §3, S1 §5, S1 §6).
   - The coredump reader window, the restore phases with their check and
     rollback, and the stopping window of automatic dumps, as code only
     (S1 §9).
   - The configure-time build guard (S1 §12).
3. The executor and C API integration:
   - The collector always on, without the per-executor code and without
     `Executor::setPreHostCallHook` (S1 §1).
   - Async invocations: admission, launch failure, teardown, wait registry,
     completion, arguments, results, cancellation, stop semantics, one-shot
     runs (S1 §7).
   - `ComponentVM` as a producer: the entry stop state in `invokeCore`, its
     switch at each task resume, and the stop slice of the scheduler poll
     (S1 §7, S2 §12).
   - C API reference rules and the public contract per entry point, with the
     symbol whitelist (S1 §8).
   - Runtime copies and plugins: attach contract and state, fingerprint and
     layout digest, allocation-domain check, probe and attach fields,
     library pin, immortal shared state, process-level shutdown and its
     `fork()` and Windows checks, the loader with other registration paths
     and reentry, the plugin API version bump (S1 §10).
   - The `_exit` fix of the codesign child (S1 §10).
4. The compiled-code integration: barriers, `load atomic i64` table and global
   loads, the 8-byte shadow slots, per-registration fields, the admission rule,
   the compiled stop check, the shadow frame of the compiled catch, the lazy JIT
   upgrade that keeps the interpreted body (S2 §9, "Lazy JIT state"), the AOT
   version bump (S1 §3, S1 §5, S1 §6, S1 §7, S2 §8). It switches in the
   stop-the-world grow, the snapshot and restore windows, and the stopping
   window of automatic dumps (S1 §9). It opens the admission gate and adds the
   ported collector tests. It also adds the test of the compiled catch and
   rethrow (§13 §6).

## 13. Tests

The S1 tests are listed by the protocol section that they check. The test
rules of Overview §6 apply to all S1 and S2 tests (S2 §14 refers here):

- both sides of every scenario, with targeted cases such as the host tail
  call and `CallingFrame` (S2 §4)
- deterministic races and the windows with no seam
- positive checks for spans with no safepoint: IR checks against an allow
  list of calls, up to the call of `kCatchPop`. Also the debug
  no-safepoint depth of C++ spans.
- the cut points with no seam by design, and the other race test rules

A seam holds a thread with no hook in production code. A cut point is where
the test wants each side of a race to stand. A deterministic test names the
seam at each cut point. A test with no seam at its cut is a best-effort
race: it repeats the race, accepts any interleaving, and says so in its
name and comment. No new hook goes into production code, and the port
drops `Executor::setPreHostCallHook` and `GC::PhaseObserver` of `gc-impl`
(§1). The seams:

| Seam | What it can hold |
|---|---|
| `Allocator::Hooks` of `gc-impl`: `PreCycle`, `TracerPause`, `PreTerminationCAS`, `SweepPause`, `PressureRetry` | `PreCycle`: after the cycle holds the exclusive token, before it leaves idle. `TracerPause`: at the top of tracing one object, before it shades the children. `PreTerminationCAS`: before the termination check. `SweepPause`: at the top of the sweep, before any free. `PressureRetry`: before each pressure retry |
| A host function that blocks on a latch that the test controls | A thread in a `NativeScope` between two of its own API calls: between a root insert and a removal, between a pin and a release, during a handshake |
| A host finalizer that blocks on a latch | A thread in a module destructor, a group finalization, or a delete at once |
| A test-binary replacement of `operator new` that fails a chosen allocation | An allocation failure at a named step, such as the name entry of a registration |
| A subprocess with a resource limit | A failed thread start |

Below, "latch" is the host function latch seam, `operator new` is the
test-binary replacement, and "limit" is the resource-limited subprocess.

### §1 The controller and startup

Linux exempts a privileged user from `RLIMIT_NPROC`. Each thread-limit test
first checks that the limit stops a thread start, and else skips.

- A limit fails the worker start. `RLIMIT_NPROC` counts every thread of
  the user, so the test does not fix how many workers start before the
  failure. The first heap use succeeds, and the heap part stays.
  `WasmEdge_RuntimeStartCollector()` returns `RuntimeInitFailed` and joins
  each started worker. A VM runs, and a caller-driven cycle frees
  unreachable structs. After the limit rises, a retry starts the workers.
- `operator new` fails the controller allocation. The first heap use
  reports `RuntimeInitFailed`, nothing is published, and
  `RefHeap::getGlobal()` returns null. The next call succeeds.
- The heap allocation fails. `WasmEdge_ValueGenExternRef` and VM create
  return null, and nothing is published. Both work after the limit rises.
- Under a limit, a canonical type registration runs first. It and the
  first heap use succeed. `WasmEdge_RuntimeStartCollector()` reports
  `RuntimeInitFailed`, and the type stays valid.
- `WasmEdge_RuntimeStartCollector()` as the first call creates the heap
  part and starts the workers. After shutdown, it starts nothing and
  returns the after-shutdown heap error. Through an attached copy, it
  starts the host workers on one shared heap part. One thread, no seam.
- Shutdown during a partial worker start waits for `Running` or the
  rollback to `Failed`, and joins only published workers. A later attempt
  returns the shutdown error. Best-effort race: no seam holds `Starting`.
- With workers blocked by a limit, a guest struct allocation in a VM that
  holds its VM mutex fails for `Capacity`, runs its cycle on the caller,
  then succeeds or reports `RefHeapFull`. S2 §14 tests the public collect
  call in a locked VM.
- The exclusive token owner at a poll with a pending trigger runs the cycle
  only after the token release, the waiter wake, and the lowered
  active-coordinator count, from the outermost token-using driver. Repeated
  triggers run as a loop with no recursion. Best-effort race: no seam at a
  poll.
- (S2) Threads release modules in a loop past the threshold while another
  thread runs the public collect call and a third runs a pressure round.
  Each requester returns after its qualifying cycle and runs no cycle for
  the trigger. A worker or a later poll runs it. Best-effort race: no seam
  between two cycles.
- Shutdown races coordinator admission, with workers and on the no-worker
  path. Shutdown never sees a coordinator with the token that the
  active-coordinator count misses. Best-effort race: no seam in the
  controller mutex.
- With no worker started, a mutator-driven cycle runs, and the process
  forks. The child exits, and its shutdown guard does nothing. One thread,
  no seam.
- A host callback, at a lock depth above zero, calls
  `WasmEdge_RuntimeStartCollector()`. With the workers running, it returns
  success. With no workers, it returns `WrongVMWorkflow` and starts
  nothing. One thread, no seam.
- Two threads make the first heap object while worker startup fails under
  a limit. The heap part starts once. Both get the worker error from
  `WasmEdge_RuntimeStartCollector()` and collect on the mutator. A retry
  after the limit lifts starts the workers. A container built before the
  heap part is not registered. Its first heap reference store registers it
  under the registry lock, then stores (§1).

### §2 Allocation and publication

- An unreached struct is freed. Its slot is reused only after the sweep.
  Flat and chunk heap mode.
- A pressure collection in a `struct.new` allocation keeps the constructor
  inputs and never marks the reserved slot.
- One of two slots in a `LiveBits` word is published while the sweep frees
  the other. Both bits end correct, and a lookup finds all fields.
- Objects born before the first cycle, at `SweepPause`, and right after the
  parity flip. The next collection frees each unreachable one and keeps a
  reachable one.
- Structs allocated at `SweepPause` survive that sweep. A later cycle
  collects them once unreachable.
- A constructor fails after its reservation in a mark. The unseen slot returns,
  and the next allocation reuses it with a higher generation. The word of the
  failed reservation finds nothing. S2: also an exception slot, and a function
  slot whose constructor runs out of memory under `operator new`. The call
  returns `AllocationFailed`, and the reservation returns.
- A `RefHeap` unit test holds a reservation while a sweep frees all block
  neighbors. The block moves to `Partial` with its reserved bit set, with
  no reset, and the commit makes the slot live with its fields. A rollback
  in a second run moves the block to `Returned`, and only then it resets.
  One thread, no seam.
- Many large-slot rollbacks with `operator new` failures. After the next
  sweep, each run is in the free runs exactly once.
- `RefHeapTest.Generation` keeps its last-generation case for functions,
  exceptions, and extern boxes: the slot is not used again. For a struct and an
  array, the next allocation uses the same block and gets generation 1, and the
  old word finds nothing. The test sets the counter of the block through
  `RefHeapTestAccess`. The other cases of a wrap, a rollback, and a new size
  class are in the test list of §2.

### §3 Roots and resolved pointers

- An executor with the GC proposal off holds a struct from an externref
  through a collection by another executor.
- An executor with the GC proposal off refuses a GC module and still
  registers its stack.
- A host callback enters a second executor on the same thread. A struct in
  its auxiliary roots only survives a collection in the nested call. The
  outer auxiliary roots stay scanned after it returns.
- In one copy, an outer call unwinds with a struct payload, and a nested
  executor in a host callback throws and catches another. The outer payload
  stays, and both survive a nested collection.
- A `*Retained` getter reads a struct that another thread replaces during
  marking. The struct survives.
- In a `NativeScope`, a host function moves a struct from a scoped root to
  a host root, held by a latch between insert and removal in a first
  handshake. The struct survives. The same for `releaseAllRefs`, and for
  an async result delivered in the handshake.
- A host function in a `NativeScope` holds on a latch while a collection
  stops at `PreCycle`, then takes its first handshake. It returns to
  running, writes a struct result, and runs a nested entry through an
  attached copy. The return waits for the handshake. The struct survives.
- A host function returns a struct from a nested call, and the test's
  post-host hook holds on a latch in the first handshake. The struct
  reaches the caller.
- A value stack slot that held the only struct reference is reused for an
  `i32`. The next collection frees the struct.
- A `v128` on the value stack holds the whole word of an unreachable struct in
  bytes 0 to 7 and a nonzero byte above them. The next collection frees the
  struct. The same for a `v128` operand of compiled code, which no shadow slot
  holds.
- An `i32` on the value stack equals the slot offset of an unreachable struct.
  The next collection frees the struct. An `i64` that equals the whole word
  keeps it.
- The packing helper of the phase word gets the sequences 2^56-2 and
  2^56-1 with each phase and kind. Each round trip is exact, the order of
  the two words is kept, and the phase and kind bits do not change. The
  test does not drive a rollover. One thread, no seam.
- Compiled code keeps the only reference to a struct in an operand across
  a call. The struct survives a collection in the call.
- A `struct.get` of a reference field writes over a slot that held a wider
  value, and an intrinsic proxy copies a reference back in place. The debug
  check of the written slots passes, and bytes 8 to 15 are zero. One thread, no
  seam.
- A debug death test. A copy-back into a reference result from a buffer with
  nonzero bytes 8 to 15 aborts. The same buffer copied back as a `v128` result
  passes. One thread, no seam.
- (S2) A generic host function writes a funcref of a non-escaped module into
  its result root with `writeResultRoot`. Then it drops the only owner of
  the module and returns. The caller calls the result, and the call works.
  Best-effort race: a second thread forces collections in a loop.
- (S2) A host function writes a struct into result 0 with
  `writeResultRoot`, then writes a different struct into the span slot 0
  and drops the sources of both. Its post-host hook forces a collection.
  The caller receives the first struct and reads its fields. One thread,
  no seam.

### §4 Containers

- A struct in a table shared by two executors survives a collection by the
  second.
- A struct outlives its deleted creating module while another module's
  global holds it.
- A container of a module that a plain delete destroys unregisters in the
  termination check. Its edges are shaded before the sweep, and marking
  resumes as needed.
- A container unregisters at `PreTerminationCAS`. The edges are shaded
  before the switch to sweeping.
- Container publications and unregistrations on several threads race the
  switch to sweeping. No deadlock, no lost shaded edge.
- A table with all live entries overwritten grows with its initializer
  after a collection. The initializer struct is alive.
- A global built during marking keeps its struct initial value.
- A module owned through `std::unique_ptr` copies a struct from its table
  into a scanned table during marking, and dies before the marker visits
  its table. The struct survives. S2: also a funcref of a pending module.
- A guest `elem.drop` races `array.new_elem`, `array.init_elem`, and
  `table.init` on one segment, interpreted and compiled. Each reader copies
  the whole segment or traps, and never reads cleared storage.
- `table.init` races a segment drop and a table grow. No deadlock, and
  each `table.init` copies the whole segment or traps.
- `array.new_data` and `array.new_elem` with an out-of-bounds range, and
  with a dropped segment and a nonzero length, under a forced reservation
  failure. Each traps with `MemoryOutOfBounds` for a data segment and
  `TableOutOfBounds` for an element segment, not `RefHeapFull`, in the
  interpreter and in compiled code. Synchronous, no seam.
- `array.new_elem` and `array.new_data` race a drop of their segment
  between the two checks, interpreted and compiled. A nonzero-length
  access traps with the bounds error, and a zero-length access at offset
  zero returns an empty array. Under a forced reservation failure, each
  returns the allocation error, also when the drop came after the first
  check. Best-effort race: no seam.
- A `NativeScope` reader under the entry lock races a table grow and never
  reads a freed buffer.
- After the shutdown, a table grow by one from Wasm and from the C API
  fails. Wasm gets -1, and the C API gets `TableOutOfBounds`. The table size
  and entries stay unchanged. A grow by zero from both returns the size and
  succeeds. Subprocess, synchronous, no seam.
- Two modules use one local type index in a table type, one for a struct
  and one for a function type. Only the struct table can hold a struct.
- The shared predicate of §4 returns "not scanned in an object collection"
  for every row of the function hierarchy. A standalone funcref table
  records it at registration. It filters the shade at publication,
  adoption, and unregistration, and the test checks each path. With no new
  production counter, the test and the review check the anti-goal on
  funcref tables. Where the marker reads a container entry, a debug build also
  asserts that the predicate of the current cycle admits the container. In S2
  a module collection of the same table is the control: it reads the entry.
- `table.copy` and `array.copy` overlap in both directions, and have length
  zero at the end of the container. The table case also runs through two imports
  of one table. The results are as the Wasm specification says, in the
  interpreter, AOT, and JIT.
- A module built before the heap part has no node, then registers a table
  with a struct. A collection keeps the struct through the unmanaged-owner
  record. A plain delete unregisters the table, and the next collection
  frees the struct. A second such module ends through
  `ModuleInstance::terminate()` and is deleted. Seam: a limit fails the
  first heap part.
- A table of a node-less module registers at its first struct store, under
  the unmanaged-owner record. Its `ModInst` does not change.
- A second thread makes the first struct store into an unregistered host
  table, and the main thread joins it. Then `addHostTable()` adopts the
  table. A third thread finds the table through
  `WasmEdge_ModuleInstanceFindTable` and runs
  `WasmEdge_TableInstanceSetData` on it. One registration under the new
  owner, the struct survives a collection, and the setter matches its type
  against the new owner. Synchronous, no seam.
- A host function makes a guarded load of a table entry and holds on a
  latch. A writer overwrites the slot, and a collection frees the old
  referent. Then the host function drops the guard and tests the type
  through the `*Retained` getter. It gets the new value, rooted, never a
  freed one. Seam: latch.
- An early active segment puts a function into an imported table, and
  another thread calls it. The function calls a host function that holds
  on a latch while a later segment fails. The call sees the state written
  before the segment store and ends with one of the two states. S2 §14
  holds the call across the cleanup of the failed instantiation. Seam:
  latch.
- Two active segments target one imported table. A function that the
  later segment places there is called early from another thread, in the
  interpreter and in compiled code. It calls through the entry that the
  earlier segment wrote, and that call reaches the right function, never
  a null entry. Best-effort race: no seam between the store and the call.
- Two active segments write a shared memory, and the second fails its
  bounds check. Another thread waits on a mutex that the embedder releases
  after the failed instantiation returns. Then it reads the bytes of the
  first segment and sees them complete. ThreadSanitizer reports no race.
  Synchronous, no seam.
- Cycles run without a break while a loop deletes modules with a plain
  delete. The table of each holds struct S1. Before the delete, the module
  copied struct S2 into a scanned global. Heap verification passes, and S2
  stays valid. Best-effort race: no seam between a cut and step 1.

### §5 Marking and sweeping

- A tracer holds at `TracerPause` after it pops an object. The termination
  check declines, and the edges are marked before the sweep.
- Pause measurement for the merge evidence: a shared table of a million
  structs, four executor loops, and a collection that retries its
  completion handshake for an unregistration. It records the longest pause
  of each handshake, with no assertion.
- A debug build under ThreadSanitizer runs rooted getters in a loop while
  cycles sweep other slots. ThreadSanitizer reports no race. Best-effort
  race: no seam.

### §6 Barriers, compiled code, dispatch, and faults

- Compiled `global.set` and `table.set` of a struct run the barrier during
  marking.
- At `TracerPause`, one thread exchanges `Y` for `X` in a slot, and
  another `Z` for `Y`. Each shades the old value it got, and `X` and `Y`
  survive. Seam: `TracerPause`. The exchange order is a best-effort race.
- The compiled fast path of a same-module `call_indirect` races
  `WasmEdge_TableInstanceSetData` on its entry.
- The IR of compiled `table.get`, `global.get`, and the `call_indirect` fast
  path reads each reference slot with `load atomic i64` and has no plain access
  to one. Compiled `table.set` and `global.set` call `kCoherentRefStore`. AOT
  code has no `libatomic` call and no other library call for an atomic access,
  on armv7 too. Build check, no seam.
- With the GC proposal off, a universal Wasm file without the marker runs
  in the interpreter, and a native shared library without it fails to load.
- One thread loads and unloads an AOT file 1000 times while another thread
  traps in compiled code of a second file. Every trap recovers, and the record
  count of the range table stays at its peak. The first part is synchronous.
  The race is best effort.
- One thread registers and retires ranges in a loop through the internal
  API of the range table, while another thread looks up a PC in one range
  that stays live. One run only appends, and it crosses into a new chunk.
  Another run only reuses retired records. The lookup always finds the live
  range and never matches a range that was not registered. TSan reports no
  race. Best-effort race, no seam.
- A universal file with no `gc.capable` marker loads and runs in the
  interpreter. All its `CodeSegment` symbols are null. The range table of
  the copy has no unretired record for that image. The unit test reads
  the table through its internal API, with no new hook. Synchronous, no
  seam.
- The release evidence reports the lookup time of the range table in three
  cases. The fault is in the last record of a table of 10000 records. Only
  one live record follows 10000 retired ones. Two independent copies each
  hold 10000 records, and the fault forwards from one to the other. The
  test checks only that each fault traps or forwards. Synchronous, no
  seam.
- With the bumped version, a binary with `call_indirect` names the heap
  mode and fails to load in the other mode. A binary without it names no
  mode and loads in both (`test/llvm/AOTVersionTest.cpp`).
- In one copy and across two attached copies, a nested and an outer entry
  unwind with exceptions. After the inner return, each sees its own unwind
  record, stop state, and shadow head.
- A checked build on armv7 and on x86-64 asserts the 8-byte alignment of the
  struct field positions and of the compiled catch and shadow buffers. A struct
  with an `i8` before a reference field is collected while compiled code writes
  the field. The field is 8-byte aligned, and its target survives. The alignment
  check is a build check and needs no seam. The write is a best-effort race.
- The armv7 job compiles the lock-free and alignment `static_assert` of
  every atomic that the signal handler reads, the 64-bit record sequence
  included. Build check, no seam.
- A compiler test compares the emitted declaration of each new or changed
  intrinsic with the wire table of "Wire types of intrinsics". The armv7
  CI job runs `kCoherentRefStore`, `kCatchPop`, and, in S2, the transfer
  intrinsic in AOT and JIT code. Synchronous, no seam.
- The emitted `kCoherentRefStore` declaration has an `i64` element offset
  on x86-64 and on armv7. A `table.set` on a two-entry table64 table at
  offset 2^32 + 1 traps with `TableOutOfBounds`, and entry 1 keeps its
  value. Synchronous, no seam.
- A compiled call at a lazy miss and a fallback site, through
  `call_indirect` and `call_ref`, passes the only struct reference. A
  collection in the call's `NativeScope` keeps it for the callee.
  Best-effort race: no seam at that cut.
- `catch_all_ref` of an imported-tag exception under exception allocation
  pressure, and a typed catch of a mixed numeric and reference payload. The
  `catch_all_ref` buffer has one slot, the exnref. The exnref and payload
  survive. Seam: `operator new` fails a chosen exception allocation. A
  collection at a given cut in the catch is a best-effort race.
- From commit 4, compiled `catch_ref` and `catch_all_ref` catch an exception.
  Then `throw_ref` rethrows it, and an outer `catch_ref` catches it. At the
  first catch, the exnref is a new module-owned exception, and its payload
  references survive a collection at the next safepoint. At the outer catch, the
  exnref is `PendingExn.Inst` with the same word. A host function sees the same
  word, and the rethrow allocates no exception slot. Synchronous, no seam.
- A guest memory fault in compiled code traps. A host callback fault at the
  same data address forwards. The classifier reads the interrupted program
  counter. Synchronous, no seam.
- Compiled code faults by an out-of-bounds access, by a stack overflow,
  and, through a runtime helper, by an out-of-bounds access. Each returns
  its own Wasm error code: `MemoryOutOfBounds`, `CallStackExhausted`, and
  `MemoryOutOfBounds`. The test checks the code apart from the
  diagnostics, on POSIX and on Windows. Synchronous, no seam.
- A native stack limit fault in compiled code is told apart from a guest
  memory fault. The handler captures only the program counter on the
  alternate stack and does not fault again. Synchronous, no seam.
- A fault in a runtime helper marked as a guest memory access traps. The
  handler walks no machine frame, and the diagnostics come from the copy
  of the shadow chain. Synchronous, no seam.
- Nested recovery: a guest fault recovers in a host callback inside an
  outer compiled call, and then the outer call faults. Between each jump
  and its formatting, the target runs code with deep stack use. Each trace
  matches the frames at its own fault. Synchronous, no seam.
- A fresh host thread enters compiled code and exhausts its stack. The
  runtime alternate stack catches it, and the entry traps. A second thread
  that installed its own alternate stack of the runtime minimum size does
  the same, and the runtime keeps that stack. Synchronous, no seam.
- On one thread, copy A calls a host function that enters independent
  copy B. A guest fault in B traps in B. A fault that B forwards reaches
  the saved action of B, and A does not claim it. Synchronous, no seam.
- Two unattached copies run their first compiled entry in turn. A fault
  with no target reaches the first saved action. A later embedder handler
  chains to the action it replaced. A guest fault still traps, and a fault
  with no target reaches the embedder handler. Synchronous, no seam.
- Two attached copies run their first compiled entry at once. A guest fault
  in each traps, and a fault with no target reaches the process's saved
  action. Best-effort race: no seam at the install.
- `raise`, `pthread_kill`, and `sigqueue` send a fault signal to a thread in
  guest code. A prior default action ends the process (a death test), a
  prior ignore ignores it, and a prior custom handler runs. None traps. The
  sender waits for a flag that the guest loop sets through a host call.
  Best-effort race: the program counter is in guest code in most runs, and
  every run must give the same result.
- On x86_64 and on aarch64, a guest fault ends a chain of mixed
  interpreter and compiled calls. Another fault ends a chain of calls
  across nested runtime copies. Each trace has every shadow record of its
  chain. Synchronous, no seam.
- On POSIX and on Windows, a thread recovers from a stack overflow trap.
  Then two more guest faults on that thread each trap. Synchronous, no
  seam.
- On POSIX and on Windows, compiled code calls a host function that
  recurses until the stack runs out. The fault forwards and ends the
  process, in a death test. Synchronous, no seam.
- On Windows, a thread with a stack reserve smaller than the guarantee
  enters compiled code. `SetThreadStackGuarantee` fails, and the entry
  fails with an error. If no reserve makes the call fail, this test is left
  to the builder (§14).
- A host callback makes a nested runtime call, which returns. Before the
  callback returns to guest code, it faults. The fault forwards, and no
  target claims it. Synchronous, no seam.
- A test binary wraps `sigaction` at link time and fails the install of
  `SIGBUS` once. The first compiled entry fails with an error. The retry
  succeeds, and a guest fault then traps. Synchronous, no seam. If the
  build cannot interpose `sigaction` for the library, this test is left
  to the builder (§14).
- With the same link-time wrap, the first compiled entry fails on
  `SIGBUS`. On that thread, an interpreted module and a universal file that
  failed admission then run and return. A second thread has an embedder
  alternate stack below the runtime minimum. Its compiled entry fails with
  an error, and an interpreted call on it returns. Synchronous, no seam.
- With the same link-time wrap, two unattached copies A and B. The first
  compiled entry of A fails on `SIGBUS`. Then B installs both signals, and
  then A retries. A guest fault in each copy traps on both signals. A
  fault with no target reaches the original action on both signals. The
  wrapper records each new action. Then `sigaction(sig, nullptr, &cur)`
  shows the handler of B for `SIGSEGV` and that of A for `SIGBUS`. A logs
  no mismatch error, and its saved action of `SIGBUS` is the handler of B.
  Synchronous, no seam.
- With the same link-time wrap, the wrapper installs another handler
  between the read of the saved action and the install of copy A. A logs
  the mismatch error, its handler stays installed, and its compiled entry
  is admitted. A guest fault in A traps. The final disposition of the
  signal is the handler of A. A fault with no target reaches the original
  action, not the handler of the wrapper. Synchronous, no seam.
- Nested entries on one thread push records into the record-allocation
  array. The inner entries return normally, and a guest fault then traps.
  Next a fault recovers in a nested entry, and the outer entry then faults.
  Each trace has exactly the records that were live at its fault. A debug
  build sees only removals of the last entry. Synchronous, no seam.
- A guest fault occurs while the last shadow record sits at the top byte
  boundary of the recorded stack range. The capture stops at that record
  and gives a PC-only or truncated trace, with no crash. Synchronous, no
  seam.
- A test binary interposes the allocator and loads a copy at run time
  with `dlopen` or `LoadLibrary`. A fresh thread that never entered that
  copy faults with no target, and the fault forwards. Another fresh thread
  makes its first compiled entry there, and a guest fault traps. The
  interposed allocator counts no call inside the handler on either thread,
  on Linux, macOS, and Windows. Synchronous, no seam. Where the test binary
  cannot interpose the allocator, this test is left to the builder (§14).
- Two VMs instantiate one AST that holds a universal file. One VM is
  deleted. A guest memory fault in the other VM still traps as a Wasm
  trap. Synchronous, no seam.
- A setter replaces a hook whose old capture has a destructor that calls
  `setPreHost`, once with no invocation and once while an invocation
  holds the last copy. No deadlock, and the last owner runs the destructor
  outside the hook mutex. Synchronous, no seam.
- (S2) A canonical built-in parks under a post-host hook that counts its
  calls. The hook's capture records the thread of its destructor. The main
  thread replaces the hook, and then a unit teardown aborts the task. The
  count does not rise for the aborted call, and the old capture is
  destroyed in the setter, not in the abort. ASan and TSan report nothing.
  Synchronous, no seam.
- A pre-host hook is a mutable lambda that captures a counter by value,
  increments it, and records it. Two sequential host calls each record 1.
  Two concurrent host calls on two threads each record 1, and TSan reports
  no race. Best-effort race for the concurrent pair: no seam.
- (S2) A pre-host hook on an async worker blocks on a latch. The main thread
  replaces the hook and opens the latch. The destructor of the old capture
  drops the last owner of a module. After a public collect, the host
  finalizer of the module runs on a thread that is not a worker. No seam.

### §7 Async invocations and stop

Cancellation and stop:

- `Executor::stop` stops two active invocations of one executor. A handle
  cancel racing the last poll and the call's completion does not stop a
  later call.
- A handle cancel and a producer-wide `Executor::stop` each stop a long
  loop in the interpreter, AOT and JIT code, a compiled call into the
  interpreter, and an `atomic.wait`. A cancelled nested host function
  invocation returns to an outer invocation that keeps running.
- A stop races `atomic.wait` registration, interpreted and compiled,
  before, during, and after the park (best-effort race). The waiter always
  wakes. Another producer's waiter on that memory stays blocked.
- `Executor::stop` wakes two invocations of one executor in `atomic.wait`
  on two memories. Another producer's waiter on either stays blocked.
- Two executors wait in `atomic.wait` on one shared memory, with equal
  start generations. A stop of one wakes only its own waiter. A component
  task whose core call installed the stop state of a resuming entry of
  another `ComponentVM` waits there too. A stop of the task's first
  producer leaves it parked, and a stop of the resuming one wakes it.
- An outer invocation's host function enters another executor that blocks
  in `atomic.wait`. A stop of the outer producer does not wake it. A stop
  of the nested one does, and the outer call returns.
- An invocation that starts after a generation raise stays parked in
  `atomic.wait` until a guest notify.
- Two invocations of one executor wait in `atomic.wait` on one address. A
  handle cancel stops the first, and in a second run its timeout passes.
  While its entry can still be in the list, a guest notify with a count of
  1 returns 1. Either the first wait returns 0 and the second stays parked,
  or the first returns the stop error or the timeout and the second returns
  0. Best-effort race: no seam.
- Two invocations wait in `atomic.wait` on one address. Two guest notifies
  with a count of 1 run back to back, before the first waiter can unlink.
  Each notify returns 1, and both waits return 0. The second notify never
  counts the first waiter again. Best-effort race: no seam.
- A guest notify with a count of 1 races a cancel of the only waiter. Either the
  notify returns 1 and the wait returns 0, or the notify returns 0 and the wait
  returns the stop error. A second run races the notify with the deadline of the
  wait. If the notify returns 1, the wait returns 0, also when its deadline
  passed. Best-effort race: no seam.
- A cancel of a completed handle does not stop a new call on its producer.
- The component stop tests of S2 §14 that need no task registry run from
  commit 3: a cancel or `ComponentVM::stop` of a guest loop on a task
  thread, a parked task that a call on another `ComponentVM` resumes and
  then cancels, a handle cancel or `ComponentVM::stop` of a pipe wait, a
  stop of a synchronous call in a pipe wait, and the predicate-only
  deadlock.
  Their `~ComponentVM` parts need the registry of S2.
- A cancel racing the destruction of a complete handle's producer does
  nothing and never touches the destroyed producer.

Launch and teardown:

- `~VM` with its async worker in an unbounded `atomic.wait`, or only
  queued. The worker wakes with a termination error, and `~VM` returns.
  Another VM's waiter on that shared memory stays blocked.
- `~VM` and `~Executor` start between launch admission and the worker's
  first instruction. The worker returns a termination error without
  running, and the destructor returns.
- Under a thread limit (`RLIMIT_NPROC` on Linux), a launch whose thread
  cannot start returns an error and drops its argument roots and module
  pin. `~VM` returns at once.
- Launch failures at each step of §7: `operator new` at step 1, at the
  control block and the payload, a closing producer at step 2, an unknown
  export at step 3, a failed result reservation at step 3 after the pin,
  a thread limit at step 5. No root, pin, or count stays. Each handle is
  `Done` with its error, a C launch whose control block fails returns
  null, and `~VM` returns at once.
- A launch waits for `CleanupPending` while another thread releases the
  original retained value of its argument. The worker reads the right
  value. Seam: a latch in an earlier worker makes the cleanup wait.
- A finalizer in a deferred host destruction cleanup launches on the same
  VM. A finalizer on another thread launches on a VM whose cleanup waits.
  No deadlock: the first returns after `CleanupPending` clears, the second
  at once with `WrongVMWorkflow`. Seam: a latch in a worker makes the
  second cleanup wait.
- A struct whose only reference is an async argument survives a collection
  before the worker starts. The handle owns its struct result. `~VM` waits
  for a queued worker.
- After `VM::asyncExecute` with a queued worker, the VM replaces its active
  module. The worker runs the resolved function and reads no freed module.
  For `Executor::asyncInvoke`, the launch pin keeps a module deleted
  before the worker starts.
- The caller frees the byte buffer right after a `VM::asyncRunWasmFile`
  launch, worker queued. The run succeeds. Then the producer dies while a
  completed handle lives. `Get` works, and a cancel is a no-op.
- A one-shot `asyncRunWasmFile` cancelled between load and execution
  returns a termination error. A wait on its handle under the same VM mutex
  asserts in a debug build.
- A named S1 `VM::asyncExecute` whose result reservation fails on the
  worker, before the function is called. The handle reports the worker
  error, and the function never runs. Seam: `operator new`.
- A launch blocked in target resolution is stopped while a cleanup waits
  for the admission count. The launch starts no thread and returns a
  `Done` handle with the stop error, and the cleanup runs. Seam: a latch
  in a host function of another call holds the lock that the resolution
  needs.
- A cancel on an old completed handle while its producer is destroyed and
  another launch rolls back. The cancel does nothing. Seam: limit fails
  the thread start of the other launch. The cancel order is a best-effort
  race.
- A callback in VM A cleans up VM B while a worker of B reenters A. The
  cleanup returns at once and changes nothing, and nothing deadlocks.
  Seam: a latch holds the callback until the worker of B waits for A.
- A callback that holds the mutex of VM A launches on VM B while the
  cleanup of B waits for a worker of B that tries to enter A. The launch
  fails at once with `WrongVMWorkflow`, and nothing deadlocks. Seam: a
  latch holds the callback until the worker of B waits for A.

Handles and results:

- Delete without a get, a partial get, and repeated gets. The results stay
  valid until the delete drops them.
- A handle deleted before its worker ends, and `Get` racing `Done`. The
  results drop once. `Get` returns the ready result or waits.
- An unread handle deleted while its producer lives, or before its worker
  finishes. An explicit collection frees the result, because the producer
  holds no root for it.
- The handle is deleted just before its worker completes. Then the first
  collection of teardown runs. The result roots are gone. Seam: a latch
  holds the worker before completion step 1.
- The control block allocation of a C++ launch fails. `get`, `wait`,
  `waitFor`, `waitUntil`, `cancel`, a move, and the destructor run on the
  returned `Async`. It is ready with the error, and the moved-from source
  is empty. Seam: `operator new`.

### §8 C API references

- A plain getter of a global of type `(ref $s)`, with `$s` a struct type,
  returns a null reference of type `(ref null $s)`.
- `WasmEdge_AsyncGetRetained` keeps a struct result alive after the handle
  delete, until the producer releases it.
- An executor retains two structs. `WasmEdge_ExecutorReleaseRefs` with the
  two values and a borrowed one returns 2. A single release of either value
  then returns `false`, and `WasmEdge_ExecutorReleaseAllRefs` returns
  nothing. The same through the VM calls.
- A release of a stale value, after another object took the slot, returns
  `false` and keeps the root of the new object.
- A C API table size query during a grow returns the old or the new size.
- Between a guarded load and a type test through a `*Retained` getter, a
  writer overwrites the slot, and a collection frees the old referent. The
  getter returns the new or the old value, rooted, and never a freed one.
  The test thread orders the steps, so no seam is needed.
- (S2) A `*Retained` getter of a table slot that holds a tombstone returns
  the reference with its type.
- `WasmEdge_ValueGetExternRef` of a Wasm C API box returns null, also
  after the last handle of the host object is gone. A Wasm C API conversion of a
  default-tag box gives null.

### §9 Snapshot, restore, and automatic dumps

- A coredump snapshot races another executor that grows and updates a
  shared table. It never reads a freed buffer or a torn reference. A mix of
  old and new values is allowed, as documented. This is the supported
  snapshot concurrency. A concurrent linear memory write is out of
  contract, and no test asserts its result.
- A restore into a live table smaller than the dump completes the resize
  and the reference writes. Nothing waits on itself.
- A later table grow fails after an earlier table and a memory grew. Both
  return to their old sizes, and restore returns the grow error.
- A restore grows one table, shrinks another table and a memory, and drops
  an element segment. The grow runs before the window, the table shrink and
  drop in it, and the memory shrink after it (§9). Nothing waits on itself.
  If the second grow fails, every size stays unchanged.
- A restore that must shrink a shared memory fails in preflight with no
  effect.
- The `operator new` replacement fails the Nth allocation of preflight,
  for each N, in a restore that grows a table and a memory. A second
  run makes the scoped-root reservation fail. Each run returns
  `CoredumpAllocationFailed`, and every table, memory, and global keeps its
  size and contents. LSan reports no leaked plan or root. Seam:
  `operator new` fails a chosen allocation.
- A restore grows a shared memory, and then a later table grow fails. The
  shared memory keeps its larger size, its old bytes are unchanged, and
  its new pages are zero. Restore returns `RestorePartial`, and the log
  reports the larger size. Synchronous, no seam.
- A dump captured with separate instances is restored to imports that
  alias one table and one memory. With the same sizes and contents, the
  restore writes each once and succeeds. With conflicting ones, it fails
  with `Mismatch` in preflight, and no target changes. Synchronous, no
  seam.
- An automatic dump of a shared and then a non-shared memory keeps an
  omitted-marker entry for the shared one. The non-shared one keeps its
  index. A restore fails in preflight with `Unsupported`. Each target
  memory and table keeps its size and bytes, and no segment drop changes.
  With the `wasmedge.memories` section removed, the restore still fails in
  preflight with `Unsupported`, by the shared flag. An unknown section
  version fails with `Malformed`. Synchronous trap, no seam.
- Another thread releases an included module between capture and output
  of an automatic dump. The output is unchanged, and ASan finds no error.
  Seam: a latch holds the releasing thread until the token release. The
  test stalls the output path until the release ends.
- A trigger is pending when an automatic dump releases the token, and the
  trap returns directly to the host. With workers, a woken worker runs the
  cycle. With no workers, the next allocation runs it. Best-effort race: no
  seam sets the trigger inside the dump window.
- A memory has old nonzero bytes below the dump size, past the last dump
  segment, and its step 4 shrink is refused. Restore returns
  `RestorePartial`, and those bytes are zero. Synchronous, no seam.
- With two memories, the first shrink fails. The second still shrinks, and
  restore returns the partial error. The first keeps its larger size, with
  the dump's bytes below the dump size. The same holds for the undo of two
  memory grows.
- After the shutdown, a trap with automatic coredumps on writes no dump,
  logs a line, and returns the trap normally. Subprocess, synchronous, no
  seam.
- The `operator new` replacement fails the Nth allocation of an automatic
  dump, for each N. Every allocation is in the reservation step, before the
  window, so the copy step has none to fail. Each run returns
  the original trap error and writes no file. Another executor that the
  window parked resumes, and a later `table.grow` takes the token. No run
  terminates. Seam: `operator new` fails a chosen allocation.
- Another executor grows a table between the count window and the copy
  window of an automatic dump. The dump reserves again and writes the
  file. Best-effort race: the dump runs no callback, so no seam holds it
  between its windows. The test logs how often a dump reserved again.
- An automatic dump whose output directory the process cannot write
  returns the original trap error and logs a line. Synchronous, no seam.
- A dump of a table whose function was deleted and whose slot has a new function
  gives the "missing" entry, not the new function. Synchronous, no seam.
- A guest `memory.grow` loop on another executor runs during automatic
  dumps. Each dump holds one memory size, with the bytes of that size, from
  before or after a whole grow. Best-effort race: the dump window runs no
  callback and allocates nothing, so no seam holds a thread in it.
- The `operator new` replacement fails the Nth allocation of a restore,
  for each N. Each run fails before any size change, or reaches success or
  `RestorePartial` with exact sizes. No run terminates.
- Under TSan, a host thread writes a reference global and a table entry
  in a loop during automatic dumps. TSan reports no race, and each dumped
  reference is the old or the new value. Best-effort race: no seam.
- On Linux only, in a subprocess under an `RLIMIT_AS` limit, a restore
  grows a memory, and then `reserveRefs` fails for a large table. The
  memory returns to its old size, and restore returns
  `CoredumpAllocationFailed`, not `RuntimeInitFailed`. Synchronous, no
  seam.
- An automatic dump copies a global whose struct has no other root. While
  the output path stalls, another thread clears the global and runs an
  object collection. The collection frees the struct, and the file then
  holds the kind and index of the struct. ASan reports nothing. Seam: the
  output stall of the test above that releases an included module.
- A loop of subprocesses. A thread loops on a restore of a dump that grows
  nothing and shrinks only a memory. It writes each result and a content
  check to a pipe. The main thread calls `std::exit`. A run whose contents
  changed never returns `RuntimeInitFailed`. Best-effort race: no seam.
- A loop of subprocesses. A restore grows a non-nullable funcref table
  with a non-null initializer, and a shutdown refuses its window. The new
  entries equal `InitValue`, and the old entries are unchanged.
  Best-effort race: no seam holds the restore before its window.

### §10 Runtime copies and plugins

Attach and copies. Each failed attach leaves the attaching copy with its
own state.

- A separately linked copy attaches and races slot access against the
  main copy.
- A manual attach fails from an S1 copy to an S2 state, and from a copy
  with another C++ runtime id.
- On Linux, a copy with the same fingerprint and a static C++ runtime with
  hidden symbols fails the allocation-domain check.
- A host state with an incompatible build fingerprint fails a manual
  attach with a valid request envelope. In S2, so does a host state that
  differs only in the Wasm C API layout digest, with a persistent reason.
- A manual attach with the envelope from the new host function succeeds.
  The copy shares structs with the host.
- A lazy first use races a manual attach. Exactly one wins, and the copy
  ends in `Own` or `Attached`, never a mix. A second attach to the same
  host succeeds, and one to another host fails.
- A repeated attach to the same host that fails a later check keeps the
  copy `Attached`.
- The symbol check shows that the removed C++ attach calls are not
  exported.
- A manual attach gets an envelope buffer that holds only the size and
  version words and states that shorter size. The attach refuses, the
  library still unloads, and ASan reports no read past the buffer.

Plugin acceptance:

- A plugin with its own runtime copy that exports only the old attach hook
  is refused at load. The old hooks return failure.
- Ordinary C++ and C plugins that link the shared runtime are accepted with
  no attach, on Linux and Windows.
- On the MSVC job, the test above also records the addresses that the
  check reads in the plugin and in `wasmedge.dll`. The `operator new`
  addresses differ, and the CRT allocation functions are equal. This proves
  the condition of the MSVC rule of §10.
- On the MSVC job, a C++ plugin that links the static CRT is refused with
  the allocation-domain reason before any factory call.
- A plugin that links the shared `libwasmedge` with a hidden static runtime
  for its descriptor code is refused: its descriptor token differs, and it
  does not attach.
- A C plugin with a null probe field is refused.
- On Linux, a C++ plugin links the shared `libwasmedge` and passes the
  probe and the fingerprint, but links a static C++ runtime with hidden
  symbols. The loader refuses it with the allocation-domain reason before
  any factory call, and it calls no attach. This test is separate from the
  attach test of the same domain check.
- A C++ plugin of the previous plugin API version that links the shared
  `libwasmedge` and constructs a module is refused before its factory runs.
- A C++ plugin that links the host runtime and matches the API version and
  the probe, but has another iterator debug level, is refused before any
  factory call. The test runs once with a module plugin and once with a
  component plugin, and the `ComponentInstance` factory never runs.
- `Plugin::registerPlugin()` refuses a descriptor of the previous API
  version. A C plugin registered through the adapter keeps its own probe
  and attach fields.
- On ELF, a plugin dependency exports the attach entry point, and the
  descriptor's probe and attach belong to a hidden static copy. The loader
  calls the descriptor's attach. For acceptance, the probe must then return
  the host's state.
- A plugin with its own runtime copy has a static initializer that runs a
  collection and starts workers. It is refused before attach by a version
  mismatch, and again by a failed attach. Each time the process keeps
  running, and the library stays mapped.

Plugin loading:

- Two threads load one refused file at once, one through a symbolic link,
  once for a persistent reason and once for a failed open. The loader opens
  one handle, and both get the same result. Only the persistent refusal is
  cached.
- Many loads of one refused library, also through a symbolic link, open one
  handle.
- An attach function that calls the plugin loader does not deadlock.
- An attach that loads its own file gets the recursive-load error, with no
  deadlock.
- T2 is in the middle of a load of file F. The `GetDescriptor` of the test
  plugin blocks on a latch, then calls into VM A. T1 is in a host callback
  of VM A and loads F. T1 gets the transient in-flight error, then T2
  completes. No deadlock. Seam: the latch in the test plugin.
- A plugin with a dependency found through `$ORIGIN` loads. On Linux, it
  also loads with procfs hidden in a user and mount namespace, with the
  fallback identity. If the CI forbids such a namespace, the test skips.

Shutdown and process exit, each in a subprocess with a clean exit. The
tests of a wait or a wake at exit run on POSIX only, except the executable
copy test below, because a Windows exit from a DLL build waits for nothing
(§10):

- On Windows, with `wasmedge.dll`: a worker holds a cycle at `SweepPause`,
  and the main thread returns from `main`. The guard does nothing, and the
  process exits within a time limit. In a second run, a claimed finalizer
  on another thread blocks on a latch at the exit, with the same result.
  Seam: `SweepPause`, and a host finalizer latch.
- On Windows, a test executable links a static runtime copy that owns the
  controller, and a C++ plugin DLL with its own copy attaches to it. The
  test calls `FreeLibrary` on the plugin, which stays mapped. A worker holds
  a cycle at `SweepPause`, and the main thread returns from `main`. The
  guard of the executable aborts the cycle and waits for it. The guard of
  the plugin finds the shutdown done. The process exits with no hang. Seam:
  `SweepPause`.

On POSIX:

- A refused plugin's initializer started workers, then a normal exit. The
  workers stop before the static objects that they use are destroyed.
- A normal exit while a handshake waits for a mutator that does not poll
  again. The shutdown wakes the waits. A worker uses the logger first after
  the start, and the logger outlives the workers.
- A test-binary static destructor calls the runtime after the shutdown
  guard ran. The call works without a collector.
- A normal exit with a sweep held at `SweepPause`, before the commit check
  of §10. The shutdown aborts the cycle, which frees nothing. After the
  commit there is no seam. So a best-effort race test releases
  `SweepPause` while the exit runs. Admission precedes both the `ShutDown`
  store and the commit decision, and the decision precedes the first free.
  Each run ends in one of two outcomes. The store came first, and the cycle
  frees nothing. Or the commit came first, and the shutdown waits for the
  sweep and its end step. With a cycle held at
  `TracerPause`, the exit abandons the cycle and frees nothing.
- A normal exit during marking while another thread adopts a host table
  with a struct edge. In a second run, the thread unregisters a table. The
  abort waits for the pending-unregister count, and a shade after the abort
  flag appends nothing. Best-effort race: no seam holds the shade.
- (S2) A public collect call waits for a cycle that a blocked mutator holds, and
  the process exits. The call returns the deferred status, and the shutdown
  completes.
- A waiter on each collector wait point returns at a normal exit.
- An exit while a worker-start attempt is in `Starting` with some workers
  started. The shutdown waits for `Running` or the rollback to `Failed`,
  and joins only published workers. A later static destructor that calls
  `WasmEdge_RuntimeStartCollector()` gets `RuntimeInitFailed`. Best-effort
  race: no seam holds `Starting`.
- Shutdown during a mutator-driven cycle's end step returns only after the
  coordinator lowered the active-coordinator count. Under ASan.
  Best-effort race: no seam holds the end step before its wakes.
- On every POSIX platform: start the collector, `fork()`, and call
  `std::exit` in the child. The child exits within a time limit. Repeat
  with no started workers after a mutator-driven cycle. One thread in the
  child, no seam.
- Shutdown races coordinator admission, with workers and on the no-worker
  path. Each coordinator refuses or is counted, and the shutdown never
  sees a zero count while a coordinator holds the token. Under ASan.
  Best-effort race: the token take and the count raise are one critical
  section, so no seam fits between them.
- A coordinator asks for admission while a `table.grow` holds the token,
  and a shutdown runs. The coordinator waits in a `NativeScope` and then
  refuses. The grow ends and releases the token, and the shutdown returns
  only after that release. Best-effort race: no seam holds a grow with the
  token.
- (S2) A claimed finalizer calls `std::exit` on a caller thread. A worker
  claims no global work (S2 §6). So a second run calls `std::exit` on an
  async worker, from the inline finalizer of a failed host-info set, which
  is no claim. Each process exits within a time limit. The first run is
  synchronous, with no seam. Seam of the second run: `operator new` fails
  the record allocation of the set (S2 §11).
- (S2) A normal exit while a caller thread runs a claimed group. The claim
  needs no exclusive token, and the shutdown returns only after it ends.
  Seam: a host finalizer latch, released after the shutdown starts.
- A `table.grow` takes the token and parks a running reader, then a
  shutdown runs. The reader stays parked until the grow ends and releases
  the token. The shutdown waits for that token release, and not for the
  steps of the grow after it. Seam: a latch in the grow after its
  handshake.
- (S2) A public collect waits on a claimed node-less item, and the shutdown
  closes the queue. The call returns the deferred status. Seam: a host
  finalizer latch in the claim.
- (S2) Two independent copies, A and B. A claimed finalizer in A calls into B,
  then calls `std::exit`. Both guards return, and the process exits within
  a time limit. Synchronous, no seam.
- A loop of subprocesses under ASan. One thread runs `table.grow` on a
  shared table, one runs Wasm with polls, and the main thread calls `exit`
  at a random time. Each process exits cleanly. Best-effort race: no seam
  holds the token release.
- A loop of subprocesses. Thread A loops `table.grow` to keep the token
  busy. Thread B loops `VM::snapshot` and writes each result to a pipe with
  write(2). The main thread calls `exit`. Each record is a success, or
  `RuntimeInitFailed` with no file. Best-effort race: no seam.
- A loop of subprocesses. Each restore of a loop grows a table and a
  memory and shrinks another memory. It writes the result and the sizes to
  a pipe. The main thread calls `exit` at a random time. Each record
  matches one result of "Restore failures" (§9). Best-effort race: no
  seam.
- A loop of subprocesses. A pending trigger is set past the threshold. One
  thread loops on `table.grow`, and the main thread calls `std::exit`. Each
  process exits cleanly with no hang. Best-effort race: no seam holds the
  trigger check after the token release.
- A loop of subprocesses. One thread holds the shared entry lock of a
  table in a host reader and sleeps briefly. Another thread starts a grow
  of that table, and the main thread calls `std::exit`. The exit ends after
  the reader drops the lock. Best-effort race: no seam.
- A host hook calls `std::exit` while it holds a VM mutex, and no claim
  runs on another thread. The process exits cleanly. Synchronous, no seam.
- A host hook calls `std::exit` while it holds a VM mutex, and a claimed
  finalizer on another thread then blocks on its entry to that VM. The child
  prints the shutdown warning. The parent sees the warning and kills the
  child after a time limit. Seam: a host finalizer latch shows that the
  claim started before the exit.

### §11 Locks and waits

- A registered thread waits on `Async::get` while the worker reaches a
  handshake. The handshake completes, and the wait returns.
- A host callback in a locked VM registers a module while another thread
  holds the worker-start mutex. The registration neither starts workers
  nor waits. Best-effort race: no seam holds `Starting`.
- From a host callback, `WasmEdge_RuntimeStartCollector()` returns success
  when the workers run, and `WrongVMWorkflow` when they do not. It never
  takes the worker-start mutex. Synchronous, no seam.

### §12 The release gate and the commit plan

- Port `test/gc` to the new storage: `GCAllocatorTest`,
  `GCControllerTest`, `GCConcurrencyTest`, `GCCapabilityTest`,
  `GCHostRootsTest`, `GCShadowTest`, and the parts of `GCTeardownTest` that
  still apply.
- A ported test of `GCAllocatorTest` or `GCControllerTest` that used
  `GC::PhaseObserver` uses a seam of the table above. A test that holds a
  thread at the start of the sweep uses `SweepPause`, and a test that
  holds the tracing uses `TracerPause`. A test that only records the order
  of the phases checks the result of the cycle instead. A test that needs a
  window with no seam becomes a best-effort race and says so.
- Drop the tests for the removed per-executor rules, with the tests of
  `Executor::setPreHostCallHook`.
- The disabled gap tests of §12, which require that the call works.
- A function reference in a struct that outlives its module traps on a call, in
  the interpreter, AOT, and JIT modes. S2 commit 8 replaces this test with the
  gap tests.
- The tests of `feat/ref-heap` for the generation, the object type check, and
  the Wasm C API references keep their checks. `FieldAccessChecksType` writes a
  global through `getValue()`, which returns a copy in the port, so it uses
  `setValue`.
- In commit 3, two compiled invocations of one executor spin in guest loops with
  no host call, so their next poll is the legacy shared-bit exchange. The words
  are in a shared memory. On loop entry each loop writes its own word with
  `i32.atomic.store`. The test thread reads both words with sequentially
  consistent atomic loads and stops the executor only after both are set. A stop
  stops exactly one of them. Then the test writes the exit word of the other
  loop with a sequentially consistent atomic store. Each loop reads its exit
  word with `i32.atomic.load`, so it ends without the shared stop bit. The guest
  loops publish their own readiness, so no seam is needed.
- In commit 3, the same test also runs on a universal Wasm file and a native
  library that the `wasmedgec` of the baseline `e4284a28a` compiled. CI builds
  that tool from the baseline in a separate build tree. Exactly one invocation
  stops, as above. The harness refuses a stored file with no manifest entry and
  a file with a changed byte before it loads them (Overview §6).
- In commit 4, every manifest entry of the wide-reference, old-proxy,
  32-bit-reference, and pointer-reference fixtures of Overview §6, each as a
  universal Wasm file and as a native library. The universal file runs in the
  interpreter, and all its `CodeSegment` symbols are null. The native library
  fails to load. In commit 3 a test only parses the four fixtures, checks that
  the loader accepts them, and runs nothing. These tests and the S2 commit 2
  test below start with an empty directory for compiled artifacts. A manifest
  entry with another target, heap mode, or format is refused before the load.
- In S2 commit 2, the same test runs on an S1 fixture, which a build of the
  S1 head makes. Both results are the same as above.
- In commit 4, the same two invocations both stop, and a third that starts
  after the stop runs to its end. This is the only test of the exact
  cancellation outcomes. The same memory words order the stop.
- An S1 tree fails to configure without
  `WASMEDGE_GC_STAGE1_UNRELEASABLE`, in a `Debug` build, a release build
  type, and a multi-configuration generator. With the option, the tests
  build and run, and no install or package target exists. `cmake --install`
  and `cpack` in that build tree fail.
- Before the branch requires the workflow of §12 for each commit, it runs on
  a guarded tree and passes. A copy with an added upload step, and a copy
  in which another workflow file names the option, each fail the audit.

## 14. Left to the builder

- The lock-free `RefHeap` query for "start of a live struct or array slot",
  within the phase gate.
- The bit positions of the color in the state word.
- The name of the internal header accessor for a slot offset (S1 §2).
- Which lease code remains for async invocations.
- The attach struct layout, and how it fits the plugin API version check.
- The names of the probe and attach fields, the C macro that fills them,
  and the C API functions behind them.
- The named queries besides `WasmEdge_VMGetFunctionTypeRegistered` that read
  a module after a store lookup (S2 §3).
- Whether the container registry lock is one lock or one per node, within
  the lock order of S1 §11.
- The allocator functions that the allocation-domain check compares on each
  platform, within the MSVC rule of S1 §10, and the classes and members of
  the layout digest (S1 §10).
- The name of the new error code for a failed start (S1 §1).
- The name of the host function that returns the attach envelope (S1 §10).
- The pinning and frequency values of the benchmark runner (Overview §6).
- The full list of kernel fault codes for each signal and platform, and the
  chunk size of the code-range table (S1 §6).
- The layout of the diagnostic record that guest code publishes for the
  signal handler, and when guest code updates it (S1 §6).
- The capacity of the per-thread record-allocation array of the shadow
  copy (S1 §6).
- How to test a failed `sigaction` install on a platform where a test
  binary cannot interpose `sigaction` for the library. The same holds for
  the allocator count of the signal handler (S1 §13).
- The order of work inside each commit.
