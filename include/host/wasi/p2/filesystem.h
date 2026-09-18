// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/host/wasi/p2/filesystem.h - wasi:filesystem host ---------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the host component instances of `wasi:filesystem@0.2.12`.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/component_valtype.h"
#include "common/component_variant.h"
#include "common/errcode.h"
#include "common/expected.h"
#include "host/wasi/component/filesystem.h"
#include "host/wasi/environ.h"
#include "host/wasi/p2/clocks.h"
#include "host/wasi/p2/io.h"
#include "host/wasi/vinode.h"
#include "runtime/component/callingframe.h"
#include "runtime/component/hostfunc.h"
#include "runtime/component/wit.h"
#include "runtime/instance/component/component.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace WasmEdge {
namespace Host {
namespace WasiP2 {

/// `descriptor-type`
enum class DescriptorType : uint32_t {
  Unknown,
  BlockDevice,
  CharacterDevice,
  Directory,
  Fifo,
  SymbolicLink,
  RegularFile,
  Socket,
};

/// `descriptor-stat`
struct DescriptorStat {
  DescriptorType Type = DescriptorType::Unknown;
  uint64_t LinkCount = 0;
  uint64_t Size = 0;
  std::optional<Datetime> DataAccess;
  std::optional<Datetime> DataModification;
  std::optional<Datetime> StatusChange;
};

enum class NewTimestampKind : uint32_t { NoChange, Now, Timestamp };

/// `new-timestamp`
struct NewTimestamp {
  /// The preview-1 timestamp: the value given, else 0; none for a value
  /// that does not fit.
  std::optional<__wasi_timestamp_t> getNanos() const noexcept {
    return Kind == NewTimestampKind::Timestamp ? Value.getNanos()
                                               : __wasi_timestamp_t(0);
  }
  /// The preview-1 flag bits of this timestamp as the access or modify time.
  uint32_t getFstFlags(bool IsAccess) const noexcept {
    if (Kind == NewTimestampKind::Now) {
      return IsAccess ? __WASI_FSTFLAGS_ATIM_NOW : __WASI_FSTFLAGS_MTIM_NOW;
    }
    if (Kind == NewTimestampKind::Timestamp) {
      return IsAccess ? __WASI_FSTFLAGS_ATIM : __WASI_FSTFLAGS_MTIM;
    }
    return 0;
  }

  NewTimestampKind Kind = NewTimestampKind::NoChange;
  Datetime Value;
};

/// `directory-entry`
struct DirectoryEntry {
  DescriptorType Type = DescriptorType::Unknown;
  std::string Name;
};

/// `directory-entry-stream`: the entries of a directory, read when the
/// stream is made.
struct DirectoryEntryStream {
  std::vector<DirectoryEntry> Entries;
  size_t Next = 0;
};

template <typename T> using FsResult = Expected<T, WasiComponent::FsErrorCode>;

} // namespace WasiP2
} // namespace Host

