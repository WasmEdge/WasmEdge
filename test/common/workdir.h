// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/common/workdir.h - Working directory of one scope ---===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains a class that gives one scope an empty working directory.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/filesystem.h"

#include <random>
#include <string>
#include <string_view>
#include <system_error>

namespace WasmEdge {

/// Makes an empty working directory and goes back at the end of the scope.
class ScopedWorkDir {
public:
  explicit ScopedWorkDir(std::string_view Stem)
      : Origin(std::filesystem::current_path()),
        Path(std::filesystem::temp_directory_path() /
             u8path(std::string(Stem) + "-" +
                    std::to_string(std::random_device{}()))) {
    std::filesystem::create_directory(Path);
    std::filesystem::current_path(Path);
  }
  ScopedWorkDir(const ScopedWorkDir &) = delete;
  ScopedWorkDir &operator=(const ScopedWorkDir &) = delete;
  ~ScopedWorkDir() noexcept {
    std::error_code EC;
    std::filesystem::current_path(Origin, EC);
    std::filesystem::remove_all(Path, EC);
  }

  const std::filesystem::path &get() const noexcept { return Path; }

private:
  std::filesystem::path Origin, Path;
};

} // namespace WasmEdge
