// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/defines.h"
#if WASMEDGE_OS_MACOS
#include "host/wasi/environ.h"
#include "host/wasi/inode.h"
#include <cstdint>
#include <gtest/gtest.h>
#include <vector>

TEST(MacOSTest, VectorLimits) {
  // Test vector validation before performing I/O.
  //
  //   1.  More vectors than the native array can hold.
  //   2.  Aggregate byte count exceeds the WASI size limit by one.

  using namespace WasmEdge;
  using namespace WasmEdge::Host::WASI;
  auto File = INode::open("/dev/null", {}, {}, VFS::Write);
  ASSERT_TRUE(File);
  const auto &Node = *File;
  __wasi_size_t Written = 0;

  // Excess vector count.
  {
    std::vector<Span<const uint8_t>> Vectors(kIOVMax + 1);
    const auto Res = Node.fdWrite(Vectors, Written);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), __WASI_ERRNO_INVAL);
  }

  // Reuse the same buffer to reach 2^32 bytes.
  {
    std::vector<uint8_t> Buffer((uint64_t{1} << 32) / kIOVMax);
    std::vector<Span<const uint8_t>> Vectors(kIOVMax, Buffer);
    const auto Res = Node.fdWrite(Vectors, Written);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), __WASI_ERRNO_OVERFLOW);
  }
}
#endif
