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
#include "host/wasi/component/env.h"
#include "host/wasi/component/fserror.h"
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

/// `descriptor-type`: a variant whose last case `other` names the type.
struct DescriptorType {
  enum Kind : uint32_t {
    BlockDevice,
    CharacterDevice,
    Directory,
    Fifo,
    SymbolicLink,
    RegularFile,
    Socket,
    Other,
  };
  Kind Case = Other;
  std::optional<std::string> Name;
};

/// `error-code`: the 0.2 cases without `would-block`, plus `other`.
struct FsError {
  FsError() = default;
  FsError(WasiComponent::FsErrorCode C) noexcept : Code(C) {}
  WasiComponent::FsErrorCode Code = WasiComponent::FsErrorCode::Io;
  std::optional<std::string> Other;
};

enum class DescriptorFlags : uint32_t {
  Read = 1U << 0,
  Write = 1U << 1,
  FileIntegritySync = 1U << 2,
  DataIntegritySync = 1U << 3,
  RequestedWriteSync = 1U << 4,
  MutateDirectory = 1U << 5,
};

enum class PathFlags : uint32_t {
  SymlinkFollow = 1U << 0,
};

/// True when Flags carries Bit.
template <typename T> bool has(T Flags, T Bit) noexcept {
  return (static_cast<uint32_t>(Flags) & static_cast<uint32_t>(Bit)) != 0;
}

/// The preview-1 lookup flags of PathFlags.
inline __wasi_lookupflags_t getLookupFlags(PathFlags Flags) noexcept {
  return has(Flags, PathFlags::SymlinkFollow)
             ? __WASI_LOOKUPFLAGS_SYMLINK_FOLLOW
             : static_cast<__wasi_lookupflags_t>(0);
}

/// Everything a descriptor may do; the open flags narrow read and write.
inline constexpr __wasi_rights_t AllRights = static_cast<__wasi_rights_t>(
    __WASI_RIGHTS_FD_DATASYNC | __WASI_RIGHTS_FD_READ | __WASI_RIGHTS_FD_SEEK |
    __WASI_RIGHTS_FD_FDSTAT_SET_FLAGS | __WASI_RIGHTS_FD_SYNC |
    __WASI_RIGHTS_FD_TELL | __WASI_RIGHTS_FD_WRITE | __WASI_RIGHTS_FD_ADVISE |
    __WASI_RIGHTS_FD_ALLOCATE | __WASI_RIGHTS_PATH_CREATE_DIRECTORY |
    __WASI_RIGHTS_PATH_CREATE_FILE | __WASI_RIGHTS_PATH_LINK_SOURCE |
    __WASI_RIGHTS_PATH_LINK_TARGET | __WASI_RIGHTS_PATH_OPEN |
    __WASI_RIGHTS_FD_READDIR | __WASI_RIGHTS_PATH_READLINK |
    __WASI_RIGHTS_PATH_RENAME_SOURCE | __WASI_RIGHTS_PATH_RENAME_TARGET |
    __WASI_RIGHTS_PATH_FILESTAT_GET | __WASI_RIGHTS_PATH_FILESTAT_SET_SIZE |
    __WASI_RIGHTS_PATH_FILESTAT_SET_TIMES | __WASI_RIGHTS_FD_FILESTAT_GET |
    __WASI_RIGHTS_FD_FILESTAT_SET_SIZE | __WASI_RIGHTS_FD_FILESTAT_SET_TIMES |
    __WASI_RIGHTS_PATH_SYMLINK | __WASI_RIGHTS_PATH_REMOVE_DIRECTORY |
    __WASI_RIGHTS_PATH_UNLINK_FILE | __WASI_RIGHTS_POLL_FD_READWRITE);

enum class OpenFlags : uint32_t {
  Create = 1U << 0,
  Directory = 1U << 1,
  Exclusive = 1U << 2,
  Truncate = 1U << 3,
};

