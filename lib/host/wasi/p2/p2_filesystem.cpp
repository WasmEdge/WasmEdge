// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/filesystem.h"
#include "executor/component/executor.h"
#include "host/wasi/component/node.h"
#include "host/wasi/p2/filesystem.h"

#include <array>
#include <cstring>
#include <memory>
#include <utility>

namespace WasmEdge {
namespace Host {
namespace WasiP2 {

namespace {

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
    return DescriptorType::Unknown;
  }
}

DescriptorStat getStat(const __wasi_filestat_t &Stat) noexcept {
  DescriptorStat Out;
  Out.Type = getType(Stat.filetype);
  Out.LinkCount = Stat.nlink;
  Out.Size = Stat.size;
  Out.DataAccess = Datetime::fromNanos(Stat.atim);
  Out.DataModification = Datetime::fromNanos(Stat.mtim);
  Out.StatusChange = Datetime::fromNanos(Stat.ctim);
  return Out;
}

// The status result of a preview-1 call.
FsResult<Runtime::Component::WitUnit>
getStatus(WASI::WasiExpect<void> Res) noexcept {
  if (!Res) {
    return Unexpected<WasiComponent::FsErrorCode>(
        WasiComponent::getFsError(Res.error()));
  }
  return Runtime::Component::WitUnit{};
}

// Every entry of the directory behind Node but `.` and `..`.
WASI::WasiExpect<std::vector<DirectoryEntry>>
getEntries(WASI::VINode &Node) noexcept {
  std::vector<DirectoryEntry> Entries;
  std::vector<uint8_t> Buffer(4096);
  __wasi_dircookie_t Cookie = 0;
  bool HasMore = true;
  while (HasMore) {
    __wasi_size_t Size = 0;
    EXPECTED_TRY(Node.fdReaddir(Buffer, Cookie, Size));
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
      if (Name != "." && Name != "..") {
        Entries.push_back(
            DirectoryEntry{getType(Dirent.d_type), std::move(Name)});
      }
    }
    if (Offset == 0 && Size > 0) {
      return WASI::WasiUnexpect(__WASI_ERRNO_NAMETOOLONG);
    }
    HasMore = IsPartial || Size == Buffer.size();
  }
  return Entries;
}

} // namespace

Expect<FsResult<Runtime::Component::Own<InputStream>>>
DescriptorReadViaStream::body(Runtime::Component::CallingFrame &,
                              Runtime::Component::Borrow<WASI::VINode> Self,
                              uint64_t Offset) {
  auto Node = WasiComponent::getNode(Table, Self.Rep);
  if (Node && (*Node)->isDirectory()) {
    Node = WASI::WasiUnexpect(__WASI_ERRNO_ISDIR);
  }
  if (!Node) {
    return FsResult<Runtime::Component::Own<InputStream>>(
        Unexpected<WasiComponent::FsErrorCode>(
            WasiComponent::getFsError(Node.error())));
  }
  auto Stream = std::make_unique<NodeInputStream>(std::move(*Node),
                                                  InputKind::File, Offset);
  return FsResult<Runtime::Component::Own<InputStream>>(
      Runtime::Component::Own<InputStream>{
          Io.getInputs().add(std::move(Stream))});
}

Expect<FsResult<Runtime::Component::Own<OutputStream>>>
DescriptorWriteViaStream::body(Runtime::Component::CallingFrame &,
                               Runtime::Component::Borrow<WASI::VINode> Self,
                               uint64_t Offset) {
  auto Node = WasiComponent::getFileNode(Table, Self.Rep);
  if (!Node) {
    return FsResult<Runtime::Component::Own<OutputStream>>(
        Unexpected<WasiComponent::FsErrorCode>(
            WasiComponent::getFsError(Node.error())));
  }
  auto Stream = std::make_unique<NodeOutputStream>(std::move(*Node),
                                                   OutputKind::File, Offset);
  return FsResult<Runtime::Component::Own<OutputStream>>(
      Runtime::Component::Own<OutputStream>{
          Io.getOutputs().add(std::move(Stream))});
}

