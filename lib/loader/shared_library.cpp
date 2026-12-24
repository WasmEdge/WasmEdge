// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "loader/shared_library.h"
#include "common/spdlog.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <optional>
#include <tuple>
#include <utility>

#if WASMEDGE_OS_WINDOWS
#include "system/winapi.h"
#elif WASMEDGE_OS_LINUX || WASMEDGE_OS_MACOS
#include <dlfcn.h>
#if WASMEDGE_OS_LINUX
#include <link.h>
#else
#include <mach-o/loader.h>
#include <mach/vm_prot.h>
#endif
#else
#error Unsupported os!
#endif

using namespace std::literals;

namespace WasmEdge::Loader {

namespace {

/// The executable parts of one image.
struct CodeSegments {
  static constexpr size_t kMax = 8;
  std::pair<uintptr_t, uintptr_t> Ranges[kMax];
  size_t Size = 0;
  bool IsComplete = true;

  void push(uintptr_t Start, uintptr_t End) noexcept {
    if (Size == kMax) {
      IsComplete = false;
      return;
    }
    Ranges[Size++] = {Start, End};
  }
};

#if WASMEDGE_OS_WINDOWS
template <typename T> T readImage(const uint8_t *Address) noexcept {
  T Value;
  std::memcpy(&Value, Address, sizeof(Value));
  return Value;
}

/// The executable sections of the image at `Base`.
CodeSegments findCodeSegments(const uint8_t *Base) noexcept {
  constexpr uint32_t ExecutableSection = 0x20000000;
  CodeSegments Segments;
  const auto *const Headers = Base + readImage<uint32_t>(Base + 0x3C);
  const auto Count = readImage<uint16_t>(Headers + 6);
  const auto *Section = Headers + 24 + readImage<uint16_t>(Headers + 20);
  for (uint16_t I = 0; I < Count; ++I, Section += 40) {
    const auto Size = readImage<uint32_t>(Section + 8);
    const auto Offset = readImage<uint32_t>(Section + 12);
    if ((readImage<uint32_t>(Section + 36) & ExecutableSection) != 0 &&
        Size != 0) {
      const auto Start = reinterpret_cast<uintptr_t>(Base) + Offset;
      Segments.push(Start, Start + Size);
    }
  }
  return Segments;
}
#elif WASMEDGE_OS_LINUX
struct SegmentSearch {
  uintptr_t Address;
  bool IsFound;
  CodeSegments Segments;
};

int findCodeSegments(dl_phdr_info *Info, size_t, void *Data) noexcept {
  auto &Search = *static_cast<SegmentSearch *>(Data);
  bool IsImage = false;
  for (size_t I = 0; I < Info->dlpi_phnum; ++I) {
    const auto &Segment = Info->dlpi_phdr[I];
    if (Segment.p_type == PT_LOAD &&
        Search.Address - (Info->dlpi_addr + Segment.p_vaddr) <
            Segment.p_memsz) {
      IsImage = true;
    }
  }
  if (!IsImage) {
    return 0;
  }
  for (size_t I = 0; I < Info->dlpi_phnum; ++I) {
    const auto &Segment = Info->dlpi_phdr[I];
    if (Segment.p_type == PT_LOAD && (Segment.p_flags & PF_X) != 0 &&
        Segment.p_memsz != 0) {
      const uintptr_t Start = Info->dlpi_addr + Segment.p_vaddr;
      Search.Segments.push(Start, Start + Segment.p_memsz);
    }
  }
  Search.IsFound = true;
  return 1;
}
#else
/// The executable segments of the image with the address `Address`.
CodeSegments findCodeSegments(const void *Address, bool &IsFound) noexcept {
  CodeSegments Segments;
  Dl_info Info;
  IsFound = ::dladdr(Address, &Info) != 0 && Info.dli_fbase != nullptr;
  if (!IsFound) {
    return Segments;
  }
  const auto *const Header =
      static_cast<const mach_header_64 *>(Info.dli_fbase);
  const auto Base = reinterpret_cast<uintptr_t>(Header);
  const auto *Command = reinterpret_cast<const uint8_t *>(Header + 1);
  std::optional<uintptr_t> Slide;
  for (uint32_t I = 0; I < Header->ncmds; ++I) {
    const auto *const Load = reinterpret_cast<const load_command *>(Command);
    if (Load->cmd == LC_SEGMENT_64) {
      const auto *const Segment =
          reinterpret_cast<const segment_command_64 *>(Command);
      if (!Slide && Segment->fileoff == 0 && Segment->filesize != 0) {
        Slide = Base - Segment->vmaddr;
      }
      if ((Segment->initprot & VM_PROT_EXECUTE) != 0 && Segment->vmsize != 0 &&
          Slide) {
        const uintptr_t Start = Segment->vmaddr + *Slide;
        Segments.push(Start, Start + Segment->vmsize);
      }
    }
    Command += Load->cmdsize;
  }
  return Segments;
}
#endif

} // namespace

// Open so file. See "include/loader/shared_library.h".
Expect<void> SharedLibrary::load(const std::filesystem::path &Path,
                                 bool IsGuestCode) noexcept {
#if WASMEDGE_OS_WINDOWS
  Handle = winapi::LoadLibraryExW(Path.c_str(), nullptr, 0);
#else
  Handle = ::dlopen(Path.c_str(), RTLD_LAZY | RTLD_LOCAL);
#endif
  if (!Handle) {
    spdlog::error(ErrCode::Value::IllegalPath);
#if WASMEDGE_OS_WINDOWS
    const auto Code = winapi::GetLastError();
    winapi::LPSTR_ ErrorText = nullptr;
    if (winapi::FormatMessageA(winapi::FORMAT_MESSAGE_FROM_SYSTEM_ |
                                   winapi::FORMAT_MESSAGE_ALLOCATE_BUFFER_ |
                                   winapi::FORMAT_MESSAGE_IGNORE_INSERTS_,
                               nullptr, Code,
                               winapi::MAKELANGID_(winapi::LANG_NEUTRAL_,
                                                   winapi::SUBLANG_DEFAULT_),
                               reinterpret_cast<winapi::LPSTR_>(&ErrorText), 0,
                               nullptr)) {
      spdlog::error("    load library failed:{}"sv, ErrorText);
      winapi::LocalFree(ErrorText);
    } else {
      spdlog::error("    load library failed:{:x}"sv, Code);
    }
#else
    spdlog::error("    load library failed:{}"sv, ::dlerror());
#endif
    return Unexpect(ErrCode::Value::IllegalPath);
  }
  if (IsGuestCode) {
    if (auto Res = addCodeRanges(); unlikely(!Res)) {
      unload();
      return Unexpect(Res);
    }
  }
  return {};
}

Expect<void> SharedLibrary::addCodeRanges() noexcept {
#if WASMEDGE_OS_WINDOWS
  const auto Segments =
      findCodeSegments(reinterpret_cast<const uint8_t *>(Handle));
  const bool IsFound = true;
#else
  const void *const Address = ::dlsym(Handle, "version");
  if (Address == nullptr) {
    spdlog::error(ErrCode::Value::IllegalGrammar);
    return Unexpect(ErrCode::Value::IllegalGrammar);
  }
#if WASMEDGE_OS_LINUX
  SegmentSearch Search{reinterpret_cast<uintptr_t>(Address), false, {}};
  // The search holds a lock of the loader, so the registration comes after it.
  ::dl_iterate_phdr(findCodeSegments, &Search);
  const auto &Segments = Search.Segments;
  const bool IsFound = Search.IsFound;
#else
  bool IsFound = false;
  const auto Segments = findCodeSegments(Address, IsFound);
#endif
#endif
  if (!IsFound || !Segments.IsComplete) {
    spdlog::error(ErrCode::Value::IllegalGrammar);
    spdlog::error("    The code of the library cannot be found."sv);
    return Unexpect(ErrCode::Value::IllegalGrammar);
  }
  for (size_t I = 0; I < Segments.Size; ++I) {
    const auto &[Start, End] = Segments.Ranges[I];
    if (auto Res = CodeRanges.add(reinterpret_cast<const void *>(Start),
                                  reinterpret_cast<const void *>(End));
        unlikely(!Res)) {
      spdlog::error(Res.error());
      return Unexpect(Res);
    }
  }
  return {};
}

void SharedLibrary::unload() noexcept {
  CodeRanges.retire();
  if (Handle) {
#if WASMEDGE_OS_WINDOWS
    winapi::FreeLibrary(Handle);
#else
    ::dlclose(Handle);
#endif
    Handle = NativeHandle{};
  }
}

const void *SharedLibrary::getImageAddress() const noexcept {
#if WASMEDGE_OS_WINDOWS
  return Handle;
#elif WASMEDGE_OS_LINUX && !defined(__ANDROID__)
  link_map *Map = nullptr;
  if (Handle && ::dlinfo(Handle, RTLD_DI_LINKMAP, &Map) == 0) {
    return Map->l_ld;
  }
  return nullptr;
#else
  return nullptr;
#endif
}

void *SharedLibrary::getSymbolAddr(const char *Name) const noexcept {
  if (!Handle) {
    return nullptr;
  }
#if WASMEDGE_OS_WINDOWS
  return reinterpret_cast<void *>(winapi::GetProcAddress(Handle, Name));
#else
  return ::dlsym(Handle, Name);
#endif
}

} // namespace WasmEdge::Loader
