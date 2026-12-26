// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/component_valtype.h"
#include "common/component_variant.h"
#include "common/filesystem.h"
#include "executor/component/executor.h"
#include "host/wasi/component/node.h"
#include "host/wasi/p3/filesystem.h"
#include "host/wasi/p3/future.h"

#include <array>
#include <cstring>
#include <memory>
#include <utility>

namespace WasmEdge {
namespace Host {
namespace WasiP3 {

namespace {

FsError getError(__wasi_errno_t Errno) noexcept {
  return FsError(WasiComponent::getFsError(Errno));
}

// The status result of a preview-1 call.
FsResult<Runtime::Component::WitUnit>
getStatus(WASI::WasiExpect<void> Res) noexcept {
  if (!Res) {
    return Unexpected<FsError>(getError(Res.error()));
  }
  return Runtime::Component::WitUnit{};
}

DescriptorType getType(__wasi_filetype_t Type) noexcept {
  switch (Type) {
  case __WASI_FILETYPE_BLOCK_DEVICE:
    return DescriptorType::BlockDevice;
  case __WASI_FILETYPE_CHARACTER_DEVICE:
    return DescriptorType::CharacterDevice;
  case __WASI_FILETYPE_DIRECTORY:
    return DescriptorType::Directory;
  case __WASI_FILETYPE_REGULAR_FILE:
    return DescriptorType::RegularFile;
  case __WASI_FILETYPE_SOCKET_DGRAM:
  case __WASI_FILETYPE_SOCKET_STREAM:
    return DescriptorType::Socket;
  case __WASI_FILETYPE_SYMBOLIC_LINK:
    return DescriptorType::SymbolicLink;
  default:
    return DescriptorType::Other;
  }
}

DescriptorStat getStat(const __wasi_filestat_t &Stat) noexcept {
  DescriptorStat Out;
  Out.Type = getType(Stat.filetype);
  Out.LinkCount = Stat.nlink;
  Out.Size = Stat.size;
  Out.DataAccess = Instant::fromNanos(Stat.atim);
  Out.DataModification = Instant::fromNanos(Stat.mtim);
  Out.StatusChange = Instant::fromNanos(Stat.ctim);
  return Out;
}

// Write all of Data to Node at Offset.
WASI::WasiExpect<void> writeAllAt(WASI::VINode &Node, Span<const uint8_t> Data,
                                  uint64_t Offset) noexcept {
  while (!Data.empty()) {
    std::array<Span<const uint8_t>, 1> IOVs{Data};
    __wasi_size_t Written = 0;
    EXPECTED_TRY(Node.fdPwrite(IOVs, Offset, Written));
    if (Written == 0) {
      return WASI::WasiUnexpect(__WASI_ERRNO_IO);
    }
    Data = Data.subspan(Written);
    Offset += Written;
  }
  return {};
}

} // namespace

void DescriptorReadViaStream::declare(
    const Runtime::Component::TypeMinter &Mint) noexcept {
  HostFunction::declare(Mint);
  ResultType =
      Runtime::Component::Wit<FsResult<Runtime::Component::WitUnit>>::type(
          Mint);
}

Expect<std::tuple<
    Runtime::Component::Stream<uint8_t>,
    Runtime::Component::Future<FsResult<Runtime::Component::WitUnit>>>>
DescriptorReadViaStream::body(Runtime::Component::CallingFrame &Frame,
                              Runtime::Component::Borrow<WASI::VINode> Self,
                              uint64_t Offset) {
  const auto Data = Frame.getExecutor().newHostStream(
      Frame, false, ComponentValType(ComponentTypeCode::U8));
  const auto Result =
      Frame.getExecutor().newHostStream(Frame, true, ResultType);
  const uint32_t DataIdx = Data.first;
  const uint32_t ResultIdx = Result.first;
  std::tuple<Runtime::Component::Stream<uint8_t>,
             Runtime::Component::Future<FsResult<Runtime::Component::WitUnit>>>
      Ends{Runtime::Component::Stream<uint8_t>{Data.second},
           Runtime::Component::Future<FsResult<Runtime::Component::WitUnit>>{
               Result.second}};
  auto File = WasiComponent::getNode(Table, Self.Rep);
  if (File && (*File)->isDirectory()) {
    File = WASI::WasiUnexpect(__WASI_ERRNO_ISDIR);
  }
  if (!File) {
    Frame.getExecutor().dropStreamHandle(Frame, DataIdx);
    spawnFutureWrite<FsResult<Runtime::Component::WitUnit>>(
        Frame, ResultIdx, Unexpected<FsError>(getError(File.error())));
    return Ends;
  }
  auto Node = std::move(*File);
  Frame.spawn([Node, DataIdx, ResultIdx,
               Offset](Runtime::Component::CallingFrame &Spawned) mutable
                  -> Expect<void> {
    std::vector<uint8_t> Buffer(65536);
    uint64_t Position = Offset;
    FsResult<Runtime::Component::WitUnit> Status{Runtime::Component::WitUnit{}};
    while (true) {
      std::array<Span<uint8_t>, 1> IOVs{Span<uint8_t>(Buffer)};
      __wasi_size_t Count = 0;
      if (auto Res = Node->fdPread(IOVs, Position, Count); !Res) {
        Status = Unexpected<FsError>(
            FsError(WasiComponent::getTransferError(Res.error())));
        break;
      }
      if (Count == 0) {
        break;
      }
      EXPECTED_TRY(
          auto Outcome,
          Spawned.getExecutor().writeStream(
              Spawned, DataIdx, Span<const uint8_t>(Buffer.data(), Count)));
      if (Outcome !=
          Runtime::Instance::Component::StreamInstance::CopyResult::Completed) {
        break;
      }
      Position += Count;
    }
    Spawned.getExecutor().dropStreamHandle(Spawned, DataIdx);
    // The file is let go before the wait for the reader of the status.
    Node.reset();
    return writeFuture<FsResult<Runtime::Component::WitUnit>>(
        Spawned, ResultIdx, std::move(Status));
  });
  return Ends;
}

void DescriptorWriteViaStream::declare(
    const Runtime::Component::TypeMinter &Mint) noexcept {
  HostFunction::declare(Mint);
  ResultType =
      Runtime::Component::Wit<FsResult<Runtime::Component::WitUnit>>::type(
          Mint);
}

Expect<Runtime::Component::Future<FsResult<Runtime::Component::WitUnit>>>
DescriptorWriteViaStream::body(Runtime::Component::CallingFrame &Frame,
                               Runtime::Component::Borrow<WASI::VINode> Self,
                               Runtime::Component::Stream<uint8_t> Data,
                               uint64_t Offset) {
  const uint32_t DataIdx = Data.HandleIdx;
  const auto Result =
      Frame.getExecutor().newHostStream(Frame, true, ResultType);
  const uint32_t ResultIdx = Result.first;
  Runtime::Component::Future<FsResult<Runtime::Component::WitUnit>>
      ResultFuture{Result.second};
  // A descriptor that takes no data says so before anything is written.
  auto File = WasiComponent::getFileNode(Table, Self.Rep);
  if (!File) {
    Frame.getExecutor().dropStreamHandle(Frame, DataIdx);
    spawnFutureWrite<FsResult<Runtime::Component::WitUnit>>(
        Frame, ResultIdx, Unexpected<FsError>(getError(File.error())));
    return ResultFuture;
  }
  auto Node = std::move(*File);
  Frame.spawn(
      [Node, DataIdx, ResultIdx, Offset](
          Runtime::Component::CallingFrame &Spawned) mutable -> Expect<void> {
        FsError Failure = WasiComponent::FsErrorCode::BadDescriptor;
        uint64_t Position = Offset;
        EXPECTED_TRY(
            const bool IsFailed,
            consumeStream(
                Spawned, DataIdx,
                [&Node, &Failure, &Position](Span<const uint8_t> Bytes) {
                  if (auto Res = writeAllAt(*Node, Bytes, Position); !Res) {
                    Failure = WasiComponent::getTransferError(Res.error());
                    return false;
                  }
                  Position += Bytes.size();
                  return true;
                }));
        Node.reset();
        return writeFuture<FsResult<Runtime::Component::WitUnit>>(
            Spawned, ResultIdx,
            IsFailed ? FsResult<Runtime::Component::WitUnit>(
                           Unexpected<FsError>(Failure))
                     : FsResult<Runtime::Component::WitUnit>(
                           Runtime::Component::WitUnit{}));
      });
  return ResultFuture;
}

void DescriptorAppendViaStream::declare(
    const Runtime::Component::TypeMinter &Mint) noexcept {
  HostFunction::declare(Mint);
  ResultType =
      Runtime::Component::Wit<FsResult<Runtime::Component::WitUnit>>::type(
          Mint);
}

Expect<Runtime::Component::Future<FsResult<Runtime::Component::WitUnit>>>
DescriptorAppendViaStream::body(Runtime::Component::CallingFrame &Frame,
                                Runtime::Component::Borrow<WASI::VINode> Self,
                                Runtime::Component::Stream<uint8_t> Data) {
  const uint32_t DataIdx = Data.HandleIdx;
  const auto Result =
      Frame.getExecutor().newHostStream(Frame, true, ResultType);
  const uint32_t ResultIdx = Result.first;
  Runtime::Component::Future<FsResult<Runtime::Component::WitUnit>>
      ResultFuture{Result.second};
  auto File = WasiComponent::getFileNode(Table, Self.Rep);
  if (!File) {
    Frame.getExecutor().dropStreamHandle(Frame, DataIdx);
    spawnFutureWrite<FsResult<Runtime::Component::WitUnit>>(
        Frame, ResultIdx, Unexpected<FsError>(getError(File.error())));
    return ResultFuture;
  }
  auto Node = std::move(*File);
  Frame.spawn(
      [Node, DataIdx, ResultIdx](
          Runtime::Component::CallingFrame &Spawned) mutable -> Expect<void> {
        FsError Failure = WasiComponent::FsErrorCode::BadDescriptor;
        EXPECTED_TRY(
            const bool IsFailed,
            consumeStream(
                Spawned, DataIdx, [&Node, &Failure](Span<const uint8_t> Bytes) {
                  __wasi_filesize_t End = 0;
                  auto Res = Node->fdSeek(0, __WASI_WHENCE_END, End);
                  if (Res) {
                    Res = writeAllAt(*Node, Bytes, End);
                  }
                  if (!Res) {
                    Failure = WasiComponent::getTransferError(Res.error());
                    return false;
                  }
                  return true;
                }));
        Node.reset();
        return writeFuture<FsResult<Runtime::Component::WitUnit>>(
            Spawned, ResultIdx,
            IsFailed ? FsResult<Runtime::Component::WitUnit>(
                           Unexpected<FsError>(Failure))
                     : FsResult<Runtime::Component::WitUnit>(
                           Runtime::Component::WitUnit{}));
      });
  return ResultFuture;
}

Expect<FsResult<Runtime::Component::WitUnit>>
DescriptorAdvise::body(Runtime::Component::CallingFrame &,
                       Runtime::Component::Borrow<WASI::VINode> Self,
                       uint64_t Offset, uint64_t Length,
                       WasiComponent::Advice Advice) {
  auto Node = WasiComponent::getFileNode(Table, Self.Rep);
  if (!Node) {
    return getStatus(WASI::WasiUnexpect(Node.error()));
  }
  return getStatus(
      (*Node)->fdAdvise(Offset, Length, static_cast<__wasi_advice_t>(Advice)));
}

Expect<FsResult<Runtime::Component::WitUnit>>
DescriptorSyncData::body(Runtime::Component::CallingFrame &,
                         Runtime::Component::Borrow<WASI::VINode> Self) {
  auto Node = WasiComponent::getNode(Table, Self.Rep);
  if (!Node) {
    return getStatus(WASI::WasiUnexpect(Node.error()));
  }
  return getStatus(WasiComponent::syncNode(std::move(*Node), true));
}

Expect<FsResult<WasiComponent::DescriptorFlags>>
DescriptorGetFlags::body(Runtime::Component::CallingFrame &,
                         Runtime::Component::Borrow<WASI::VINode> Self) {
  auto Node = WasiComponent::getNode(Table, Self.Rep);
  if (!Node) {
    return FsResult<WasiComponent::DescriptorFlags>(
        Unexpected<FsError>(getError(Node.error())));
  }
  __wasi_fdstat_t Stat;
  std::memset(&Stat, 0, sizeof(Stat));
  if (auto Res = (*Node)->fdFdstatGet(Stat); !Res) {
    return FsResult<WasiComponent::DescriptorFlags>(
        Unexpected<FsError>(getError(Res.error())));
  }
  uint32_t Flags = 0;
  if ((*Node)->can(__WASI_RIGHTS_FD_READ) ||
      ((*Node)->isDirectory() && (*Node)->can(__WASI_RIGHTS_FD_READDIR))) {
    Flags |= static_cast<uint32_t>(WasiComponent::DescriptorFlags::Read);
  }
  if ((*Node)->can(__WASI_RIGHTS_FD_WRITE)) {
    Flags |= static_cast<uint32_t>(WasiComponent::DescriptorFlags::Write);
  }
  if (Table.getHolder(Self.Rep)->IsMutating) {
    Flags |=
        static_cast<uint32_t>(WasiComponent::DescriptorFlags::MutateDirectory);
  }
  if (Stat.fs_flags & __WASI_FDFLAGS_SYNC) {
    Flags |= static_cast<uint32_t>(
        WasiComponent::DescriptorFlags::FileIntegritySync);
  }
  if (Stat.fs_flags & __WASI_FDFLAGS_DSYNC) {
    Flags |= static_cast<uint32_t>(
        WasiComponent::DescriptorFlags::DataIntegritySync);
  }
  if (Stat.fs_flags & __WASI_FDFLAGS_RSYNC) {
    Flags |= static_cast<uint32_t>(
        WasiComponent::DescriptorFlags::RequestedWriteSync);
  }
  return FsResult<WasiComponent::DescriptorFlags>(
      static_cast<WasiComponent::DescriptorFlags>(Flags));
}

Expect<FsResult<DescriptorType>>
DescriptorGetType::body(Runtime::Component::CallingFrame &,
                        Runtime::Component::Borrow<WASI::VINode> Self) {
  auto Node = WasiComponent::getNode(Table, Self.Rep);
  if (!Node) {
    return FsResult<DescriptorType>(
        Unexpected<FsError>(getError(Node.error())));
  }
  auto Stat = WasiComponent::getFdFilestat(**Node);
  if (!Stat) {
    return FsResult<DescriptorType>(
        Unexpected<FsError>(getError(Stat.error())));
  }
  return FsResult<DescriptorType>(getType(Stat->filetype));
}

Expect<FsResult<Runtime::Component::WitUnit>>
DescriptorSetSize::body(Runtime::Component::CallingFrame &,
                        Runtime::Component::Borrow<WASI::VINode> Self,
                        uint64_t Size) {
  auto Node = WasiComponent::getFileNode(Table, Self.Rep);
  if (!Node) {
    return getStatus(WASI::WasiUnexpect(Node.error()));
  }
  // What is not open for writing keeps its size.
  if (!(*Node)->can(__WASI_RIGHTS_FD_WRITE)) {
    return getStatus(WASI::WasiUnexpect(__WASI_ERRNO_INVAL));
  }
  return getStatus((*Node)->fdFilestatSetSize(Size));
}

Expect<FsResult<Runtime::Component::WitUnit>>
DescriptorSetTimes::body(Runtime::Component::CallingFrame &,
                         Runtime::Component::Borrow<WASI::VINode> Self,
                         NewTimestamp Access, NewTimestamp Modification) {
  // A time that does not fit is told before anything else.
  const auto AccessNanos = Access.getNanos();
  const auto ModificationNanos = Modification.getNanos();
  if (!AccessNanos || !ModificationNanos) {
    return getStatus(WASI::WasiUnexpect(__WASI_ERRNO_OVERFLOW));
  }
  auto Node = WasiComponent::getNode(Table, Self.Rep);
  if (!Node) {
    return getStatus(WASI::WasiUnexpect(Node.error()));
  }
  // A directory that may not change keeps its times.
  if ((*Node)->isDirectory() && !WasiComponent::isMutable(**Node)) {
    return getStatus(WASI::WasiUnexpect(__WASI_ERRNO_ROFS));
  }
  return getStatus((*Node)->fdFilestatSetTimes(
      *AccessNanos, *ModificationNanos,
      static_cast<__wasi_fstflags_t>(Access.getFstFlags(true) |
                                     Modification.getFstFlags(false))));
}

void DescriptorReadDirectory::declare(
    const Runtime::Component::TypeMinter &Mint) noexcept {
  HostFunction::declare(Mint);
  EntryType = Runtime::Component::Wit<DirectoryEntry>::type(Mint);
  ResultType =
      Runtime::Component::Wit<FsResult<Runtime::Component::WitUnit>>::type(
          Mint);
}

Expect<std::tuple<
    Runtime::Component::Stream<DirectoryEntry>,
    Runtime::Component::Future<FsResult<Runtime::Component::WitUnit>>>>
DescriptorReadDirectory::body(Runtime::Component::CallingFrame &Frame,
                              Runtime::Component::Borrow<WASI::VINode> Self) {
  const auto Data = Frame.getExecutor().newHostStream(Frame, false, EntryType);
  const auto Result =
      Frame.getExecutor().newHostStream(Frame, true, ResultType);
  const uint32_t DataIdx = Data.first;
  const uint32_t ResultIdx = Result.first;
  std::tuple<Runtime::Component::Stream<DirectoryEntry>,
             Runtime::Component::Future<FsResult<Runtime::Component::WitUnit>>>
      Ends{Runtime::Component::Stream<DirectoryEntry>{Data.second},
           Runtime::Component::Future<FsResult<Runtime::Component::WitUnit>>{
               Result.second}};
  auto Directory = WasiComponent::getNode(Table, Self.Rep);
  if (Directory && !(*Directory)->isDirectory()) {
    Directory = WASI::WasiUnexpect(__WASI_ERRNO_NOTDIR);
  }
  if (!Directory) {
    Frame.getExecutor().dropStreamHandle(Frame, DataIdx);
    spawnFutureWrite<FsResult<Runtime::Component::WitUnit>>(
        Frame, ResultIdx, Unexpected<FsError>(getError(Directory.error())));
    return Ends;
  }
  auto Node = std::move(*Directory);
  Frame.spawn([Node, DataIdx,
               ResultIdx](Runtime::Component::CallingFrame &Spawned) mutable
                  -> Expect<void> {
    std::vector<uint8_t> Buffer(4096);
    __wasi_dircookie_t Cookie = 0;
    FsResult<Runtime::Component::WitUnit> Status{Runtime::Component::WitUnit{}};
    bool HasMore = true;
    while (HasMore) {
      __wasi_size_t Size = 0;
      if (auto Res = Node->fdReaddir(Buffer, Cookie, Size); !Res) {
        Status = Unexpected<FsError>(getError(Res.error()));
        break;
      }
      // Entries are a dirent followed by the name; the last may be cut off.
      std::vector<ComponentValVariant> Entries;
      size_t Offset = 0;
      bool IsPartial = false;
      while (Offset + sizeof(__wasi_dirent_t) <= Size) {
        __wasi_dirent_t Dirent;
        std::memcpy(&Dirent, Buffer.data() + Offset, sizeof(Dirent));
        if (Offset + sizeof(Dirent) + Dirent.d_namlen > Size) {
          IsPartial = true;
          break;
        }
        std::string Name(reinterpret_cast<const char *>(Buffer.data() + Offset +
                                                        sizeof(Dirent)),
                         Dirent.d_namlen);
        Cookie = Dirent.d_next;
        Offset += sizeof(Dirent) + Dirent.d_namlen;
        // A name that is no UTF-8 ends the listing with its error.
        if (!Spawned.getExecutor().isValidUTF8(Name)) {
          Status = Unexpected<FsError>(
              FsError(WasiComponent::FsErrorCode::IllegalByteSequence));
          break;
        }
        if (Name != "." && Name != "..") {
          Entries.push_back(Runtime::Component::Wit<DirectoryEntry>::into(
              DirectoryEntry{getType(Dirent.d_type), std::move(Name)}));
        }
      }
      if (Offset == 0 && Size > 0) {
        Status = Unexpected<FsError>(
            FsError(WasiComponent::FsErrorCode::NameTooLong));
        break;
      }
      HasMore = Status && (IsPartial || Size == Buffer.size());
      if (!Entries.empty()) {
        EXPECTED_TRY(auto Outcome, Spawned.getExecutor().writeStream(
                                       Spawned, DataIdx, std::move(Entries)));
        if (Outcome != Runtime::Instance::Component::StreamInstance::
                           CopyResult::Completed) {
          break;
        }
      }
    }
    Spawned.getExecutor().dropStreamHandle(Spawned, DataIdx);
    Node.reset();
    return writeFuture<FsResult<Runtime::Component::WitUnit>>(
        Spawned, ResultIdx, std::move(Status));
  });
  return Ends;
}

Expect<FsResult<Runtime::Component::WitUnit>>
DescriptorSync::body(Runtime::Component::CallingFrame &,
                     Runtime::Component::Borrow<WASI::VINode> Self) {
  auto Node = WasiComponent::getNode(Table, Self.Rep);
  if (!Node) {
    return getStatus(WASI::WasiUnexpect(Node.error()));
  }
  return getStatus(WasiComponent::syncNode(std::move(*Node), false));
}

Expect<FsResult<Runtime::Component::WitUnit>>
DescriptorCreateDirectoryAt::body(Runtime::Component::CallingFrame &,
                                  Runtime::Component::Borrow<WASI::VINode> Self,
                                  std::string Path) {
  auto Node = WasiComponent::getMutableDirectoryNode(Table, Self.Rep, Path);
  if (!Node) {
    return getStatus(WASI::WasiUnexpect(Node.error()));
  }
  return getStatus(WASI::VINode::pathCreateDirectory(*Node, Path));
}

Expect<FsResult<DescriptorStat>>
DescriptorStatFunc::body(Runtime::Component::CallingFrame &,
                         Runtime::Component::Borrow<WASI::VINode> Self) {
  auto Node = WasiComponent::getNode(Table, Self.Rep);
  if (!Node) {
    return FsResult<DescriptorStat>(
        Unexpected<FsError>(getError(Node.error())));
  }
  auto Stat = WasiComponent::getFdFilestat(**Node);
  if (!Stat) {
    return FsResult<DescriptorStat>(
        Unexpected<FsError>(getError(Stat.error())));
  }
  return FsResult<DescriptorStat>(getStat(*Stat));
}

Expect<FsResult<DescriptorStat>>
DescriptorStatAt::body(Runtime::Component::CallingFrame &,
                       Runtime::Component::Borrow<WASI::VINode> Self,
                       WasiComponent::PathFlags Flags, std::string Path) {
  auto Node = WasiComponent::getDirectoryNode(Table, Self.Rep, Path);
  if (!Node) {
    return FsResult<DescriptorStat>(
        Unexpected<FsError>(getError(Node.error())));
  }
  auto Stat = WasiComponent::getPathFilestat(
      *Node, WasiComponent::getLookupFlags(Flags), Path);
  if (!Stat) {
    return FsResult<DescriptorStat>(
        Unexpected<FsError>(getError(Stat.error())));
  }
  return FsResult<DescriptorStat>(getStat(*Stat));
}

Expect<FsResult<Runtime::Component::WitUnit>>
DescriptorSetTimesAt::body(Runtime::Component::CallingFrame &,
                           Runtime::Component::Borrow<WASI::VINode> Self,
                           WasiComponent::PathFlags Flags, std::string Path,
                           NewTimestamp Access, NewTimestamp Modification) {
  const auto AccessNanos = Access.getNanos();
  const auto ModificationNanos = Modification.getNanos();
  if (!AccessNanos || !ModificationNanos) {
    return getStatus(WASI::WasiUnexpect(__WASI_ERRNO_OVERFLOW));
  }
  auto Node = WasiComponent::getMutableDirectoryNode(Table, Self.Rep, Path);
  if (!Node) {
    return getStatus(WASI::WasiUnexpect(Node.error()));
  }
  return getStatus(WASI::VINode::pathFilestatSetTimes(
      *Node, Path, WasiComponent::getLookupFlags(Flags), *AccessNanos,
      *ModificationNanos,
      static_cast<__wasi_fstflags_t>(Access.getFstFlags(true) |
                                     Modification.getFstFlags(false))));
}

Expect<FsResult<Runtime::Component::WitUnit>>
DescriptorLinkAt::body(Runtime::Component::CallingFrame &,
                       Runtime::Component::Borrow<WASI::VINode> Self,
                       WasiComponent::PathFlags Flags, std::string OldPath,
                       Runtime::Component::Borrow<WASI::VINode> NewDescriptor,
                       std::string NewPath) {
  auto Old = WasiComponent::getMutableDirectoryNode(Table, Self.Rep, OldPath);
  if (!Old) {
    return getStatus(WASI::WasiUnexpect(Old.error()));
  }
  auto New =
      WasiComponent::getMutableDirectoryNode(Table, NewDescriptor.Rep, NewPath);
  if (!New) {
    return getStatus(WASI::WasiUnexpect(New.error()));
  }
  return getStatus(WASI::VINode::pathLink(
      *Old, OldPath, *New, NewPath, WasiComponent::getLookupFlags(Flags)));
}

Expect<FsResult<Runtime::Component::Own<WASI::VINode>>>
DescriptorOpenAt::body(Runtime::Component::CallingFrame &,
                       Runtime::Component::Borrow<WASI::VINode> Self,
                       WasiComponent::PathFlags Flags, std::string Path,
                       WasiComponent::OpenFlags Open,
                       WasiComponent::DescriptorFlags Access) {
  auto Node = WasiComponent::getDirectoryNode(Table, Self.Rep, Path);
  if (!Node) {
    return FsResult<Runtime::Component::Own<WASI::VINode>>(
        Unexpected<FsError>(getError(Node.error())));
  }
  auto Opened =
      WasiComponent::openAt(std::move(*Node), Flags, Path, Open, Access);
  if (!Opened) {
    return FsResult<Runtime::Component::Own<WASI::VINode>>(
        Unexpected<FsError>(getError(Opened.error())));
  }
  return FsResult<Runtime::Component::Own<WASI::VINode>>(
      Runtime::Component::Own<WASI::VINode>{Table.add(std::move(*Opened))});
}

Expect<FsResult<std::string>>
DescriptorReadlinkAt::body(Runtime::Component::CallingFrame &Frame,
                           Runtime::Component::Borrow<WASI::VINode> Self,
                           std::string Path) {
  auto Node = WasiComponent::getDirectoryNode(Table, Self.Rep, Path);
  if (!Node) {
    return FsResult<std::string>(Unexpected<FsError>(getError(Node.error())));
  }
  std::vector<char> Buffer(4096);
  __wasi_size_t Read = 0;
  if (auto Res = WASI::VINode::pathReadlink(*Node, Path, Buffer, Read); !Res) {
    return FsResult<std::string>(Unexpected<FsError>(getError(Res.error())));
  }
  // A target that is no UTF-8 is no string.
  std::string Target(Buffer.data(), Read);
  if (!Frame.getExecutor().isValidUTF8(Target)) {
    return FsResult<std::string>(Unexpected<FsError>(
        FsError(WasiComponent::FsErrorCode::IllegalByteSequence)));
  }
  // An absolute target names nothing the guest may reach.
  if (u8path(Target).has_root_path()) {
    return FsResult<std::string>(
        Unexpected<FsError>(FsError(WasiComponent::FsErrorCode::NotPermitted)));
  }
  return FsResult<std::string>(std::move(Target));
}

Expect<FsResult<Runtime::Component::WitUnit>>
DescriptorRemoveDirectoryAt::body(Runtime::Component::CallingFrame &,
                                  Runtime::Component::Borrow<WASI::VINode> Self,
                                  std::string Path) {
  auto Node = WasiComponent::getMutableDirectoryNode(Table, Self.Rep, Path);
  if (!Node) {
    return getStatus(WASI::WasiUnexpect(Node.error()));
  }
  return getStatus(WASI::VINode::pathRemoveDirectory(*Node, Path));
}

Expect<FsResult<Runtime::Component::WitUnit>>
DescriptorRenameAt::body(Runtime::Component::CallingFrame &,
                         Runtime::Component::Borrow<WASI::VINode> Self,
                         std::string OldPath,
                         Runtime::Component::Borrow<WASI::VINode> NewDescriptor,
                         std::string NewPath) {
  auto Old = WasiComponent::getMutableDirectoryNode(Table, Self.Rep, OldPath);
  if (!Old) {
    return getStatus(WASI::WasiUnexpect(Old.error()));
  }
  auto New =
      WasiComponent::getMutableDirectoryNode(Table, NewDescriptor.Rep, NewPath);
  if (!New) {
    return getStatus(WASI::WasiUnexpect(New.error()));
  }
  return getStatus(WASI::VINode::pathRename(*Old, OldPath, *New, NewPath));
}

Expect<FsResult<Runtime::Component::WitUnit>>
DescriptorSymlinkAt::body(Runtime::Component::CallingFrame &,
                          Runtime::Component::Borrow<WASI::VINode> Self,
                          std::string OldPath, std::string NewPath) {
  auto Node = WasiComponent::getMutableDirectoryNode(Table, Self.Rep, NewPath);
  if (!Node) {
    return getStatus(WASI::WasiUnexpect(Node.error()));
  }
  // A link holds no NUL and no absolute target.
  if (!WASI::VINode::isPathValid(OldPath)) {
    return getStatus(WASI::WasiUnexpect(__WASI_ERRNO_INVAL));
  }
  if (u8path(OldPath).has_root_path()) {
    return getStatus(WASI::WasiUnexpect(__WASI_ERRNO_PERM));
  }
  return getStatus(WASI::VINode::pathSymlink(OldPath, *Node, NewPath));
}

Expect<FsResult<Runtime::Component::WitUnit>>
DescriptorUnlinkFileAt::body(Runtime::Component::CallingFrame &,
                             Runtime::Component::Borrow<WASI::VINode> Self,
                             std::string Path) {
  auto Node = WasiComponent::getMutableDirectoryNode(Table, Self.Rep, Path);
  if (!Node) {
    return getStatus(WASI::WasiUnexpect(Node.error()));
  }
  return getStatus(WASI::VINode::pathUnlinkFile(*Node, Path));
}

Expect<bool>
DescriptorIsSameObject::body(Runtime::Component::CallingFrame &,
                             Runtime::Component::Borrow<WASI::VINode> Self,
                             Runtime::Component::Borrow<WASI::VINode> Other) {
  auto Node = WasiComponent::getNode(Table, Self.Rep);
  auto OtherNode = WasiComponent::getNode(Table, Other.Rep);
  if (!Node || !OtherNode) {
    return false;
  }
  auto Stat = WasiComponent::getFdFilestat(**Node);
  auto OtherStat = WasiComponent::getFdFilestat(**OtherNode);
  if (!Stat || !OtherStat) {
    return false;
  }
  return Stat->dev == OtherStat->dev && Stat->ino == OtherStat->ino;
}

Expect<FsResult<WasiComponent::MetadataHashValue>>
DescriptorMetadataHash::body(Runtime::Component::CallingFrame &,
                             Runtime::Component::Borrow<WASI::VINode> Self) {
  auto Node = WasiComponent::getNode(Table, Self.Rep);
  if (!Node) {
    return FsResult<WasiComponent::MetadataHashValue>(
        Unexpected<FsError>(getError(Node.error())));
  }
  auto Stat = WasiComponent::getFdFilestat(**Node);
  if (!Stat) {
    return FsResult<WasiComponent::MetadataHashValue>(
        Unexpected<FsError>(getError(Stat.error())));
  }
  return FsResult<WasiComponent::MetadataHashValue>(
      WasiComponent::MetadataHashValue(*Stat));
}

Expect<FsResult<WasiComponent::MetadataHashValue>>
DescriptorMetadataHashAt::body(Runtime::Component::CallingFrame &,
                               Runtime::Component::Borrow<WASI::VINode> Self,
                               WasiComponent::PathFlags Flags,
                               std::string Path) {
  auto Node = WasiComponent::getDirectoryNode(Table, Self.Rep, Path);
  if (!Node) {
    return FsResult<WasiComponent::MetadataHashValue>(
        Unexpected<FsError>(getError(Node.error())));
  }
  auto Stat = WasiComponent::getPathFilestat(
      *Node, WasiComponent::getLookupFlags(Flags), Path);
  if (!Stat) {
    return FsResult<WasiComponent::MetadataHashValue>(
        Unexpected<FsError>(getError(Stat.error())));
  }
  return FsResult<WasiComponent::MetadataHashValue>(
      WasiComponent::MetadataHashValue(*Stat));
}

Expect<
    std::vector<std::tuple<Runtime::Component::Own<WASI::VINode>, std::string>>>
GetDirectories::body(Runtime::Component::CallingFrame &) {
  std::vector<std::tuple<Runtime::Component::Own<WASI::VINode>, std::string>>
      Out;
  // The preview-1 environment opens the preopened directories from fd 3 on.
  const auto Names = Env.getPreopenNames();
  for (__wasi_fd_t Fd = 3;; ++Fd) {
    auto Node = Env.getNodeOrNull(Fd);
    if (!Node) {
      break;
    }
    const auto Index = static_cast<size_t>(Fd - 3);
    std::string Name = Index < Names.size() ? Names[Index] : Node->name();
    const bool IsMutating = WasiComponent::isMutable(*Node);
    Out.emplace_back(
        Runtime::Component::Own<WASI::VINode>{Table.add(
            WasiComponent::DescriptorHolder{std::move(Node), IsMutating})},
        std::move(Name));
  }
  return Out;
}

FilesystemTypesInstance::FilesystemTypesInstance()
    : ComponentInstance("wasi:filesystem/types@0.3.3") {
  exportType("descriptor",
             addHostResourceType<WASI::VINode>(
                 [this](uint64_t Rep) { Descriptors.remove(Rep); }));
  const auto Mint = getTypeMinter();
  exportType("instant",
             Runtime::Component::Wit<Instant>::type(Mint).getTypeIndex());
  exportType("filesize", Mint.primDefType(PrimValType::U64).getTypeIndex());
  exportType("link-count", Mint.primDefType(PrimValType::U64).getTypeIndex());
  exportType(
      "descriptor-type",
      Runtime::Component::Wit<DescriptorType>::type(Mint).getTypeIndex());
  exportType("descriptor-flags",
             Runtime::Component::Wit<WasiComponent::DescriptorFlags>::type(Mint)
                 .getTypeIndex());
  exportType("path-flags",
             Runtime::Component::Wit<WasiComponent::PathFlags>::type(Mint)
                 .getTypeIndex());
  exportType("open-flags",
             Runtime::Component::Wit<WasiComponent::OpenFlags>::type(Mint)
                 .getTypeIndex());
  exportType(
      "descriptor-stat",
      Runtime::Component::Wit<DescriptorStat>::type(Mint).getTypeIndex());
  exportType("new-timestamp",
             Runtime::Component::Wit<NewTimestamp>::type(Mint).getTypeIndex());
  exportType(
      "directory-entry",
      Runtime::Component::Wit<DirectoryEntry>::type(Mint).getTypeIndex());
  exportType("error-code",
             Runtime::Component::Wit<FsError>::type(Mint).getTypeIndex());
  exportType("advice",
             Runtime::Component::Wit<WasiComponent::Advice>::type(Mint)
                 .getTypeIndex());
  exportType(
      "metadata-hash-value",
      Runtime::Component::Wit<WasiComponent::MetadataHashValue>::type(Mint)
          .getTypeIndex());
  addHostFunc("[method]descriptor.read-via-stream",
              std::make_unique<DescriptorReadViaStream>(Descriptors));
  addHostFunc("[method]descriptor.write-via-stream",
              std::make_unique<DescriptorWriteViaStream>(Descriptors));
  addHostFunc("[method]descriptor.append-via-stream",
              std::make_unique<DescriptorAppendViaStream>(Descriptors));
  addHostFunc("[method]descriptor.advise",
              std::make_unique<DescriptorAdvise>(Descriptors));
  addHostFunc("[method]descriptor.sync-data",
              std::make_unique<DescriptorSyncData>(Descriptors));
  addHostFunc("[method]descriptor.get-flags",
              std::make_unique<DescriptorGetFlags>(Descriptors));
  addHostFunc("[method]descriptor.get-type",
              std::make_unique<DescriptorGetType>(Descriptors));
  addHostFunc("[method]descriptor.set-size",
              std::make_unique<DescriptorSetSize>(Descriptors));
  addHostFunc("[method]descriptor.set-times",
              std::make_unique<DescriptorSetTimes>(Descriptors));
  addHostFunc("[method]descriptor.read-directory",
              std::make_unique<DescriptorReadDirectory>(Descriptors));
  addHostFunc("[method]descriptor.sync",
              std::make_unique<DescriptorSync>(Descriptors));
  addHostFunc("[method]descriptor.create-directory-at",
              std::make_unique<DescriptorCreateDirectoryAt>(Descriptors));
  addHostFunc("[method]descriptor.stat",
              std::make_unique<DescriptorStatFunc>(Descriptors));
  addHostFunc("[method]descriptor.stat-at",
              std::make_unique<DescriptorStatAt>(Descriptors));
  addHostFunc("[method]descriptor.set-times-at",
              std::make_unique<DescriptorSetTimesAt>(Descriptors));
  addHostFunc("[method]descriptor.link-at",
              std::make_unique<DescriptorLinkAt>(Descriptors));
  addHostFunc("[method]descriptor.open-at",
              std::make_unique<DescriptorOpenAt>(Descriptors));
  addHostFunc("[method]descriptor.readlink-at",
              std::make_unique<DescriptorReadlinkAt>(Descriptors));
  addHostFunc("[method]descriptor.remove-directory-at",
              std::make_unique<DescriptorRemoveDirectoryAt>(Descriptors));
  addHostFunc("[method]descriptor.rename-at",
              std::make_unique<DescriptorRenameAt>(Descriptors));
  addHostFunc("[method]descriptor.symlink-at",
              std::make_unique<DescriptorSymlinkAt>(Descriptors));
  addHostFunc("[method]descriptor.unlink-file-at",
              std::make_unique<DescriptorUnlinkFileAt>(Descriptors));
  addHostFunc("[method]descriptor.is-same-object",
              std::make_unique<DescriptorIsSameObject>(Descriptors));
  addHostFunc("[method]descriptor.metadata-hash",
              std::make_unique<DescriptorMetadataHash>(Descriptors));
  addHostFunc("[method]descriptor.metadata-hash-at",
              std::make_unique<DescriptorMetadataHashAt>(Descriptors));
}

PreopensInstance::PreopensInstance(WASI::Environ &HostEnv,
                                   FilesystemTypesInstance &Types)
    : ComponentInstance("wasi:filesystem/preopens@0.3.3") {
  exportType("descriptor", addSharedResourceType<WASI::VINode>(
                               Types.findTypeResource("descriptor")));
  addHostFunc("get-directories", std::make_unique<GetDirectories>(
                                     HostEnv, Types.getDescriptors()));
}

std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newFilesystemInstances(WASI::Environ &HostEnv) {
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>> Out;
  auto Types = std::make_unique<FilesystemTypesInstance>();
  auto Preopens = std::make_unique<PreopensInstance>(HostEnv, *Types);
  Out.push_back(std::move(Types));
  Out.push_back(std::move(Preopens));
  return Out;
}

} // namespace WasiP3
} // namespace Host
} // namespace WasmEdge