/// The preview-1 form of an `open-at`.
struct OpenMode {
  __wasi_oflags_t OFlags;
  __wasi_rights_t Rights;
  __wasi_fdflags_t FdFlags;
};

/// How to open under the directory Dir: an open that creates or truncates
/// writes, a directory is created by no open, and a directory that gives no
/// write access takes reading opens only.
inline WASI::WasiExpect<OpenMode> getOpenMode(const WASI::VINode &Dir,
                                              OpenFlags Open,
                                              DescriptorFlags DFlags) noexcept {
  const bool IsMaking =
      has(Open, OpenFlags::Create) || has(Open, OpenFlags::Truncate);
  if (has(Open, OpenFlags::Directory) &&
      (IsMaking || has(Open, OpenFlags::Exclusive))) {
    return WASI::WasiUnexpect(__WASI_ERRNO_INVAL);
  }
  const bool IsWriting = IsMaking || has(DFlags, DescriptorFlags::Write);
  if (IsWriting && Dir.isDirectory() &&
      !Dir.can(__WASI_RIGHTS_PATH_OPEN, __WASI_RIGHTS_FD_WRITE)) {
    return WASI::WasiUnexpect(__WASI_ERRNO_PERM);
  }
  // The preview-1 open mode follows the rights that imply reading or writing.
  uint64_t Rights = AllRights;
  if (!has(DFlags, DescriptorFlags::Read)) {
    Rights &= ~static_cast<uint64_t>(__WASI_RIGHTS_FD_READ |
                                     __WASI_RIGHTS_FD_READDIR);
  }
  if (!IsWriting) {
    Rights &= ~static_cast<uint64_t>(
        __WASI_RIGHTS_FD_WRITE | __WASI_RIGHTS_FD_DATASYNC |
        __WASI_RIGHTS_FD_ALLOCATE | __WASI_RIGHTS_FD_FILESTAT_SET_SIZE);
  }
  uint32_t OFlags = 0;
  if (has(Open, OpenFlags::Create)) {
    OFlags |= __WASI_OFLAGS_CREAT;
  }
  if (has(Open, OpenFlags::Directory)) {
    OFlags |= __WASI_OFLAGS_DIRECTORY;
  }
  if (has(Open, OpenFlags::Exclusive)) {
    OFlags |= __WASI_OFLAGS_EXCL;
  }
  if (has(Open, OpenFlags::Truncate)) {
    OFlags |= __WASI_OFLAGS_TRUNC;
  }
  uint32_t FdFlags = 0;
  if (has(DFlags, DescriptorFlags::FileIntegritySync)) {
    FdFlags |= __WASI_FDFLAGS_SYNC;
  }
  if (has(DFlags, DescriptorFlags::DataIntegritySync)) {
    FdFlags |= __WASI_FDFLAGS_DSYNC;
  }
  if (has(DFlags, DescriptorFlags::RequestedWriteSync)) {
    FdFlags |= __WASI_FDFLAGS_RSYNC;
  }
  return OpenMode{static_cast<__wasi_oflags_t>(OFlags),
                  static_cast<__wasi_rights_t>(Rights),
                  static_cast<__wasi_fdflags_t>(FdFlags)};
}

enum class Advice : uint32_t {
  Normal,
  Sequential,
  Random,
  WillNeed,
  DontNeed,
  NoReuse,
};

struct DescriptorStat {
  DescriptorType Type;
  uint64_t LinkCount = 0;
  uint64_t Size = 0;
  std::optional<Instant> DataAccess;
  std::optional<Instant> DataModification;
  std::optional<Instant> StatusChange;
};

/// `new-timestamp`: no-change, now, or a given instant.
struct NewTimestamp {
  enum Kind : uint32_t { NoChange, Now, Timestamp };
  Kind Case = NoChange;
  Instant Value;

