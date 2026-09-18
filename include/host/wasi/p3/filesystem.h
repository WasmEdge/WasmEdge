// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/host/wasi/p3/filesystem.h - wasi:filesystem host ---------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the host component instances of `wasi:filesystem@0.3.3`.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/component_valtype.h"
#include "common/component_variant.h"
#include "common/errcode.h"
#include "common/expected.h"
#include "host/wasi/component/filesystem.h"
#include "host/wasi/component/result.h"
#include "host/wasi/environ.h"
#include "host/wasi/p3/clocks.h"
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
namespace WasiP3 {

/// `descriptor-type`; `other` carries no name.
enum class DescriptorType : uint32_t {
  BlockDevice,
  CharacterDevice,
  Directory,
  Fifo,
  SymbolicLink,
  RegularFile,
  Socket,
  Other,
};

/// `error-code`: the shared code; `would-block` is given as `other`.
struct FsError {
  FsError() = default;
  FsError(WasiComponent::FsErrorCode Code) noexcept : Code(Code) {}

  WasiComponent::FsErrorCode Code = WasiComponent::FsErrorCode::Io;
};

/// `descriptor-stat`
struct DescriptorStat {
  DescriptorType Type;
  uint64_t LinkCount = 0;
  uint64_t Size = 0;
  std::optional<Instant> DataAccess;
  std::optional<Instant> DataModification;
  std::optional<Instant> StatusChange;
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
  Instant Value;
};

/// `directory-entry`
struct DirectoryEntry {
  DescriptorType Type;
  std::string Name;
};

template <typename T> using FsResult = Expected<T, FsError>;

} // namespace WasiP3
} // namespace Host

namespace Runtime {
namespace Component {

template <>
struct Wit<Host::WasiP3::DescriptorType>
    : WitEnumVariant<Host::WasiP3::DescriptorType> {
  static constexpr const char *Labels[] = {
      "block-device",  "character-device", "directory", "fifo",
      "symbolic-link", "regular-file",     "socket"};
};

template <> struct Wit<Host::WasiP3::FsError> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    WitVariant::Cases Cases;
    for (const char *Label : {"access",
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
                              "cross-device"}) {
      Cases.emplace_back(Label, std::nullopt);
    }
    Cases.emplace_back("other", Wit<std::optional<std::string>>::type(Mint));
    return WitVariant::type(Mint, std::move(Cases));
  }
  /// The 0.3 case index of a shared code: `would-block` has no case.
  static uint32_t getCase(Host::WasiComponent::FsErrorCode Code) noexcept {
    const auto Idx = static_cast<uint32_t>(Code);
    if (Code == Host::WasiComponent::FsErrorCode::WouldBlock) {
      return 36;
    }
    return Idx > 1 ? Idx - 1 : Idx;
  }
  static Host::WasiP3::FsError from(const ComponentValVariant &Val) {
    const uint32_t Case = WitVariant::value(Val).Case;
    if (Case >= 36) {
      return Host::WasiComponent::FsErrorCode::Io;
    }
    return static_cast<Host::WasiComponent::FsErrorCode>(Case == 0 ? 0
                                                                   : Case + 1);
  }
  static ComponentValVariant into(Host::WasiP3::FsError &&Error) noexcept {
    const uint32_t Case = getCase(Error.Code);
    if (Case == 36) {
      return WitVariant::into(Case, Wit<std::optional<std::string>>::into({}));
    }
    return WitVariant::into(Case);
  }
};

template <> struct Wit<Host::WasiP3::DescriptorStat> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return WitRecord::type(
        Mint, {{"type", Wit<Host::WasiP3::DescriptorType>::type(Mint)},
               {"link-count", Wit<uint64_t>::type(Mint)},
               {"size", Wit<uint64_t>::type(Mint)},
               {"data-access-timestamp",
                Wit<std::optional<Host::WasiP3::Instant>>::type(Mint)},
               {"data-modification-timestamp",
                Wit<std::optional<Host::WasiP3::Instant>>::type(Mint)},
               {"status-change-timestamp",
                Wit<std::optional<Host::WasiP3::Instant>>::type(Mint)}});
  }
  static Host::WasiP3::DescriptorStat from(const ComponentValVariant &Val) {
    auto Fields = WitRecord::fields(Val);
    Host::WasiP3::DescriptorStat Stat;
    Stat.Type = Wit<Host::WasiP3::DescriptorType>::from(Fields[0]);
    Stat.LinkCount = Wit<uint64_t>::from(Fields[1]);
    Stat.Size = Wit<uint64_t>::from(Fields[2]);
    Stat.DataAccess =
        Wit<std::optional<Host::WasiP3::Instant>>::from(Fields[3]);
    Stat.DataModification =
        Wit<std::optional<Host::WasiP3::Instant>>::from(Fields[4]);
    Stat.StatusChange =
        Wit<std::optional<Host::WasiP3::Instant>>::from(Fields[5]);
    return Stat;
  }
  static ComponentValVariant
  into(Host::WasiP3::DescriptorStat &&Stat) noexcept {
    return WitRecord::into(
        {Wit<Host::WasiP3::DescriptorType>::into(std::move(Stat.Type)),
         Wit<uint64_t>::into(Stat.LinkCount), Wit<uint64_t>::into(Stat.Size),
         Wit<std::optional<Host::WasiP3::Instant>>::into(
             std::move(Stat.DataAccess)),
         Wit<std::optional<Host::WasiP3::Instant>>::into(
             std::move(Stat.DataModification)),
         Wit<std::optional<Host::WasiP3::Instant>>::into(
             std::move(Stat.StatusChange))});
  }
};