Expect<FsResult<Runtime::Component::Own<OutputStream>>>
DescriptorAppendViaStream::body(Runtime::Component::CallingFrame &,
                                Runtime::Component::Borrow<WASI::VINode> Self) {
  auto Node = WasiComponent::getFileNode(Table, Self.Rep);
  if (!Node) {
    return FsResult<Runtime::Component::Own<OutputStream>>(
        Unexpected<WasiComponent::FsErrorCode>(
            WasiComponent::getFsError(Node.error())));
  }
  auto Stream =
      std::make_unique<NodeOutputStream>(std::move(*Node), OutputKind::Append);
  return FsResult<Runtime::Component::Own<OutputStream>>(
      Runtime::Component::Own<OutputStream>{
          Io.getOutputs().add(std::move(Stream))});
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
        Unexpected<WasiComponent::FsErrorCode>(
            WasiComponent::getFsError(Node.error())));
  }
  __wasi_fdstat_t Stat;
  std::memset(&Stat, 0, sizeof(Stat));
  if (auto Res = (*Node)->fdFdstatGet(Stat); !Res) {
    return FsResult<WasiComponent::DescriptorFlags>(
        Unexpected<WasiComponent::FsErrorCode>(
            WasiComponent::getFsError(Res.error())));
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
    return FsResult<DescriptorType>(Unexpected<WasiComponent::FsErrorCode>(
        WasiComponent::getFsError(Node.error())));
  }
  auto Stat = WasiComponent::getFdFilestat(**Node);
  if (!Stat) {
    return FsResult<DescriptorType>(Unexpected<WasiComponent::FsErrorCode>(
        WasiComponent::getFsError(Stat.error())));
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

Expect<FsResult<std::tuple<std::vector<uint8_t>, bool>>>
DescriptorRead::body(Runtime::Component::CallingFrame &,
                     Runtime::Component::Borrow<WASI::VINode> Self,
                     uint64_t Length, uint64_t Offset) {
  auto Node = WasiComponent::getFileNode(Table, Self.Rep);
  if (!Node) {
    return FsResult<std::tuple<std::vector<uint8_t>, bool>>(
        Unexpected<WasiComponent::FsErrorCode>(
            WasiComponent::getFsError(Node.error())));
  }
  std::vector<uint8_t> Buffer(
      static_cast<size_t>(std::min<uint64_t>(Length, 1U << 20)));
  __wasi_size_t Count = 0;
  if (!Buffer.empty()) {
    std::array<Span<uint8_t>, 1> IOVs{Span<uint8_t>(Buffer)};
    if (auto Res = (*Node)->fdPread(IOVs, Offset, Count); !Res) {
      return FsResult<std::tuple<std::vector<uint8_t>, bool>>(
          Unexpected<WasiComponent::FsErrorCode>(
              WasiComponent::getTransferError(Res.error())));
    }
  }
  const bool IsEnd = Count == 0 && Length > 0;
  Buffer.resize(Count);
  return FsResult<std::tuple<std::vector<uint8_t>, bool>>(
      std::make_tuple(std::move(Buffer), IsEnd));
}

Expect<FsResult<uint64_t>>
DescriptorWrite::body(Runtime::Component::CallingFrame &,
                      Runtime::Component::Borrow<WASI::VINode> Self,
                      std::vector<uint8_t> Buffer, uint64_t Offset) {
  auto Node = WasiComponent::getFileNode(Table, Self.Rep);
  if (!Node) {
    return FsResult<uint64_t>(Unexpected<WasiComponent::FsErrorCode>(
        WasiComponent::getFsError(Node.error())));
  }
  std::array<Span<const uint8_t>, 1> IOVs{Span<const uint8_t>(Buffer)};
  __wasi_size_t Written = 0;
  if (auto Res = (*Node)->fdPwrite(IOVs, Offset, Written); !Res) {
    return FsResult<uint64_t>(Unexpected<WasiComponent::FsErrorCode>(
        WasiComponent::getTransferError(Res.error())));
  }
  return FsResult<uint64_t>(static_cast<uint64_t>(Written));
}

Expect<FsResult<Runtime::Component::Own<DirectoryEntryStream>>>
DescriptorReadDirectory::body(Runtime::Component::CallingFrame &,
                              Runtime::Component::Borrow<WASI::VINode> Self) {
  auto Node = WasiComponent::getNode(Table, Self.Rep);
  if (!Node) {
    return FsResult<Runtime::Component::Own<DirectoryEntryStream>>(
        Unexpected<WasiComponent::FsErrorCode>(
            WasiComponent::getFsError(Node.error())));
  }
  auto Entries = getEntries(**Node);
  if (!Entries) {
    return FsResult<Runtime::Component::Own<DirectoryEntryStream>>(
        Unexpected<WasiComponent::FsErrorCode>(
            WasiComponent::getFsError(Entries.error())));
  }
  auto Stream = std::make_unique<DirectoryEntryStream>();
  Stream->Entries = std::move(*Entries);
  return FsResult<Runtime::Component::Own<DirectoryEntryStream>>(
      Runtime::Component::Own<DirectoryEntryStream>{
          Directories.add(std::move(Stream))});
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
    return FsResult<DescriptorStat>(Unexpected<WasiComponent::FsErrorCode>(
        WasiComponent::getFsError(Node.error())));
  }
  auto Stat = WasiComponent::getFdFilestat(**Node);
  if (!Stat) {
    return FsResult<DescriptorStat>(Unexpected<WasiComponent::FsErrorCode>(
        WasiComponent::getFsError(Stat.error())));
  }
  return FsResult<DescriptorStat>(getStat(*Stat));
}