  /// The preview-1 timestamp: the value given, else 0.
  __wasi_timestamp_t nanos() const noexcept {
    return Case == Timestamp ? Value.nanos() : 0;
  }
  /// The preview-1 flag bits of this timestamp as the access or modify time.
  uint32_t fstFlags(bool IsAccess) const noexcept {
    if (Case == Now) {
      return IsAccess ? __WASI_FSTFLAGS_ATIM_NOW : __WASI_FSTFLAGS_MTIM_NOW;
    }
    if (Case == Timestamp) {
      return IsAccess ? __WASI_FSTFLAGS_ATIM : __WASI_FSTFLAGS_MTIM;
    }
    return 0;
  }
};

struct DirectoryEntry {
  DescriptorType Type;
  std::string Name;
};

struct MetadataHashValue {
  uint64_t Lower = 0;
  uint64_t Upper = 0;

  /// The hash of the identity, the modification time and the size of a file.
  static MetadataHashValue of(const __wasi_filestat_t &Stat) noexcept {
    auto Mix = [](uint64_t A, uint64_t B) noexcept {
      uint64_t Z = A + 0x9e3779b97f4a7c15ULL + (B << 1);
      Z = (Z ^ (Z >> 30)) * 0xbf58476d1ce4e5b9ULL;
      Z = (Z ^ (Z >> 27)) * 0x94d049bb133111ebULL;
      return Z ^ (Z >> 31);
    };
    return MetadataHashValue{
        Mix(Mix(Stat.dev, Stat.ino), Mix(Stat.mtim, Stat.size)),
        Mix(Mix(Stat.ino, Stat.dev), Mix(Stat.size, Stat.mtim))};
  }
};

/// The descriptors behind the `descriptor` resource.
using DescriptorTable =
    Runtime::Component::ResourceTable<WASI::VINode,
                                      std::shared_ptr<WASI::VINode>>;
using Descriptor = Runtime::Component::Borrow<WASI::VINode>;

template <typename T> using FsResult = Expected<T, FsError>;
using FsStatus = Expected<Runtime::Component::WitUnit, FsError>;

} // namespace WasiP3
} // namespace Host

namespace Runtime {
namespace Component {

template <> struct Wit<Host::WasiP3::DescriptorType> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return WitVariant::type(
        Mint, {{"block-device", std::nullopt},
               {"character-device", std::nullopt},
               {"directory", std::nullopt},
               {"fifo", std::nullopt},
               {"symbolic-link", std::nullopt},
               {"regular-file", std::nullopt},
               {"socket", std::nullopt},
               {"other", Wit<std::optional<std::string>>::type(Mint)}});
  }
  static Host::WasiP3::DescriptorType from(const ComponentValVariant &V) {
    const auto &Val = WitVariant::value(V);
    Host::WasiP3::DescriptorType T;
    T.Case = static_cast<Host::WasiP3::DescriptorType::Kind>(Val.Case);
    if (T.Case == Host::WasiP3::DescriptorType::Other && Val.Payload) {
      T.Name = Wit<std::optional<std::string>>::from(*Val.Payload);
    }
    return T;
  }
  static ComponentValVariant into(Host::WasiP3::DescriptorType &&T) noexcept {
    if (T.Case == Host::WasiP3::DescriptorType::Other) {
      return WitVariant::into(
          T.Case, Wit<std::optional<std::string>>::into(std::move(T.Name)));
    }
    return WitVariant::into(T.Case);
  }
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
  static Host::WasiP3::FsError from(const ComponentValVariant &V) {
    const auto &Val = WitVariant::value(V);
    Host::WasiP3::FsError E;
    if (Val.Case >= 36) {
      E.Code = Host::WasiComponent::FsErrorCode::Io;
      if (Val.Payload) {
        E.Other = Wit<std::optional<std::string>>::from(*Val.Payload);
      }
      return E;
    }
    E.Code = static_cast<Host::WasiComponent::FsErrorCode>(
        Val.Case == 0 ? 0 : Val.Case + 1);
    return E;
  }
  static ComponentValVariant into(Host::WasiP3::FsError &&E) noexcept {
    const uint32_t Case = getCase(E.Code);
    if (Case == 36) {
      return WitVariant::into(
          Case, Wit<std::optional<std::string>>::into(std::move(E.Other)));
    }
    return WitVariant::into(Case);
  }
};

