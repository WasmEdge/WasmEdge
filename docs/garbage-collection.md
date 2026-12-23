# Garbage Collection for Embedders

This document is for embedders, plug-in authors, and authors of host functions.
It gives an overview of the rules that the garbage collector adds. The comments
in the headers in `include/api/wasmedge/` have the exact contract of each
function.

Four terms are used in the whole document:

- An object is a struct or an array that WebAssembly (Wasm) code makes.
- The reference heap is the memory that holds all objects of a process, and also
  the entries for functions and for host references.
- The collector is the part of the runtime that finds unused objects and frees
  their memory.
- The host is the program that uses WasmEdge, with its host functions and
  plug-ins.

This version of the runtime prepares the collector, but it does not start a
collection. The memory of an object stays in use until the process exits. If the
reference heap is full, an allocation fails with the error `RefHeapFull`. Follow
the rules in this document now, because a version that frees objects depends on
them.

## The collector and its threads

The process has one reference heap and one collector, and all VMs and executors
use them. No option turns the collector off. The GC proposal in the
configuration only tells which modules the runtime accepts.

### The start of the reference heap

The runtime creates the reference heap at the first use. This can fail, and the
next use tries again. The error is `RefHeapUnsupported` if the platform does not
support the reference heap, `RefHeapFull` if there is not enough memory, or
`RuntimeInitFailed` for other causes. A function that gives no
`WasmEdge_Result` cannot show this error. If it creates a context, it gives
NULL, and `WasmEdge_ValueGenExternRef` gives a null reference. So a null result
can mean that the reference heap did not start.

A C++ constructor cannot give an error. To get the error before you construct a
VM or an executor, call `Runtime::RefHeap::tryGetGlobal`.

### The start of the threads

The collector has up to four threads of its own. The first call of a VM or an
executor that can run Wasm code starts them. So a process with one thread gets
more threads at that time. The threads are optional. If they cannot start, the
runtime logs a warning, and the threads that run Wasm code do the work of the
collector.

The runtime tries this only one time without a request. To try again, call
`WasmEdge_RuntimeStartCollector`, for example after you raise a limit for
threads. You can also call it first, to start the threads early. It gives
`RuntimeInitFailed` if the reference heap or a thread cannot start.

### Replaced memory functions

A program can replace the global `operator new` and `operator delete`, or
install a `new_handler`. Such a function must not call WasmEdge. It must not
wait for a thread that is in a call of WasmEdge, or for an event that needs such
a call to continue. The runtime can allocate memory while it holds a lock, so a
violation can block the process. The runtime does not detect a violation.

## References that the host gets

The runtime must know which objects the host still uses. So each reference to an
object reaches the host in one of three ways. `WasmEdge_ExecutorReleaseRef` has
the exact rules.

- Retained: the executor or the VM keeps the object until the host releases the
  reference, or until the executor or the VM is deleted.
- Owned by a handle: a `WasmEdge_Async` keeps its results until
  `WasmEdge_AsyncDelete`.
- Borrowed: nothing keeps the object for the host. The parameters of a host
  function are borrowed, and they are valid until the host function returns.

A host reference is not an object. `WasmEdge_ValueGenExternRef` keeps one entry
for each distinct pointer that is not NULL until the process exits, and the
number of entries is limited.

### Retained results

Each synchronous call retains the objects that it gives as results. This is also
true if the host ignores them, and if Wasm code converted an object to an
`externref`. Release each one with `WasmEdge_ExecutorReleaseRef` or
`WasmEdge_VMReleaseRef`. A host that never releases keeps each object until it
deletes the VM or the executor. `WasmEdge_VMCleanup` releases nothing. A result
that does not fit in the `Returns` buffer is not retained.

### Release of a reference

One release ends one retention, so an object that the host got two times needs
two releases. Release only what the same executor or VM retained, and only one
time for each retention. The runtime cannot always detect a violation, because a
release that is too much can end another retention of the same object.

