// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/host/wasi/component/filesystem.h - Shared filesystem -----===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains what the 0.2 and 0.3 hosts of `wasi:filesystem` share.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/component_valtype.h"
#include "common/component_variant.h"
#include "host/wasi/environ.h"
#include "host/wasi/error.h"
#include "host/wasi/vinode.h"
#include "runtime/component/hostfunc.h"
#include "runtime/component/wit.h"
#include "wasi/api.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace Host {
namespace WasiComponent {

/// `error-code` of 0.2; 0.3 drops `would-block` and ends in `other`.
enum class FsErrorCode : uint32_t {
  Access,
  WouldBlock,
  Already,
  BadDescriptor,
  Busy,
  Deadlock,
  Quota,
  Exist,
  FileTooLarge,
  IllegalByteSequence,
  InProgress,
  Interrupted,
  Invalid,
  Io,
  IsDirectory,
  Loop,
  TooManyLinks,
  MessageSize,
  NameTooLong,
  NoDevice,
  NoEntry,
  NoLock,
  InsufficientMemory,
  InsufficientSpace,
  NotDirectory,
  NotEmpty,
  NotRecoverable,
  Unsupported,
  NoTty,
  NoSuchDevice,
  Overflow,
  NotPermitted,
  Pipe,
  ReadOnly,
  InvalidSeek,
  TextFileBusy,
  CrossDevice,
};

/// `descriptor-flags`
enum class DescriptorFlags : uint32_t {
  Read = 1U << 0,
  Write = 1U << 1,
  FileIntegritySync = 1U << 2,
  DataIntegritySync = 1U << 3,
  RequestedWriteSync = 1U << 4,
  MutateDirectory = 1U << 5,
};

/// `path-flags`
enum class PathFlags : uint32_t {
  SymlinkFollow = 1U << 0,
};

/// `open-flags`
enum class OpenFlags : uint32_t {
  Create = 1U << 0,
  Directory = 1U << 1,
  Exclusive = 1U << 2,
  Truncate = 1U << 3,
};

/// `advice`
enum class Advice : uint32_t {
  Normal,
  Sequential,
  Random,
  WillNeed,
  DontNeed,
  NoReuse,
};

/// `metadata-hash-value`
struct MetadataHashValue {
  MetadataHashValue() noexcept = default;
  MetadataHashValue(uint64_t Lower, uint64_t Upper) noexcept
      : Lower(Lower), Upper(Upper) {}
  /// The hash of the identity, the modification time and the size of a file.
  explicit MetadataHashValue(const __wasi_filestat_t &Stat) noexcept;

  uint64_t Lower = 0;
  uint64_t Upper = 0;
};

/// A descriptor: its node, and whether its flags hold `mutate-directory`.
struct DescriptorHolder {
  DescriptorHolder() noexcept = default;
  DescriptorHolder(std::nullptr_t) noexcept {}
  DescriptorHolder(std::shared_ptr<WASI::VINode> Node, bool IsMutating) noexcept
      : Node(std::move(Node)), IsMutating(IsMutating) {}

  WASI::VINode *get() const noexcept { return Node.get(); }
  explicit operator bool() const noexcept { return Node != nullptr; }

