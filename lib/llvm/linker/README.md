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
| Linux | ARMv7 (EABI version 5 with VFP) | ELF | Yes |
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

## Output files

Both linkers replace an existing output file in the same way:

- A shared library goes to a temporary file, which then replaces the output
  by rename. Other hard links to the old file keep the old contents. lld
  also links into a temporary file, so a failed link leaves the old output
  in place.
- A universal Wasm file that has other hard links is written over the
  existing file, so all of its names show the new output. The linker
  encodes the whole output before it opens the file, so a failed link or
  encoding leaves the file unchanged. It locks the file while it writes, so
  links that run at the same time do not mix their outputs. Some file
  systems do not support the lock. If the write itself fails, for example on a
  full disk, the file is incomplete under all of its names.
- An output that is not a regular file, such as a named pipe, receives the
  output directly. A Mach-O output must be signed, so the native linker
  rejects a Mach-O output that is not a regular file.

The linker signs a Mach-O library before it replaces the output. On arm64,
the system does not load unsigned code, so a signing failure fails the link
and keeps the old output. On x86-64, signing is best effort: if
`/usr/bin/codesign` fails, the linker logs the failure and publishes the
unsigned library.

## Input restrictions

The native linker is not a general linker. It accepts only the object that the
WasmEdge LLVM compiler emits. For other objects, it gives a diagnostic that
names the section, the symbol, or the relocation type.

- The input is exactly one relocatable object. Archives and extra objects are
  not supported.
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
