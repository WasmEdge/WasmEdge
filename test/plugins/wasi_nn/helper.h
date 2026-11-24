// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "wasinnmodule.h"

#include "common/span.h"
#include "common/types.h"
#include "host/wasi/wasimodule.h"
#include "runtime/callingframe.h"
#include "runtime/instance/memory.h"
#include "runtime/instance/module.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <numeric>
#include <string>
#include <string_view>
#include <vector>

namespace WasmEdge {
namespace Host {
namespace WASINN {

class WasiWiredModule : public WasmEdge::Runtime::Instance::ModuleInstance {
public:
  using ModuleInstance::ModuleInstance;
  void wireWASIModule(const ModuleInstance *M) noexcept { setWASIModule(M); }
};

std::unique_ptr<WasiNNModule> createModule(std::string_view NNRPCURI = "");

std::vector<uint8_t> readEntireFile(const std::string &Path);

template <typename T>
void writeBinaries(WasmEdge::Runtime::Instance::MemoryInstance &MemInst,
                   WasmEdge::Span<const T> Binaries, uint32_t Ptr) noexcept {
  std::copy(Binaries.begin(), Binaries.end(), MemInst.getPointer<T *>(Ptr));
}

void writeUInt32(WasmEdge::Runtime::Instance::MemoryInstance &MemInst,
                 uint32_t Value, uint32_t &Ptr);

void writeFatPointer(WasmEdge::Runtime::Instance::MemoryInstance &MemInst,
                     uint32_t PtrVal, uint32_t PtrSize, uint32_t &Ptr);

// Writes a set_input tensor descriptor at Ptr. The dimensions start at DimPtr
// and the data follows the dimensions.
void writeTensorDescriptor(WasmEdge::Runtime::Instance::MemoryInstance &MemInst,
                           uint32_t DimPtr, uint32_t DimCount, TensorType Type,
                           uint32_t DataLength, uint32_t &Ptr);

ErrNo runHostFunc(WasmEdge::Host::WasiNNModule &NNMod,
                  const WasmEdge::Runtime::CallingFrame &CallFrame,
                  std::string_view Name,
                  std::initializer_list<WasmEdge::ValVariant> Args);

template <typename T>
std::vector<size_t> classSort(WasmEdge::Span<const T> Array) {
  std::vector<size_t> Indices(Array.size());
  std::iota(Indices.begin(), Indices.end(), 0);
  std::sort(Indices.begin(), Indices.end(),
            [&Array](size_t Left, size_t Right) -> bool {
              // Sort indices according to the corresponding array elements.
              return Array[Left] > Array[Right];
            });
  return Indices;
}

} // namespace WASINN
} // namespace Host
} // namespace WasmEdge