Expect<FsResult<DescriptorStat>>
DescriptorStatAt::body(Runtime::Component::CallingFrame &,
                       Runtime::Component::Borrow<WASI::VINode> Self,
                       WasiComponent::PathFlags Flags, std::string Path) {
  auto Node = WasiComponent::getDirectoryNode(Table, Self.Rep, Path);
  if (!Node) {
    return FsResult<DescriptorStat>(Unexpected<WasiComponent::FsErrorCode>(
        WasiComponent::getFsError(Node.error())));
  }
  auto Stat = WasiComponent::getPathFilestat(
      *Node, WasiComponent::getLookupFlags(Flags), Path);
  if (!Stat) {
    return FsResult<DescriptorStat>(Unexpected<WasiComponent::FsErrorCode>(
        WasiComponent::getFsError(Stat.error())));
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
        Unexpected<WasiComponent::FsErrorCode>(
            WasiComponent::getFsError(Node.error())));
  }
  auto Opened =
      WasiComponent::openAt(std::move(*Node), Flags, Path, Open, Access);
  if (!Opened) {
    return FsResult<Runtime::Component::Own<WASI::VINode>>(
        Unexpected<WasiComponent::FsErrorCode>(
            WasiComponent::getFsError(Opened.error())));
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
    return FsResult<std::string>(Unexpected<WasiComponent::FsErrorCode>(
        WasiComponent::getFsError(Node.error())));
  }
  std::vector<char> Buffer(4096);
  __wasi_size_t Read = 0;
  if (auto Res = WASI::VINode::pathReadlink(*Node, Path, Buffer, Read); !Res) {
    return FsResult<std::string>(Unexpected<WasiComponent::FsErrorCode>(
        WasiComponent::getFsError(Res.error())));
  }
  // A target that is no UTF-8 is no string.
  std::string Target(Buffer.data(), Read);
  if (!Frame.getExecutor().isValidUTF8(Target)) {
    return FsResult<std::string>(Unexpected<WasiComponent::FsErrorCode>(
        WasiComponent::FsErrorCode::IllegalByteSequence));
  }
  // An absolute target names nothing the guest may reach.
  if (u8path(Target).has_root_path()) {
    return FsResult<std::string>(Unexpected<WasiComponent::FsErrorCode>(
        WasiComponent::FsErrorCode::NotPermitted));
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
  auto Res = WASI::VINode::pathUnlinkFile(*Node, Path);
  // A directory is no file to unlink, whatever the system calls it.
  if (!Res && Res.error() != __WASI_ERRNO_ISDIR) {
    if (auto Stat = WasiComponent::getPathFilestat(
            *Node, static_cast<__wasi_lookupflags_t>(0), Path);
        Stat && Stat->filetype == __WASI_FILETYPE_DIRECTORY) {
      Res = WASI::WasiUnexpect(__WASI_ERRNO_ISDIR);
    }
  }
  return getStatus(Res);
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
        Unexpected<WasiComponent::FsErrorCode>(
            WasiComponent::getFsError(Node.error())));
  }
  auto Stat = WasiComponent::getFdFilestat(**Node);
  if (!Stat) {
    return FsResult<WasiComponent::MetadataHashValue>(
        Unexpected<WasiComponent::FsErrorCode>(
            WasiComponent::getFsError(Stat.error())));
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
        Unexpected<WasiComponent::FsErrorCode>(
            WasiComponent::getFsError(Node.error())));
  }
  auto Stat = WasiComponent::getPathFilestat(
      *Node, WasiComponent::getLookupFlags(Flags), Path);
  if (!Stat) {
    return FsResult<WasiComponent::MetadataHashValue>(
        Unexpected<WasiComponent::FsErrorCode>(
            WasiComponent::getFsError(Stat.error())));
  }
  return FsResult<WasiComponent::MetadataHashValue>(
      WasiComponent::MetadataHashValue(*Stat));
}