namespace Runtime {
namespace Component {

template <>
struct Wit<Host::WasiP2::DescriptorType>
    : WitEnum<Host::WasiP2::DescriptorType> {
  static constexpr const char *Labels[] = {
      "unknown", "block-device",  "character-device", "directory",
      "fifo",    "symbolic-link", "regular-file",     "socket"};
};

template <>
struct Wit<Host::WasiComponent::FsErrorCode>
    : WitEnum<Host::WasiComponent::FsErrorCode> {
  static constexpr const char *Labels[] = {"access",
                                           "would-block",
                                           "already",
                                           "bad-descriptor",
                                           "busy",
                                           "deadlock",
                                           "quota",
                                           "exist",
                                           "file-too-large",
                                           "illegal-byte-sequence",
                                           "in-progress",
                                           "interrupted",
                                           "invalid",
                                           "io",
                                           "is-directory",
                                           "loop",
                                           "too-many-links",
                                           "message-size",
                                           "name-too-long",
                                           "no-device",
                                           "no-entry",
                                           "no-lock",
                                           "insufficient-memory",
                                           "insufficient-space",
                                           "not-directory",
                                           "not-empty",
                                           "not-recoverable",
                                           "unsupported",
                                           "no-tty",
                                           "no-such-device",
                                           "overflow",
                                           "not-permitted",
                                           "pipe",
                                           "read-only",
                                           "invalid-seek",
                                           "text-file-busy",
                                           "cross-device"};
};

template <> struct Wit<Host::WasiP2::DescriptorStat> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return WitRecord::type(
        Mint, {{"type", Wit<Host::WasiP2::DescriptorType>::type(Mint)},
               {"link-count", Wit<uint64_t>::type(Mint)},
               {"size", Wit<uint64_t>::type(Mint)},
               {"data-access-timestamp",
                Wit<std::optional<Host::WasiP2::Datetime>>::type(Mint)},
               {"data-modification-timestamp",
                Wit<std::optional<Host::WasiP2::Datetime>>::type(Mint)},
               {"status-change-timestamp",
                Wit<std::optional<Host::WasiP2::Datetime>>::type(Mint)}});
  }
  static Host::WasiP2::DescriptorStat from(const ComponentValVariant &Val) {
    auto Fields = WitRecord::fields(Val);
    Host::WasiP2::DescriptorStat Stat;
    Stat.Type = Wit<Host::WasiP2::DescriptorType>::from(Fields[0]);
    Stat.LinkCount = Wit<uint64_t>::from(Fields[1]);
    Stat.Size = Wit<uint64_t>::from(Fields[2]);
    Stat.DataAccess =
        Wit<std::optional<Host::WasiP2::Datetime>>::from(Fields[3]);
    Stat.DataModification =
        Wit<std::optional<Host::WasiP2::Datetime>>::from(Fields[4]);
    Stat.StatusChange =
        Wit<std::optional<Host::WasiP2::Datetime>>::from(Fields[5]);
    return Stat;
  }
  static ComponentValVariant
  into(Host::WasiP2::DescriptorStat &&Stat) noexcept {
    return WitRecord::into({Wit<Host::WasiP2::DescriptorType>::into(Stat.Type),
                            Wit<uint64_t>::into(Stat.LinkCount),
                            Wit<uint64_t>::into(Stat.Size),
                            Wit<std::optional<Host::WasiP2::Datetime>>::into(
                                std::move(Stat.DataAccess)),
                            Wit<std::optional<Host::WasiP2::Datetime>>::into(
                                std::move(Stat.DataModification)),
                            Wit<std::optional<Host::WasiP2::Datetime>>::into(
                                std::move(Stat.StatusChange))});
  }
};

template <> struct Wit<Host::WasiP2::NewTimestamp> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return WitVariant::type(
        Mint, {{"no-change", std::nullopt},
               {"now", std::nullopt},
               {"timestamp", Wit<Host::WasiP2::Datetime>::type(Mint)}});
  }
  static Host::WasiP2::NewTimestamp from(const ComponentValVariant &Val) {
    const auto &Variant = WitVariant::value(Val);
    Host::WasiP2::NewTimestamp Time;
    Time.Kind = static_cast<Host::WasiP2::NewTimestampKind>(Variant.Case);
    if (Time.Kind == Host::WasiP2::NewTimestampKind::Timestamp &&
        Variant.Payload) {
      Time.Value = Wit<Host::WasiP2::Datetime>::from(*Variant.Payload);
    }
    return Time;
  }
  static ComponentValVariant into(Host::WasiP2::NewTimestamp &&Time) noexcept {
    if (Time.Kind == Host::WasiP2::NewTimestampKind::Timestamp) {
      return WitVariant::into(
          static_cast<uint32_t>(Time.Kind),
          Wit<Host::WasiP2::Datetime>::into(std::move(Time.Value)));
    }
    return WitVariant::into(static_cast<uint32_t>(Time.Kind));
  }
};

