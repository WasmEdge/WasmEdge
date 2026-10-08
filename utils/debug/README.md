# Debugging WasmEdge AOT and JIT code with gdb

Compile the wasm module with DWARF debug info. For example, with the clang
of the WASI SDK, or another clang with the WASI sysroot of the WASI SDK.
Set `WASI_SDK_PATH` to the directory where you installed the WASI SDK:

```bash
export WASI_SDK_PATH=/opt/wasi-sdk
clang --target=wasm32-wasip1 --sysroot="$WASI_SDK_PATH/share/wasi-sysroot" \
  -g -O0 app.c -o app.wasm
```

With Rust, build for `wasm32-wasip1` with `-g` or a profile with
`debug = true`. Then turn on native debug info in WasmEdge.

For AOT, compile the module with `wasmedgec` and run the shared library:

```bash
wasmedgec --debug-info --optimize 0 app.wasm app.so
gdb --args wasmedge --run-mode=aot app.so
```

For JIT, pass `--debug-info` to `wasmedge`. This option also makes the
JIT compile at `--optimize g`. To use another level, add `--optimize`:

```bash
gdb --args wasmedge --run-mode=jit --debug-info app.wasm
gdb --args wasmedge --run-mode=jit --debug-info --optimize 0 app.wasm
```

These commands run a WASI command module, which starts at `_start`. For a
reactor module, add `--reactor` before the file and the name of an exported
function after it.

The debugger finds the source files through the paths in the DWARF. If the
sources moved, or the module was built with `-fdebug-prefix-map`, map the
recorded directory to the local one:

```text
(gdb) set substitute-path /recorded/dir /local/dir
```

## Optimization levels

Use `--optimize g` for optimized code that you can still debug. The JIT
uses this level by default with `--debug-info`:

```bash
wasmedgec --debug-info --optimize g app.wasm app.so
gdb --args wasmedge --run-mode=jit --debug-info app.wasm
```

`--optimize g` runs the same optimizations as `--optimize 1`. With
`--debug-info`, it also keeps these values available:

- Wasm locals that hold source variables. The compiler keeps each value
  alive until the end of its source scope. For a variable in a block, this
  is the end of the block. For other variables, this is the function
  return. If code jumps out of a block, for example with `break`, the value
  can become unavailable before the jump.
- Variables on the wasm shadow stack.
- `__wasm_memory`.

Some values can still show as `<optimized out>`. For example, a value can
be unavailable between two uses. The compiler can also move or merge code.
Then a breakpoint on a line can stop on a nearby line.

Use `--optimize 0` to see all values. At levels 1, 2, 3, s, and z, variables
on the wasm shadow stack and `__wasm_memory` show as `<optimized out>`.
Other optimized code can also show `<optimized out>`.

For the JIT, `--optimize` selects the LLVM IR passes. The native code
generator of the lazy JIT always runs without optimization. The native code
generator of the JIT runs without optimization at `--optimize 0` with debug
info, and with the default optimization of LLVM otherwise. `wasmedgec` uses
the level for both steps.

## Helpers

Load the helper in gdb: `source utils/debug/wasmedge_gdb.py`

| Helper | gdb |
|--------|-----|
| Follow a wasm pointer | `print *$wasm(p)` |
| Read a C global for the current instance | `print $wasm_global("name")` |
| Pretty-print wasm pointers | automatic |

The pretty-printer shows a wasm pointer as `(wasm) 0x<address> -> <value>`.
It shows the target one level deep. To see the raw fields, use
`print -raw-values -- p`. This option needs gdb 10 or newer. To show only
the address, which reads no target memory, run `set wasm-deref off`. To
turn the printer off, run `disable pretty-printer global wasmedge`.

The global helper looks for the name first in the compile unit of the
selected frame, and then in the whole module. If more than one compile unit
of the module defines a file-scope variable with that name, select a frame
in the unit that you want.

The helper finds `__wasm_memory` in the selected frame. If the selected
frame is an inlined function, it also looks in the function that it is
inlined into. It does not look in callers, because a caller can belong to
another instance with another memory. If no frame has a value, select the
frame of a wasm function, for example with `up`.

## How wasm values appear

- A wasm pointer appears as a struct with the name `__wasm_ptr<T>`, where
  `T` is the type it points to. The field `__addr` is
  the offset in linear memory. The field `__pointee` is a zero-length array
  of native pointers. It only carries the pointee type. Its value is not
  meaningful.