Each reference has a number that is different for the next object in the same
place of the reference heap. So the release of a stale reference, which is a
reference to an object that is already freed, does not release another object.
The numbers repeat only after about four billion allocations in the same part of
the reference heap. After that, a stale reference can be equal to the reference
of a new object.

### Getters of tables and globals

`WasmEdge_TableInstanceGetData` and `WasmEdge_GlobalInstanceGetValue` retain
nothing. For an object, they give a null reference of the nullable type. To get
the object, call `WasmEdge_TableInstanceGetDataRetained` or
`WasmEdge_GlobalInstanceGetValueRetained`. A function reference is borrowed. It
is valid while its module instance exists. After that, Wasm code that calls the
function traps, and `WasmEdge_ValueGetFuncRef` gives NULL. This is also true if
a new function takes the place in the reference heap.

## Host functions and finalizers

### Results of a host function

The runtime takes the references from the result buffer only after the host
function returns. Until then, something must keep each object in the buffer. It
can be a parameter of the same call, or a retained reference that no other
thread releases. A host function can read an object with a getter for retained
references, write it as a result, release it, and return, because a release
takes effect only when the host function returns.

Two errors break this rule. In the first one, the host function writes a
reference and drops the last thing that keeps the object. An example is a
release by a host function in a nested call. In the second one, it writes a
borrowed reference and then deletes the owner, such as a `WasmEdge_Async`. A C++
host function can avoid both with `CallingFrame::writeResultRoot`, which keeps
the result from that time on.

### Functions before and after a host function

An executor can have one function that runs before each host function, and one
that runs after it. The C++ functions `Executor::registerPreHostFunction` and
`Executor::registerPostHostFunction` set them. Such a function can own data. The
last copy of the function can end on any thread that runs Wasm code. So it must
be possible to destroy that data on each of these threads.

### Finalizers of module instances

The finalizer of a module instance can run on any thread that releases the
instance. It can start an execution. It cannot wait for an asynchronous
execution, reset or delete a VM, or delete an executor. It must not wait for
work of the host that needs the finalizer to return first.

### Code in a shared library

A library that contains a host function, a finalizer, or another callback must
stay loaded while the runtime can call this code. The runtime keeps only plug-in
libraries and libraries with a copy of the runtime loaded. The embedder is
responsible for all other libraries. The safe choice is to keep such a library
loaded until the process exits.

## Tables, globals, and memories

### Types of host tables and globals

If a table or a global of the host holds references, its type must be an
abstract reference type, such as `funcref`, `externref`, or `structref`. A type
that names a defined type of a module has no meaning outside of that module. So
the create functions refuse it. No public function takes the number that the
runtime gives to a type internally.

### Add a table or a global to a module instance

`WasmEdge_ModuleInstanceAddTable` and `WasmEdge_ModuleInstanceAddGlobal` change
the owner of the table or the global with no synchronization. Until the call
returns, no other thread can use this table or global, not even with a getter.

### Size limits of a table

`WasmEdge_TableInstanceGetTableType` gives a context that belongs to the table.
A growth of the table changes the limit in this context. Read the limit only
while no other thread can grow the table.

### Active data segments

An active data segment is data that the runtime copies to a memory when it
instantiates a module. The copy has no synchronization. From the start of the
instantiation until it returns, no other thread can access the bytes of these
segments in a shared memory, or grow that memory. If the memory is not shared,
no other thread can use it at all. This applies to each memory that an active
segment writes, also to an imported one, and also if the instantiation fails.
`WasmEdge_ExecutorInstantiate` has the exact rule.

A later use on another thread needs synchronization with the return of the
instantiation, such as a mutex or a join. A function of the new module can
appear in an imported table before the data is ready. So the function in the
table is not a sign that the other thread can start.

## Asynchronous executions

### Start and result