template <> struct Wit<Host::WasiP2::DirectoryEntry> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return WitRecord::type(
        Mint, {{"type", Wit<Host::WasiP2::DescriptorType>::type(Mint)},
               {"name", Wit<std::string>::type(Mint)}});
  }
  static Host::WasiP2::DirectoryEntry from(const ComponentValVariant &Val) {
    auto Fields = WitRecord::fields(Val);
    return {Wit<Host::WasiP2::DescriptorType>::from(Fields[0]),
            Wit<std::string>::from(Fields[1])};
  }
  static ComponentValVariant
  into(Host::WasiP2::DirectoryEntry &&Entry) noexcept {
    return WitRecord::into({Wit<Host::WasiP2::DescriptorType>::into(Entry.Type),
                            Wit<std::string>::into(std::move(Entry.Name))});
  }
};

} // namespace Component
} // namespace Runtime

namespace Host {
namespace WasiP2 {

/// The base of the `descriptor` methods: the table their `self` names.
template <typename T> class DescriptorMethod : public IoFunction<T> {
public:
  DescriptorMethod(
      IoHost &HostIo,
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : IoFunction<T>(HostIo), Table(Descriptors) {}

protected:
  Runtime::Component::ResourceTable<WASI::VINode,
                                    WasiComponent::DescriptorHolder> &Table;
};

/// `[method]descriptor.read-via-stream`
class DescriptorReadViaStream
    : public DescriptorMethod<DescriptorReadViaStream> {
public:
  static constexpr const char *ParamNames[] = {"self", "offset"};
  DescriptorReadViaStream(
      IoHost &HostIo,
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(HostIo, Descriptors) {}
  Expect<FsResult<Runtime::Component::Own<InputStream>>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self, uint64_t Offset);
};

/// `[method]descriptor.write-via-stream`
class DescriptorWriteViaStream
    : public DescriptorMethod<DescriptorWriteViaStream> {
public:
  static constexpr const char *ParamNames[] = {"self", "offset"};
  DescriptorWriteViaStream(
      IoHost &HostIo,
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(HostIo, Descriptors) {}
  Expect<FsResult<Runtime::Component::Own<OutputStream>>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self, uint64_t Offset);
};

/// `[method]descriptor.append-via-stream`
class DescriptorAppendViaStream
    : public DescriptorMethod<DescriptorAppendViaStream> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  DescriptorAppendViaStream(
      IoHost &HostIo,
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(HostIo, Descriptors) {}
  Expect<FsResult<Runtime::Component::Own<OutputStream>>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self);
};

/// `[method]descriptor.advise`
class DescriptorAdvise : public DescriptorMethod<DescriptorAdvise> {
public:
  static constexpr const char *ParamNames[] = {"self", "offset", "length",
                                               "advice"};
  DescriptorAdvise(
      IoHost &HostIo,
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(HostIo, Descriptors) {}
  Expect<FsResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self, uint64_t Offset,
       uint64_t Length, WasiComponent::Advice Advice);
};

/// `[method]descriptor.sync-data`
class DescriptorSyncData : public DescriptorMethod<DescriptorSyncData> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  DescriptorSyncData(
      IoHost &HostIo,
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(HostIo, Descriptors) {}
  Expect<FsResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self);
};

/// `[method]descriptor.get-flags`
class DescriptorGetFlags : public DescriptorMethod<DescriptorGetFlags> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  DescriptorGetFlags(
      IoHost &HostIo,
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(HostIo, Descriptors) {}
  Expect<FsResult<WasiComponent::DescriptorFlags>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self);
};

/// `[method]descriptor.get-type`
class DescriptorGetType : public DescriptorMethod<DescriptorGetType> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  DescriptorGetType(
      IoHost &HostIo,
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(HostIo, Descriptors) {}
  Expect<FsResult<DescriptorType>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self);
};

