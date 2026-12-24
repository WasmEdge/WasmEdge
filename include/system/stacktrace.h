// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/system/stacktrace.h - Runtime call stack trace -----------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains helpers for collecting calling stacks for various
/// operating systems.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/span.h"
#include "runtime/stackmgr.h"
#include "system/dispatch.h"

#include <cstdint>
#include <utility>

namespace WasmEdge {

namespace Runtime::Instance {
class ModuleInstance;
} // namespace Runtime::Instance

/// One frame of a recorded stack trace: the function's defining module and its
/// index within that module. A frame of compiled code with no symbol has no
/// module.
struct StackTraceEntry {
  const Runtime::Instance::ModuleInstance *Module;
  uint32_t FuncIndex;
};

Span<void *const> stackTrace(Span<void *> Buffer) noexcept;

/// Lowest and highest addresses of the current thread's stack, or {0, 0} when
/// the platform cannot tell.
std::pair<uintptr_t, uintptr_t> getThreadStackBounds() noexcept;

Span<const StackTraceEntry>
interpreterStackTrace(const Runtime::StackManager &StackMgr,
                      Span<StackTraceEntry> Buffer) noexcept;

/// The trace of a fault of compiled code from its diagnostic buffer. The
/// program counter gives the function that contains it in the code of a module
/// of the frames of `StackMgr`, or a frame with no symbol. Each shadow record
/// gives a frame with no symbol.
Span<const StackTraceEntry>
compiledStackTrace(const Runtime::StackManager &StackMgr,
                   const DiagnosticBuffer &Diagnostics,
                   Span<StackTraceEntry> Buffer) noexcept;

} // namespace WasmEdge
