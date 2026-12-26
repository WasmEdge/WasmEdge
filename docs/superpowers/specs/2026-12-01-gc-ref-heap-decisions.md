# Decisions: process-wide GC and module lifetime on the reference heap

This record lists each decision of the port once, with its current answer
and the section that holds the rule. Overview is the overview document, S1
the stage 1 collector design, and S2 the stage 2 module lifetime design.

## Startup and errors

- Startup has a heap part and optional workers. Each step rolls back on
  failure for the next call to retry. A published heap part is never
  destroyed, also by a failed worker start (S1 §1).
- Worker startup has its own state machine and mutex. Only named sites run
  a cycle on a mutator (S1 §1).
- `WasmEdge_RuntimeStartCollector()` ensures the heap through
  `RefHeap::tryGetGlobal()` or returns `RuntimeInitFailed`. Then it returns
  the result of `Controller::tryStartWorkers()`, or the shutdown error
  after `ShutDown`. An attached copy forwards it (S1 §1, S1 §10).
- At a lock depth above zero or in a host reentry,
  `WasmEdge_RuntimeStartCollector()` starts nothing and skips the
  worker-start mutex. If the workers run, it returns success. Otherwise it
  returns `WrongVMWorkflow` (S1 §1).
- A threshold reached under a collector lock sets a pending trigger. The
  next poll, allocation, token release, or public collect call of any
  thread takes it. With no later runtime entry,
  the work stays pending. An allocation failure is never deferred (S1 §1,
  S2 §7).
- Every token owner (a cycle, `table.grow`, a restore, a trap dump)
  releases through one path, which never starts a cycle inline. The
  outermost token-using driver of the thread then checks the pending
  trigger, with no recursion (S1 §1, S1 §9, S2 §5). A synchronous
  requester leaves the trigger set and returns after its own cycle. After
  `ShutDown`, the check does nothing (S1 §1).
- Only unlocked public boundaries call `Controller::tryStartWorkers()`.
  Other callers try-lock and skip a busy attempt (S1 §1).
- The startup tests fail the worker start with a thread limit through
  `WasmEdge_RuntimeStartCollector()`, and heap use must still work. An
  injected allocation failure covers the unpublished case (S1 §13).
- Mode queries create the heap but start no worker. Only code that decodes
  heap offsets queries the mode (S1 §1).
- A container built before the heap exists registers at its first heap
  reference store, so the `void` setters keep their signatures (S1 §1).
- A module built before the heap exists is unmanaged. A process-wide
  unmanaged-owner record, a root of every cycle, holds its containers
  until `terminate()` or the C module-delete call deletes it. Adoption and
  store registration return an error (S1 §1, S2 §10).
- The shared block and its heap part have two publications. An entry point
  that cannot report `RuntimeInitFailed` returns a null result (S1 §1,
  S1 §10).
- `RefHeapFull` is the public code for every slot allocation failure, with
  the internal reasons `Capacity`, `Impossible`, and `System`. A
  constructor out of memory keeps `AllocationFailed`, a `System` reason.
  Only `Capacity` starts recovery. `RuntimeInitFailed` is new (S1 §1).
- A throwing constructor in a reserved object slot rolls back the
  reservation in place of the free of `RefHeap::construct` (S1 §2).
- The color lives in `State`, one 16-bit atomic word in bytes 2 to 3 of the
  header. The leases and the drain are removed (S1 §1, S1 §2).

## References and generations

- The port uses the base `e4284a28a`. The first design used `d6e2c4ae5`, where a
  reference was a 32-bit heap offset (Overview §6).
- A reference is one `uint64_t` word: the tagged slot offset in the low half,
  and a generation in the high half that is never 0 for an object. A rooted
  lookup and the marker compare the generation, so a stale word finds no later
  object in the same slot (S1 §2, S1 §5).
- The generation counter of a data block wraps from `UINT32_MAX` to 1. Nothing
  resets it, and no data block retires. So a long-running process loses no
  struct or array space. A stale copy that the collector does not know can match
  a new object only at the same slot, after an exact multiple of 2^32 - 1
  allocations in that block. The user chose this (S1 §2).
- Two other answers for data blocks were refused. The upstream rule retires a
  block at the last generation, so a long-running process loses heap space. With
  no generation for structs and arrays, a stale host copy matches the next
  object in the slot, and plain integers can look like references.
- An object slot keeps the upstream rule: at the last generation it is never
  used again. `Length` holds the last generation of the slot, also while it is
  free, reserved, or a tombstone (S1 §2, S2 §4).
- A rollback uses up the generation of its reservation (S1 §2).
- Only the intrusive lists hold slot offsets. An internal accessor gives the
  header of a slot offset with no generation check. Its only users are the
  all-object and gray lists, `sweepFree`, and (S2) the deferred-free, retiring,
  and tombstone lists, whose slots have a `Generation` of 0 (S1 §2, S1 §5, S2
  §4).
- The object header stays 32 bytes, with room for the fields of S2 (S1 §2, S2
  §4).
- The upstream limits on slots apply: 16,777,216 functions and 33,554,432 extern
  boxes (S1 §2).

## Allocation

- New `RefHeap` calls make reservations invisible (S1 §2).
- The bitmap bit publishes a data slot, and a `Generation` other than 0 an
  object slot. Header fields are atomic objects, never `memset`. Every function
  flag is in the state word (S1 §2).
- The birth color is a formula of `CurrentMark` (S1 §2).
- A `ReservedBits` bitmap marks reserved data slots, whose headers live
  from reservation to free (S1 §2).
- Only the sweeper reclassifies blocks and runs `releasePending` (S1 §2,
  S1 §5).
- A large slot whose reset returns `Decommitted` stays occupied on the
  `DecommittedHead` chain. Each sweep commits its pages again through
  `releasePending`, and gives it back if that works. The port keeps this chain
  (S1 §2).
- A free allocates nothing, so the port removes `PendingFree` and its path in
  `freeData`. `releasePending` stays only for the `DecommittedHead` chain
  (S1 §2).
- A class keeps intrusive block lists in the states `Partial`,
  `Reserved full`, `Full`, and `Returned`. Every sweep drains the list of
  rolled-back runs (S1 §2).
- After a sweep, a `Full` or `Reserved full` block with a free slot moves to
  `Partial`, and an empty block to `Returned`. Only a `Returned` block is
  reset (S1 §2, S1 §5).
- A free-run index in block metadata replaces `FreeRuns`, `RunStarts`,
  `reserveRun`, `SpareRun`, and `SpareStart`, so a run insert cannot fail.
  A rolled-back large slot joins the returned-run list (S1 §2).

## Roots

- Each registration has its own auxiliary roots and pending exception
  payload (S1 §3).
- The collector uses root locations, not root types, and no conservative
  native-stack scan (S1 §3).
- One first cut, with sequentially consistent phase stores (S1 §3, S1 §5).
- Inserts and removals of shared roots are both shaded (S1 §3, S1 §5).
- Roots that a registration owns change only in the running state (S1 §3).
- Host callback results go into a private buffer. Before the callback
  runs, the executor reserves an operation root for each reference result.
  The runtime fills it after the return. An early fill goes only through
  `writeResultRoot`, which runs the escape check first. The root of an
  early fill is the result, and the runtime ignores that span slot (S1 §3,
  S2 §11).
- A host root that a callback releases stays in place, marked with the
  callback identity, until that callback exits. A release in a callback
  deeper than the owner of the result span is a contract violation. An
  outer callback result needs its own authority at publication (S1 §3).
- Untyped root slots are written in full. A value stack slot is accepted only
  with zero bytes above its 64-bit word and a word that the marker accepts.
  False retention while the slot lives is accepted (S1 §3).
- Stack writes go through one audited write path with no `emplace` on a
  slot, not a type map. `StackManager` exposes only whole-slot writes of a
  zero-filled `ValVariant`. A debug build tests each written slot for zero
  above its write width (S1 §3).
- Root reservations come before any root or output write, also in calls
  that return retained results (S1 §3).
- The interpreter's entry poll runs after the callee frame is pushed
  (S1 §3).
- The compiler tracks the Wasm type of each operand and spills only references,
  each into an 8-byte shadow slot. The marker checks each shadow slot by the
  candidate rule (S1 §3).
- New roots and pins come only from an existing authority, and a borrowed
  value is not one (S1 §3).
- The rule for resolved pointers holds, with the sweep after the mutators
  resume (S1 §3, S1 §5).

## Containers

- No visible managed heap edge bypasses registration. A container with
  only null, immediate, or numeric values can have
  `isRegistered() == false`. An import or adoption runs the first-use
  transaction before it returns (S1 §1, S1 §4).
- One shared predicate, with the creator's canonical type id, decides
  registration and scanning and filters every shade path (S1 §4).
- Registration records are embedded, and adoption happens in place (S1 §4).
- Adoption runs no escape check. Restore runs it without the shade (S1 §4).
- Table metadata is read in the running state (S1 §4).
- A table grow by zero is a size read. It takes no token and succeeds also
  after the shutdown (S1 §4).
- The edges include `InitValue` (S1 §4).
- The entry lock covers locked reads of element instances, data segments,
  and table buffers, also at instantiation. A thread holds at most one
  (S1 §4).