/// `[method]descriptor.set-size`
class DescriptorSetSize : public DescriptorMethod<DescriptorSetSize> {
public:
  static constexpr const char *ParamNames[] = {"self", "size"};
  DescriptorSetSize(
      IoHost &HostIo,
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(HostIo, Descriptors) {}
  Expect<FsResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self, uint64_t Size);
};

/// `[method]descriptor.set-times`
class DescriptorSetTimes : public DescriptorMethod<DescriptorSetTimes> {
public:
  static constexpr const char *ParamNames[] = {"self", "data-access-timestamp",
                                               "data-modification-timestamp"};
  DescriptorSetTimes(
      IoHost &HostIo,
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(HostIo, Descriptors) {}
  Expect<FsResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self, NewTimestamp Access,
       NewTimestamp Modification);
};

/// `[method]descriptor.read`
class DescriptorRead : public DescriptorMethod<DescriptorRead> {
public:
  static constexpr const char *ParamNames[] = {"self", "length", "offset"};
  DescriptorRead(
      IoHost &HostIo,
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(HostIo, Descriptors) {}
  Expect<FsResult<std::tuple<std::vector<uint8_t>, bool>>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self, uint64_t Length,
       uint64_t Offset);
};

/// `[method]descriptor.write`
class DescriptorWrite : public DescriptorMethod<DescriptorWrite> {
public:
  static constexpr const char *ParamNames[] = {"self", "buffer", "offset"};
  DescriptorWrite(
      IoHost &HostIo,
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(HostIo, Descriptors) {}
  Expect<FsResult<uint64_t>> body(Runtime::Component::CallingFrame &Frame,
                                  Runtime::Component::Borrow<WASI::VINode> Self,
                                  std::vector<uint8_t> Buffer, uint64_t Offset);
};

/// `[method]descriptor.read-directory`
class DescriptorReadDirectory
    : public DescriptorMethod<DescriptorReadDirectory> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  DescriptorReadDirectory(
      IoHost &HostIo,
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors,
      Runtime::Component::ResourceTable<DirectoryEntryStream>
          &Directories) noexcept
      : DescriptorMethod(HostIo, Descriptors), Directories(Directories) {}
  Expect<FsResult<Runtime::Component::Own<DirectoryEntryStream>>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self);

private:
  Runtime::Component::ResourceTable<DirectoryEntryStream> &Directories;
};

/// `[method]descriptor.sync`
class DescriptorSync : public DescriptorMethod<DescriptorSync> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  DescriptorSync(
      IoHost &HostIo,
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(HostIo, Descriptors) {}
  Expect<FsResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self);
};

/// `[method]descriptor.create-directory-at`
class DescriptorCreateDirectoryAt
    : public DescriptorMethod<DescriptorCreateDirectoryAt> {
public:
  static constexpr const char *ParamNames[] = {"self", "path"};
  DescriptorCreateDirectoryAt(
      IoHost &HostIo,
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(HostIo, Descriptors) {}
  Expect<FsResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self, std::string Path);
};

/// `[method]descriptor.stat`
class DescriptorStatFunc : public DescriptorMethod<DescriptorStatFunc> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  DescriptorStatFunc(
      IoHost &HostIo,
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(HostIo, Descriptors) {}
  Expect<FsResult<DescriptorStat>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self);
};

/// `[method]descriptor.stat-at`
class DescriptorStatAt : public DescriptorMethod<DescriptorStatAt> {
public:
  static constexpr const char *ParamNames[] = {"self", "path-flags", "path"};
  DescriptorStatAt(
      IoHost &HostIo,
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(HostIo, Descriptors) {}
  Expect<FsResult<DescriptorStat>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self,
       WasiComponent::PathFlags Flags, std::string Path);
};