template <> struct Wit<Host::WasiP3::NewTimestamp> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return WitVariant::type(
        Mint, {{"no-change", std::nullopt},
               {"now", std::nullopt},
               {"timestamp", Wit<Host::WasiP3::Instant>::type(Mint)}});
  }
  static Host::WasiP3::NewTimestamp from(const ComponentValVariant &Val) {
    const auto &Variant = WitVariant::value(Val);
    Host::WasiP3::NewTimestamp Time;
    Time.Kind = static_cast<Host::WasiP3::NewTimestampKind>(Variant.Case);
    if (Time.Kind == Host::WasiP3::NewTimestampKind::Timestamp &&
        Variant.Payload) {
      Time.Value = Wit<Host::WasiP3::Instant>::from(*Variant.Payload);
    }
    return Time;
  }
  static ComponentValVariant into(Host::WasiP3::NewTimestamp &&Time) noexcept {
    if (Time.Kind == Host::WasiP3::NewTimestampKind::Timestamp) {
      return WitVariant::into(
          static_cast<uint32_t>(Time.Kind),
          Wit<Host::WasiP3::Instant>::into(std::move(Time.Value)));
    }
    return WitVariant::into(static_cast<uint32_t>(Time.Kind));
  }
};

template <> struct Wit<Host::WasiP3::DirectoryEntry> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return WitRecord::type(
        Mint, {{"type", Wit<Host::WasiP3::DescriptorType>::type(Mint)},
               {"name", Wit<std::string>::type(Mint)}});
  }
  static Host::WasiP3::DirectoryEntry from(const ComponentValVariant &Val) {
    auto Fields = WitRecord::fields(Val);
    return {Wit<Host::WasiP3::DescriptorType>::from(Fields[0]),
            Wit<std::string>::from(Fields[1])};
  }
  static ComponentValVariant
  into(Host::WasiP3::DirectoryEntry &&Entry) noexcept {
    return WitRecord::into(
        {Wit<Host::WasiP3::DescriptorType>::into(std::move(Entry.Type)),
         Wit<std::string>::into(std::move(Entry.Name))});
  }
};

} // namespace Component
} // namespace Runtime

namespace Host {
namespace WasiP3 {

/// The base of the `descriptor` methods: the table their `self` names.
template <typename T>
class DescriptorMethod : public Runtime::Component::HostFunction<T> {
public:
  DescriptorMethod(
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors,
      bool IsAsync = true) noexcept
      : Runtime::Component::HostFunction<T>(IsAsync), Table(Descriptors) {}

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
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(Descriptors, false) {}
  void declare(const Runtime::Component::TypeMinter &Mint) noexcept override;
  Expect<std::tuple<
      Runtime::Component::Stream<uint8_t>,
      Runtime::Component::Future<FsResult<Runtime::Component::WitUnit>>>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self, uint64_t Offset);

private:
  ComponentValType ResultType;
};

/// `[method]descriptor.write-via-stream`
class DescriptorWriteViaStream
    : public DescriptorMethod<DescriptorWriteViaStream> {
public:
  static constexpr const char *ParamNames[] = {"self", "data", "offset"};
  DescriptorWriteViaStream(
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(Descriptors, false) {}
  void declare(const Runtime::Component::TypeMinter &Mint) noexcept override;
  Expect<Runtime::Component::Future<FsResult<Runtime::Component::WitUnit>>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self,
       Runtime::Component::Stream<uint8_t> Data, uint64_t Offset);

private:
  ComponentValType ResultType;
};

/// `[method]descriptor.append-via-stream`
class DescriptorAppendViaStream
    : public DescriptorMethod<DescriptorAppendViaStream> {
public:
  static constexpr const char *ParamNames[] = {"self", "data"};
  DescriptorAppendViaStream(
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(Descriptors, false) {}
  void declare(const Runtime::Component::TypeMinter &Mint) noexcept override;
  Expect<Runtime::Component::Future<FsResult<Runtime::Component::WitUnit>>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self,
       Runtime::Component::Stream<uint8_t> Data);

private:
  ComponentValType ResultType;
};

/// `[method]descriptor.advise`
class DescriptorAdvise : public DescriptorMethod<DescriptorAdvise> {
public:
  static constexpr const char *ParamNames[] = {"self", "offset", "length",
                                               "advice"};
  DescriptorAdvise(
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(Descriptors) {}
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
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(Descriptors) {}
  Expect<FsResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self);
};

/// `[method]descriptor.get-flags`
class DescriptorGetFlags : public DescriptorMethod<DescriptorGetFlags> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  DescriptorGetFlags(
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(Descriptors) {}
  Expect<FsResult<WasiComponent::DescriptorFlags>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self);
};

