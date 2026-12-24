// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "common/errcode.h"
#include "common/span.h"
#include "common/types.h"
#include "linker/link_graph.h"

#include <cstdint>
#include <llvm/Support/raw_ostream.h>
#include <memory>
#include <string_view>
#include <vector>

namespace WasmEdge {
namespace LLVM {
namespace Linker {

class Writer {
public:
  explicit Writer(int FileDescriptor);
  explicit Writer(std::vector<Byte> &Buffer) noexcept : Buffer(&Buffer) {}
  explicit Writer(uint64_t &Counter) noexcept : Counter(&Counter) {}
  Writer(Writer &&) = delete;
  Writer(const Writer &) = delete;
  Writer &operator=(Writer &&) = delete;
  Writer &operator=(const Writer &) = delete;
  ~Writer();

  Expect<void> writeByte(uint8_t Data);
  Expect<void> writeULEB(uint64_t Data);
  Expect<void> writeU32(uint32_t Data) { return writeULEB(Data); }
  Expect<void> writeU64(uint64_t Data) { return writeULEB(Data); }
  Expect<void> writeLengthPrefixed(Span<const Byte> Data);
  Expect<void> writeName(std::string_view Data);
  Expect<void> write(Span<const Byte> Data);
  Expect<void> writeZeros(uint64_t Count);
  Expect<void> flush();
  Expect<void> close();

private:
  Expect<void> writeRaw(const char *Data, size_t Size);
  Expect<void> count(uint64_t Size);

  std::unique_ptr<llvm::raw_fd_ostream> DescriptorStream;
  std::vector<Byte> *Buffer = nullptr;
  uint64_t *Counter = nullptr;
  bool Closed = false;
};

LinkExpect<void> writeImage(Writer &Output, Span<const Byte> Bytes,
                            std::string_view Format);
LinkExpect<std::vector<const Symbol *>>
getSortedUniqueExports(const LinkGraph &Graph);

} // namespace Linker
} // namespace LLVM
} // namespace WasmEdge
