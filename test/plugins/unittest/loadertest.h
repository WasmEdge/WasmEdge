// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/plugins/unittest/loadertest.h - Loader test helpers -===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the part of the loader tests that opens a plug-in of
/// `loaderplugin.cpp`.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "loaderplugin.h"

#include "common/defines.h"
#include "common/filesystem.h"
#include "loader/shared_library.h"

#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>

namespace WasmEdge {
namespace LoaderPluginTest {

/// A path in the working directory that no other run uses.
inline std::filesystem::path makePath(const std::string &Suffix) {
  static uint32_t Count = 0;
  const auto Time = std::chrono::steady_clock::now().time_since_epoch();
  return u8path("./loader-" + std::to_string(Time.count()) + "-" +
                std::to_string(Count++) + Suffix);
}

/// A copy of a test library. Its file, its state, and its plug-in name are new,
/// because the loader keeps its results for the life of the process.
class TestPlugin {
public:
  explicit TestPlugin(const std::string &Library)
      : TestPlugin(Library, makePath(WASMEDGE_LIB_EXTENSION)) {}
  TestPlugin(const std::string &Library, std::filesystem::path Path)
      : File(std::move(Path)), Lib(std::make_shared<Loader::SharedLibrary>()) {
    // The registry of the plug-ins keeps the name.
    static auto &Names = *new std::deque<std::string>;
    std::error_code Error;
    std::filesystem::copy_file(
        u8path("./" WASMEDGE_LIB_PREFIX + Library + WASMEDGE_LIB_EXTENSION),
        File, Error);
    if (!Error && Lib->load(File)) {
      if (auto Get = Lib->get<Control *()>("getLoaderPluginControl")) {
        Seams = Get();
        Name = Names.emplace_back(u8string(makePath("").filename())).c_str();
        *Seams->Name = Name;
      }
    }
  }
  ~TestPlugin() {
    Lib.reset();
    std::error_code Error;
    std::filesystem::remove(File, Error);
  }
  TestPlugin(const TestPlugin &) = delete;
  TestPlugin &operator=(const TestPlugin &) = delete;

  explicit operator bool() const { return Seams != nullptr; }
  Control *operator->() const { return Seams; }
  const std::filesystem::path &getPath() const { return File; }
  const char *getName() const { return Name; }
  template <typename T> auto get(const char *Symbol) {
    return Lib->get<T>(Symbol);
  }
  /// Drop the handle of the test. The seams then exist only while the loader
  /// keeps the library.
  void release() { Lib->unload(); }
  /// Keep the library until the process exits, for a descriptor that the test
  /// registers itself.
  void keep() { Lib->detach(); }

private:
  std::filesystem::path File;
  std::shared_ptr<Loader::SharedLibrary> Lib;
  Control *Seams = nullptr;
  const char *Name = nullptr;
};

#define TEST_PLUGIN(Plug, ...)                                                 \
  LoaderPluginTest::TestPlugin Plug{__VA_ARGS__};                              \
  ASSERT_TRUE(Plug) << "the library cannot be loaded";                         \
  static_assert(true)

/// `F` as a callback, which does not own it.
template <typename Fn> Callback makeCallback(Fn &F) {
  return {[](void *Data) { (*static_cast<Fn *>(Data))(); }, &F};
}

} // namespace LoaderPluginTest
} // namespace WasmEdge
