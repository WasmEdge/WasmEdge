// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/plugins/unittest/loaderplugin.h - Loader plug-in ----===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains what the tests of the plug-in loader change and count in
/// a plug-in of `loaderplugin.cpp`.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "plugin/plugin.h"
#include "wasmedge/wasmedge.h"

#include <atomic>
#include <cstdint>

namespace WasmEdge {
namespace LoaderPluginTest {

/// A function of the test and its argument.
struct Callback {
  void (*Func)(void *) = nullptr;
  void *Data = nullptr;
  void operator()() const {
    if (Func != nullptr) {
      Func(Data);
    }
  }
};

/// The seams of one plug-in. A test opens the library, changes the descriptor,
/// and then gives the file to the loader.
struct Control {
  // The fields that the C++ and the C descriptor have.
  const char **Name;
  uint32_t *APIVersion;
  const void *(**RuntimeProbe)() noexcept;
  /// The first value counts the call, calls `OnAttach`, and then attaches with
  /// the default function.
  uint32_t (**RuntimeAttach)(const void *) noexcept;
  /// Make the other fields of the descriptor wrong, so that a read of a list or
  /// of a name fails.
  void (*Poison)() noexcept;
  /// Null for a plug-in with a C descriptor.
  Plugin::Plugin::PluginDescriptor *CXX;
  /// The C descriptor that a C++ plug-in gives too. Null at first.
  const WasmEdge_PluginDescriptor *SecondC;

  /// State of the shared library, if the plug-in links it.
  const void *(*GetLibraryState)() noexcept;
  /// Address that the plug-in has for `operator new`.
  const void *OperatorNew;
  /// Whether the workers of its private runtime run.
  bool (*HasWorkers)() noexcept;

  /// The function for the descriptor calls it first.
  Callback OnDescriptor;
  Callback OnAttach;
  std::atomic<uint32_t> Descriptors{0};
  std::atomic<uint32_t> Attaches{0};
  /// Calls of the factories.
  std::atomic<uint32_t> Creates{0};
};

} // namespace LoaderPluginTest
} // namespace WasmEdge
