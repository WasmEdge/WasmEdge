// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "host/wasi/component/filesystem.h"

#include "common/defines.h"

#include <cstring>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace Host {
namespace WasiComponent {

namespace {

// Everything a descriptor may do; the open flags narrow read and write.
constexpr __wasi_rights_t AllRights = static_cast<__wasi_rights_t>(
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

} // namespace

MetadataHashValue::MetadataHashValue(const __wasi_filestat_t &Stat) noexcept {
  auto Mix = [](uint64_t Left, uint64_t Right) noexcept {
    uint64_t Mixed = Left + 0x9e3779b97f4a7c15ULL + (Right << 1);
    Mixed = (Mixed ^ (Mixed >> 30)) * 0xbf58476d1ce4e5b9ULL;
    Mixed = (Mixed ^ (Mixed >> 27)) * 0x94d049bb133111ebULL;
    return Mixed ^ (Mixed >> 31);
  };
  Lower = Mix(Mix(Stat.dev, Stat.ino), Mix(Stat.mtim, Stat.size));
  Upper = Mix(Mix(Stat.ino, Stat.dev), Mix(Stat.size, Stat.mtim));
}

FsErrorCode getFsError(__wasi_errno_t Errno) noexcept {
  switch (Errno) {
  case __WASI_ERRNO_ACCES:
    return FsErrorCode::Access;
  case __WASI_ERRNO_AGAIN:
    return FsErrorCode::WouldBlock;
  case __WASI_ERRNO_ALREADY:
    return FsErrorCode::Already;
  case __WASI_ERRNO_BADF:
    return FsErrorCode::BadDescriptor;
  case __WASI_ERRNO_BUSY:
    return FsErrorCode::Busy;
  case __WASI_ERRNO_DEADLK:
    return FsErrorCode::Deadlock;
  case __WASI_ERRNO_DQUOT:
    return FsErrorCode::Quota;
  case __WASI_ERRNO_EXIST:
    return FsErrorCode::Exist;
  case __WASI_ERRNO_FBIG:
    return FsErrorCode::FileTooLarge;
  case __WASI_ERRNO_ILSEQ:
    return FsErrorCode::IllegalByteSequence;
  case __WASI_ERRNO_INPROGRESS:
    return FsErrorCode::InProgress;
  case __WASI_ERRNO_INTR:
    return FsErrorCode::Interrupted;
  case __WASI_ERRNO_INVAL:
    return FsErrorCode::Invalid;
  case __WASI_ERRNO_IO:
    return FsErrorCode::Io;
  case __WASI_ERRNO_ISDIR:
    return FsErrorCode::IsDirectory;
  case __WASI_ERRNO_LOOP:
    return FsErrorCode::Loop;
  case __WASI_ERRNO_MLINK:
    return FsErrorCode::TooManyLinks;
  case __WASI_ERRNO_MSGSIZE:
    return FsErrorCode::MessageSize;
  case __WASI_ERRNO_NAMETOOLONG:
    return FsErrorCode::NameTooLong;
  case __WASI_ERRNO_NODEV:
    return FsErrorCode::NoDevice;
  case __WASI_ERRNO_NOENT:
    return FsErrorCode::NoEntry;
  case __WASI_ERRNO_NOLCK:
    return FsErrorCode::NoLock;
  case __WASI_ERRNO_NOMEM:
    return FsErrorCode::InsufficientMemory;
  case __WASI_ERRNO_NOSPC:
    return FsErrorCode::InsufficientSpace;
  case __WASI_ERRNO_NOTDIR:
    return FsErrorCode::NotDirectory;
  case __WASI_ERRNO_NOTEMPTY:
    return FsErrorCode::NotEmpty;
  case __WASI_ERRNO_NOTRECOVERABLE:
    return FsErrorCode::NotRecoverable;
  case __WASI_ERRNO_NOTSUP:
  case __WASI_ERRNO_NOSYS:
    return FsErrorCode::Unsupported;
  case __WASI_ERRNO_NOTTY:
    return FsErrorCode::NoTty;
  case __WASI_ERRNO_NXIO:
    return FsErrorCode::NoSuchDevice;
  case __WASI_ERRNO_OVERFLOW:
    return FsErrorCode::Overflow;
  case __WASI_ERRNO_PERM:
  case __WASI_ERRNO_NOTCAPABLE:
    return FsErrorCode::NotPermitted;
  case __WASI_ERRNO_PIPE:
    return FsErrorCode::Pipe;
  case __WASI_ERRNO_ROFS:
    return FsErrorCode::ReadOnly;
  case __WASI_ERRNO_SPIPE:
    return FsErrorCode::InvalidSeek;
  case __WASI_ERRNO_TXTBSY:
    return FsErrorCode::TextFileBusy;
  case __WASI_ERRNO_XDEV:
    return FsErrorCode::CrossDevice;
  default:
    return FsErrorCode::Io;
  }
}

FsErrorCode getTransferError(__wasi_errno_t Errno) noexcept {
  return Errno == __WASI_ERRNO_NOTCAPABLE ? FsErrorCode::BadDescriptor
                                          : getFsError(Errno);
}

__wasi_lookupflags_t getLookupFlags(PathFlags Flags) noexcept {
  return hasFlag(Flags, PathFlags::SymlinkFollow)
             ? __WASI_LOOKUPFLAGS_SYMLINK_FOLLOW
             : static_cast<__wasi_lookupflags_t>(0);
}

bool isMutable(const WASI::VINode &Node) noexcept {
  return Node.isDirectory() && Node.can(__WASI_RIGHTS_PATH_CREATE_FILE);
}

WASI::WasiExpect<std::shared_ptr<WASI::VINode>>
getNode(const Runtime::Component::ResourceTable<WASI::VINode, DescriptorHolder>
            &Table,
        uint64_t Rep) noexcept {
  const DescriptorHolder *Holder = Table.getHolder(Rep);
  if (!Holder) {
    return WASI::WasiUnexpect(__WASI_ERRNO_BADF);
  }
  return Holder->Node;
}

WASI::WasiExpect<std::shared_ptr<WASI::VINode>> getFileNode(
    const Runtime::Component::ResourceTable<WASI::VINode, DescriptorHolder>
        &Table,
    uint64_t Rep) noexcept {
  auto Node = getNode(Table, Rep);
  if (Node && (*Node)->isDirectory()) {
    return WASI::WasiUnexpect(__WASI_ERRNO_BADF);
  }
  return Node;
}

WASI::WasiExpect<std::shared_ptr<WASI::VINode>> getDirectoryNode(
    const Runtime::Component::ResourceTable<WASI::VINode, DescriptorHolder>
        &Table,
    uint64_t Rep, std::string_view Path) noexcept {
  if (!WASI::VINode::isPathValid(Path)) {
    return WASI::WasiUnexpect(__WASI_ERRNO_INVAL);
  }
  auto Node = getNode(Table, Rep);
  if (Node && !(*Node)->isDirectory()) {
    return WASI::WasiUnexpect(__WASI_ERRNO_NOTDIR);
  }
  return Node;
}

WASI::WasiExpect<std::shared_ptr<WASI::VINode>> getMutableDirectoryNode(
    const Runtime::Component::ResourceTable<WASI::VINode, DescriptorHolder>
        &Table,
    uint64_t Rep, std::string_view Path) noexcept {
  auto Node = getDirectoryNode(Table, Rep, Path);
  if (Node && !isMutable(**Node)) {
    return WASI::WasiUnexpect(__WASI_ERRNO_ROFS);
  }
  return Node;
}

WASI::WasiExpect<void> syncNode(std::shared_ptr<WASI::VINode> Node,
                                bool IsDataOnly) {
  if (!Node->isDirectory()) {
    if (!Node->can(__WASI_RIGHTS_FD_WRITE)) {
      return {};
    }
    return IsDataOnly ? Node->fdDatasync() : Node->fdSync();
  }
  if (!isMutable(*Node)) {
    return {};
  }
#if WASMEDGE_OS_WINDOWS
  // A directory handle cannot be flushed there.
  return {};
#else
  // The directory is synced through a handle of its own with these rights.
  EXPECTED_TRY(auto Opened,
               WASI::VINode::pathOpen(
                   std::move(Node), ".", static_cast<__wasi_lookupflags_t>(0),
                   __WASI_OFLAGS_DIRECTORY,
                   static_cast<__wasi_rights_t>(__WASI_RIGHTS_FD_DATASYNC |
                                                __WASI_RIGHTS_FD_SYNC |
                                                __WASI_RIGHTS_FD_READDIR),
                   static_cast<__wasi_rights_t>(0),
                   static_cast<__wasi_fdflags_t>(0)));
  return IsDataOnly ? Opened->fdDatasync() : Opened->fdSync();
#endif
}

Expect<
    std::vector<std::tuple<Runtime::Component::Own<WASI::VINode>, std::string>>>
GetDirectories::body(const Runtime::Component::CallingFrame &) {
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
    const bool IsMutating = isMutable(*Node);
    Out.emplace_back(Runtime::Component::Own<WASI::VINode>{Table.add(
                         DescriptorHolder{std::move(Node), IsMutating})},
                     std::move(Name));
  }
  return Out;
}

WASI::WasiExpect<bool> readDirectoryEntries(
    WASI::VINode &Node, __wasi_dircookie_t &Cookie,
    std::vector<std::pair<std::string, __wasi_filetype_t>> &Entries) noexcept {
  std::vector<uint8_t> Buffer(4096);
  __wasi_size_t Size = 0;
  EXPECTED_TRY(Node.fdReaddir(Buffer, Cookie, Size));
  // Entries are a dirent followed by the name; the last may be cut off.
  size_t Offset = 0;
  bool IsPartial = false;
  while (Offset + sizeof(__wasi_dirent_t) <= Size) {
    __wasi_dirent_t Dirent;
    std::memcpy(&Dirent, Buffer.data() + Offset, sizeof(Dirent));
    if (Offset + sizeof(Dirent) + Dirent.d_namlen > Size) {
      IsPartial = true;
      break;
    }
    std::string Name(
        reinterpret_cast<const char *>(Buffer.data() + Offset + sizeof(Dirent)),
        Dirent.d_namlen);
    Cookie = Dirent.d_next;
    Offset += sizeof(Dirent) + Dirent.d_namlen;
    if (Name != "." && Name != "..") {
      Entries.emplace_back(std::move(Name), Dirent.d_type);
    }
  }
  if (Offset == 0 && Size > 0) {
    return WASI::WasiUnexpect(__WASI_ERRNO_NAMETOOLONG);
  }
  return IsPartial || Size == Buffer.size();
}

WASI::WasiExpect<DescriptorHolder> openAt(std::shared_ptr<WASI::VINode> Dir,
                                          PathFlags Flags,
                                          std::string_view Path, OpenFlags Open,
                                          DescriptorFlags Access) {
  // An open that creates or truncates writes, and creates no directory.
  const bool IsMaking =
      hasFlag(Open, OpenFlags::Create) || hasFlag(Open, OpenFlags::Truncate);
  if (hasFlag(Open, OpenFlags::Directory) &&
      (IsMaking || hasFlag(Open, OpenFlags::Exclusive))) {
    return WASI::WasiUnexpect(__WASI_ERRNO_INVAL);
  }
  // A directory that may not change takes reading opens only.
  const bool IsWriting = IsMaking || hasFlag(Access, DescriptorFlags::Write);
  if ((IsWriting || hasFlag(Access, DescriptorFlags::MutateDirectory)) &&
      Dir->isDirectory() && !isMutable(*Dir)) {
    return WASI::WasiUnexpect(__WASI_ERRNO_ROFS);
  }
  // The preview-1 open mode follows the rights that imply reading or writing.
  uint64_t Rights = AllRights;
  if (!hasFlag(Access, DescriptorFlags::Read) &&
      hasFlag(Access, DescriptorFlags::Write)) {
    Rights &= ~static_cast<uint64_t>(__WASI_RIGHTS_FD_READ |
                                     __WASI_RIGHTS_FD_READDIR);
  }
  if (!IsWriting) {
    Rights &= ~static_cast<uint64_t>(
        __WASI_RIGHTS_FD_WRITE | __WASI_RIGHTS_FD_DATASYNC |
        __WASI_RIGHTS_FD_ALLOCATE | __WASI_RIGHTS_FD_FILESTAT_SET_SIZE);
  }
  uint32_t OFlags = 0;
  if (hasFlag(Open, OpenFlags::Create)) {
    OFlags |= __WASI_OFLAGS_CREAT;
  }
  if (hasFlag(Open, OpenFlags::Directory)) {
    OFlags |= __WASI_OFLAGS_DIRECTORY;
  }
  if (hasFlag(Open, OpenFlags::Create) && hasFlag(Open, OpenFlags::Exclusive)) {
    OFlags |= __WASI_OFLAGS_EXCL;
  }
  if (hasFlag(Open, OpenFlags::Truncate)) {
    OFlags |= __WASI_OFLAGS_TRUNC;
  }
  uint32_t FdFlags = 0;
  if (hasFlag(Access, DescriptorFlags::FileIntegritySync)) {
    FdFlags |= __WASI_FDFLAGS_SYNC;
  }
  if (hasFlag(Access, DescriptorFlags::DataIntegritySync)) {
    FdFlags |= __WASI_FDFLAGS_DSYNC;
  }
  if (hasFlag(Access, DescriptorFlags::RequestedWriteSync)) {
    FdFlags |= __WASI_FDFLAGS_RSYNC;
  }
  // The open of a FIFO does not wait for its other end, which would hold
  // the store; the file then reads and writes as one opened without that.
  EXPECTED_TRY(auto Opened, WASI::VINode::pathOpen(
                                std::move(Dir), Path, getLookupFlags(Flags),
                                static_cast<__wasi_oflags_t>(OFlags),
                                static_cast<__wasi_rights_t>(Rights), AllRights,
                                static_cast<__wasi_fdflags_t>(
                                    FdFlags | __WASI_FDFLAGS_NONBLOCK)));
  static_cast<void>(
      Opened->fdFdstatSetFlags(static_cast<__wasi_fdflags_t>(FdFlags)));
  // A directory holds `mutate-directory` when the open asked for it.
  const bool IsMutating = hasFlag(Access, DescriptorFlags::MutateDirectory) &&
                          Opened->isDirectory();
  return DescriptorHolder{std::move(Opened), IsMutating};
}

} // namespace WasiComponent
} // namespace Host
} // namespace WasmEdge