template <>
struct Wit<Host::WasiP3::DescriptorFlags>
    : WitFlags<Host::WasiP3::DescriptorFlags> {
  static constexpr const char *Labels[] = {"read",
                                           "write",
                                           "file-integrity-sync",
                                           "data-integrity-sync",
                                           "requested-write-sync",
                                           "mutate-directory"};
};

template <>
struct Wit<Host::WasiP3::PathFlags> : WitFlags<Host::WasiP3::PathFlags> {
  static constexpr const char *Labels[] = {"symlink-follow"};
};

template <>
struct Wit<Host::WasiP3::OpenFlags> : WitFlags<Host::WasiP3::OpenFlags> {
  static constexpr const char *Labels[] = {"create", "directory", "exclusive",
                                           "truncate"};
};

template <> struct Wit<Host::WasiP3::Advice> : WitEnum<Host::WasiP3::Advice> {
  static constexpr const char *Labels[] = {
      "normal", "sequential", "random", "will-need", "dont-need", "no-reuse"};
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
  static Host::WasiP3::DescriptorStat from(const ComponentValVariant &V) {
    auto F = WitRecord::fields(V);
    Host::WasiP3::DescriptorStat S;
    S.Type = Wit<Host::WasiP3::DescriptorType>::from(F[0]);
    S.LinkCount = Wit<uint64_t>::from(F[1]);
    S.Size = Wit<uint64_t>::from(F[2]);
    S.DataAccess = Wit<std::optional<Host::WasiP3::Instant>>::from(F[3]);
    S.DataModification = Wit<std::optional<Host::WasiP3::Instant>>::from(F[4]);
    S.StatusChange = Wit<std::optional<Host::WasiP3::Instant>>::from(F[5]);
    return S;
  }
  static ComponentValVariant into(Host::WasiP3::DescriptorStat &&S) noexcept {
    return WitRecord::into(
        {Wit<Host::WasiP3::DescriptorType>::into(std::move(S.Type)),
         Wit<uint64_t>::into(S.LinkCount), Wit<uint64_t>::into(S.Size),
         Wit<std::optional<Host::WasiP3::Instant>>::into(
             std::move(S.DataAccess)),
         Wit<std::optional<Host::WasiP3::Instant>>::into(
             std::move(S.DataModification)),
         Wit<std::optional<Host::WasiP3::Instant>>::into(
             std::move(S.StatusChange))});
  }
};

template <> struct Wit<Host::WasiP3::NewTimestamp> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return WitVariant::type(
        Mint, {{"no-change", std::nullopt},
               {"now", std::nullopt},
               {"timestamp", Wit<Host::WasiP3::Instant>::type(Mint)}});
  }
  static Host::WasiP3::NewTimestamp from(const ComponentValVariant &V) {
    const auto &Val = WitVariant::value(V);
    Host::WasiP3::NewTimestamp T;
    T.Case = static_cast<Host::WasiP3::NewTimestamp::Kind>(Val.Case);
    if (T.Case == Host::WasiP3::NewTimestamp::Timestamp && Val.Payload) {
      T.Value = Wit<Host::WasiP3::Instant>::from(*Val.Payload);
    }
    return T;
  }
  static ComponentValVariant into(Host::WasiP3::NewTimestamp &&T) noexcept {
    if (T.Case == Host::WasiP3::NewTimestamp::Timestamp) {
      return WitVariant::into(
          T.Case, Wit<Host::WasiP3::Instant>::into(std::move(T.Value)));
    }
    return WitVariant::into(T.Case);
  }
};