  std::shared_ptr<WASI::VINode> Node;
  bool IsMutating = false;
};

/// Whether Flags carries Bit.
template <typename T> bool hasFlag(T Flags, T Bit) noexcept {
  return (static_cast<uint32_t>(Flags) & static_cast<uint32_t>(Bit)) != 0;
}

/// The error code of a preview-1 errno.
FsErrorCode getFsError(__wasi_errno_t Errno) noexcept;

/// The error code of a transfer of file data: a file that is not open for the
/// direction is a bad descriptor.
FsErrorCode getTransferError(__wasi_errno_t Errno) noexcept;

/// The preview-1 lookup flags of Flags.
__wasi_lookupflags_t getLookupFlags(PathFlags Flags) noexcept;

/// Whether the directory Node may change what it holds.
bool isMutable(const WASI::VINode &Node) noexcept;

/// The node of the descriptor Rep of Table, or the bad-descriptor errno.
WASI::WasiExpect<std::shared_ptr<WASI::VINode>>
getNode(const Runtime::Component::ResourceTable<WASI::VINode, DescriptorHolder>
            &Table,
        uint64_t Rep) noexcept;

/// The file of the descriptor Rep for a transfer of its data; a directory is
/// the bad-descriptor errno.
WASI::WasiExpect<std::shared_ptr<WASI::VINode>> getFileNode(
    const Runtime::Component::ResourceTable<WASI::VINode, DescriptorHolder>
        &Table,
    uint64_t Rep) noexcept;

/// The directory of the descriptor Rep for a walk along Path, which holds no
/// NUL.
WASI::WasiExpect<std::shared_ptr<WASI::VINode>> getDirectoryNode(
    const Runtime::Component::ResourceTable<WASI::VINode, DescriptorHolder>
        &Table,
    uint64_t Rep, std::string_view Path) noexcept;

/// The directory of the descriptor Rep for a change along Path; one that may
/// not change is the read-only errno.
WASI::WasiExpect<std::shared_ptr<WASI::VINode>> getMutableDirectoryNode(
    const Runtime::Component::ResourceTable<WASI::VINode, DescriptorHolder>
        &Table,
    uint64_t Rep, std::string_view Path) noexcept;

/// Sync Node as `sync` does, or as `sync-data` when IsDataOnly; a file not
/// open for writing and a directory that may not change sync nothing.
WASI::WasiExpect<void> syncNode(std::shared_ptr<WASI::VINode> Node,
                                bool IsDataOnly);

/// `preopens.get-directories: func() -> list<tuple<descriptor, string>>`
class GetDirectories : public Runtime::Component::HostFunction<GetDirectories> {
public:
  GetDirectories(
      WASI::Environ &HostEnv,
      Runtime::Component::ResourceTable<WASI::VINode, DescriptorHolder>
          &Descriptors) noexcept
      : Env(HostEnv), Table(Descriptors) {}
  Expect<std::vector<
      std::tuple<Runtime::Component::Own<WASI::VINode>, std::string>>>
  body(const Runtime::Component::CallingFrame &Frame);

private:
  WASI::Environ &Env;
  Runtime::Component::ResourceTable<WASI::VINode, DescriptorHolder> &Table;
};

/// Read the entries of the directory Node after Cookie, without `.` and `..`,
/// and move Cookie past them; the result tells whether more may follow.
WASI::WasiExpect<bool> readDirectoryEntries(
    WASI::VINode &Node, __wasi_dircookie_t &Cookie,
    std::vector<std::pair<std::string, __wasi_filetype_t>> &Entries) noexcept;

/// Open Path under the directory Dir as `open-at` does.
WASI::WasiExpect<DescriptorHolder> openAt(std::shared_ptr<WASI::VINode> Dir,
                                          PathFlags Flags,
                                          std::string_view Path, OpenFlags Open,
                                          DescriptorFlags Access);

} // namespace WasiComponent
} // namespace Host

namespace Runtime {
namespace Component {

template <>
struct Wit<Host::WasiComponent::DescriptorFlags>
    : WitFlags<Host::WasiComponent::DescriptorFlags> {
  static constexpr const char *Labels[] = {"read",
                                           "write",
                                           "file-integrity-sync",
                                           "data-integrity-sync",
                                           "requested-write-sync",
                                           "mutate-directory"};
};

template <>
struct Wit<Host::WasiComponent::PathFlags>
    : WitFlags<Host::WasiComponent::PathFlags> {
  static constexpr const char *Labels[] = {"symlink-follow"};
};

template <>
struct Wit<Host::WasiComponent::OpenFlags>
    : WitFlags<Host::WasiComponent::OpenFlags> {
  static constexpr const char *Labels[] = {"create", "directory", "exclusive",
                                           "truncate"};
};

template <>
struct Wit<Host::WasiComponent::Advice> : WitEnum<Host::WasiComponent::Advice> {
  static constexpr const char *Labels[] = {
      "normal", "sequential", "random", "will-need", "dont-need", "no-reuse"};
};

template <> struct Wit<Host::WasiComponent::MetadataHashValue> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return WitRecord::type(Mint, {{"lower", Wit<uint64_t>::type(Mint)},
                                  {"upper", Wit<uint64_t>::type(Mint)}});
  }
  static Host::WasiComponent::MetadataHashValue
  from(const ComponentValVariant &Val) {
    auto Fields = WitRecord::fields(Val);
    return {Wit<uint64_t>::from(Fields[0]), Wit<uint64_t>::from(Fields[1])};
  }
  static ComponentValVariant
  into(Host::WasiComponent::MetadataHashValue &&Hash) noexcept {
    return WitRecord::into(
        {Wit<uint64_t>::into(Hash.Lower), Wit<uint64_t>::into(Hash.Upper)});
  }
};

} // namespace Component
} // namespace Runtime
} // namespace WasmEdge