- The unregistration protocol holds, and every raw context has a
  caller-held owner (S1 §4). Step 1 of an unregistration takes the
  container out of every later cut (S1 §4 "Unregistration during
  marking").
- Containers with no module take only abstract heap types (S1 §4).
- `growTable` returns the old size (S1 §4).
- Aligned table storage moves by copy. Only `__atomic` builtins and
  intrinsics access plain words (S1 §4, S1 §5).

## Marking, sweeping, and locks

- The phase gate is the gray-list mutex, and the sweep uses a detached
  list (S1 §5).
- Termination also needs no tracer or claim in flight, for objects and
  nodes (S1 §5).
- One lock graph with short and long locks, and waits only in a
  `NativeScope` (S1 §11).
- The collector never takes a VM mutex, so a cycle can run under one. Only
  finalization never runs under a VM mutex (S1 §1, S1 §11).

## Async and stop

- Async lifetime uses worker counts, per-invocation stop state with its
  ABI, a producer wait registry, and one completion point (S1 §7).
- A launch takes admission first, with a token and the stop generation.
  The count drops at the worker's completion point. Each launch step has a
  rollback, which releases admission last (S1 §7).
- The launch state is a control block and a payload. A failed launch drops
  the payload, then its admission token, and returns a `Done` handle with
  the error. If the control block allocation fails, a C launch returns
  null, and the C++ `Async` holds the error inline (S1 §7).
- An inline-error `Async` is valid and ready at once, because no producer
  exists. Its waits return at once, `cancel` does nothing, and a move leaves
  the source empty. It stays ready also on a finalizer thread (S1 §7).
- The async worker drops its argument roots, its result-bag share, and the
  launch payload before it releases its pin or unit owner hold, and so
  before the producer count decrement. That decrement is its
  last access, so teardown finds no stale result roots (S1 §7).
- `VM::asyncExecute` in S1, and a one-shot run in both stages, resolve the
  target, pin, and reserve the result roots on the worker, so a failure
  there is a worker error. Every other launch does these steps at launch, so a
  failure is a launch error (S1 §7, S2 §3).
- The operation that publishes `Done`, also for an error handle, clears
  the producer pointer under the control block mutex. So teardown needs
  only the outstanding set (S1 §7).
- Teardown sets `Closing` and waits for the admission count in a
  `NativeScope`, outside every VM mutex. A launch that waited for its
  target lock rechecks the stop generation and `Closing`. If either is
  set, it returns a `Done` handle with the stop error (S1 §7).
- One admission gate covers launches and cleanup, so a launch from inside
  the VM's own invocation, or at a lock depth above zero, fails during
  cleanup (S1 §7).
- Cleanup waits for its workers outside the VM mutex, behind a
  `CleanupPending` flag. In S2 it waits for the VM's own admitted workers
  (S1 §7).
- `VM::cleanup()` and `WasmEdge_VMCleanup` stay `void`. A cleanup with this
  VM on the thread's invocation stack, or at a lock depth above zero,
  changes nothing, logs an error, and asserts in a debug build. The lock
  depth check comes before the gate and the cleanup mutex (S1 §7).
- `VM::unsafeCleanup` keeps its store and calls `StoreRef.reset()` only
  on a store that it owns. On a borrowed store, it unlinks only its own
  registrations by id, then registers fresh hosts (S1 §7, S2 §3).
- The handle owns async results, a cancel control block serves cancels, and
  one-shot runs use copied bytes (S1 §7).
- Teardown can wait forever on a blocked host function (S1 §7).
- A nested invocation has its own producer. A stop does not reach nested
  invocations of another producer and wakes only what it stopped (S1 §7).
- Handle waits run in a `NativeScope` (S1 §7).
- In S2 two kinds of worker take a VM mutex. A one-shot worker holds the
  mutex of its VM for the run. A component worker takes the shared lock of
  its `ComponentVM` to resolve its target (S1 §7).
- The `atomic.wait` producer registration stays outside the list mutex
  (S1 §7).
- `ComponentVM` is a producer of S1 §7 from S1 commit 3. Its async calls
  resolve on the worker under its shared lock in both stages, and a stop
  or a cancel reaches core code on a task thread through the stop state of
  the entry (S1 §7, S2 §12).
- A task thread takes the stop state of the entry that resumes it, at each
  resume. A parked task holds no share of an earlier entry's state (S2 §12).
- Each top-level `ComponentVM` call creates its own stop state, and its
  entry records it. This includes each named registration that
  instantiates, and the state lasts across its pressure rerun. A direct
  `ComponentExecutor` call gets an entry state of its core executor, which
  stops its core calls, also on a resumed task, but not its scheduler
  waits (S1 §7, S2 §7, S2 §12).
- A blocking scheduler poll runs in a `NativeScope` and waits at most one stop
  slice of 100 milliseconds when it has a handle or a deadline and its entry has
  a stop state that a caller recorded. A predicate-only wait sees only progress
  inside the scheduler. With nothing to poll, a stop wins over the deadlock
  report, and a deadlock gets no slice (S1 §11, S2 §12).
- A stop walk wakes an `atomic.wait` entry by generation only if the
  entry's installed stop state names the stopping producer (S1 §7).
- Each `atomic.wait` entry has a wait state under its waiter mutex:
  `Parked`, `Notified`, or `Left`. A guest notify counts an entry only when
  it moves it from `Parked` to `Notified` with no stop installed. A stop or
  a timeout moves it to `Left` before the unlink. So each counted notify
  returns `ok` to its waiter, and no count goes to a waiter that left or
  was already notified (S1 §7).
- The winner of a notify and a stop, or of a notify and a timeout, is the
  transition out of `Parked` under the waiter mutex. A stop published after the
  notify read it, or a passed deadline that the waiter did not act on, loses to
  the notify (S1 §7).

## Compiled code and faults

- Compiled code has one admission rule, and table-entry loads are coherent
  (S1 §6).
- The deletion barrier is a coherent exchange whose old value is shaded
  with no safepoint between. "Before publication" names only the escape
  check (S1 §5, S1 §6).
- Every boundary states its proven alignment, 8 bytes for a reference word, and
  a coherent access never claims more. Reference spills use an `i64` alloca
  aligned to 8 (S1 §4, S1 §6).
- The slot access rule is shared ABI. Every access to a reference slot is a
  lock-free 64-bit atomic, through the `__atomic` builtins or the MSVC
  intrinsics in C++ and `atomicrmw xchg i64` or `load atomic i64` in compiled
  code. A `static_assert` checks the lock-free property. No target table,
  striped path, or slot lock exists (S1 §5).
- Compiled reference stores call `kCoherentRefStore`, and compiled reference
  loads stay inline as `load atomic i64` (S1 §6).
- Every new or changed intrinsic passes scalar wire words, as `faa6d5038` does:
  `uint64_t` for a reference, `uint64_t` for a type, `uint32_t` for a flag, and
  `uint64_t` for a table element offset, so `kCoherentRefStore` keeps the `i64`
  index of `table.set`. More than one output goes through caller buffers (S1
  §6).
- Compiled code reloads named per-registration fields (S1 §6).
- Each stage bumps the AOT version once and keeps the heap mode flags. S1
  and S2 add no inline decode of heap offsets (S1 §6).
- `Loader::loadExecutable` runs every fallible admission check before it
  installs any symbol, so a failed admission leaves the AST unchanged
  (S1 §6).
- The host copy publishes one dispatch record for intrinsics, per-thread
  state, and fault handlers. Every fault target has a checkpoint (S1 §6).
- Hook captures can be destroyed on any thread, as documented. A capture
  destructor runs in the host call's `NativeScope` with the rules of a
  hook body (S1 §6).
- The hook handler stores each hook in a `shared_ptr`. Snapshots copy the
  pointer, and setters release the old one after the lock, so no capture
  code runs under the hook mutex. Each call still copies the callable
  outside the lock and runs that copy (S1 §6).
- A hook copy lives only while its hook runs, and no frame of an aborted
  component stack runs a post-host hook. A stack-wide `Aborting` flag on
  the root `Thread` marks the stack until the resumer regains it. So a
  teardown runs no hook body and releases no hook capture (S1 §6, S2 §12).
- One signal handler serves a host copy and its attached copies, and each
  independent copy installs its own. A handler is installed once and never
  removed, and the default returns only at process end. It forwards to the
  previous action and jumps only for a guest fault (S1 §6, S1 §10).
- A guest fault needs a kernel fault `si_code` from a fixed list and a PC in
  a guest code range. A software signal goes to the prior disposition
  (S1 §6).
- The handler writes a fixed trap code for each accepted signal and code,
  stack exhaustion first, and recovery returns it (S1 §6).
- The runtime owns the fault signal disposition from its first install,
  and a later embedder handler must chain. Each install attempt of a
  signal writes the saved previous action again, and a successful install
  fixes it. If the install returns a different one, the runtime logs an
  error, keeps its record and its handler, and
  admits compiled code. Concurrent
  disposition changes and concurrent install attempts of independent
  copies, retries included, are forbidden (S1 §6, S1 §10).
- If the install of one fault signal fails, the compiled entry fails, the
  installed signals stay, and the next entry retries the rest (S1 §6).
- On Windows the vectored handler classifies by the exception code and the
  guest PC, so the PC test rejects a `RaiseException` (S1 §6).
- Each native transition saves the fault eligibility and fault target of
  its copy, clears its active flag, and restores the saved values on
  return. Trap recovery restores the values of the matching entry. So
  nested callbacks and nested runtime calls keep a correct flag, and a
  suspended outer copy never claims a fault (S1 §6, S1 §10).
- The fault classifier uses the interrupted program counter, never
  `si_addr`, and a table of code ranges that the handler reads with no lock.
  A retired record is reused. The lookup cost scales with the peak number
  of live ranges of each copy on the forward path. Link-time
  symbols bound the runtime access functions (S1 §6).
- The `Executable` registers and retires the ranges of eager compiled
  code, and no instance does. A refused `Executable` retires its ranges
  before the loader returns (S1 §6).
- The signal handler walks no machine frames. Like a trap in normal code,
  it copies the checked shadow chain into a preallocated per-thread buffer
  before its jump. On stack exhaustion it captures the PC only. Formatting
  reads only that buffer and symbolizes only protected modules of live
  frames (S1 §6).
- S1 records name no module. In S2 a record holds the callee node index.
  Formatting symbolizes it only when it equals the index of a live
  executor frame module, so no generation is needed (S1 §6, S2 §9).
- The shadow copy needs no address order between records. Mixed and nested
  calls do not order their records by address. Before any read, the copy
  checks the whole record header. It must lie in the native stack range of
  the thread or in one entry of a per-thread record-allocation array. A failed
  check falls back to the PC-only capture. Entries leave in LIFO order, and a
  fault checkpoint restores their count (S1 §6).
- The first compiled entry of a thread registers it. The thread records its
  stack and guard ranges. If it has no alternate stack, it installs a
  runtime one. The handlers use `SA_ONSTACK`. A failed install fails that entry.
  The TLS destructor frees the stack. An interpreted call never registers,
  and a failed install or a small alternate stack never refuses it (S1 §6).
- If an embedder alternate stack is below the minimum, each compiled entry
  on that thread fails, with no limited handler. A later change of the
  alternate stack is an embedder precondition violation (S1 §6).
- On POSIX, a fault in the guard range or a stack pointer near the limit
  selects the PC-only capture. The jump uses `_setjmp`, which saves
  no mask. The handler restores the mask of the interrupted code, so later
  faults on the thread recover too (S1 §6).
- On Windows, `_resetstkoflw` runs after the jump, on the normal stack. If
  it fails, each later compiled entry on that thread fails with an error.
  A compiled entry still calls `SetThreadStackGuarantee`, and a failed call
  fails that entry (S1 §6).
- Compiled code has no stack probes. A stack overflow outside a guest code
  range, such as in a runtime helper or a host callback, forwards and can
  end the process, as documented (S1 §6).
- The signal handler reads its per-thread state through one TLS accessor
  that never allocates. It uses initial-exec TLS on ELF and
  `pthread_getspecific` on Mach-O. On PE it uses a constant-initialized
  `thread_local` pointer. A thread that never registered reads null and
  forwards (S1 §6).
- Every atomic that the signal handler reads, the 64-bit sequence of a code
  range record included, has a lock-free and alignment `static_assert`
  (S1 §6).

## C APIs

- C API setters work from any thread (S1 §8).
- `WasmEdge_StoreFindModule` stays a borrowed lookup with no retained form.
  The caller holds an authority for the module or synchronizes with its
  unregister and owner release (S2 §10).
- Release by value works per producer and compares the whole word (S1 §8).
- The single release returns `bool`, `true` if it matched a root. The array
  form returns the number of roots that it consumed. The release of all roots
  returns `void`. A no-match is no error, so no new `ErrCode` exists (S1 §8).
- Plain getters return the null of the nullable type (S1 §8).
- `WasmEdge_AsyncGetRetained` is added (S1 §8).
- Each entry point has a public contract (S1 §8).
- `TableInstance::readLock()` serves spans outside the running state
  (S1 §8).
- `GlobalInstance::getValue()` returns by value. The non-const
  `GlobalInstance::getValue()` and a writable `TableInstance::getDataPtr()`
  become internal (S1 §8).
- Retention depends on the slot kind, and funcrefs can be borrowed (S1 §8,
  S2 §10).
- A read under the table read guard gives borrowed bits. They allow only a null
  test, a compare of the word, and an i31 decode. A type check, a keep, a store,
  or a pass needs the `*Retained` getter. It never nests the guard and the
  registry mutex (S1 §3, S1 §8, S1 §11).
- Provenance holds in both directions. `WasmEdge_ValueGetExternRef` and
  every other raw-pointer accessor return null for a box with the Wasm C
  API tag. A Wasm C API conversion of a default-tag box gives null (S1 §8,
  S2 §11).

## Snapshot and dumps

- A coredump runs with quiesced writers and no concurrent release. For a VM
  call, the VM mutex and the import pins exclude every managed release. Only
  tables and globals keep intact references (S1 §9).
- Restore runs in four phases. Preflight refuses a shrink of a shared
  memory. It merges consistent aliases and refuses conflicting ones with
  `Mismatch` (S1 §9).
- Restore keeps `Expect<void>` and adds `RestorePartial` for a failed memory
  shrink, which logs the memory indexes and does not stop the others. Zero fills
  end at the dump size and run in the commit step, so a committed restore wrote
  every byte below the dump size (S1 §9). The result of a refused or partial
  restore depends only on the state fields, the commit flag that preflight
  allocates, and whether a step 2 grow failed on allocation (S1 §9 "Restore
  failures"). A grow failure with a complete undo
  returns `CoredumpAllocationFailed`, and residual growth returns
  `RestorePartial` (S1 §9). An allocation failure in preflight frees the
  partial plan and returns `CoredumpAllocationFailed` with no change
  (S1 §9).
- Snapshot finds a function by its whole word. It keeps `kRefMissing` for
  unnamed and stale references, and restore refuses them in preflight (S1 §9).
- Automatic dumps capture in a stopping window that parks every running
  mutator, and write after it. They replace shared memories with a marked
  entry, so indices do not shift, and restore refuses them in preflight
  with `Unsupported`. The `wasmedge.memories` custom section marks them.
  An older reader ignores it and still refuses them by the shared flag
  (S1 §9).
- The capture converts every runtime reference to durable data in the
  window, so the serializer uses only the owned buffer (S1 §9).
- A dump or a snapshot build allocates nothing while it holds the token or
  the reader window, because other mutators stay parked there.
  A first window counts, the caller reserves outside every window, and a
  second window counts again and copies into the reservation. A count
  above the reservation retries a bounded number of times (S1 §9, S1 §11).
- A reservation that fails to allocate frees its partial storage and
  writes no file. The automatic dump keeps the trap error as the result.
  An explicit snapshot returns `CoredumpAllocationFailed` (S1 §9).
- An explicit snapshot copies into its reservation in its reader window.
  After the window it builds the owned module, serializes it, and writes
  it, as late work (S1 §9).
- With automatic coredumps on, a native grow or shrink of a guest memory
  joins the native-writer contract. A resize can move or unmap the buffer,
  so a violation can crash the dump. A guest `memory.grow` stays parked
  (S1 §9). Numeric and `v128` globals join the same contract, and only
  reference slots stay best effort (S1 §9 "Automatic trap dumps").
- The native-writer scope is each invocation of a module that has the item
  in its index space, on a thread other than the writer. It ends when that
  invocation returns, its dump included.
  Native code on the trapping thread never overlaps its own capture. Both CLI
  coredump options link to the contract (S1 §9).

## Runtime copies and plugins

- Runtime copies have one attach contract (S1 §10).
- The attach checks the size, the version, and the fingerprint with no
  lock, then pins its library, then takes the init mutex. Under the mutex
  it compares the digests and the allocation domain. So a failed
  allocation-domain check leaves the pin (S1 §10). It reads the size
  before the version and the fingerprint (S1 §10 "The attach contract and
  state").
- The layout digest covers every synchronizing class, the fields of
  `HeapHeader`, `Block`, and `Part`, the core and component instance types that
  a plugin factory returns, and a shared ABI version. S2 raises that version for
  its component protocols (S1 §10).
- In S2 a second digest covers the Wasm C API block, record, and wrapper
  layouts, and each attach compares it (S1 §10). A handle that goes to an
  independent copy is a precondition violation, which a debug build asserts (S2
  §11).
- Plugin descriptors gain probe and attach fields at the end. A C++
  descriptor also carries the fingerprint and the allocation-domain
  function. The loader reads `APIVersion` first (S1 §10).
- A C++ descriptor also gains an allocation-domain function, compiled into
  the plugin. The loader compares its addresses with the host before any
  factory call, also on the equal-probe path (S1 §10).
- With the MSVC runtime, each image links its own `operator new`, so the
  allocation-domain check compares only the CRT allocation functions there.
  This holds on the condition that the MSVC CI job proves: the `operator new`
  addresses of a plugin and of `wasmedge.dll` differ, and the CRT allocation
  functions are equal (S1 §10, S1 §13).
- With the MSVC runtime, a replacement `operator new` in one image is not
  detected and not supported, also on the equal-probe path. An object that
  crosses images carries no deleter of its image (S1 §10).
- The attach has a state, and every registration path runs identity checks
  (S1 §10).
- Copies share the per-thread record. In S2 it also holds the current component
  entry, and attached copies share the teardown table of the heap part (S1 §10,
  S2 §12).
- The loader never unloads a library, and the library pin holds (S1 §10).
- A refused library stays mapped until exit. Repeated scans that refuse a
  new image each time are not supported. The embedder bounds the number of
  distinct images that it loads (S1 §10).
- No registry mutex is held across descriptor code (S1 §10).
- The embedder owns the code lifetime. Shared state is never destroyed
  (S1 §10).
- Each copy has a static shared block with an infallible type table
  (S1 §10).
- The two legacy C++ attach calls are removed. A host function hands out
  the attach envelope (S1 §10).
- Containers have no `final`. The C++ ABI breaks, with a rebuild note but
  no soname change (S1 §10, S2 §4).
- A plugin file has one in-flight load, with no self-wait. The key is the
  path and, on Linux, a mapped-image identity, best effort elsewhere. Every
  waiter gets its result. Only persistent refusals are cached (S1 §10). A
  thread at a nonzero lock depth, or a `Finalizing` thread, never waits for
  the load of another thread (S1 §10).
- On POSIX, a normal process exit can wait without a bound for host code or
  for an exclusive operation. This is accepted (S1 §10).
- Shutdown is process-level. After it, every collector wait in a closed
  list returns at once, except the step 5 waits and the abort waits
  (S1 §10).
- After `ShutDown`, every new exclusive operation refuses under the
  controller mutex, so no thread takes the token again. A `table.grow`
  fails as a grow failure. A restore and a snapshot fail before any change
  with `RuntimeInitFailed`. A trap skips its dump with a log line (S1 §4,
  S1 §9, S1 §10).
- If a restore is already running when shutdown starts, its later
  exclusive steps refuse. It stops with no undo and returns
  `RuntimeInitFailed` before any size change or content write, otherwise
  `RestorePartial`. Each grown table and memory stays valid (S1 §9, S1 §10).
- Shutdown interrupts only collector acknowledgment waits and wakes only
  mutators that a cycle parked. A grow, restore, or dump that took the
  token earlier keeps its parks until it ends. Shutdown waits for the
  token release, not for the later steps of the operation (S1 §10).
- An enqueue after `QueueClosed` still links the entry, because
  `QueueClosed` affects only claims. The entry stays at exit as a bounded
  leak, and a waiter for it returns the deferred status (S1 §10, S2 §6).
- Shutdown sets `ShutDown` under the worker-start mutex, which an attempt
  holds from `Starting` to `Running` or `Failed`. So shutdown waits for a
  pending attempt and joins only published workers. A later attempt
  returns the shutdown error (S1 §1, S1 §10).
- The commit point of a cycle is the moment its sweeper sees `ShutDown`
  clear under the phase gate. Before that, its coordinator aborts and
  restores its state. After it, shutdown waits for an active-coordinator
  count of zero. Deletes at once still run (S1 §10).
- Coordinator admission refuses after `ShutDown`, or takes a free token
  and raises the active-coordinator count in one section of the controller
  mutex. It waits for a busy token in a `NativeScope`. So every
  coordinator that holds the token is counted (S1 §1, S1 §10).
- Claimed work never needs the exclusive token. Only a request that needs
  a later cycle waits for the token or for `CompletedSeq`, and it returns
  the shutdown outcome at `ShutDown`. Shutdown waits until the all-claims
  count of its controller equals the claim depth of its own thread in that
  controller. So a blocked finalizer blocks exit, and `std::exit` from a
  claimed finalizer does not wait for itself (S1 §10, S2 §3, S2 §5).
- A thread keeps one claim depth for each controller, so the guard of an
  independent copy waits only for its own claims. A finalizer that waits
  for an exit handler or an exiting thread deadlocks the exit, as
  documented. An exit at a lock depth above zero is such a case, and
  shutdown warns of it (S1 §10).
- The shutdown guard and the process id are installed with the controller
  and the heap part. In a child after `fork()`, the guard does nothing. The
  child can only call async-signal-safe functions until `exec`, and the
  codesign child calls `_exit` (S1 §1, S1 §10).
- On Windows, the guard of a DLL does nothing at process termination, as in a
  child after `fork()`, because `ExitProcess` ends the other threads first. So
  a Windows exit abandons a cycle, a claim, and an exclusive operation.
  Except for the executable copy test below, the exit tests of a wait or a
  wake run on POSIX only (S1 §10, S1 §13).
- A copy pins its image before it arms its guard, so the guard of a DLL
  runs only at process termination. A guard of an executable copy runs
  first, from `exit`, and waits as on POSIX. One exit test of an executable
  copy runs on Windows (S1 §10, S1 §13).

## Module nodes and escape

- Functions stay owned by their module (Overview §2, S2 §1, S2 §4).
- Node ids carry generations. Headers and frames hold the index, and
  exceptions the full id (S2 §1, S2 §4).
- The lifetime word is 64 bits with a module epoch, and nodes are freed
  (S2 §1, S2 §4).
- A reserved chunk directory uses release publication, and a held node
  keeps its group record (S2 §1).
- Only a `Done` and unheld node is freed. A destruction holds its
  node, a freed entry raises its generation at once, and a `Retiring`
  header loses its index (S2 §1, S2 §5). A claimant holds its node or
  group until it removes its queue links (S2 §3).
- The batch of a core module counts each function import from an official
  plugin module name, because the module can need a stand-in host function
  for it (S2 §7).
- Function-slot reservation comes first, and a failed instantiation gets an
  owner release (S2 §1).
- A core module owns its code, as an invariant (S2 §1).
- The escape rules hold: the classifier by slot, the safe skips, the
  transfer check, and the `Published` flag (S2 §2).
- An exception's tag is not checked at construction. Its payload is, so a
  slot payload names only escaped modules, and no check walks it (S2 §2).
- During a call, the embedder rule, import pins, or `Escaped` keep the callee
  and each third module until the receiver's transfer check (S2 §2).
- Adoption of a function, a table, or a global happens before any use on
  another thread, a store included (S1 §4, S2 §2).
- The embedder rule holds (S2 §2).
- The delete of a standalone function leaves a tombstone if its reference was
  published, and frees the slot at once if not. No call of it can run at the
  delete (S2 §2).
- A tail call into a host function makes the `CallingFrame` module escape
  (S2 §4).
- The cohort is frozen, and the root set, edge barrier, and module epoch
  hold (S2 §3, S2 §4).
- Freeing is deferred through `Retiring`, and eligibility comes from the state
  word. The slots in `Retiring` have their own list with links in both
  directions, so a late destructor takes its slot out of the middle.
  `~ModuleInstance` unlinks before the host finalizer (S2 §4).
- Host and `unique_ptr` modules are roots, with an order rule (S2 §10).
- A marker that finds `Generation` 0 in a function slot reads `State`. Only for
  `Deferred` or `Tombstone` does it compare the high half of the word with
  `Length`. So a stale funcref never leads to the module of a later function (S2
  §4, S2 §12).
- A plain delete turns its function slots into tombstones that trap. Only
  a module collection frees a tombstone (Overview §2). A non-empty pending
  list or a tombstone count above zero makes a cut a module collection.
  Its empty cohort then has a zero-sized reservation that cannot fail
  (S2 §4, S2 §5, S2 §10).
- A tombstone has its own header state and mark bit. The plain delete runs
  the body destructor once, after the gate. A module collection frees an
  unmarked tombstone born before its cut, with no destructor (S2 §4,
  S2 §10).
- Both tombstone predicates compare the low 32 bits of the birth with the
  low 32 bits of `CycleSeq`, through one helper. After a rollover, a match
  only defers a tombstone by one cut, and the sweep marks it `Unconsidered`
  again (S2 §4).
- A tombstone keeps its dynamic type in the `TypeId` of its slot header for
  `Matcher` and type tests. Every use of its body traps or gives null. A
  generation cannot replace the tombstone, because it does not give the type of
  a deleted function (S2 §10).
- (S2) Type tests read `TypeId` through a rooted lookup with no gate and no test
  of `Generation` or `Tombstone`. Uses of the body still require the
  `Generation` of the word (S1 §2, S2 §10). An S1 type test looks up the
  function first, with the generation check, so a stale funcref matches no type
  (S1 §2).
- Every function slot gets its canonical type id before publication. If the
  type cannot register, a factory for standalone host functions fails.
  Adoption keeps the id and fails on a mismatch (S1 §2, S2 §10).
- The tombstone sweep runs after the all-object list mutex drops. It
  detaches the gate-owned tombstone list and walks it with no gate. It
  checks entries in batches under the gate, frees each batch after it
  drops the gate, and splices the kept entries back (S1 §5, S2 §4).
- A function that an early active segment places in an imported table can
  run on another thread before instantiation ends. It sees only state
  written before that segment store. A failed instantiation does not wait
  for the call, whose frame keeps the module (S1 §4, S2 §1).
- An early call that reads or writes a non-shared memory still in data
  application is outside the contract. Wasm gives a non-shared memory no
  concurrent-access contract (S1 §4, S2 §1).
- Until the instantiation returns, no other thread can grow a shared
  memory in data application or access a byte that an active segment
  writes. A later user needs a happens-before edge from the return, on
  success or on an error. A table publication gives no such edge (S1 §4).
- A plain delete requires that no thread is in a call to the module or
  between its resolution and entry. The tombstone trap covers only later
  resolutions (S2 §10).

## Release and admission

- The release lock, pin admission, and the one-swap pin release hold
  (S2 §3).
- Store links use ids and handles. Named calls and queries follow one rule.
  Named deletion is exact, uses the VM's own registration id, and returns
  `WrongVMWorkflow` without a VM record (S2 §3).
- Every import route adds the pin and the edge in one critical section. It
  reserves edge room before the lookup, with one pin per distinct provider
  (S2 §3).
- The caller of a raw `registerModule` follows a caller rule (S2 §3).
- Exports freeze inside `registerModule()` at the first successful store
  link, which breaks a host module filled after registration (S2 §3).
- A unit node is never retired. The root's teardown sets `Dead` and `Done`
  after the last part (S2 §3, S2 §12).
- The store teardown holds both locks across its detach, with a
  preallocated name entry (S2 §3).
- The deferred-delete list and the lock order hold (S2 §3).
- The deletion states are `Deleting`, either `DeletingQueued` (thread-owned
  or global) or `DeletingRunning`, then `Done` (S2 §3, S2 §7).
- Only the owning thread runs a thread-owned delete, and pressure does not
  wait for it (S2 §3, S2 §7).
- A drain runs at every embedder-call boundary, and one gate covers every
  destruction that runs host code (S2 §3, S2 §6).
- Workers never delete at once. A last async pin leaves the module pending.
  The one exception is the release of a unit-owner hold. It is the launch
  hold that a core `asyncInvoke` took on a unit function, or the call hold
  of a `ComponentVM::asyncExecute` worker. Its last release claims and runs
  the delete of the unit on the worker, before its completion point
  (S2 §12).
  Any other delete that a worker starts goes to the global queue as a
  single-node entry (S2 §3, S2 §6).
- A queued thread-owned delete owns its module and host data. The embedder
  keeps other state that a host destructor reads alive until the outermost
  runtime call ends, as the `~VM` and `WasmEdge_VMDelete` documentation
  states (S2 §3).

## Retirement and requests

- Retirement and the end step run in one order under the release lock. The
  record states what every finalization callback can read (S2 §5).
- Every cut takes the cycle sequence number under the release lock (S2 §5).
  It publishes it in the high 56 bits of the 64-bit phase word, with the
  phase and kind, in one store. A cut at the 56-bit limit aborts with no
  log, because it holds collector locks (S1 §3, S2 §5).
- Groups stay on a private list until the end step. Every record after the
  first free is reserved before the cut or at the request. The group record
  is sized by the pending count plus a margin, before the cycle takes the
  exclusive token. So no allocation runs under the token or a collector
  lock. The reservation can run under a VM mutex of its caller (S2 §5).
- A replaced global `operator new` or `operator delete` must call no WasmEdge
  API on any thread. It also must not wait for a thread that is in a
  WasmEdge call. The runtime does not detect a violation (S1 §11).
- A failed cut reservation completes only in step 4.2 of the end step of
  the same cycle, as an object collection. Each module request with a
  lower stored sequence gets a `System` sample. The cut takes no cohort
  and leaves `UnconsideredPending` unchanged (S2 §5, S2 §7).
- A pending count above the capacity at the cut is a resize abort. The cut
  takes no cohort and writes no sample. A module request waits for a later
  cut, up to a bound, and then reports the failure (S2 §5).
- In step 3 of the end step, a reached cohort member with no owner, no
  pin, and `Escaped` clear moves to `DeletingQueued` as a `Staged` global
  single-node entry with the cycle's `CycleSeq`. Step 4.1 makes it
  `Ready`. Every other reached member goes back to `Pending` (S2 §3,
  S2 §5).
- While the module gate is closed (S2 commits 6 and 7), every object
  collection qualifies for module requests, also with pending nodes or
  tombstones (S2 §5, S2 §13).
- Requests are intrusive records, each with its own flag. The release lock
  owns their samples and flags (S2 §5).
- Step 4.2 of the end step calls `notify_all` on the request condition
  variable for every request transition: completion, a failed reservation,
  a resize abort, and `CompletedSeq`. A waiter also wakes when its
  resize-abort count changes, then drives the next cut itself (S2 §5).
- A background resize abort sets the pending trigger again, up to the same
  bound of consecutive aborts. Then the work waits for the next threshold
  crossing (S2 §5).
- A request sample also enumerates the cohort of the running cycle, and a
  cohort member stays a target. If the member goes back to `Pending`, the
  request waits for the next qualifying cut. Otherwise it waits for the
  group of the member (S2 §6).
- The end step writes `Staged` and `CycleSeq` under the release lock before
  it publishes the node state, as initialization. After publication only
  the queue mutex writes the stage. A read under the release lock is only a
  hint (S2 §3, S2 §5).
- Completion is published in sequence order before the token release,
  under the queue mutex and then the release lock, never nested (S2 §5).
- A cycle whose cut found no pending node and a tombstone count of zero
  also answers a module request (S2 §5, S2 §6).
- The sample of both cycle kinds records the group of each `Condemned`
  target, also a group of an earlier cycle. So a public collect call that
  runs an object collection still drains that group (S2 §5, S2 §6).
- Detached containers of a condemned group skip unregistration at their
  late destruction (S2 §5).
- The end step has a `Completing` phase from its parity flip until it
  stores `Idle`. A new cut waits for `Idle`. Pressure waits until the phase
  word shows the active module cycle complete, and then it reads the
  installed function-slot counts. A request counts a `Condemned`
  node of a `Staged` group as in progress and waits for `CompletedSeq`. A
  fast release of the node does nothing (S2 §5, S2 §7).

## Finalization

- Reclamation is caller-driven, and no background thread runs finalizers. An
  embedder that uses only async calls makes the public collect call from time
  to time (S2 §7).
- Groups have states, waiters take holds, and target sets are fixed at the
  request (S2 §6).
- The `Finalizing` state allows no nested claims (S2 §6).
- Each exit of an exit segment runs through the gate as `Finalizing`. So a
  host callback of the segment never claims or waits for the outer claim
  (S2 §3).
- A target set is fixed by node identity. A cascaded release of a sampled
  target keeps it in the set, reported from the sample, and the boundary
  drain runs it (S2 §6).
- A synchronous wait does not wait for a delete queued on another thread,
  and reports the deferred status (S2 §6).
- A synchronous caller can wait with entries that its own claims spliced
  back on its list. No thread waits for an entry on another thread's list
  (S2 §6).
- The bound on host callbacks of the public call covers steps 1 to 5. The
  drain of step 0 and the boundary drain at its exit have no bound (S2 §3,
  S2 §6).
- The public collect call always runs a cycle. Only `~VM` skips it, when
  its target set holds no `Pending` node (S2 §6).
- Every call commits its results, drains only at an embedder-call boundary,
  and copies results to the caller after the drain (S2 §6).
- A producer with an active call is never destroyed (S2 §6).
- A closing VM refuses only error-capable entries on its own drain (S2 §6).
- The public collect call drains each group of a sampled target that is
  `Ready` or later. It also waits for node-less entries at or below a
  local sequence cutoff, taken before it links its request. It handles a
  global single-node entry only as a node target. `~VM` and
  pressure do not wait for those entries (S2 §6).
- A waiter on a global single-node target waits for `CompletedSeq` while
  the entry is `Staged`. Then it claims the entry. If another thread
  claimed it, the waiter waits for `Done`. A `~VM` that skips global work
  uses the same rule (S2 §3, S2 §6).
- The queue mutex owns queue membership, the stage after publication,
  `Claimed`, and the running count. The release lock owns `DeletingRunning`
  and `Done`. A waiter reads `Done` under the release lock first. The
  queue-owned fields select only its action for work that is not `Done`.
  A claimant lowers the atomic all-claims count last, and no
  claim raises it after `QueueClosed`. The running count serves pressure
  only (S2 §3).
- A claim or a thread-owned node run releases every share of its work and
  runs only its own exit segment before it sets `Done` (S2 §3 end step 1a). So
  completion means that every destructor and share drop
  of the claim returned. A share of another owner and a slot freed on
  another thread stay outside it (S2 §3).
- A public collect waits for non-group drain completion on the queue
  mutex. Shutdown notifies that wait after it sets `QueueClosed`, and the
  call then returns the deferred status (S1 §10, S2 §6).
- Every release step of `~VM` is allocation-free, because its ownership
  records are preallocated. Only its wait sample allocates, outside the
  release lock. If that allocation fails, `~VM` still releases and returns
  as on the deferred path (S2 §6). The public collect call sizes its sample
  the same way. If that fails, it returns the allocation error with no
  request and no hold (S2 §6).
- A thread that runs finalizers is marked. From a finalizer, cleanup and
  `WasmEdge_VMDelete` log an error, assert in debug, and do nothing. A
  forbidden `~VM` or `~Executor` logs an error and aborts. Async waits
  return at once. Invocations are allowed (S1 §7, S2 §6).
- A finalizer can use only its module's memory data and host data. Other
  calls return a stable result while the node is `Condemned`, queued, or
  in destruction (S2 §5, S2 §6).

## Pressure

- Triggers are batched, with no timer thread (S2 §7).
- The pressure decision reads running work, the global queue, and claims in
  flight under the queue mutex, in which a claim raises the running count.
  The `Claimed` bit uses release stores and acquire loads (S2 §6, S2 §7).
  A `Counted` bit charges global work only at claim and a thread-owned
  node only at its destructor start (S2 §7).
- `RefHeapFull` from the function-slot pressure loop means only that a
  final retry of the requested batch failed, and the caller can retry. One
  free slot does not make a batch fit. The loop stops at exhaustion, at the
  round cap while progress continued, or at shutdown, and logs the reason
  at debug level. The round cap counts each round that starts, however it
  ends (S2 §7).
- When the destructor of a node-less release or a plain delete returns, its
  slots become `Unconsidered` tombstones in batches of the sweep batch
  size. So a publisher waits on the phase gate for at most one batch. Then
  they leave the running count, and then the progress generation rises. A
  module sweep clears
  `Unconsidered` on each eligible tombstone that it checks, and lowers the
  count only on a set-to-clear transition (S2 §4). Pressure treats
  an unconsidered tombstone as a reason to run another collection, never
  as storage to wait for. Freeing a tombstone lowers the count and raises
  the generation (S2 §4, S2 §7, S2 §10).
- Exhaustion reads the running count, the unconsidered count,
  `UnconsideredPending`, and the generation in that order. Its queue mutex
  section also needs the phase `Idle` or an object collection, and an unchanged
  module epoch. So only an active module collection starts another round.
  Exhaustion is exactly these checks (S2 §7).
- After those reads, the loop retries the requested batch once more. The
  failed final retry, not the queue mutex section, is the linearization
  point. Each condition held only at its own observation (S2 §7).
- Pressure waits on the progress mutex until the phase word shows the
  active module cycle complete, or `ShutDown`. So it cannot miss a cycle
  that ends and is followed at once by another cut (S1 §11, S2 §7).
- A counted slot that becomes `Deferred` carries a `CountedDeferred` bit
  and leaves the count of its work item. The thread that frees it consumes
  the bit before the free, then lowers the running count. So a claim can
  end before the slot is free (S2 §4, S2 §7).
- Before a wait for counted work, step 5 checks claimable global work, then
  the unconsidered-tombstone count and `UnconsideredPending`. Either one
  starts the next round with no wait. A ready entry wins over running work,
  and a new tombstone forces a cut first (S2 §7).
- Pressure waits for an object collection only when the cut of step 3 needs
  the token of a cycle whose snapshot came first. Steps 2, 5, and 6 never
  wait for one (S2 §6, S2 §7).
- Pressure never waits for function slots that another thread reserved.
  The owner can run a start function for an unbounded time, and a
  reentrant allocation must not wait for its own batch. The report gives
  those slots apart, and their return is a progress event (S1 §1, S2 §7).
- `UnconsideredPending` counts pending-list nodes with an `Unseen`
  flag. The cohort snapshot clears the flags, and a last-pin delete before a
  cut lowers the count (S2 §3, S2 §7).
- The last async pin release of a worker sets a clear `Unseen` flag of its
  pending-list node and raises `UnconsideredPending`. So the trigger starts
  the collection that condemns the node, also after an earlier cut reached it
  (S2 §3, S2 §7).
- On a cohort member, that release sets the flag only. The end step raises
  `UnconsideredPending` when it puts the member back on the pending list. So
  the trigger holds in both orders of the release and the cut (S2 §3,
  S2 §7).
- A named call such as `WasmEdge_VMExecuteRegistered` releases its async
  pin by the same worker rules. So it never deletes its module at once
  (S2 §3).
- A root release such as `releaseRef` is no progress event. Pressure can
  return before a collection sees it, and the caller retries. An owner
  release raises `UnconsideredPending`. Each raise is a progress event, so it
  also ends a wait for counted work and starts another round (S2 §7).
- A pressure round claims only queue entries at or below its starting enqueue
  sequence, and only work with a function slot. It retries the reservation after
  each claimed item with a function slot, also when its slots became
  `Deferred` or tombstones. After a step-2 wait it reads a
  new cutoff (S2 §7).
- For function slots, `Impossible` means the request exceeds usable total
  capacity. `Capacity` means it exceeds free capacity minus reservations.
  Returned batch reservations are a progress event (S1 §1, S2 §7).
- The memory threshold is in bytes, over pending modules only (S2 §7).
- The progress loop waits only for work with function slots and cannot
  lose a wake. Only events that can free or queue function slots raise the
  progress generation (S2 §7).
- Node-less queue work is best effort. The background trigger runs only
  for an unconsidered release or tombstone, or after a module collection
  that reclaimed work (S2 §7). Pressure always runs one qualifying collection
  after a capacity failure (S2 §6, S2 §7).
- The recovery of the instantiation retry is one pass that does not wait for
  other threads. It claims and finalizes the claimable work at or below a
  cutoff, runs one module collection, finalizes the groups that it condemned,
  and returns. Only the cut can wait, for a cycle that holds the token (S2 §7).
- The retry flow reruns only the instantiation, at most once. A one-shot
  async worker does not recover. A named registration recovers too. It keeps
  its validated AST, its executable, and its ownership record, and checks
  the name again. A core conflict returns `ModuleNameConflict`, and a
  component conflict returns `ComponentRegistrationConflict` (S2 §7).
- The VM allocates the ownership record of a named registration before it
  instantiates, so a failed record runs no start function (S2 §3).

## Exceptions

- Exceptions move under the collector (Overview §2, S2 §8), after nodes in
  the commit order (S2 §13).
- Exceptions store a reference map of their payload at creation (S1 §5).
- The unwind record has clear points, and the trap wins (S2 §8).
- `throw_ref` checks the node id of the exception's tag first and traps on
  a stale or `Dead` node. A plain delete requires that no throw, catch, or
  unwind holds a tag of the module, and that no thread is between a
  successful tag check and the fill of its record (S2 §8, S2 §10).
- The compiled catch uses a separate reference buffer (S2 §8). A failed
  allocation in it keeps `RefHeapFull` apart from `AllocationFailed`, as
  in the interpreter (S2 §8).
- The result buffer of `catch_all_ref` has one slot, the exnref, because
  the exception holds the payload and the unwind record protects it (S2 §8).

## Lazy JIT

- The callee field, entry frames, and the transfer intrinsic hold (S2 §9).
- Every return call follows the same rules, and nothing runs after it, so LLVM
  can still honor a `tail` hint. A kept list roots each module whose native
  frame can stay under a declined hint (S2 §9).
- No safepoint lies between resolution and entry (S2 §9).
- At a lazy miss and a fallback call site, every argument is in shadow
  argument slots or on the value stack before the `NativeScope` (S2 §9).
- Exceptional returns are checked before results, and a fallback roots the
  exact reference that it runs (S2 §9).
- The transfer check compares nodes, not contexts (S2 §9). Its type rule
  covers only values. The exceptional edge of every call between nodes
  runs it (S2 §9).
- The inline `call_indirect` fast path pushes a frame in a module with a
  cross-module tail call (S2 §9).
- Lazy JIT records have their own lifetime (S2 §9).
- The JIT state of one AST module is a shared object. The pending map holds
  one share, and the record of each instance of that module holds one share.
  So a second instantiation binds to the same code while the first instance
  lives, and the code goes at the last share (S2 §9).
- `registerInstance` allocates its record before it installs it with one atomic
  store with release order. A miss loads the record pointer with acquire order,
  and a null pointer takes the fallback. A call before the binding, or after a
  failed binding, runs interpreted. A failed binding does not fail the
  registration (S2 §9).
- Compilation, linking, code-range publication, and error rollback stay
  under the engine mutex. The per-module record lock guards only the
  module's lifetime fields and pending state lookup, and comes before the
  engine mutex. Neither lock is a leaf (S2 §9).
- The lazy JIT upgrade keeps the interpreted body and publishes code with
  release order, already in S1 (S2 §9).
- A symbol proxy that must compile roots the exact reference first and
  compiles in a `NativeScope` (S2 §9).

## Wasm C API

- The keep-alive bundle has no wrappers. It replaces the import handles of
  each shim and the failed-shim list of the store (S2 §11).
- Host-created objects are their own modules (S2 §11).
- Exported views hold async pins, and view copies share one pin. A tag view
  follows the same rule (S2 §11).
- Reference wrappers hold host roots, one per wrapper. A copy adds its own
  root and shares no root with its source (S2 §11).
- The store of S1 has no `retained` set, and its references are no host roots.
  The `retained` set of S2 is a new root registry (S1 §3, S2 §11).
- Store close drops the handles of its store on host objects (S2 §11).
  A call to a host function of a closed `wasm.h` store traps, as a
  deliberate compatibility change (S2 §11).
- A store close while the backing block admits calls leaves a
  pending-close record on the block, outside every deferred-delete list,
  global queue, and drain. The thread that lowers the admitted count to
  zero makes the close ready after its callback and wrapper cleanup. A
  ready close is one unit of the destruction gate. So a callback can close
  its own store, also on a worker (S2 §3, S2 §6, S2 §11).
- A pending close owns the `wasm_store_t` object, and the close unit
  destroys it as its last step. So an admitted call can still use store
  state after a callback deleted the store (S2 §11).
- A top-level operation writes all outputs in one commit section under
  the block mutex, and lowers the admitted count at its release point. If
  a close is pending,
  each output shape gets a fixed close result, and the close destroys the
  staged wrappers (S2 §11).
  A pending close takes precedence over a guest trap and a conversion
  failure, and only a complete result vector writes outputs (S2 §11).
- The admission and the commit section live in the shared implementation
  of the C++ `wasm::` methods, as `stage` and one commit per format. So no
  adapter touches an output after its commit (S2 §11).
- The two immortal traps are constant-initialized static objects. They
  need no allocation and exist before the first call. Delete, copy, and
  host-info calls on them change nothing. A host-info set with a finalizer
  takes ownership and disposes of the info as a refused setter does. So
  every wrapper has one disposal rule (S2 §11 "Host callbacks").
- Every public Wasm C API operation that uses a store wrapper takes one
  top-level admission on its destination block for its whole duration,
  conversions and trap construction included. A callback inside it is
  nested work. Other stores that it reads must stay open, as an embedder
  precondition. So must the store of each trap or result that a callback
  returns (S2 §11).
- Concurrent operations on one wrapper object need embedder
  synchronization (S2 §11).
- Shims live through import edges, with no owner handle (S2 §11).
- A funcref wrapper with no exporter roots its defining module. An import
  through it takes a pin or fails with the pending-provider error, and a
  call through it still works (S2 §11).
- A host object has one foreign object, and at most one box in the process names
  it. The foreign object counts its handles, which are the wrappers in any
  store, the kept objects of global wrappers, and the returned objects of a
  block. The last drop releases the box, so a stale externref reads as null, as
  at `e4284a28a` (decided 2026-12-26, S2 §11).
- A read takes a handle under the mutex of the boxes and gives null if the count
  is zero (S2 §11).
- A block keeps one handle for each host object that a callback returned, until
  the store closes, for C and C++. Without it, an object with no other handle
  reads as null at once. The memory grows with each new returned object (decided
  2026-12-27, S2 §11).
- A non-null wrapper that is not a `wasm_foreign_t` fails its conversion to
  `externref`, by the failure rule of each call, also in the source store. A
  null result loses a value and breaks a non-nullable destination. A box would
  have to keep a module alive with no trace for the collector. This is a
  deliberate compatibility change (S2 §11).
- `wasm_global_set` keeps its `void` result, and S2 adds no call that checks
  a wrapper kind first. Its refusal leaves the value with no error (S2 §11).
- Store close has one admission cut: `Closing` and one admitted count in
  the backing block. A thread with an admitted call enters other callbacks
  of the block with no new admission. After the cut, a callback entered
  through a block share returns `HostFuncError` to the executor and makes
  no trap object (S2 §11 "Host callbacks").
- An entry through a raw wrapper handle reads the wrapper before it has an
  admission. So the embedder must order each `wasm_store_delete` with such
  entries. Each entry must come before the last admission release of the
  closing block (S2 §11).
- A raw-wrapper entry in that order can be refused. It then has no effect
  and gives the refused result of its output shape (S2 §11).
- The block mutex is a leaf that guards only the wrapper list, the set of
  returned objects, the kept object of each global wrapper, and admission.
  Retained roots of the store use the
  shared-root registry. A conversion inserts the root, then registers the
  wrapper. Close releases the roots, then the wrappers (S1 §3, S2 §11).
- The wrapper list is intrusive, so `link` cannot fail. A per-thread stack
  of admission records in caller frames tells nested work from a top-level
  admission, with no allocation and no depth cap. Its head is in the
  per-thread record that attached copies share (S1 §10, S2 §11).
- A vector conversion is staged, with the staging vector and failure trap
  allocated after the admission and before the invocation. If either
  allocation fails, the call returns an immortal "out of memory" trap, or the
  "store closed" trap if a close is pending. A later conversion failure
  deletes the staged wrappers, leaves `results` unchanged, and returns the
  failure trap. A failed call never returns null (S2 §11).
- Function calls, conversions, and table, memory, and global access can
  run concurrently on one block. Loading, validation, and instantiation
  keep the one-thread-per-store rule, which a debug build asserts.
  Same-thread reentry stays supported (S2 §11).
- The admission orders no data access. Reference words are coherent. The
  embedder orders overlapping writes of a numeric global and each memory
  grow with other grows and the memory getters, as today (S2 §11).
- Staging owns every object that the manager does not own, such as trap
  message bytes, frames, vector backing arrays, and the unused failure
  trap. It frees them after the commit section, and a staged vector never
  deletes its entries (S2 §11).
- A failed `set_host_info_with_finalizer` always takes ownership and stores
  nothing. The setter allocates the new record after its admission attempt. On
  a refusal it drops that record through the destruction gate. On a failed
  allocation it releases its own top-level admission, never an outer one, and
  calls the finalizer inline, with
  the `Finalizing`
  depth raised, so the finalizer restrictions apply (S2 §6, S2 §11).
- Each host-info record carries an intrusive work link, so the gate
  defers its last drop with no allocation (S2 §11).
- A single-value read that fails its root or wrapper allocation leaves
  the C `*out` unchanged, also with a pending close. The C++ getter and
  the table getters return a null reference, and only their documentation
  describes the failure as a null (S2 §11).
- A callback's own block stays admitted until `run` consumes its result.
  So a callback can close its own block and return its trap, also from a
  cross-store call. A third store must stay open (S2 §11).
- Reads root a value before they build a wrapper (S2 §11).
- A failed callback argument conversion deletes the argument wrappers made so
  far, runs no host code, and returns `AllocationFailed` to the executor (S2
  §11).
- A read of a tombstone releases its root before it returns the null
  `wasm_func_t` reference. So repeated reads do not keep the tombstone
  alive (S2 §11).
- No public `wasm.h` path makes a plain delete or a standalone function, also
  in a program that mixes `wasm.h` with the C or C++ API. No `wasm.h` call
  takes their values or objects.
  So no `wasm.h` test reaches a tombstone, and the body-lifetime inventory
  reviews those branches (S2 §11, Overview §6).
- `wasm::Ref::same` and every `*_same` call compare the underlying object, never
  a wrapper. A function compares by its whole word. So
  copies, repeated reads, and boxed foreign references compare equal (S2 §11).
- Every `*_copy` call returns a new wrapper, except for an immortal trap. Each
  wrapper keeps its own host-info share, except that the wrappers of a host
  object share the one of its foreign object. `inner` names a shared trap object
  for a trap, the module instance for an instance, the AST module for a
  module, and the tag instance for a tag (S2 §11).
- A view passed as an import after its exporter was released fails
  (S2 §11).
- The extern box key is the pointer plus a provenance tag (S2 §11).
- `wasm_foreign_new` allocates a foreign object, and `inner` names it. It lives
  while a handle exists, so an equality key is never a reused address (S2 §11).
- Host info lives in one shared record with its own shares. Its finalizers
  go through the destruction gate (S2 §11). A deferred host-info finalizer
  and a ready close run in any order (S2 §11).
- The finalizer of a host object runs when its last handle drops, as at
  `e4284a28a`. A box in a guest holds no handle. Otherwise a long-running store
  would keep each host object that it ever boxed (decided 2026-12-26, S2 §11).
- A `wasm_global_t` keeps a handle on the host object that the caller set, until
  the next set. It keeps nothing for a function reference, because the collector
  traces the value and a kept root could hold an unused module (decided
  2026-12-26, S2 §11). Copies of the wrapper do not share the kept handle, as
  one handle for each wrapper needs no shared slot (S2 §11).
- `run` takes ownership of each result wrapper of a callback, for C and C++. A
  C callback that returns a wrapper that it keeps must return a copy (S2 §11).
- A failure in `wasm_instance_exports` returns an empty vector and releases
  the views it made (S2 §11). Staging unlinks each view and drops its pin
  holder before the commit section, also with a pending close. A view
  allocates before it pins, and a pin can still fail on overflow (S2 §11).
- C++ `Func::call` moves the old result entries into preallocated staging
  inside the commit section, which destroys nothing. It drops them after
  the commit, under the admission and outside every lock. So a host-info
  finalizer sees the committed results. The C adapter displaces nothing
  (S2 §11).
- C++ staging sizes its arrays by the signature, with a checked
  `new (std::nothrow)` and `vec<Val>::adopt`, never `make_uninitialized`.
  With no results it allocates nothing and uses `vec<Val>::make()`. The
  commit section chooses the short or the full path from the shape of the
  vector at the commit. So a callback can change the vector during the call
  (S2 §11).
- A top-level operation lowers the admitted count in its release. The release is
  part of the commit section, except after the drop of old C++ result entries,
  where it is a second section (S2 §11).
- A C++ owning object of a closed store is dead. The embedder gives it up with
  `release()` or `release_ref().release()` and never destroys it. The runtime
  does this for the owners of the destination store in the first result-count
  entries of a top-level C++ `Func::call` vector, on every outcome. Every
  release and every refusal that sees a pending close clears them, also when
  the count stays above zero. Entries beyond the result count, nested results,
  and owners moved out of the vector stay with the embedder (S2 §11).
- C++ owners get no control block that outlives a store close. The rule that
  a store owns its objects stays, as in the baseline. The C++ documentation
  gives a lifetime example, and the change notes state the rule (S2 §11,
  Overview §6).
- The alternative is a control block. It needs a count in each wrapper that
  the C++ owner and the close both change, also in the C wrappers of the same
  types. The dead-owner rule needs no new state, so it stays. An owner is
  dead from the start of the store delete, also when the close runs later on
  another thread. So the embedder needs no completion event. An unwind after
  the delete destroys owners, so the embedder gives them up first (S2 §11).
- The clear runs under the block mutex, before the release lowers the count.
  A refused C++ `Func::call` runs it in the admission section that finds
  `Closing` set, before that section unlocks. The precondition orders that
  section before the last release. The clear skips null entries and immortal
  traps, whose manager link is null, and never dereferences a link.
  It selects entries by the manager link of each wrapper, not by a recorded
  index or address. So address reuse and moves within the result count cannot
  mislead it, and every wrapper that it reads is live. It is bounded by the
  signature. An invalid vector has no entries for it (S2 §11).
- C++ result staging allocates its arrays after the admission. A failure ends
  in the commit section, where a pending close takes precedence over the "out
  of memory" trap. Between its raw-wrapper read and its admission attempt, an
  operation allocates nothing and runs no host code. A successful commit
  replaces an invalid destination vector (S2 §11).
- The runtime reads only entries within the result count. The embedder keeps
  their stores open until the call returns, on every outcome. This holds also
  for an entry that a callback or a finalizer put there (S2 §11).
- The argument and result vectors of C++ `Func::call` can alias. Arguments are
  read only before the invocation, and a result gets a new wrapper with its own
  root (S2 §11).
- The C result length is the smaller of the signature and the buffer, and
  zero for a null buffer. Only results within it are converted. C++ grows a
  short vector (S2 §11).
- A conversion can box a host object of another store. The box belongs to no
  store, and the last handle in any store releases it (S2 §11).
- A nested operation commits its outputs with the close results but never
  lowers the admitted count. Only the top-level release does (S2 §11).
- The inline finalizer of a failed host-info set runs in a `NativeScope`, also
  on a worker. At a lock depth above zero, every entry point that can wait
  for a VM mutex or a component entry mutex refuses before it waits. A
  fallible one returns `WrongVMWorkflow`, and a VM getter returns its empty
  result (S2 §6, S2 §11).
- A last component owner drop on a `Finalizing` thread, or outside an entry
  while the thread holds a VM mutex or another runtime long lock, queues the
  unit on its own thread list and never waits. The thread runs it at its next
  point with no lock that is not `Finalizing`: the deferred-delete drain, or
  completion step 4 on a core async worker. A drop under an abort record queues
  the unit on the list of the resumer. A component unit never goes to the global
  queue (S2 §6, S2 §12).

## Components

- S2 keeps the lifetime model of the component layer: `RefLifetime`,
  `terminate()`, and provider dependencies. It changes that lifetime model in
  three places: a dependency also takes an owner hold on the provider's unit
  owner, `~ComponentExecutor` aborts the tasks of each registered store
  root, and a canonical built-in dispatches through the executor of the
  current entry (S2 §12). S2 §12 lists the other changes to the component layer.
  `ComponentVM` becomes an S1 §7 producer in S1 (S1 §7).
- No core reference leaves a component unit through the component layer.
  A unit node refuses an import pin from another node and a core
  registration. Every other direct C++ access is borrowed from the unit owner.
  A unit node carries `UnitClosed`, and no check sets `Escaped` on it, also
  for a store into an object. So every delete of a unit is a delete at
  once (S2 §2, S2 §12).
- A unit is the ownership tree of one top-level instantiation, not the
  execution root of `getRoot()`. A dependency also takes an owner hold on
  the provider's unit owner (S2 §12).
- A component lookup takes a hold under the store lock with
  `tryAddDependent()`. A named execute and an importer use that hold. The
  pre-link pass binds each store import once per attempt, and the walk
  reads the binding table (S2 §12).
- No `ComponentVM` entry point releases a unit owner under its VM mutex. It
  detaches under the mutex and terminates after it drops it. Only a
  top-level instantiation or a named registration waits for entry mutexes
  under the unique lock. An execute takes a call hold under the shared
  lock and enters with no VM mutex held. It counts in the worker count, so
  `cleanup` waits for it (S1 §11, S2 §12).
- A component store registration has an id, and its unlink erases only the
  entry with that id. A link mutex guards `LinkedStores`. `unlinkAllStores()`
  sets `Closing` under it, so a later link of that instance fails
  (S2 §12).
- A `ComponentVM` unregisters only its own registrations, by exact id. With
  no record for the name it returns `WrongVMWorkflow`. Its cleanup resets
  only a store that it owns (S2 §12).
- A unit has one node. Its core modules and canonical built-ins share it,
  and the root's teardown publishes `Dead` and `Done` after the last part
  (S2 §3, S2 §12).
- A dependency between units is not a provider edge, and the marker does
  not trace it (S2 §12).
- The first step reserves the function slots of the whole unit. A pass
  that changes no instance counts every definition that the unit instantiates,
  also the store-bound and argument-bound ones, and the real walk reuses
  its bindings. Only that batch can be marked as retryable (S2 §7,
  S2 §12).
- A definition binding holds a share of the definition, and the store holds
  one while the name is registered. `registerDefinition` takes a
  `std::shared_ptr` to a const definition, a C++ API change. A registered
  definition never changes. With a borrowed pointer the registrar cannot know
  when the last unit that bound it is deleted, because a delete can run later
  (S2 §12).
- A canonical built-in joins the unit node at its reservation. Its first
  synthesized re-export links its dispatch metadata, and later ones do not
  change it (S2 §12).
- A component registration freezes nothing. S2 changes the component
  store only by the registration ids, its own store handle,
  the exact unlink, the `Closing` flag, and the link mutex (S2 §3,
  S2 §12).
- A component call takes no pin on its unit. A named execute keeps its
  lookup hold through the invoke (S2 §12).
- A host-created component instance, such as a plugin instance, is its own unit
  owner for owner holds and teardown. `ComponentVM` keeps a plugin instance in
  an `OwnerPtr`, and an embedder releases its own with `terminate()`. A
  published host-created root is never deleted plainly, and a debug assert
  catches a plain delete (S2 §12).
- A host-created root is deleted in two phases. `detach()` runs the runtime
  teardown under the lock set, in the order of today's root destructor, with
  `releaseHandles()` before `releaseStreams()`. The virtual destructor, with any
  plugin
  subclass code, runs after the thread drops every teardown and entry lock
  (S2 §12). A derived destructor is inert. So a core async worker that
  deletes a unit runs the destructors of the roots that it detaches,
  before its completion point (S2 §6, S2 §12).
- A host-created root allocates its lock block at its first publication. A
  failure is an `AllocationFailed` of that publication, and an unpublished
  instance is deleted with no lock (S1 §1, S2 §12).
- `~ComponentExecutor` and `~ComponentVM` abort the process on a
  `Finalizing` thread before any lock, as `~Executor` does on a finalizer
  thread (S2 §6, S2 §12). They also abort under a runtime long lock, such as
  a core VM mutex, when the registry holds a store root. The registry
  teardown can wait for an entry whose host function needs that lock. An
  empty registry needs no wait, so it stays supported (S2 §12).
- A component store link holds its own store handle, so an unlink
  callback after an unregister or a store delete reads no freed store (S2 §3, S2
  §12). Only `~StoreManager` clears its alive flag. A `reset()` keeps it, so
  `ComponentVM` cleanup can register fresh plugins in the same store.
- An abort walk finds a new store through the immutable `StoreRoot` of a task,
  not `Opts.Inst`. It skips an aborted task (S2 §12).
- A top-level component owner is a `std::unique_ptr` whose deleter calls
  `terminate()`. A failed instantiation or registration withdraws the unit
  from the executor registry and aborts its tasks before it releases the
  owner. A new nested execution root joins its parent, the entry locks,
  and `EntryStores` before its first section (S2 §12).
- An `Executor::asyncInvoke` launch of a unit function takes an owner hold on
  the unit owner. The worker releases it before its completion point. A
  reference result of the call is a reference of the unit, so the embedder keeps
  its unit owner until the handle and each retained root go (S1 §7, S2 §12).
- A component task OS thread runs at a lock depth above zero for its whole
  life, as an async worker does. A component entry raises the depth while
  it holds the entry mutexes (S2 §12).
- The stack handoff and the joins of a task thread are waits in a
  `NativeScope`. A parked task keeps its registration and roots visible
  until it unwinds (S1 §11, S2 §12).
- The executor registers each store root where it starts or resumes a root
  thread, with an owner hold on the root's unit owner. A root leaves when the
  last root thread that the executor started or resumed in it is dropped, under
  any entry.
  `~ComponentExecutor` sets `Closing` and drains the registry in one section, so
  no root joins later. It locks each root's teardown set and aborts every task
  of that root before its executors go, also tasks of another `ComponentVM` (S2
  §12).
- When executor B resumes a task that executor A started, B first registers
  the task's root in its own registry, as `newRootThread` does. The root
  `Thread` records both executors, and a drop lowers both counts. So the
  teardown of B waits for or refuses the stack as for its own tasks. A failed
  registration resumes nothing and fails as `newRootThread` does (S2 §12).
- The registry keeps one intrusive record for each root, allocated at its first
  insertion. At zero, the drainer moves the record
  and its owner hold onto the adopted list of its entry, pass, or thread. So the
  transfer allocates nothing. The registry teardown drains R and only the stores
  whose threads its abort ended (S2 §12).
- A lifted stream end never has a null holder. It names a transit root, the root
  of the store that receives the value, or the host root for an end that
  leaves a host table. It sits on that root's intrusive transit list. So the
  stream links of the transit root find the owner and the
  peer. A host body holds ends only in its host table. A conversion step spans
  the producer and the consumer of its values. It keeps each end that it moves
  on the transit list until it ends. Each end records the table or the
  buffer slot that the step put it in. A failed step removes exactly those
  entries and drops those ends (S2 §12).
- A failed copy unlinks the end that started it and the peer end that `onCopy`
  returned. After a forward, they can be on two stream objects. The other role
  of each object keeps its link. Both ends collect `Dropped` with the progress
  of earlier copies, which stays valid. No copy reuses either buffer. If a store
  into guest memory failed, the copy sets the persistent `Poisoned` bit of the
  receiving store at once, for every error, also `Terminated`, and always
  latches a trap on that store. The scheduler tests only the trap, for all
  stores of the entry. `resumeThread` resumes no stack with a frame of a trapped
  store. So no code of that store runs again (S2 §12). The runtime does not
  restore a partial range. Its bytes are unspecified, and an index in it names
  at most a slot of the receiving store's own table. A failed call returns its
  error to the caller. A failed argument lower never starts the core function of
  the callee. It poisons the callee store, except for `Terminated` (S2 §12).
- A refused `spawnStreamWrite` is not a trap. It refuses a busy end before it
  spawns. A body that finds the end busy keeps the handle and returns success,
  so the store is not poisoned. The helper also captures the generation of each
  host handle that it uses. A reused slot fails the compare, so the helper
  never writes to another end (S2 §12).
- Between steps, an end is in a handle table or in one slot of a host buffer. A
  slot owns its end. A copy moves a consumed slot and leaves it empty. A host
  buffer keeps an intrusive list of its ends, and each end takes the holder of
  the carrying end. A write drops its unread ends when it returns, and the drop
  of the carrying end drops the rest. A creator loss unlinks the ends as today,
  so a buffered end never reaches the peer after it. A host copy, lift, or drop
  on a busy end fails, as the guest operation does. A host lift or copy of a
  done end fails too, and it consumes nothing. A refused `spawnStreamWrite`
  keeps its handle (S2 §12).
- The lock set of a teardown closes over provider edges, owner holds, nested
  execution roots, and stream links. The stream links follow the `Peer` fields
  to forwarded streams. Every lock set, of a teardown or of an entry, adds the
  stores that an abort reaches and their providers. A pass reads each link only
  under its root's entry mutex, and it holds the unit of each new root while no
  lock covers it (S2 §12).
- Each write that changes the roots that a stream names holds the entry
  mutexes of the stream's owner and of each named root, before and after.
  So the roots that a pass finds through a stream stay fixed and alive
  while it holds one of them (S2 §12).
- A pass takes no hold on a root of its own unit. Two closing neighbors
  are ordered by the address of the unit owner in a process-wide teardown
  table. The higher one waits for the lower one, and no lifetime word goes
  up from zero (S2 §12).
- A record keeps a count of the marks on it, and each marker lowers its
  marks when it yields or ends. So a marked delete waits only for the
  deletes that marked it, never for an unrelated lower attempt. A
  teardown wait holds no entry mutex. It holds a `ComponentVM` mutex only
  in a top-level instantiation or a named registration. There it waits in
  the pre-body pass of its entry, in a delete that this pass claims, or in
  the delete of a failed new root (S2 §12, S1 §11).
- A fallback pass keeps the fallback mutex across its rounds and clears
  its intrusive state before it releases the mutex. One cleanup walk reads
  each next link first, unlocks each locked block once, and then releases
  its hold or mark. The pass never waits on the teardown table while it
  holds the mutex. It releases its adopted list and drains its thread list
  only after it releases the mutex (S2 §12).
- The destructor body allocates nothing. `abortTasks`,
  `releaseProviders`, and `releaseStreams` use intrusive fields in place
  of their sets and vectors, so a delete ends under any number of
  allocation failures (S2 §12).
- A handle remove never allocates. Each add reserves free-list room for every
  slot of its table before it publishes the slot. A failed add returns
  `AllocationFailed` and changes nothing (S2 §12).
- A failed handle add in a conversion is an error of its step. The end is
  already on the transit list, so the rollback drops it. A new stream whose
  second add fails drops both ends (S2 §12).
- A drop that sets a unit's count to zero never starts a teardown in place. It
  queues the unit's record, and any thread can claim it. A thread runs a delete
  only below each of its own running records, and a yield claims a queued lower
  delete instead of waiting for it. So no thread waits for a delete of its own
  thread. A drop on an aborting stack queues the unit on the resumer, even under
  an entry record. A drop in an entry decides in two steps. First it walks the
  closure under the entry locks with reserved scratch. Then it checks the
  neighbor records in the section of the zero transition. A drop on a
  `Finalizing` thread, or outside an entry while the thread holds a VM mutex or
  another runtime long lock, queues the unit on its own thread. The per-thread
  record counts these locks apart from the lock depth, so a core async worker at
  completion still claims its own record. Any other dropper with no lower
  running record claims its own record. An instance that no path published
  deletes in place with no record. A cascaded delete under the outer lock set is
  exempt from the queue and the address rule, because it takes no lock and no
  wait. It takes the bypass only while it holds the full set of the cascaded
  unit. It links its record as `Running` in the section of the zero transition.
  A delete pass takes no temporary hold on a unit that the import or owner holds
  of the deleted unit keep, so the body can cascade it. A drop in an entry
  reaches zero only for a unit that no entry hold covers, so its in-place branch
  is defensive. A hold can fail through a stream link or an abort link, and the
  same rules apply (S2 §12).
- A release that can set a unit's lifetime word to zero takes the table
  mutex and links the record in the same section. So a unit at zero always
  has a record, and the dropper decides to claim or queue before any pass
  can claim. The lists of entries and threads use one doubly linked
  intrusive link under the table mutex. A claim unlinks the unit, so a
  foreign claimant never leaves a list pointing at a freed unit (S2 §12).
- The entry mutex of a root lives in a counted lock block, not in
  `ComponentInstance`. Each lock set holds a block reference for each
  root, so a teardown can destroy a root while it still holds the root's
  mutex. A pass drops a root whose block is `Dead` (S2 §12).
- The teardown table, its records, and the lists are intrusive. A waiter
  keys its wait on an attempt number, not on an address. A delete that
  cannot grow its pass lists starts again in a fallback mode under a
  process-wide mutex, with intrusive fields in the lock block of each
  root, so the state outlives a root that the delete destroys. A delete
  in place inside an entry grows no list, and an inconclusive decision
  queues its unit on the entry-root list.
  `runEntry` returns `AllocationFailed` before the body, and reserves
  list space for fresh nested roots (S2 §12).
- Every entry, abort, and join uses one lock set rule. `runEntry` closes
  its set over provider edges, stream links, and abort links before the
  body runs. So ordinary stream operations and the aborts of `runEntry`
  and of the root destructor run under the locks of each store that they
  touch. A walk reads a store only under its entry mutex (S2 §12).
- An entry locks `LockedStores` but runs only `EntryStores`, the stores of
  `getStoreRoots()` and its fresh nested roots. It never runs a task of a
  locked neighbor. It reads the trap of a neighbor only to skip a stack with
  a frame of that neighbor. An abort drains each store that lost
  a thread to it, also a neighbor, so an ended stack holds no unit
  (S2 §12).
- An entry keeps its locks until the body ends. A synchronous wait in an
  entry for progress that only another entry can make is not supported.
  Two entries move stream data by turns (S2 §12).
- An abort resumes a host body with `ComponentAsyncAborted` under the
  aborting thread's entry or abort record. Every later fallible entry point
  fails at once. `getExecutor` and `getInstance` keep their values, and a
  release never waits. Any other effect is under the inert precondition
  (S2 §12).
- A component path admits the heap part before it publishes a hold, a link,
  a registration, or an entry. An unpublished instance deletes in place with
  no teardown record (S1 §1, S2 §12).
- `newRootThread` returns its failure reason. A refusal latches
  `Terminated`, and an allocation or OS-thread failure traps, except that
  `thread.new-indirect` returns -1 on such a failure. Each caller that
  created a task ends it as aborted. `thread.new-indirect` creates no task
  (S2 §12).
- `newThread` returns `Expect<Thread *>`. It reserves the vector slots and
  allocates the `Thread` before it starts the OS thread, and a failed start
  is an error, not an ended thread. So no failure ends the process or
  leaves a listed thread, and the registry count drops once (S2 §12).
- Step 3 of `newThread` also reserves the activation storage of the task and
  of the thread table, through a count of reserved activations. So the later
  `addThread` at the first turn or in `thread.new-indirect` never allocates.
  The `Thread` owns its reservation, so every failure returns it (S2 §12).
- `newTask` and the conversion of a thread body can fail with `ComponentTrap`.
  A spawn that cannot allocate traps its store (S2 §12).
- Only `drainEndedTasks` drops a root thread. `drainEndedTask` leaves a task
  that still lists one (S2 §12).
- Step 3 pushes the null entry of index zero into an empty thread table before
  it reserves. Step 1 reserves the `Waiting` list of the store for every owned
  thread. So a published thread never allocates to register or to queue
  (S2 §12).
- A nested `newThread` marks the outer thread `Blocked` in the same
  last step that pushes the new thread on the stack. So a failed nested
  creation leaves the caller running and innermost (S2 §12).
- A `ComponentVM` entry point that runs an entry returns
  `ComponentCannotEnter` before it takes the VM mutex when its thread is in
  an entry (S1 §11, S2 §12).
- `~ComponentVM` and `cleanup` inside a component entry, also on a task
  thread that an entry resumed, abort the process before any wait. Each
  thread records its entry root across stack handoffs (S1 §7, S2 §12).
- A canonical built-in dispatches through the executor of the current
  entry, not through a stored executor reference. It runs only if its
  store is in the entry's store set and its store's stack runs on the
  thread. Otherwise it returns `ComponentCannotEnter` (S2 §12).
- A host wait predicate is a host capture under the inert rule. The pump
  calls it under the entry mutexes at a raised lock depth, so it must be
  short and must not block (S2 §12).

## Delivery and tests

- The performance anti-goal has narrow exceptions (Overview §2).
- Pauses are an objective, with recorded measurements (S1 §1, S1 §13).
- A release gate covers the stage 1 gap. A stale function or exception reference
  only traps or reads as null in S1. But S1 alone does not fix the
  module-lifetime bug, and S2 replaces its AOT version and shared layout at once
  (S1 §12).
- Each commit has a behavior matrix, and opt-in build-tree binaries carry a
  version suffix (S1 §12, Overview §6).
- The per-commit, stage-head, and merge test matrices are separate. Each
  commit runs the full suite on x86-64 Linux with one compiler in the three
  compiler modes, less its deferred and disabled tests. Each stage head runs
  every merge configuration (Overview §6).
- S1 commit 3 keeps the baseline compiled stop, which stops only the first
  invocation that swaps the shared token to zero. Its test parks the
  invocations in guest loops with no host call. Each loop uses its own
  words of a shared memory, with atomic accesses on both sides, for
  readiness and exit, not the shared stop bit. From
  commit 4, every invocation that started before the stop stops, and only
  commit 4 tests the exact outcomes (S1 §12, Overview §6).
- S1 commit 3 supports only compiled artifacts of the baseline `e4284a28a`.
  Older version 4 artifacts of `feat/ref-heap`, with 32-bit references too, and
  every version 4 artifact of `master` and 0.19.0, have another ABI that the
  loader cannot detect. The test harness runs none of them before commit 4, and
  the commit 4 bump refuses all of them. The bump of each stage takes a value
  that no release or `master` used (Overview §6).
- The tests of refused artifacts use four fixtures, all with version 4: wide
  reference, old proxy, 32-bit reference, and pointer reference (Overview §6).
- Commit gates (S1 §12, S2 §13):
  - Collector admission and the new table and setter paths stay closed
    until S1 commit 4.
  - Module collections stay off until S2 commit 8.
  - Deletes at once come no earlier than in S1.
  - Exceptions come after nodes, and the transfer check lands before
    them.
  - The build guard stays until the last S2 commit.
- Merge evidence covers interpreter-only, 32-bit, and both heap modes. The
  merge and release gates are separate (S1 §12, Overview §6).
- Performance: identical IR on named paths, a structural check of the
  inline `call_indirect` path, and a measured 3 percent budget elsewhere,
  with a noise policy and owner override. Start-up has 5 milliseconds
  (Overview §6).
- Combined configurations cover the slot races, the compiler, and attached
  copies (Overview §6).
- Spans with no safepoint get debug assertions. A materializing call has
  three such spans, and each resolved direct path one (S1 §13,
  Overview §6).
- A test is deterministic only with a named seam from the S1 §13 seam
  table. Other tests are labeled best effort (S1 §13).
- The port drops the test hooks `Executor::setPreHostCallHook` and
  `GC::PhaseObserver` of `gc-impl`. No test hook goes into production code
  beyond `Allocator::Hooks`. Ported tests use the seam table or become
  best-effort races (Overview §6, S1 §1, S1 §13).
- Compatibility and performance use the base `e4284a28a`, and new APIs report
  absolute costs. The tolerance applies to each stage head against that base.
  The accepted numbers against the old base are measured again, and the owner
  approves the new ones (Overview §6).
- Three new CI jobs are merge gates: no LLVM, ASan with LSan, and TSan with LLVM
  off. The full suite under TSan is optional (Overview §6).
- The place inventories are complete at S2 commit 8 (Overview §6).
- S2 commit 8 turns on module collections and enables the gap tests. Only the
  build guard waits for the last commit (S2 §13).
- A best-effort race checks the results that every legal order must give
  (Overview §6).
- The no-safepoint IR checks use an allow list of calls (Overview §6).
- The tail-chain series of the kept list has no 3 percent tolerance. It
  reports absolute costs for N distinct modules, and the owner approves them
  (Overview §6).
- The pull request lists every owner release, reference store, compiled call,
  and raw read, with the authority that protects it (Overview §6).