template <> struct Wit<Host::WasiP3::DirectoryEntry> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return WitRecord::type(
        Mint, {{"type", Wit<Host::WasiP3::DescriptorType>::type(Mint)},
               {"name", Wit<std::string>::type(Mint)}});
  }
  static Host::WasiP3::DirectoryEntry from(const ComponentValVariant &V) {
    auto F = WitRecord::fields(V);
    return {Wit<Host::WasiP3::DescriptorType>::from(F[0]),
            Wit<std::string>::from(F[1])};
  }
  static ComponentValVariant into(Host::WasiP3::DirectoryEntry &&E) noexcept {
    return WitRecord::into(
        {Wit<Host::WasiP3::DescriptorType>::into(std::move(E.Type)),
         Wit<std::string>::into(std::move(E.Name))});
  }
};

template <> struct Wit<Host::WasiP3::MetadataHashValue> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return WitRecord::type(Mint, {{"lower", Wit<uint64_t>::type(Mint)},
                                  {"upper", Wit<uint64_t>::type(Mint)}});
  }
  static Host::WasiP3::MetadataHashValue from(const ComponentValVariant &V) {
    auto F = WitRecord::fields(V);
    return {Wit<uint64_t>::from(F[0]), Wit<uint64_t>::from(F[1])};
  }
  static ComponentValVariant
  into(Host::WasiP3::MetadataHashValue &&H) noexcept {
    return WitRecord::into(
        {Wit<uint64_t>::into(H.Lower), Wit<uint64_t>::into(H.Upper)});
  }
};

} // namespace Component
} // namespace Runtime

namespace Host {
namespace WasiP3 {

/// The base of the `descriptor` methods: the table their `self` resolves in.
template <typename T>
class DescriptorMethod : public Runtime::Component::HostFunction<T> {
public:
  DescriptorMethod(DescriptorTable &Tab, bool Async = true) noexcept
      : Runtime::Component::HostFunction<T>(Async), Table(Tab) {}

protected:
  /// The node of Self, or the bad-descriptor error.
  WASI::WasiExpect<std::shared_ptr<WASI::VINode>>
  node(Descriptor Self) const noexcept {
    const std::shared_ptr<WASI::VINode> *Node = Table.getHolder(Self.Rep);
    if (!Node) {
      return WASI::WasiUnexpect(__WASI_ERRNO_BADF);
    }
    return *Node;
  }
  /// The node of Self for a walk along Path, which may hold no NUL.
  WASI::WasiExpect<std::shared_ptr<WASI::VINode>>
  node(Descriptor Self, std::string_view Path) const noexcept {
    if (!WASI::VINode::isPathValid(Path)) {
      return WASI::WasiUnexpect(__WASI_ERRNO_INVAL);
    }
    return node(Self);
  }
  /// Run Op on the node of Self as a status result.
  template <typename Op>
  FsStatus status(Descriptor Self, Op &&Run) const noexcept {
    auto Node = node(Self);
    if (!Node) {
      return Unexpected<FsError>(
          FsError(WasiComponent::getFsError(Node.error())));
    }
    if (auto Res = Run(**Node); !Res) {
      return Unexpected<FsError>(
          FsError(WasiComponent::getFsError(Res.error())));
    }
    return Runtime::Component::WitUnit{};
  }
  DescriptorTable &Table;
};

/// `[method]descriptor.read-via-stream`
class DescriptorReadViaStream
    : public DescriptorMethod<DescriptorReadViaStream> {
public:
  static constexpr const char *ParamNames[] = {"self", "offset"};
  DescriptorReadViaStream(DescriptorTable &Tab) noexcept
      : DescriptorMethod(Tab, false) {}
  void declare(const Runtime::Component::TypeMinter &Mint) noexcept override;
  Expect<std::tuple<Runtime::Component::Stream<uint8_t>,
                    Runtime::Component::Future<FsStatus>>>
  body(Runtime::Component::CallingFrame &Frame, Descriptor Self,
       uint64_t Offset);

private:
  ComponentValType ResultType;
};

/// `[method]descriptor.write-via-stream`
class DescriptorWriteViaStream
    : public DescriptorMethod<DescriptorWriteViaStream> {
public:
  static constexpr const char *ParamNames[] = {"self", "data", "offset"};
  DescriptorWriteViaStream(DescriptorTable &Tab) noexcept
      : DescriptorMethod(Tab, false) {}
  void declare(const Runtime::Component::TypeMinter &Mint) noexcept override;
  Expect<Runtime::Component::Future<FsStatus>>
  body(Runtime::Component::CallingFrame &Frame, Descriptor Self,
       Runtime::Component::Stream<uint8_t> Data, uint64_t Offset);

private:
  ComponentValType ResultType;
};

/// `[method]descriptor.append-via-stream`
class DescriptorAppendViaStream
    : public DescriptorMethod<DescriptorAppendViaStream> {
public:
  static constexpr const char *ParamNames[] = {"self", "data"};
  DescriptorAppendViaStream(DescriptorTable &Tab) noexcept
      : DescriptorMethod(Tab, false) {}
  void declare(const Runtime::Component::TypeMinter &Mint) noexcept override;
  Expect<Runtime::Component::Future<FsStatus>>
  body(Runtime::Component::CallingFrame &Frame, Descriptor Self,
       Runtime::Component::Stream<uint8_t> Data);

private:
  ComponentValType ResultType;
};

/// `[method]descriptor.advise`
class DescriptorAdvise : public DescriptorMethod<DescriptorAdvise> {
public:
  static constexpr const char *ParamNames[] = {"self", "offset", "length",
                                               "advice"};
  using DescriptorMethod::DescriptorMethod;
  Expect<FsStatus> body(Runtime::Component::CallingFrame &, Descriptor Self,
                        uint64_t Offset, uint64_t Length, Advice Adv);
};

/// `[method]descriptor.sync-data: async func() -> result<_, error-code>`
class DescriptorSyncData : public DescriptorMethod<DescriptorSyncData> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using DescriptorMethod::DescriptorMethod;
  Expect<FsStatus> body(Runtime::Component::CallingFrame &, Descriptor Self);
};

/// `[method]descriptor.get-flags`
class DescriptorGetFlags : public DescriptorMethod<DescriptorGetFlags> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using DescriptorMethod::DescriptorMethod;
  Expect<FsResult<DescriptorFlags>> body(Runtime::Component::CallingFrame &,
                                         Descriptor Self);
};