A function that starts an asynchronous execution gives a handle. If the
execution cannot start, the handle is ready at once, and `WasmEdge_AsyncGet`
gives the error. The C function gives NULL if a needed argument is NULL, or if
there is no memory for the handle. For NULL, `WasmEdge_AsyncGet` gives an error.
For a handle, each call gives the same result.

The handle owns the objects in the results. To use one after you delete the
handle, get the results with `WasmEdge_AsyncGetRetained`.

The runtime copies the inputs before the start function returns. This includes
the bytes, the path, or the AST module of `WasmEdge_VMAsyncRunWasmFromBytes` and
the functions like it.

### Cancel and stop

`WasmEdge_AsyncCancel` stops only its own execution. It does not stop a call
that a host function in this execution made, also if this call runs on the same
VM or executor. The canceled execution stops after the host function returns.
The C++ functions `VM::stop` and `Executor::stop` stop all calls of one VM or
executor that started before the stop, also these inner calls. They do not stop
a call on another VM or executor. The C API has no such function.

Compiled code is less exact. The compiled code of one VM or executor shares one
stop signal, and the first code that reads the signal stops. So a cancel or a
stop can end only one compiled execution, and this can be another one than the
caller wants. Compiled code sees the signal only if it was compiled with the
interruptible option.

### Waits

Do not wait in a host function that a VM runs for an execution of the same VM.
Both can need the lock of the VM, and then they wait without end. In the
finalizer of a module instance, a wait returns at once with no result.

### Deletion and reset of a VM or an executor

`WasmEdge_VMDelete` and `WasmEdge_ExecutorDelete` ask all executions to stop,
and wait for the end of each asynchronous one. So they also wait for a host
function of such an execution, and for a call that this host function made on
another VM or executor. They do not wait for a synchronous call on another
thread, so make sure that no such call runs.

The wait has no end if a host function never returns, or if compiled code
without the interruptible option loops forever. If two or more executions loop
in compiled code, only one of them sees the stop, so first call
`WasmEdge_AsyncCancel` and `WasmEdge_AsyncWaitFor` in turns for each handle
until the wait gives true.

`WasmEdge_VMCleanup` also waits for the asynchronous executions, but it does not
stop them. So it waits without end for an execution that never ends. An
asynchronous execution that another thread starts during the reset waits for the
end of the reset.

Do not call these three functions in the finalizer of a module instance, or in a
host function that the same VM or executor runs. There they log an error and
change nothing, and a debug build stops with an assertion. The C++ destructors
of a VM and an executor abort the process there. In a host function that another
VM runs, do not reset a VM, and do not delete a VM or an executor that has
asynchronous executions.

## Exit and fork

### Exit of the process

At a normal exit, the runtime stops the threads of the collector. The exit can
wait for a collection or a table growth in progress. Such an operation waits for
each thread that runs Wasm code to reach a point where it can pause. A thread
that never gets there can block the exit. `_exit` and `quick_exit` wait for
nothing. On Windows, the exit of a process that uses the shared library also
waits for nothing.

Do not call `exit` in a host function if the exit ends the VM or the executor
that runs this function. This is the case for a C++ object with static storage
duration, and for a context that a handler of `atexit` deletes. The C++
destructor then aborts the process. The C function logs an error and does not
delete the context, and a debug build stops with an assertion. Call `_exit`, or
return an error from the host function.

Do not depend on Wasm code that runs after the exit began. A growth of a table
can fail then, and so can an allocation that needs a collection. The threads of
the collector do not start any more.

### Fork

After a `fork` in a process that used the runtime, the runtime does not work in
the child. The child can only call async-signal-safe functions until it calls
`exec` or `_exit`.

## Plug-ins and copies of the runtime

A process can have more than one copy of the runtime. An example is the shared
library of WasmEdge, and a plug-in that contains the static library. Copies that
exchange runtime objects must use the same reference heap and the same
collector. To attach a copy means to make it use the state of another copy, the
host copy.

### Build a plug-in

