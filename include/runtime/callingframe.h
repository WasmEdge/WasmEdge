// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/runtime/callingframe.h - Calling frame definition --------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the definition of CallingFrame class.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "runtime/instance/module.h"

namespace WasmEdge {

namespace Executor {
class Executor;
}

namespace Runtime {

class CallingFrame {
public:
  CallingFrame(Executor::Executor *E,
               const Instance::ModuleInstance *M) noexcept
      : Exec(E), Module(M) {}

  /// Get the current executor.
  Executor::Executor *getExecutor() const noexcept { return Exec; }

  /// Get the current module on this frame.
  const Instance::ModuleInstance *getModule() const noexcept { return Module; }

  /// Helper function for getting the WASI module.
  const Instance::ModuleInstance *getWASIModule() const noexcept {
    if (Module) {
      return Module->getWASIModule();
    }
    return nullptr;
  }

  /// Get the filesystem of the WASI module on this frame, which a host function
  /// opens the files of the guest with. Null when the module imports no WASI.
  const Host::FileSystem *getFileSystem() const noexcept {
    if (const auto *WasiMod = getWASIModule()) {
      return WasiMod->getFileSystem();
    }
    return nullptr;
  }

  /// Helper function for getting the memory instance by index from the module.
  Instance::MemoryInstance *getMemoryByIndex(uint32_t Index) const noexcept {
    if (Module) {
      if (auto Res = Module->getMemory(Index); Res) {
        return *Res;
      }
    }
    return nullptr;
  }

  /// Get the memory that the module on this frame exports as "memory", which a
  /// host function resolves the pointers of the guest in. Null when the module
  /// has no such export.
  Instance::MemoryInstance *getExportedMemory() const noexcept {
    if (Module) {
      return Module->findMemoryExports("memory");
    }
    return nullptr;
  }

private:
  Executor::Executor *Exec;
  const Instance::ModuleInstance *Module;
};

} // namespace Runtime
} // namespace WasmEdge