/// `[method]descriptor.get-type`
class DescriptorGetType : public DescriptorMethod<DescriptorGetType> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using DescriptorMethod::DescriptorMethod;
  Expect<FsResult<DescriptorType>> body(Runtime::Component::CallingFrame &,
                                        Descriptor Self);
};

/// `[method]descriptor.set-size`
class DescriptorSetSize : public DescriptorMethod<DescriptorSetSize> {
public:
  static constexpr const char *ParamNames[] = {"self", "size"};
  using DescriptorMethod::DescriptorMethod;
  Expect<FsStatus> body(Runtime::Component::CallingFrame &, Descriptor Self,
                        uint64_t Size);
};

/// `[method]descriptor.set-times`
class DescriptorSetTimes : public DescriptorMethod<DescriptorSetTimes> {
public:
  static constexpr const char *ParamNames[] = {"self", "data-access-timestamp",
                                               "data-modification-timestamp"};
  using DescriptorMethod::DescriptorMethod;
  Expect<FsStatus> body(Runtime::Component::CallingFrame &, Descriptor Self,
                        NewTimestamp Access, NewTimestamp Modification);
};

/// `[method]descriptor.read-directory`
class DescriptorReadDirectory
    : public DescriptorMethod<DescriptorReadDirectory> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  DescriptorReadDirectory(DescriptorTable &Tab) noexcept
      : DescriptorMethod(Tab, false) {}
  void declare(const Runtime::Component::TypeMinter &Mint) noexcept override;
  Expect<std::tuple<Runtime::Component::Stream<DirectoryEntry>,
                    Runtime::Component::Future<FsStatus>>>
  body(Runtime::Component::CallingFrame &Frame, Descriptor Self);