The plug-in API version is 7. You must build each plug-in again, also a plug-in
that uses only the C API. A plug-in in C must put
`WasmEdge_Plugin_RuntimeFields` at the end of its descriptor. A plug-in in C++
needs no change in its source for this. Build a C++ plug-in with the headers of
the same WasmEdge version, the same compiler family, the same C++ library, and
the same ABI options as the host.

The plug-in and the host must use the same memory functions, because one can
free what the other allocated. Link both to the same shared C and C++ libraries.
Do not give one of them its own `operator new`. The loader makes the comparison
for C++ plug-ins and for attached copies, but it cannot find every difference.

### Code that runs during the load

A static initializer of a plug-in must not call WasmEdge. If it does, a plug-in
with its own copy of the runtime can no longer attach, and the loader refuses
it. The function that gives the descriptor must not use a VM or an executor.

### Refused plug-ins

The loader refuses a plug-in that does not fit, and logs the reason. If a
plug-in with the same name is already loaded, or if the library has no plug-in
descriptor, only the debug log has the reason. The loader remembers the file, so
the file stays refused until the process exits, also after a change of its
content. Some refusals are temporary, for example if the library cannot be
opened, or if the runtime cannot create its reference heap. A later load of the
same file can then succeed.

If the process refused the old version of a plug-in, put the new version at a
path that the process did not load before. If the process accepted the old
version, only a new process can load the new one, because a plug-in with the
same name is already loaded. `WasmEdge_PluginLoadFromPath` tells how the loader
finds a replaced file on each platform.

### Libraries stay loaded

The loader never unloads a library that it opened, also if it refuses the
plug-in. So each different file uses memory until the process exits. Do not scan
a directory again and again while its files are replaced. Limit the number of
different files that the process loads.

The library of the runtime also stays loaded from the first use of the reference
heap. `dlclose` or `FreeLibrary` does not remove it. The same applies to a
library with a copy of the runtime that attached, or that failed a late check of
the attach.

### Attach a copy without the plug-in loader

The plug-in loader attaches a plug-in when this is necessary. For another
library with its own copy of the runtime, the embedder does it:

1. Call `WasmEdge_RuntimeGetAttachEnvelope` of the host copy.
2. Before any other use of the library, get the address of its function
   `wasmedge_plugin_runtime_attach_v1`, for example with `dlsym` or
   `GetProcAddress` on the handle of this library. Call it with the result of
   step 1.
3. Make sure that the function returns 0. If it returns 2, a later call can
   succeed. If it returns 1, do not pass runtime objects between the copies.

A copy that was used before the attach has its own state, and it can never
attach. Copies that exchange no objects need no attach.

## Coredumps and snapshots

Only the C++ configuration and the command line options can turn coredumps on,
and only the interpreter writes them. If coredumps are on, the thread with a
trap copies the tables, the memories, and the globals of the modules on its
stack. The other threads continue to run during the copy. So while the module
runs, code on another thread must not grow one of these tables or memories,
write a memory that is not shared, or write a numeric global. This applies to
host code and to Wasm code. A violation can crash the process.
`RuntimeConfigure::setEnableCoredump` in `include/common/configure.h` has the
exact rules. They also apply to the options `--enable-coredump` and
`--coredump-for-wasmgdb`.

The C++ functions `VM::snapshot` and `VM::restore` copy the state of the modules
of a VM. Before the call, stop each thread that runs or changes these modules or
something that they import. The lock of the VM does not stop a thread of another
VM. After a restore, do not use a pointer into a memory or a table from before.

## The WebAssembly C API

The WebAssembly C API (`wasm.h`) uses the same reference heap and the same
collector. `wasm_engine_new` and `wasm_engine_new_with_config` return NULL if
the reference heap cannot start. Examine the result before you use it. The log
has the cause, and a later call tries again.

A reference to a host object belongs to the API that made it. If
`WasmEdge_ValueGetExternRef` gets a reference that the WebAssembly C API made,
it gives NULL. In the other direction, the WebAssembly C API gives a null
reference.