/// `[method]descriptor.set-times-at`
class DescriptorSetTimesAt : public DescriptorMethod<DescriptorSetTimesAt> {
public:
  static constexpr const char *ParamNames[] = {"self", "path-flags", "path",
                                               "data-access-timestamp",
                                               "data-modification-timestamp"};
  DescriptorSetTimesAt(
      IoHost &HostIo,
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(HostIo, Descriptors) {}
  Expect<FsResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self,
       WasiComponent::PathFlags Flags, std::string Path, NewTimestamp Access,
       NewTimestamp Modification);
};

/// `[method]descriptor.link-at`
class DescriptorLinkAt : public DescriptorMethod<DescriptorLinkAt> {
public:
  static constexpr const char *ParamNames[] = {
      "self", "old-path-flags", "old-path", "new-descriptor", "new-path"};
  DescriptorLinkAt(
      IoHost &HostIo,
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(HostIo, Descriptors) {}
  Expect<FsResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self,
       WasiComponent::PathFlags Flags, std::string OldPath,
       Runtime::Component::Borrow<WASI::VINode> NewDescriptor,
       std::string NewPath);
};

/// `[method]descriptor.open-at`
class DescriptorOpenAt : public DescriptorMethod<DescriptorOpenAt> {
public:
  static constexpr const char *ParamNames[] = {"self", "path-flags", "path",
                                               "open-flags", "flags"};
  DescriptorOpenAt(
      IoHost &HostIo,
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(HostIo, Descriptors) {}
  Expect<FsResult<Runtime::Component::Own<WASI::VINode>>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self,
       WasiComponent::PathFlags Flags, std::string Path,
       WasiComponent::OpenFlags Open, WasiComponent::DescriptorFlags Access);
};

/// `[method]descriptor.readlink-at`
class DescriptorReadlinkAt : public DescriptorMethod<DescriptorReadlinkAt> {
public:
  static constexpr const char *ParamNames[] = {"self", "path"};
  DescriptorReadlinkAt(
      IoHost &HostIo,
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(HostIo, Descriptors) {}
  Expect<FsResult<std::string>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self, std::string Path);
};

/// `[method]descriptor.remove-directory-at`
class DescriptorRemoveDirectoryAt
    : public DescriptorMethod<DescriptorRemoveDirectoryAt> {
public:
  static constexpr const char *ParamNames[] = {"self", "path"};
  DescriptorRemoveDirectoryAt(
      IoHost &HostIo,
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(HostIo, Descriptors) {}
  Expect<FsResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self, std::string Path);
};

/// `[method]descriptor.rename-at`
class DescriptorRenameAt : public DescriptorMethod<DescriptorRenameAt> {
public:
  static constexpr const char *ParamNames[] = {"self", "old-path",
                                               "new-descriptor", "new-path"};
  DescriptorRenameAt(
      IoHost &HostIo,
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(HostIo, Descriptors) {}
  Expect<FsResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self, std::string OldPath,
       Runtime::Component::Borrow<WASI::VINode> NewDescriptor,
       std::string NewPath);
};

/// `[method]descriptor.symlink-at`
class DescriptorSymlinkAt : public DescriptorMethod<DescriptorSymlinkAt> {
public:
  static constexpr const char *ParamNames[] = {"self", "old-path", "new-path"};
  DescriptorSymlinkAt(
      IoHost &HostIo,
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(HostIo, Descriptors) {}
  Expect<FsResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self, std::string OldPath,
       std::string NewPath);
};

/// `[method]descriptor.unlink-file-at`
class DescriptorUnlinkFileAt : public DescriptorMethod<DescriptorUnlinkFileAt> {
public:
  static constexpr const char *ParamNames[] = {"self", "path"};
  DescriptorUnlinkFileAt(
      IoHost &HostIo,
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(HostIo, Descriptors) {}
  Expect<FsResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self, std::string Path);
};