private:
  ComponentValType EntryType;
  ComponentValType ResultType;
};

/// `[method]descriptor.sync: async func() -> result<_, error-code>`
class DescriptorSync : public DescriptorMethod<DescriptorSync> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using DescriptorMethod::DescriptorMethod;
  Expect<FsStatus> body(Runtime::Component::CallingFrame &, Descriptor Self);
};

/// `[method]descriptor.create-directory-at`
class DescriptorCreateDirectoryAt
    : public DescriptorMethod<DescriptorCreateDirectoryAt> {
public:
  static constexpr const char *ParamNames[] = {"self", "path"};
  using DescriptorMethod::DescriptorMethod;
  Expect<FsStatus> body(Runtime::Component::CallingFrame &, Descriptor Self,
                        std::string Path);
};

/// `[method]descriptor.stat`
class DescriptorStatFunc : public DescriptorMethod<DescriptorStatFunc> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using DescriptorMethod::DescriptorMethod;
  Expect<FsResult<DescriptorStat>> body(Runtime::Component::CallingFrame &,
                                        Descriptor Self);
};

/// `[method]descriptor.stat-at`
class DescriptorStatAt : public DescriptorMethod<DescriptorStatAt> {
public:
  static constexpr const char *ParamNames[] = {"self", "path-flags", "path"};
  using DescriptorMethod::DescriptorMethod;
  Expect<FsResult<DescriptorStat>> body(Runtime::Component::CallingFrame &,
                                        Descriptor Self, PathFlags Flags,
                                        std::string Path);
};

/// `[method]descriptor.set-times-at`
class DescriptorSetTimesAt : public DescriptorMethod<DescriptorSetTimesAt> {
public:
  static constexpr const char *ParamNames[] = {"self", "path-flags", "path",
                                               "data-access-timestamp",
                                               "data-modification-timestamp"};
  using DescriptorMethod::DescriptorMethod;
  Expect<FsStatus> body(Runtime::Component::CallingFrame &, Descriptor Self,
                        PathFlags Flags, std::string Path, NewTimestamp Access,
                        NewTimestamp Modification);
};

/// `[method]descriptor.link-at`
class DescriptorLinkAt : public DescriptorMethod<DescriptorLinkAt> {
public:
  static constexpr const char *ParamNames[] = {
      "self", "old-path-flags", "old-path", "new-descriptor", "new-path"};
  using DescriptorMethod::DescriptorMethod;
  Expect<FsStatus> body(Runtime::Component::CallingFrame &, Descriptor Self,
                        PathFlags Flags, std::string OldPath,
                        Descriptor NewDescriptor, std::string NewPath);
};

/// `[method]descriptor.open-at`
class DescriptorOpenAt : public DescriptorMethod<DescriptorOpenAt> {
public:
  static constexpr const char *ParamNames[] = {"self", "path-flags", "path",
                                               "open-flags", "flags"};
  using DescriptorMethod::DescriptorMethod;
  Expect<FsResult<Runtime::Component::Own<WASI::VINode>>>
  body(Runtime::Component::CallingFrame &, Descriptor Self, PathFlags Flags,
       std::string Path, OpenFlags Open, DescriptorFlags DFlags);
};

/// `[method]descriptor.readlink-at`
class DescriptorReadlinkAt : public DescriptorMethod<DescriptorReadlinkAt> {
public:
  static constexpr const char *ParamNames[] = {"self", "path"};
  using DescriptorMethod::DescriptorMethod;
  Expect<FsResult<std::string>> body(Runtime::Component::CallingFrame &,
                                     Descriptor Self, std::string Path);
};

/// `[method]descriptor.remove-directory-at`
class DescriptorRemoveDirectoryAt
    : public DescriptorMethod<DescriptorRemoveDirectoryAt> {
public:
  static constexpr const char *ParamNames[] = {"self", "path"};
  using DescriptorMethod::DescriptorMethod;
  Expect<FsStatus> body(Runtime::Component::CallingFrame &, Descriptor Self,
                        std::string Path);
};