- In a C++ method, `this` appears as the parameter `__this`, and the
  method appears as static. gdb reads `this` only as a native pointer. To
  read a member, use `print $wasm(__this)->Value`.
- In a Rust slice or `&str`, the field `data_ptr` appears as `__data_ptr`.
  gdb reads `data_ptr` only as a native pointer.
- `__wasm_memory` in each function is the host address of memory 0.
- Variables on the wasm shadow stack and in linear memory show their real
  values.
- A global that the wasm linker removed shows as `<optimized out>`.

## Limits

- Linux only. The helpers work with AOT shared libraries and with JIT.
  Universal wasm output gets no native debug info. The file still holds
  the wasm DWARF sections of the input module, because it keeps the
  original wasm bytes.
- Debug info sends the DWARF sections of the module to the LLVM DWARF
  parser. Use it only with modules that you trust.
- WasmEdge reads only the DWARF sections inside the module. It does not
  read split DWARF or a separate debug file. A variable on the wasm operand
  stack shows as `<optimized out>`.
- LLVM and the WebAssembly DWARF convention give different meanings to a
  `DW_OP_WASM_location` without `DW_OP_stack_value`. For LLVM, the wasm
  local or global holds the memory address of the variable. For the
  convention, it holds the value. WasmEdge uses the LLVM meaning when the
  `DW_AT_producer` of the compile unit names an LLVM-based compiler, such
  as clang or rustc, and the convention for any other producer. If the
  compile unit has no producer, such a variable shows as `<optimized out>`.
- C globals read the memory base of the last function that ran in that
  compiled module. If two instances of one module run together, or two
  threads run together, a global can show the value of another instance.
  Use `$wasm_global("name")` to read the value through the selected frame.
- On LLVM 17 and older, code without optimization, such as AOT code from
  `--optimize 0`, shows each variable in a wasm local as
  `<optimized out>`. The instruction selector of LLVM for such code drops
  these locations. Variables on the wasm shadow stack still show their
  values. Use `--optimize g` to see the variables in wasm locals.
- Locals of inlined functions show as `<optimized out>`.
- Pointers always refer to memory 0. If memory 0 is a 64-bit memory
  (memory64 proposal), only functions and line numbers get debug info.
  Variables and globals do not.
- On a big-endian target, only functions and line numbers get debug info.
  Wasm memory is little-endian, and the debugger would read its values in
  the byte order of the target.
- A variable whose location list moves between the wasm shadow stack and a
  wasm local shows only its wasm local ranges. A frame base that a
  location list describes is not supported, so the shadow-stack variables
  of that function show as `<optimized out>`.
- The JIT adds and removes its entries in the GDB JIT interface list under
  its own lock. Other JIT code in the same process that registers code
  with the debugger through LLVM uses another lock. Do not run both at the
  same time.
- The public embedding API does not let an application add a JITLink
  plugin to the WasmEdge JIT. A custom integration with the internal JIT
  debugger support can add one. If that plugin fails a link in its
  emission callback, after the code is in memory, LLVM 15 to 18 do not
  free the code. Its debugger entry then stays until its resource tracker
  or the JIT goes away, and an LLVM build with assertions stops at an
  assertion failure. LLVM 19 to 21 remove the debugger entry. For ELF
  code, LLVM also keeps its debug object until the resource tracker goes
  away. A failure earlier in the link frees the code and removes the
  debugger entry.
- A method that returns or takes a type defined in its own body, also
  through a pointer, is declared in its class with the type `auto` on
  LLVM 11 to 21. The definition keeps the real type. On LLVM 9 and 10,
  such a method is not in its class and has only its short name.
- A variable on the wasm shadow stack whose `DW_AT_start_scope` starts
  after the start of its block shows as `<optimized out>`.
- At a breakpoint on the first line of a function, variables on the wasm
  shadow stack can show old values. The function has not yet set its frame
  base there. Step one line to see the real values.
- In lazy JIT mode (`--run-mode=lazyjit`), static variables inside a
  function have no debug info. Globals at file scope work, but the global
  helpers cannot tell apart two file-scope variables with the same name in
  two compile units, because lazy JIT keeps the globals in a separate
  object. Use AOT or JIT to read such variables.