/// `[method]descriptor.is-same-object`
class DescriptorIsSameObject : public DescriptorMethod<DescriptorIsSameObject> {
public:
  static constexpr const char *ParamNames[] = {"self", "other"};
  DescriptorIsSameObject(
      IoHost &HostIo,
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(HostIo, Descriptors) {}
  Expect<bool> body(Runtime::Component::CallingFrame &Frame,
                    Runtime::Component::Borrow<WASI::VINode> Self,
                    Runtime::Component::Borrow<WASI::VINode> Other);
};

/// `[method]descriptor.metadata-hash`
class DescriptorMetadataHash : public DescriptorMethod<DescriptorMetadataHash> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  DescriptorMetadataHash(
      IoHost &HostIo,
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(HostIo, Descriptors) {}
  Expect<FsResult<WasiComponent::MetadataHashValue>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self);
};

/// `[method]descriptor.metadata-hash-at`
class DescriptorMetadataHashAt
    : public DescriptorMethod<DescriptorMetadataHashAt> {
public:
  static constexpr const char *ParamNames[] = {"self", "path-flags", "path"};
  DescriptorMetadataHashAt(
      IoHost &HostIo,
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(HostIo, Descriptors) {}
  Expect<FsResult<WasiComponent::MetadataHashValue>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self,
       WasiComponent::PathFlags Flags, std::string Path);
};

/// `[method]directory-entry-stream.read-directory-entry`
class ReadDirectoryEntry
    : public Runtime::Component::HostFunction<ReadDirectoryEntry> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  ReadDirectoryEntry(Runtime::Component::ResourceTable<DirectoryEntryStream>
                         &Directories) noexcept
      : Directories(Directories) {}
  Expect<FsResult<std::optional<DirectoryEntry>>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<DirectoryEntryStream> Self);

private:
  Runtime::Component::ResourceTable<DirectoryEntryStream> &Directories;
};

/// `filesystem-error-code: func(err: borrow<error>) -> option<error-code>`
class FilesystemErrorCode : public IoFunction<FilesystemErrorCode> {
public:
  static constexpr const char *ParamNames[] = {"err"};
  FilesystemErrorCode(IoHost &HostIo) noexcept : IoFunction(HostIo) {}
  Expect<std::optional<WasiComponent::FsErrorCode>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<IoError> Err);
};

/// `preopens.get-directories: func() -> list<tuple<descriptor, string>>`
class GetDirectories : public Runtime::Component::HostFunction<GetDirectories> {
public:
  GetDirectories(
      WASI::Environ &HostEnv,
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : Env(HostEnv), Table(Descriptors) {}
  Expect<std::vector<
      std::tuple<Runtime::Component::Own<WASI::VINode>, std::string>>>
  body(Runtime::Component::CallingFrame &Frame);

private:
  WASI::Environ &Env;
  Runtime::Component::ResourceTable<WASI::VINode,
                                    WasiComponent::DescriptorHolder> &Table;
};

/// `wasi:filesystem/types@0.2.12`
class FilesystemTypesInstance : public Runtime::Instance::ComponentInstance {
public:
  FilesystemTypesInstance(IoHost &HostIo);
  Runtime::Component::ResourceTable<WASI::VINode,
                                    WasiComponent::DescriptorHolder> &
  getDescriptors() noexcept {
    return Descriptors;
  }

private:
  Runtime::Component::ResourceTable<WASI::VINode,
                                    WasiComponent::DescriptorHolder>
      Descriptors;
  Runtime::Component::ResourceTable<DirectoryEntryStream> Directories;
};

/// `wasi:filesystem/preopens@0.2.12`, over the descriptor resource of `types`.
class PreopensInstance : public Runtime::Instance::ComponentInstance {
public:
  PreopensInstance(WASI::Environ &HostEnv, FilesystemTypesInstance &Types);
};

/// The two instances of `wasi:filesystem@0.2.12`, `types` first.
std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newFilesystemInstances(WASI::Environ &HostEnv, IoHost &HostIo);

} // namespace WasiP2
} // namespace Host
} // namespace WasmEdge
