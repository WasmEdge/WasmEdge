// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "loader/aot_section.h"
#include "common/spdlog.h"
#include "system/allocator.h"

#include <limits>

#if (WASMEDGE_OS_LINUX && !defined(__ARM_EABI__)) || WASMEDGE_OS_MACOS
extern "C" {
extern void __register_frame(void *);
extern void __deregister_frame(void *);
}
#endif

using namespace std::literals;

namespace {
uint64_t roundDownPageBoundary(const uint64_t Value,
                               const uint64_t PageSize) noexcept {
  return Value & ~(PageSize - 1);
}
uint64_t roundUpPageBoundary(const uint64_t Value,
                             const uint64_t PageSize) noexcept {
  return roundDownPageBoundary(Value + PageSize - 1, PageSize);
}
} // namespace

namespace WasmEdge::Loader {

Expect<void> AOTSection::load(const AST::AOTSection &AOTSec) noexcept {
  unload();
  const uint64_t PageSize = Allocator::chunk_page_size();
  for (const auto &Section : AOTSec.getSections()) {
    const auto Offset = std::get<1>(Section);
    const auto Size = std::get<2>(Section);
    if (Size > std::numeric_limits<size_t>::max() - PageSize ||
        Offset > std::numeric_limits<size_t>::max() - PageSize - Size) {
      spdlog::error(ErrCode::Value::IntegerTooLarge);
      spdlog::error("    AOT section exceeds the address space."sv);
      return Unexpect(ErrCode::Value::IntegerTooLarge);
    }
    BinarySize = std::max(BinarySize, Offset + Size);
  }
  BinarySize = roundUpPageBoundary(BinarySize, PageSize);

  // The symbol addresses are offsets into the binary about to be mapped, and
  // are dereferenced without any further check, so reject the out-of-range
  // ones here.
  if (!checkAccessBound(AOTSec.getIntrinsicsAddress(),
                        sizeof(const IntrinsicsTable *))) {
    spdlog::error(ErrCode::Value::IntegerTooLarge);
    spdlog::error("    AOT intrinsics address out of range."sv);
    return Unexpect(ErrCode::Value::IntegerTooLarge);
  }
  for (const auto Address : AOTSec.getTypesAddress()) {
    if (!checkAccessBound(Address, 1)) {
      spdlog::error(ErrCode::Value::IntegerTooLarge);
      spdlog::error("    AOT type address out of range."sv);
      return Unexpect(ErrCode::Value::IntegerTooLarge);
    }
  }
  for (const auto Address : AOTSec.getCodesAddress()) {
    if (!checkAccessBound(Address, 1)) {
      spdlog::error(ErrCode::Value::IntegerTooLarge);
      spdlog::error("    AOT code address out of range."sv);
      return Unexpect(ErrCode::Value::IntegerTooLarge);
    }
  }

  Binary = Allocator::allocate_chunk(BinarySize);
  if (unlikely(!Binary)) {
    spdlog::error(ErrCode::Value::MemoryOutOfBounds);
    return Unexpect(ErrCode::Value::MemoryOutOfBounds);
  }

  std::vector<std::pair<uint8_t *, uint64_t>> ExecutableRanges;
  for (const auto &Section : AOTSec.getSections()) {
    const auto Offset = std::get<1>(Section);
    const auto Size = std::get<2>(Section);
    const auto &Content = std::get<3>(Section);
    if (Size > BinarySize || Offset > BinarySize ||
        Offset + Size > BinarySize || Content.size() > Size) {
      unload();
      return Unexpect(ErrCode::Value::IntegerTooLarge);
    }
    std::copy(Content.begin(), Content.end(), Binary + Offset);
    switch (std::get<0>(Section)) {
    case 1: { // Text
      const auto O = roundDownPageBoundary(Offset, PageSize);
      const auto S = roundUpPageBoundary(Size + (Offset - O), PageSize);
      ExecutableRanges.emplace_back(Binary + O, S);
      break;
    }
    case 2: // Data
      break;
    case 3: // BSS
      break;
#if WASMEDGE_OS_LINUX
    case 4: // EHFrame
      EHFrameAddress = reinterpret_cast<void *>(Binary + Offset);
      break;
#elif WASMEDGE_OS_MACOS
    case 4: // EHFrame
      EHFrameAddress = reinterpret_cast<uint8_t *>(Binary + Offset);
      EHFrameSize = Size;
      break;
#elif WASMEDGE_OS_WINDOWS
    case 4: // PData
      PDataAddress = reinterpret_cast<void *>(Binary + Offset);
      PDataSize =
          static_cast<uint32_t>(Size / sizeof(winapi::RUNTIME_FUNCTION_));
      break;
#endif
    default:
      unload();
      return Unexpect(ErrCode::Value::IntegerTooLarge);
    }
  }

  for (const auto &[Pointer, Size] : ExecutableRanges) {
    if (!Allocator::set_chunk_executable(Pointer, Size)) {
      spdlog::error(ErrCode::Value::MemoryOutOfBounds);
      spdlog::error("    set_chunk_executable failed:{}"sv,
                    std::strerror(errno));
      unload();
      return Unexpect(ErrCode::Value::MemoryOutOfBounds);
    }
  }

  IntrinsicsAddress = AOTSec.getIntrinsicsAddress();
  TypesAddress = AOTSec.getTypesAddress();
  CodesAddress = AOTSec.getCodesAddress();

  Registered = true;
#if WASMEDGE_OS_LINUX
#if !defined(__ARM_EABI__)
  if (EHFrameAddress) {
    __register_frame(EHFrameAddress);
  }
#endif
#elif WASMEDGE_OS_MACOS
  if (EHFrameAddress) {
    auto Iter = EHFrameAddress;
    const auto End = EHFrameAddress + EHFrameSize;

    while (End - Iter > 4) {
      const uint32_t Length = *reinterpret_cast<const uint32_t *>(Iter);
      if (Length == 0 || Length > static_cast<uint64_t>(End - Iter) - 4) {
        break;
      }
      if (Iter != EHFrameAddress) {
        __register_frame(Iter);
      }
      Iter += Length + 4;
    }
  }
#elif WASMEDGE_OS_WINDOWS
  if (PDataSize != 0) {
    winapi::RtlAddFunctionTable(
        static_cast<winapi::PRUNTIME_FUNCTION_>(PDataAddress), PDataSize,
        reinterpret_cast<winapi::ULONG_PTR_>(Binary));
  }
#endif

  return {};
}

void AOTSection::unload() noexcept {
  if (Binary) {
#if WASMEDGE_OS_LINUX
#if !defined(__ARM_EABI__)
    if (Registered && EHFrameAddress) {
      __deregister_frame(EHFrameAddress);
    }
#endif
#elif WASMEDGE_OS_MACOS
    if (Registered && EHFrameAddress) {
      auto Iter = EHFrameAddress;
      const auto End = EHFrameAddress + EHFrameSize;

      while (End - Iter > 4) {
        const uint32_t Length = *reinterpret_cast<const uint32_t *>(Iter);
        if (Length == 0 || Length > static_cast<uint64_t>(End - Iter) - 4) {
          break;
        }
        if (Iter != EHFrameAddress) {
          __deregister_frame(Iter);
        }
        Iter += Length + 4;
      }
    }
#elif WASMEDGE_OS_WINDOWS
    if (Registered && PDataSize != 0) {
      winapi::RtlDeleteFunctionTable(
          static_cast<winapi::PRUNTIME_FUNCTION_>(PDataAddress));
    }
#endif
    Allocator::set_chunk_readable_writable(Binary, BinarySize);
    Allocator::release_chunk(Binary, BinarySize);
    Binary = nullptr;
  }
  BinarySize = 0;
  Registered = false;
#if WASMEDGE_OS_LINUX
  EHFrameAddress = nullptr;
#elif WASMEDGE_OS_MACOS
  EHFrameAddress = nullptr;
  EHFrameSize = 0;
#elif WASMEDGE_OS_WINDOWS
  PDataAddress = nullptr;
  PDataSize = 0;
#endif
}

} // namespace WasmEdge::Loader