/// `[method]descriptor.get-type`
class DescriptorGetType : public DescriptorMethod<DescriptorGetType> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  DescriptorGetType(
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(Descriptors) {}
  Expect<FsResult<DescriptorType>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self);
};

/// `[method]descriptor.set-size`
class DescriptorSetSize : public DescriptorMethod<DescriptorSetSize> {
public:
  static constexpr const char *ParamNames[] = {"self", "size"};
  DescriptorSetSize(
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(Descriptors) {}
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
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(Descriptors) {}
  Expect<FsResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self, NewTimestamp Access,
       NewTimestamp Modification);
};

/// `[method]descriptor.read-directory`
class DescriptorReadDirectory
    : public DescriptorMethod<DescriptorReadDirectory> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  DescriptorReadDirectory(
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(Descriptors, false) {}
  void declare(const Runtime::Component::TypeMinter &Mint) noexcept override;
  Expect<std::tuple<
      Runtime::Component::Stream<DirectoryEntry>,
      Runtime::Component::Future<FsResult<Runtime::Component::WitUnit>>>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self);

private:
  ComponentValType EntryType;
  ComponentValType ResultType;
};

/// `[method]descriptor.sync`
class DescriptorSync : public DescriptorMethod<DescriptorSync> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  DescriptorSync(
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(Descriptors) {}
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
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(Descriptors) {}
  Expect<FsResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self, std::string Path);
};

/// `[method]descriptor.stat`
class DescriptorStatFunc : public DescriptorMethod<DescriptorStatFunc> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  DescriptorStatFunc(
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(Descriptors) {}
  Expect<FsResult<DescriptorStat>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self);
};

/// `[method]descriptor.stat-at`
class DescriptorStatAt : public DescriptorMethod<DescriptorStatAt> {
public:
  static constexpr const char *ParamNames[] = {"self", "path-flags", "path"};
  DescriptorStatAt(
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(Descriptors) {}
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
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(Descriptors) {}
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
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(Descriptors) {}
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
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(Descriptors) {}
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
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(Descriptors) {}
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
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(Descriptors) {}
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
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(Descriptors) {}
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
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(Descriptors) {}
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
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(Descriptors) {}
  Expect<FsResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self, std::string Path);
};

/// `[method]descriptor.is-same-object`
class DescriptorIsSameObject : public DescriptorMethod<DescriptorIsSameObject> {
public:
  static constexpr const char *ParamNames[] = {"self", "other"};
  DescriptorIsSameObject(
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(Descriptors) {}
  Expect<bool> body(Runtime::Component::CallingFrame &Frame,
                    Runtime::Component::Borrow<WASI::VINode> Self,
                    Runtime::Component::Borrow<WASI::VINode> Other);
};

/// `[method]descriptor.metadata-hash`
class DescriptorMetadataHash : public DescriptorMethod<DescriptorMetadataHash> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  DescriptorMetadataHash(
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(Descriptors) {}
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
      Runtime::Component::ResourceTable<
          WASI::VINode, WasiComponent::DescriptorHolder> &Descriptors) noexcept
      : DescriptorMethod(Descriptors) {}
  Expect<FsResult<WasiComponent::MetadataHashValue>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WASI::VINode> Self,
       WasiComponent::PathFlags Flags, std::string Path);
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

/// `wasi:filesystem/types@0.3.3`
class FilesystemTypesInstance : public Runtime::Instance::ComponentInstance {
public:
  FilesystemTypesInstance();
  Runtime::Component::ResourceTable<WASI::VINode,
                                    WasiComponent::DescriptorHolder> &
  getDescriptors() noexcept {
    return Descriptors;
  }

private:
  Runtime::Component::ResourceTable<WASI::VINode,
                                    WasiComponent::DescriptorHolder>
      Descriptors;
};

/// `wasi:filesystem/preopens@0.3.3`, over the descriptor resource of `types`.
class PreopensInstance : public Runtime::Instance::ComponentInstance {
public:
  PreopensInstance(WASI::Environ &HostEnv, FilesystemTypesInstance &Types);
};

/// The two instances of `wasi:filesystem@0.3.3`, `types` first.
std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newFilesystemInstances(WASI::Environ &HostEnv);

} // namespace WasiP3
} // namespace Host
} // namespace WasmEdge