Expect<FsResult<std::optional<DirectoryEntry>>> ReadDirectoryEntry::body(
    Runtime::Component::CallingFrame &Frame,
    Runtime::Component::Borrow<DirectoryEntryStream> Self) {
  auto *Stream = Directories.get(Self.Rep);
  if (!Stream) {
    return FsResult<std::optional<DirectoryEntry>>(
        Unexpected<WasiComponent::FsErrorCode>(
            WasiComponent::FsErrorCode::BadDescriptor));
  }
  if (Stream->Next >= Stream->Entries.size()) {
    return FsResult<std::optional<DirectoryEntry>>(
        std::optional<DirectoryEntry>());
  }
  // An entry whose name is no UTF-8 is an error of its own; the next follows.
  const auto &Entry = Stream->Entries[Stream->Next++];
  if (!Frame.getExecutor().isValidUTF8(Entry.Name)) {
    return FsResult<std::optional<DirectoryEntry>>(
        Unexpected<WasiComponent::FsErrorCode>(
            WasiComponent::FsErrorCode::IllegalByteSequence));
  }
  return FsResult<std::optional<DirectoryEntry>>(
      std::optional<DirectoryEntry>(Entry));
}

Expect<std::optional<WasiComponent::FsErrorCode>>
FilesystemErrorCode::body(Runtime::Component::CallingFrame &,
                          Runtime::Component::Borrow<IoError> Err) {
  // The error of a socket or of a message body is none of the filesystem.
  auto *Error = Io.getErrors().get(Err.Rep);
  if (!Error || !Error->IsFile) {
    return std::optional<WasiComponent::FsErrorCode>();
  }
  return std::optional<WasiComponent::FsErrorCode>(
      WasiComponent::getFsError(Error->Errno));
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

FilesystemTypesInstance::FilesystemTypesInstance(IoHost &HostIo)
    : ComponentInstance("wasi:filesystem/types@0.2.12") {
  exportType("input-stream",
             addSharedResourceType<InputStream>(HostIo.InputType));
  exportType("output-stream",
             addSharedResourceType<OutputStream>(HostIo.OutputType));
  exportType("error", addSharedResourceType<IoError>(HostIo.ErrorType));
  exportType("descriptor",
             addHostResourceType<WASI::VINode>(
                 [this](uint64_t Rep) { Descriptors.remove(Rep); }));
  exportType("directory-entry-stream",
             addHostResourceType<DirectoryEntryStream>(
                 [this](uint64_t Rep) { Directories.remove(Rep); }));
  const auto Mint = getTypeMinter();
  exportType("datetime",
             Runtime::Component::Wit<Datetime>::type(Mint).getTypeIndex());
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
             Runtime::Component::Wit<WasiComponent::FsErrorCode>::type(Mint)
                 .getTypeIndex());
  exportType("advice",
             Runtime::Component::Wit<WasiComponent::Advice>::type(Mint)
                 .getTypeIndex());
  exportType(
      "metadata-hash-value",
      Runtime::Component::Wit<WasiComponent::MetadataHashValue>::type(Mint)
          .getTypeIndex());

  addHostFunc("[method]descriptor.read-via-stream",
              std::make_unique<DescriptorReadViaStream>(HostIo, Descriptors));
  addHostFunc("[method]descriptor.write-via-stream",
              std::make_unique<DescriptorWriteViaStream>(HostIo, Descriptors));
  addHostFunc("[method]descriptor.append-via-stream",
              std::make_unique<DescriptorAppendViaStream>(HostIo, Descriptors));
  addHostFunc("[method]descriptor.advise",
              std::make_unique<DescriptorAdvise>(HostIo, Descriptors));
  addHostFunc("[method]descriptor.sync-data",
              std::make_unique<DescriptorSyncData>(HostIo, Descriptors));
  addHostFunc("[method]descriptor.get-flags",
              std::make_unique<DescriptorGetFlags>(HostIo, Descriptors));
  addHostFunc("[method]descriptor.get-type",
              std::make_unique<DescriptorGetType>(HostIo, Descriptors));
  addHostFunc("[method]descriptor.set-size",
              std::make_unique<DescriptorSetSize>(HostIo, Descriptors));
  addHostFunc("[method]descriptor.set-times",
              std::make_unique<DescriptorSetTimes>(HostIo, Descriptors));
  addHostFunc("[method]descriptor.read",
              std::make_unique<DescriptorRead>(HostIo, Descriptors));
  addHostFunc("[method]descriptor.write",
              std::make_unique<DescriptorWrite>(HostIo, Descriptors));
  addHostFunc("[method]descriptor.read-directory",
              std::make_unique<DescriptorReadDirectory>(HostIo, Descriptors,
                                                        Directories));
  addHostFunc("[method]descriptor.sync",
              std::make_unique<DescriptorSync>(HostIo, Descriptors));
  addHostFunc(
      "[method]descriptor.create-directory-at",
      std::make_unique<DescriptorCreateDirectoryAt>(HostIo, Descriptors));
  addHostFunc("[method]descriptor.stat",
              std::make_unique<DescriptorStatFunc>(HostIo, Descriptors));
  addHostFunc("[method]descriptor.stat-at",
              std::make_unique<DescriptorStatAt>(HostIo, Descriptors));
  addHostFunc("[method]descriptor.set-times-at",
              std::make_unique<DescriptorSetTimesAt>(HostIo, Descriptors));
  addHostFunc("[method]descriptor.link-at",
              std::make_unique<DescriptorLinkAt>(HostIo, Descriptors));
  addHostFunc("[method]descriptor.open-at",
              std::make_unique<DescriptorOpenAt>(HostIo, Descriptors));
  addHostFunc("[method]descriptor.readlink-at",
              std::make_unique<DescriptorReadlinkAt>(HostIo, Descriptors));
  addHostFunc(
      "[method]descriptor.remove-directory-at",
      std::make_unique<DescriptorRemoveDirectoryAt>(HostIo, Descriptors));
  addHostFunc("[method]descriptor.rename-at",
              std::make_unique<DescriptorRenameAt>(HostIo, Descriptors));
  addHostFunc("[method]descriptor.symlink-at",
              std::make_unique<DescriptorSymlinkAt>(HostIo, Descriptors));
  addHostFunc("[method]descriptor.unlink-file-at",
              std::make_unique<DescriptorUnlinkFileAt>(HostIo, Descriptors));
  addHostFunc("[method]descriptor.is-same-object",
              std::make_unique<DescriptorIsSameObject>(HostIo, Descriptors));
  addHostFunc("[method]descriptor.metadata-hash",
              std::make_unique<DescriptorMetadataHash>(HostIo, Descriptors));
  addHostFunc("[method]descriptor.metadata-hash-at",
              std::make_unique<DescriptorMetadataHashAt>(HostIo, Descriptors));
  addHostFunc("[method]directory-entry-stream.read-directory-entry",
              std::make_unique<ReadDirectoryEntry>(Directories));
  addHostFunc("filesystem-error-code",
              std::make_unique<FilesystemErrorCode>(HostIo));
}

PreopensInstance::PreopensInstance(WASI::Environ &HostEnv,
                                   FilesystemTypesInstance &Types)
    : ComponentInstance("wasi:filesystem/preopens@0.2.12") {
  exportType("descriptor", addSharedResourceType<WASI::VINode>(
                               Types.findTypeResource("descriptor")));
  addHostFunc("get-directories", std::make_unique<GetDirectories>(
                                     HostEnv, Types.getDescriptors()));
}

std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newFilesystemInstances(WASI::Environ &HostEnv, IoHost &HostIo) {
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>> Out;
  auto Types = std::make_unique<FilesystemTypesInstance>(HostIo);
  auto Preopens = std::make_unique<PreopensInstance>(HostEnv, *Types);
  Out.push_back(std::move(Types));
  Out.push_back(std::move(Preopens));
  return Out;
}

} // namespace WasiP2
} // namespace Host
} // namespace WasmEdge
