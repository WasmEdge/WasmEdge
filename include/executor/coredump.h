// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors
#pragma once

#include "ast/instruction.h"
#include "ast/module.h"
#include "common/errcode.h"
#include "common/span.h"
#include "runtime/stackmgr.h"

#include <cstdint>
#include <filesystem>

namespace WasmEdge {

namespace GC {
enum class ExclusiveState : uint8_t;
} // namespace GC

namespace Coredump {

/// WasmEdge extension sections, omitted in wasmgdb mode except for
/// wasmedge.memories. Integers use the LEB128 encoding of the Wasm binary
/// format.
///
///   wasmedge.tables    ::= version:u32 vec(table)
///   table              ::= type:tabletype size:u64 elems:vec(ref)
///   wasmedge.instances ::= version:u32 vec(instance)
///   instance           ::= tables:vec(u32) datadropped:vec(u8)
///                          elemdropped:vec(u8)
///   wasmedge.globals   ::= version:u32 vec(global)
///   global             ::= globalidx:u32 type:globaltype ref
///   wasmedge.memories  ::= version:u32 omitted:vec(memidx:u32)
///   ref                ::= 0x00                              null
///                        | 0x01 instanceidx:u32 funcidx:u32   function
///                        | 0x02                              missing
///
/// Instance indices follow the coreinstances order and function indices
/// include imports. Missing references are non-null externrefs, GC references,
/// and functions absent from all dumped modules. Dropped flags are 0 (live) or
/// 1 (dropped). Each version covers the layout of its own section only.
///
/// An omitted memory has its entry in the memory section, with the size, and no
/// data segment. So a reader that ignores wasmedge.memories sees zero bytes. A
/// dump that omits no memory does not have the section.
///
/// Extension types keep the original limits, mutability, and reference types;
/// concrete type indices keep their module-local meaning. The standard
/// sections use nullable abstract tops instead, so readers need GC enabled for
/// anyref placeholders (including unresolved concrete types) and
/// ExceptionHandling for exnref placeholders.
static inline constexpr const uint32_t kTablesVersion = 1;
static inline constexpr const uint32_t kInstancesVersion = 1;
static inline constexpr const uint32_t kGlobalsVersion = 1;
static inline constexpr const uint32_t kMemoriesVersion = 1;
static inline constexpr const Byte kRefNull = 0x00;
static inline constexpr const Byte kRefFunction = 0x01;
static inline constexpr const Byte kRefMissing = 0x02;

struct RestoreRequest {
  /// Live instances in coremodules order, without nulls or duplicates.
  Span<Runtime::Instance::ModuleInstance *const> Modules;
  std::filesystem::path Path;
};

/// Restore data at rest after validating the complete snapshot. Call only
/// between invocations, with no other thread that runs or writes the modules,
/// their imported tables and memories, or reads them. Frames are ignored;
/// non-null external/GC references and segment undrops are unsupported. Typed
/// imported references require their defining module in Modules. The entries
/// of the dump that name one live instance must agree, or the call fails with
/// CoredumpMismatch. A dump of a memory that is not shared can also restore a
/// shared memory, which then must not shrink.
///
/// The calling thread holds no lock that a running thread can wait for, and
/// does not own the exclusive token. The call can run a requested cycle at its
/// end, and after it no earlier pointer into a table or memory is valid.
///
/// The error tells what the call changed:
/// - RestorePartial: a table or a memory is larger than it should be. The log
///   lists them, and tells if the contents of the dump were written. Either all
///   of them were, or none.
/// - CoredumpAllocationFailed: nothing, because an allocation failed.
/// - RuntimeInitFailed: nothing, because the collector is shut down or cannot
///   start.
/// - IllegalPath: nothing, because the dump file cannot be opened or mapped.
/// - Any other error: nothing, because the dump does not fit.
Expect<void> restore(const RestoreRequest &Req);

/// What to dump and where to write it. The caller must keep the referenced
/// modules, stack, instructions, and path alive until generate returns.
struct Request {
  /// Modules to dump, in order. The first non-null module names the executable.
  /// Null pointers are skipped and duplicate instances are included only once.
  Span<const Runtime::Instance::ModuleInstance *const> Modules;
  /// An in-flight interpreter stack, or nullptr between invocations.
  const Runtime::StackManager *Stack = nullptr;
  /// Innermost frame's instruction. Ignored when Stack is nullptr.
  AST::InstrView::iterator PC = nullptr;
  /// Emit the layout readable by wasmgdb.
  bool ForWasmgdb = false;
  /// Output path. Empty selects coredump.<unix time> in the working directory.
  std::filesystem::path Path;
};

/// Dump the requested state, retaining none of the request's references.
/// Modules must not be empty. Stack modules are appended when missing.
/// A null Stack emits a main thread with zero frames.
///
/// Copies the state as captureModule does in a `HostReader` window, so the
/// caller stops each writer of the modules. Then it writes the file with no
/// window. The calling thread holds no lock that a running thread can wait
/// for, and does not own the exclusive token.
///
/// \returns the path of the written file, or an error code.
Expect<std::filesystem::path> generate(const Request &Req) noexcept;

/// Copy the requested state into a dump. Ignores the output path.
///
/// The copy runs in a window of the collector of the kind `Window`, and calls
/// no `operator new` in it. With `Stopping`, the other threads can run guest
/// code before and after the window, so the dump omits the bytes of the shared
/// memories. Otherwise the caller stops each writer of the modules.
///
/// The calling thread holds no lock that a running thread can wait for, and
/// does not own the exclusive token. The modules stay alive and get no new
/// instance until the call returns. The result borrows nothing from them.
///
/// Fails with CoredumpAllocationFailed if an allocation fails, or if the state
/// grows again and again during the call, and with RuntimeInitFailed if the
/// collector is shut down or cannot start.
Expect<AST::Module> captureModule(const Request &Req,
                                  GC::ExclusiveState Window);

/// Dump the trapping execution's modules, as generate does, but copy them in a
/// `Stopping` window. So the dump omits the bytes of the shared memories, and
/// the other threads with guest code stand still while it copies. The native
/// code of other threads follows the rules of Configure::setEnableCoredump.
///
/// \param StackMgr the stack manager of the trapping execution.
/// \param PC the instruction which caused the trap. May be an empty iterator
/// when the trapping instruction is unknown.
/// \param ForWasmgdb generate a coredump consumable by the `wasmgdb` debugger.
/// Its parser reads the size of the operand stack vector but not its content,
/// therefore the operand stack is omitted in this mode.
///
/// \returns the path of the generated coredump file, or an error code.
Expect<std::filesystem::path>
generateCoredump(const Runtime::StackManager &StackMgr,
                 AST::InstrView::iterator PC, bool ForWasmgdb) noexcept;

} // namespace Coredump
} // namespace WasmEdge
