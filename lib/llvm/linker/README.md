# Native AOT linker

The AOT compiler emits one object file. The native linker in this directory
links that object into a shared library or a universal Wasm file without lld.

## Select the linker

| Build configuration | Default linker | How to select the native linker |
| --- | --- | --- |
| `WASMEDGE_USE_LLD=ON` (default) | lld | `wasmedgec --enable-native-linker`, or `setNativeLinker(true)` on the compiler configuration |
| `WASMEDGE_USE_LLD=OFF` | native linker | Always used. lld is not built or required. `--enable-native-linker` is accepted and has no effect. |

The C API has no setter for the native linker. A C API caller uses the default
linker of the build.

## Supported hosts and outputs

The native linker links only for the build host. The output format comes
from the host operating system.

| Host | Architectures | Shared library | Universal Wasm |
| --- | --- | --- | --- |
| Linux | x86-64, AArch64, RISC-V 64, s390x | ELF | Yes |
| Linux | ARMv7 (EABI version 5 with VFP; hard-float also needs NEON) | ELF | Yes |
| macOS | x86-64, arm64 | Mach-O, signed with `/usr/bin/codesign` (see below) | Yes |
| Windows | x86-64, ARM64 | PE DLL | Yes |

CI does not run native linker output on macOS x86-64, Windows ARM64, s390x, or
ARMv7 with the softfp ABI.

On Windows, the native linker accepts unwind data without exception handlers
or chained unwind information. LLVM does not emit either form for AOT code.
The linker rejects an object that has relocations in `.xdata`, because a
handler address or a chained entry always needs one. It also rejects unwind
records that set the handler or chain flags. It rejects ARM64 `.pdata` records
that link to a parent record (flag 3), because the linker does not remap the
parent after it sorts the table.

AOT compilation with lld supports the same hosts. Other hosts, for example
32-bit x86, have no AOT target for either linker. On 32-bit x86, CMake stops
with an error unless you configure with `-DWASMEDGE_USE_LLVM=OFF`.

On ARMv7, a native stack trace does not walk through AOT code that the loader
reads from a universal Wasm file. The universal Wasm file keeps the ARM
exception index table as plain data, and the loader does not register it with
the unwinder. A shared library has a `PT_ARM_EXIDX` program header, so the
system unwinder finds that table.

On RISC-V 64, AOT code uses only the extensions that the WasmEdge build
itself requires. A build for RV64GC, the baseline of the common Linux
distributions, gives AOT code with the M, A, F, D, and C extensions.

On s390x, AOT code for a generic binary uses the vector facility if the
WasmEdge build itself uses it, because compiled modules call each other
directly and then pass v128 values in vector registers.

On ARMv7, AOT code for a generic binary uses the ARMv7-A instructions. The
float ABI of the WasmEdge build sets the other extensions:

- With the hard-float ABI, the code also uses NEON and needs a CPU that has
  it, because compiled modules pass v128 values in NEON registers.
- With the softfp ABI, the code also uses VFPv3 with 16 registers.
- Without VFP, the code uses no floating-point registers.

## Output files

Both linkers replace an existing output file in the same way:

- A shared library goes to a temporary file, which then replaces the output
  by rename. Other hard links to the old file keep the old contents. lld
  also links into a temporary file, so a failed link leaves the old output
  in place.
- A universal Wasm file that has other hard links is written over the
  existing file, so all of its names show the new output. The linker encodes
  the whole output before it opens the file, so a failed link or encoding
  leaves the file unchanged. It locks the file while it writes, so links
  that run at the same time do not mix their outputs. If the lock fails, for
  example because the file system does not support it, the linker logs a
  warning and writes without the lock. If the write itself fails, for
  example on a full disk, the file is incomplete under all of its names.
- An output that is not a regular file, such as a named pipe, receives the
  output directly. A Mach-O output must be signed, so the native linker
  rejects a Mach-O output that is not a regular file.

The linker signs a Mach-O library before it replaces the output. On arm64,
the system does not load unsigned code, so a signing failure fails the link
and keeps the old output. On x86-64, signing is best effort: if
`/usr/bin/codesign` fails, the linker logs the failure and publishes the
unsigned library.

## ARM float requirements

On ARMv7 Linux, the native linker accepts the hard-float and the softfp ABI.
Both need VFP, and the hard-float ABI also needs NEON. The native linker does
not support a WasmEdge build for the pure soft-float ABI. AOT compilation then fails with this error:
`ARM pure-soft float ABI is unsupported by the native linker.`

The hard-float and softfp ABIs pass floating-point values in different
registers, so a universal Wasm file records the ABI in its architecture tag.
Tag 6 is hard-float, and tag 7 is softfp. Earlier WasmEdge releases wrote
tag 4 for every ARMv7 build, so that tag does not tell the ABI. If the tag is
4 or does not match the host ABI, the loader ignores the AOT code and runs the
module in the interpreter.

The float ABI of the LLVM default target triple must match the WasmEdge
build: a `gnueabihf` triple for a hard-float build, and a `gnueabi` triple
otherwise. If they differ, AOT compilation fails for both linkers with an
error that names the triple.

Neither linker links a runtime library such as libgcc, and a universal Wasm
file cannot import functions. Thus, for an ARMv7 object, the compiler adds its
own helpers for integer division, float conversion, and rounding to the
object. If the target calls libm for rounding, the compiler also adds rounding
helpers for the same reason. These targets are x86-64 without SSE4.1, s390x
without the floating-point extension facility, for example z10, and RISC-V 64.
LLVM inlines a function with a Wasm min or max into its caller. Then x86-64,
RISC-V 64, and s390x before z14 call `fmin` or `fmax`. These targets also get
the `fmin`, `fmax`, `fminf`, and `fmaxf` helpers. With lld, a pure soft-float
build gets no helpers. When its shared library loads, the library takes them
from the process. Its universal Wasm output fails with this error:
`universal Wasm output cannot carry dynamic relocations`

LLVM can replace a run of stores with a call to `memset` or `bzero`. The
compiler sets the `no-builtins` attribute on the functions of the module, so
LLVM does not create these calls.

## Input restrictions

The native linker is not a general linker. It accepts only the object that the
WasmEdge LLVM compiler emits. For other objects, it gives a diagnostic that
names the section, the symbol, or the relocation type.

- The input is exactly one relocatable object. Archives and extra objects are
  not supported.
- Debug sections are not copied. With the native linker, `--debug-info` logs a
  warning and has no effect. Use lld to keep the debug info in the library.
- Undefined symbols are rejected. The exceptions are the `_fltused` marker
  that MSVC-style COFF objects reference and the ARM exception-handling
  personality markers that `R_ARM_NONE` references.
- Each relocation type must be one that the target relocation table lists.
  `utils/llvm/collect-aot-relocations.sh` reports the relocation types that an
  LLVM version emits.
- Only AArch64 gets branch thunks. On ARMv7, a branch to a target more than
  32 MiB away in ARM code, or 16 MiB away in Thumb code, fails with an error.
  A `R_ARM_JUMP24` branch that changes between ARM and Thumb state also fails.
- Universal Wasm output does not support absolute address fixups, because the
  universal Wasm loader applies no relocations. Shared library output stores
  these fixups as dynamic relocations.

## When to keep lld

A new LLVM version or a custom compiler option can make LLVM emit input
that the native linker rejects: a relocation, a section, or an undefined
symbol. If that occurs, keep lld available. The AOT compilation then fails with an error, so the output is
never wrong silently. Rebuild with `WASMEDGE_USE_LLD=ON`, and report the error
message.