/// `[method]descriptor.rename-at`
class DescriptorRenameAt : public DescriptorMethod<DescriptorRenameAt> {
public:
  static constexpr const char *ParamNames[] = {"self", "old-path",
                                               "new-descriptor", "new-path"};
  using DescriptorMethod::DescriptorMethod;
  Expect<FsStatus> body(Runtime::Component::CallingFrame &, Descriptor Self,
                        std::string OldPath, Descriptor NewDescriptor,
                        std::string NewPath);
};

/// `[method]descriptor.symlink-at`
class DescriptorSymlinkAt : public DescriptorMethod<DescriptorSymlinkAt> {
public:
  static constexpr const char *ParamNames[] = {"self", "old-path", "new-path"};
  using DescriptorMethod::DescriptorMethod;
  Expect<FsStatus> body(Runtime::Component::CallingFrame &, Descriptor Self,
                        std::string OldPath, std::string NewPath);
};

/// `[method]descriptor.unlink-file-at`
class DescriptorUnlinkFileAt : public DescriptorMethod<DescriptorUnlinkFileAt> {
public:
  static constexpr const char *ParamNames[] = {"self", "path"};
  using DescriptorMethod::DescriptorMethod;
  Expect<FsStatus> body(Runtime::Component::CallingFrame &, Descriptor Self,
                        std::string Path);
};

/// `[method]descriptor.is-same-object`
class DescriptorIsSameObject : public DescriptorMethod<DescriptorIsSameObject> {
public:
  static constexpr const char *ParamNames[] = {"self", "other"};
  using DescriptorMethod::DescriptorMethod;
  Expect<bool> body(Runtime::Component::CallingFrame &, Descriptor Self,
                    Descriptor Other);
};

/// `[method]descriptor.metadata-hash`
class DescriptorMetadataHash : public DescriptorMethod<DescriptorMetadataHash> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using DescriptorMethod::DescriptorMethod;
  Expect<FsResult<MetadataHashValue>> body(Runtime::Component::CallingFrame &,
                                           Descriptor Self);
};

/// `[method]descriptor.metadata-hash-at`
class DescriptorMetadataHashAt
    : public DescriptorMethod<DescriptorMetadataHashAt> {
public:
  static constexpr const char *ParamNames[] = {"self", "path-flags", "path"};
  using DescriptorMethod::DescriptorMethod;
  Expect<FsResult<MetadataHashValue>> body(Runtime::Component::CallingFrame &,
                                           Descriptor Self, PathFlags Flags,
                                           std::string Path);
};

/// `preopens.get-directories: func() -> list<tuple<descriptor, string>>`
class GetDirectories : public Runtime::Component::HostFunction<GetDirectories> {
public:
  GetDirectories(WasiComponent::Env &E, DescriptorTable &Tab) noexcept
      : Env(E), Table(Tab) {}
  Expect<std::vector<
      std::tuple<Runtime::Component::Own<WASI::VINode>, std::string>>>
  body(Runtime::Component::CallingFrame &);

private:
  WasiComponent::Env &Env;
  DescriptorTable &Table;
};

/// `wasi:filesystem/types@0.3.3`
class FilesystemTypesInstance : public Runtime::Instance::ComponentInstance {
public:
  FilesystemTypesInstance();
  DescriptorTable &descriptors() noexcept { return Descriptors; }

private:
  DescriptorTable Descriptors;
};

/// `wasi:filesystem/preopens@0.3.3`, over the descriptor resource of `types`.
class PreopensInstance : public Runtime::Instance::ComponentInstance {
public:
  PreopensInstance(WasiComponent::Env &Env, FilesystemTypesInstance &Types);
};

/// The two instances of `wasi:filesystem@0.3.3`, `types` first.
std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newFilesystemInstances(WasiComponent::Env &Env);

} // namespace WasiP3
} // namespace Host
} // namespace WasmEdge
