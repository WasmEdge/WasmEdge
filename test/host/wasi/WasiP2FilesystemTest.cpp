// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- test/host/wasi/WasiP2FilesystemTest.cpp - wasi:filesystem@0.2.12 --===//

#include "common/component_variant.h"
#include "common/defines.h"
#include "common/filesystem.h"
#include "host/wasi/component/env.h"
#include "host/wasi/p2/filesystem.h"
#include "host/wasi/p2/io.h"
#include "hostcall.h"
#include "runtime/component/wit.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <fstream>
#include <memory>
#include <string>
#include <system_error>
#include <tuple>
#include <vector>

namespace {

using namespace WasmEdge;
using namespace Host::WasiP2;
using HostTest::call;
namespace fs = std::filesystem;

class WasiP2FilesystemTest : public testing::Test {
protected:
  void SetUp() override {
    // A relative root: a drive letter would split the `guest:host` preopen.
    Root = fs::path("wasmedge_p2_filesystem_test");
    fs::remove_all(Root);
    fs::create_directories(Root);
    const std::vector<std::string> Dirs{"/:" + Root.string()};
    Env.init(Dirs, "prog", {}, {});
    Io = std::make_unique<IoHost>(Env);
    IoInsts = newIoInstances(*Io);
    Insts = newFilesystemInstances(Env, *Io);
    Types = static_cast<FilesystemTypesInstance *>(Insts[0].get());
    auto Res = call(*Insts[1], "get-directories", {});
    ASSERT_TRUE(Res);
    auto Dirs2 = Runtime::Component::Wit<
        std::vector<std::tuple<Runtime::Component::Own<Host::WASI::VINode>,
                               std::string>>>::from((*Res)[0]);
    ASSERT_EQ(Dirs2.size(), 1u);
    RootRep = std::get<0>(Dirs2[0]).Rep;
  }
  void TearDown() override { fs::remove_all(Root); }

  ComponentValVariant self(uint64_t Rep) {
    return Runtime::Component::Wit<Descriptor>::into(Descriptor{Rep});
  }
  ComponentValVariant str(std::string S) {
    return Runtime::Component::Wit<std::string>::into(std::move(S));
  }
  FsResult<Runtime::Component::Own<Host::WASI::VINode>>
  openAt(uint64_t Dir, std::string Path, uint32_t Open, uint32_t Flags) {
    auto Res = call(
        *Types, "[method]descriptor.open-at",
        {self(Dir), Runtime::Component::Wit<PathFlags>::into(PathFlags(0)),
         str(std::move(Path)),
         Runtime::Component::Wit<OpenFlags>::into(static_cast<OpenFlags>(Open)),
         Runtime::Component::Wit<DescriptorFlags>::into(
             static_cast<DescriptorFlags>(Flags))});
    if (!Res) {
      return Unexpected<FsErrorCode>(FsErrorCode::Io);
    }
    return Runtime::Component::Wit<
        FsResult<Runtime::Component::Own<Host::WASI::VINode>>>::from((*Res)[0]);
  }

  fs::path Root;
  Host::WasiComponent::Env Env;
  std::unique_ptr<IoHost> Io;
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>> IoInsts;
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>> Insts;
  FilesystemTypesInstance *Types = nullptr;
  uint64_t RootRep = 0;
};

TEST_F(WasiP2FilesystemTest, TypesAndSharedResources) {
  EXPECT_EQ(Insts[0]->getComponentName(), "wasi:filesystem/types@0.2.12");
  EXPECT_EQ(Insts[1]->getComponentName(), "wasi:filesystem/preopens@0.2.12");
  EXPECT_EQ(Types->findTypeResource("input-stream"), Io->InputType);
  EXPECT_EQ(Types->findTypeResource("error"), Io->ErrorType);
  EXPECT_NE(Types->findTypeResource("directory-entry-stream"), nullptr);
  const auto *Err = Types->findType("error-code");
  ASSERT_NE(Err, nullptr);
  ASSERT_TRUE(Err->getDefValType().isEnumTy());
  EXPECT_EQ(Err->getDefValType().getEnum().Labels.size(), 37u);
  EXPECT_EQ(Err->getDefValType().getEnum().Labels[1], "would-block");
  const auto *Ty = Types->findType("descriptor-type");
  ASSERT_TRUE(Ty->getDefValType().isEnumTy());
  EXPECT_EQ(Ty->getDefValType().getEnum().Labels[0], "unknown");
  auto *Stat = Types->findFunction("[method]descriptor.stat");
  ASSERT_NE(Stat, nullptr);
  EXPECT_FALSE(Stat->getFuncType().isAsync());
}

TEST_F(WasiP2FilesystemTest, PreopensKeepTheirDeclaredNames) {
  Host::WasiComponent::Env Named;
  const std::vector<std::string> Dirs{"/fixture:" + Root.string(),
                                      "scratch:" + Root.string()};
  Named.init(Dirs, "prog", {}, {});
  IoHost NamedIo(Named);
  auto NamedInsts = newFilesystemInstances(Named, NamedIo);
  auto Res = call(*NamedInsts[1], "get-directories", {});
  ASSERT_TRUE(Res);
  auto Got = Runtime::Component::Wit<
      std::vector<std::tuple<Runtime::Component::Own<Host::WASI::VINode>,
                             std::string>>>::from((*Res)[0]);
  ASSERT_EQ(Got.size(), 2u);
  EXPECT_EQ(std::get<1>(Got[0]), "/fixture");
  EXPECT_EQ(std::get<1>(Got[1]), "scratch");
}

TEST_F(WasiP2FilesystemTest, ReadWriteAndStreams) {
  auto File = openAt(RootRep, "p2.txt", 1 | 8, 1 | 2);
  ASSERT_TRUE(File);
  auto Written = call(
      *Types, "[method]descriptor.write",
      {self(File->Rep),
       Runtime::Component::Wit<std::vector<uint8_t>>::into({'a', 'b', 'c'}),
       ComponentValVariant{uint64_t(0)}});
  ASSERT_TRUE(Written);
  EXPECT_EQ(*Runtime::Component::Wit<FsResult<uint64_t>>::from((*Written)[0]),
            3u);
  auto Read = call(*Types, "[method]descriptor.read",
                   {self(File->Rep), ComponentValVariant{uint64_t(10)},
                    ComponentValVariant{uint64_t(1)}});
  ASSERT_TRUE(Read);
  using Chunk = std::tuple<std::vector<uint8_t>, bool>;
  auto Got = Runtime::Component::Wit<FsResult<Chunk>>::from((*Read)[0]);
  ASSERT_TRUE(Got);
  EXPECT_EQ(std::get<0>(*Got), (std::vector<uint8_t>{'b', 'c'}));
  EXPECT_FALSE(std::get<1>(*Got));
  auto End = call(*Types, "[method]descriptor.read",
                  {self(File->Rep), ComponentValVariant{uint64_t(10)},
                   ComponentValVariant{uint64_t(3)}});
  ASSERT_TRUE(End);
  EXPECT_TRUE(
      std::get<1>(*Runtime::Component::Wit<FsResult<Chunk>>::from((*End)[0])));

  auto Append =
      call(*Types, "[method]descriptor.append-via-stream", {self(File->Rep)});
  ASSERT_TRUE(Append);
  auto Out = Runtime::Component::Wit<
      FsResult<Runtime::Component::Own<OutputStream>>>::from((*Append)[0]);
  ASSERT_TRUE(Out);
  auto Wrote =
      call(*IoInsts[2], "[method]output-stream.blocking-write-and-flush",
           {Runtime::Component::Wit<OutputBorrow>::into(OutputBorrow{Out->Rep}),
            Runtime::Component::Wit<std::vector<uint8_t>>::into({'d', 'e'})});
  ASSERT_TRUE(Wrote);
  EXPECT_TRUE(
      Runtime::Component::Wit<IoResult<Runtime::Component::WitUnit>>::from(
          (*Wrote)[0]));
  auto In = call(*Types, "[method]descriptor.read-via-stream",
                 {self(File->Rep), ComponentValVariant{uint64_t(1)}});
  ASSERT_TRUE(In);
  auto Input = Runtime::Component::Wit<
      FsResult<Runtime::Component::Own<InputStream>>>::from((*In)[0]);
  ASSERT_TRUE(Input);
  auto Rest =
      call(*IoInsts[2], "[method]input-stream.blocking-read",
           {Runtime::Component::Wit<InputBorrow>::into(InputBorrow{Input->Rep}),
            ComponentValVariant{uint64_t(100)}});
  ASSERT_TRUE(Rest);
  EXPECT_EQ(*Runtime::Component::Wit<IoResult<std::vector<uint8_t>>>::from(
                (*Rest)[0]),
            (std::vector<uint8_t>{'b', 'c', 'd', 'e'}));
  auto Eof =
      call(*IoInsts[2], "[method]input-stream.blocking-read",
           {Runtime::Component::Wit<InputBorrow>::into(InputBorrow{Input->Rep}),
            ComponentValVariant{uint64_t(100)}});
  ASSERT_TRUE(Eof);
  EXPECT_TRUE(
      Runtime::Component::Wit<IoResult<std::vector<uint8_t>>>::from((*Eof)[0])
          .error()
          .Closed);
  std::ifstream Check(Root / "p2.txt", std::ios::binary);
  std::string Content((std::istreambuf_iterator<char>(Check)),
                      std::istreambuf_iterator<char>());
  EXPECT_EQ(Content, "abcde");
}

TEST_F(WasiP2FilesystemTest, OpenAtPermissions) {
  // Test the access an open asks for.
  //
  //   1.  A creating or a truncating open writes.
  //   2.  A directory is not created by an open.
  //   3.  A read-only directory takes reading opens only.
  auto GetFlags = [this](uint64_t Rep) {
    auto Res = call(*Types, "[method]descriptor.get-flags", {self(Rep)});
    EXPECT_TRUE(Res);
    auto Flags =
        Runtime::Component::Wit<FsResult<DescriptorFlags>>::from((*Res)[0]);
    EXPECT_TRUE(Flags);
    return Flags ? static_cast<uint32_t>(*Flags) : 0;
  };
  const uint32_t Create = static_cast<uint32_t>(OpenFlags::Create);
  const uint32_t Directory = static_cast<uint32_t>(OpenFlags::Directory);
  const uint32_t Truncate = static_cast<uint32_t>(OpenFlags::Truncate);
  const uint32_t Read = static_cast<uint32_t>(DescriptorFlags::Read);
  const uint32_t Write = static_cast<uint32_t>(DescriptorFlags::Write);

  // A creating or a truncating open writes.
  {
    auto Made = openAt(RootRep, "kept.txt", Create, Read);
    ASSERT_TRUE(Made);
    EXPECT_EQ(GetFlags(Made->Rep) & (Read | Write), Read | Write);
    std::ofstream(Root / "kept.txt") << "kept";
#if !WASMEDGE_OS_WINDOWS
    // The preview-1 layer of Windows fails an open that only truncates.
    auto Cut = openAt(RootRep, "kept.txt", Truncate, Read);
    ASSERT_TRUE(Cut);
    EXPECT_EQ(GetFlags(Cut->Rep) & (Read | Write), Read | Write);
    EXPECT_EQ(fs::file_size(Root / "kept.txt"), 0u);
#endif
  }

  // A directory is not created by an open.
  {
    auto Both = openAt(RootRep, "made", Create | Directory, Read);
    ASSERT_FALSE(Both);
    EXPECT_EQ(Both.error(), FsErrorCode::Invalid);
    EXPECT_FALSE(fs::exists(Root / "made"));
  }

  // A read-only directory takes reading opens only.
  {
    std::ofstream(Root / "kept.txt") << "kept";
    Host::WasiComponent::Env Fixed;
    const std::vector<std::string> Dirs{"/:" + Root.string() + ":readonly"};
    Fixed.init(Dirs, "prog", {}, {});
    IoHost FixedIo(Fixed);
    auto FixedInsts = newFilesystemInstances(Fixed, FixedIo);
    auto Listed = call(*FixedInsts[1], "get-directories", {});
    ASSERT_TRUE(Listed);
    const uint64_t Dir =
        std::get<0>(Runtime::Component::Wit<std::vector<
                        std::tuple<Runtime::Component::Own<Host::WASI::VINode>,
                                   std::string>>>::from((*Listed)[0])[0])
            .Rep;
    uint64_t Base = Dir;
    auto Open = [this, &FixedInsts, &Base](std::string Path, uint32_t OFlags,
                                           uint32_t Flags) {
      auto Res = call(*FixedInsts[0], "[method]descriptor.open-at",
                      {self(Base),
                       Runtime::Component::Wit<PathFlags>::into(PathFlags(0)),
                       str(std::move(Path)),
                       Runtime::Component::Wit<OpenFlags>::into(
                           static_cast<OpenFlags>(OFlags)),
                       Runtime::Component::Wit<DescriptorFlags>::into(
                           static_cast<DescriptorFlags>(Flags))});
      EXPECT_TRUE(Res);
      return Runtime::Component::
          Wit<FsResult<Runtime::Component::Own<Host::WASI::VINode>>>::from(
              (*Res)[0]);
    };
    auto Kept = Open("kept.txt", 0, Read);
    ASSERT_TRUE(Kept);
    for (const auto &[OFlags, Flags] :
         {std::pair{uint32_t(0), Write}, std::pair{uint32_t(0), Read | Write},
          std::pair{Truncate, Read}, std::pair{Create, Read}}) {
      auto Refused = Open("kept.txt", OFlags, Flags);
      ASSERT_FALSE(Refused) << OFlags << " " << Flags;
      EXPECT_EQ(Refused.error(), FsErrorCode::NotPermitted)
          << OFlags << " " << Flags;
    }
    EXPECT_EQ(fs::file_size(Root / "kept.txt"), 4u);
    // A file is no directory to open under, whatever the access.
    Base = Kept->Rep;
    auto Under = Open("x", 0, Write);
    ASSERT_FALSE(Under);
    EXPECT_EQ(Under.error(), FsErrorCode::NotDirectory);
  }
}

TEST_F(WasiP2FilesystemTest, DirectoryEntriesAndErrors) {
  std::ofstream(Root / "one.txt") << "1";
  std::ofstream(Root / "two.txt") << "22";
  fs::create_directory(Root / "sub");
  auto Res = call(*Types, "[method]descriptor.read-directory", {self(RootRep)});
  ASSERT_TRUE(Res);
  auto Stream = Runtime::Component::Wit<
      FsResult<Runtime::Component::Own<DirectoryEntryStream>>>::from((*Res)[0]);
  ASSERT_TRUE(Stream);
  std::vector<std::string> Names;
  while (true) {
    auto Entry =
        call(*Types, "[method]directory-entry-stream.read-directory-entry",
             {Runtime::Component::
                  Wit<Runtime::Component::Borrow<DirectoryEntryStream>>::into(
                      Runtime::Component::Borrow<DirectoryEntryStream>{
                          Stream->Rep})});
    ASSERT_TRUE(Entry);
    auto Next =
        Runtime::Component::Wit<FsResult<std::optional<DirectoryEntry>>>::from(
            (*Entry)[0]);
    ASSERT_TRUE(Next);
    if (!Next->has_value()) {
      break;
    }
    Names.push_back((*Next)->Name);
    if ((*Next)->Name == "sub") {
      EXPECT_EQ((*Next)->Type, DescriptorType::Directory);
    } else {
      EXPECT_EQ((*Next)->Type, DescriptorType::RegularFile);
    }
  }
  std::sort(Names.begin(), Names.end());
  EXPECT_EQ(Names, (std::vector<std::string>{"one.txt", "sub", "two.txt"}));

  auto Missing = openAt(RootRep, "missing", 0, 1);
  ASSERT_FALSE(Missing);
  EXPECT_EQ(Missing.error(), FsErrorCode::NoEntry);
  // A directory is no file to unlink, and the root syncs with no effect.
  auto Unlinked = call(*Types, "[method]descriptor.unlink-file-at",
                       {self(RootRep), str("sub")});
  ASSERT_TRUE(Unlinked);
  auto NotFile = Runtime::Component::Wit<FsStatus>::from((*Unlinked)[0]);
  ASSERT_FALSE(NotFile);
  EXPECT_EQ(NotFile.error(), FsErrorCode::IsDirectory);
  auto Synced = call(*Types, "[method]descriptor.sync", {self(RootRep)});
  ASSERT_TRUE(Synced);
  EXPECT_TRUE(Runtime::Component::Wit<FsStatus>::from((*Synced)[0]));
  auto RootFlags =
      call(*Types, "[method]descriptor.get-flags", {self(RootRep)});
  ASSERT_TRUE(RootFlags);
  auto Flags =
      Runtime::Component::Wit<FsResult<DescriptorFlags>>::from((*RootFlags)[0]);
  ASSERT_TRUE(Flags);
  EXPECT_NE(static_cast<uint32_t>(*Flags) &
                static_cast<uint32_t>(DescriptorFlags::Read),
            0u);
  // The error of a file stream has a code; that of another stream has none.
  auto Sealed = openAt(RootRep, "two.txt", 0, 1);
  ASSERT_TRUE(Sealed);
  auto Out = call(*Types, "[method]descriptor.write-via-stream",
                  {self(Sealed->Rep), ComponentValVariant{uint64_t(0)}});
  ASSERT_TRUE(Out);
  auto OutStream = Runtime::Component::Wit<
      FsResult<Runtime::Component::Own<OutputStream>>>::from((*Out)[0]);
  ASSERT_TRUE(OutStream);
  auto Wrote =
      call(*IoInsts[2], "[method]output-stream.write",
           {Runtime::Component::Wit<OutputBorrow>::into(
                OutputBorrow{OutStream->Rep}),
            Runtime::Component::Wit<std::vector<uint8_t>>::into({'x'})});
  ASSERT_TRUE(Wrote);
  auto Failed =
      Runtime::Component::Wit<IoResult<Runtime::Component::WitUnit>>::from(
          (*Wrote)[0]);
  ASSERT_FALSE(Failed);
  ASSERT_FALSE(Failed.error().Closed);
  const uint64_t OtherRep = Io->errors().add(
      std::make_unique<IoError>(IoError{__WASI_ERRNO_NOENT, "x"}));
  for (const auto &[ErrRep, HasCode] :
       {std::pair{Failed.error().ErrorRep, true}, std::pair{OtherRep, false}}) {
    auto Code =
        call(*Types, "filesystem-error-code",
             {Runtime::Component::Wit<ErrorBorrow>::into(ErrorBorrow{ErrRep})});
    ASSERT_TRUE(Code);
    EXPECT_EQ(
        Runtime::Component::Wit<std::optional<FsErrorCode>>::from((*Code)[0])
            .has_value(),
        HasCode);
  }
  auto Stat = call(*Types, "[method]descriptor.stat-at",
                   {self(RootRep),
                    Runtime::Component::Wit<PathFlags>::into(PathFlags(0)),
                    str("two.txt")});
  ASSERT_TRUE(Stat);
  auto S = Runtime::Component::Wit<FsResult<DescriptorStat>>::from((*Stat)[0]);
  ASSERT_TRUE(S);
  EXPECT_EQ(S->Size, 2u);
  EXPECT_EQ(S->Type, DescriptorType::RegularFile);
  EXPECT_GT(S->DataModification->Seconds, 1700000000u);

#if !WASMEDGE_OS_WINDOWS
  // The target of a link that is no UTF-8 is no string, where one can be made.
  std::error_code NoLink;
  fs::create_symlink(fs::path("\xff\xfe"), Root / "link", NoLink);
  if (!NoLink) {
    auto Link = call(*Types, "[method]descriptor.readlink-at",
                     {self(RootRep), str("link")});
    ASSERT_TRUE(Link);
    auto Target =
        Runtime::Component::Wit<FsResult<std::string>>::from((*Link)[0]);
    ASSERT_FALSE(Target);
    EXPECT_EQ(Target.error(), FsErrorCode::IllegalByteSequence);
  }
  // Nor is the name of such an entry, where the file system takes one.
  if (std::ofstream(Root / "\xff\xfe").good()) {
    auto Again =
        call(*Types, "[method]descriptor.read-directory", {self(RootRep)});
    ASSERT_TRUE(Again);
    auto Listing = Runtime::Component::
        Wit<FsResult<Runtime::Component::Own<DirectoryEntryStream>>>::from(
            (*Again)[0]);
    ASSERT_TRUE(Listing);
    uint32_t NumIllegal = 0;
    while (true) {
      auto Entry =
          call(*Types, "[method]directory-entry-stream.read-directory-entry",
               {Runtime::Component::
                    Wit<Runtime::Component::Borrow<DirectoryEntryStream>>::into(
                        Runtime::Component::Borrow<DirectoryEntryStream>{
                            Listing->Rep})});
      ASSERT_TRUE(Entry);
      auto Next = Runtime::Component::Wit<
          FsResult<std::optional<DirectoryEntry>>>::from((*Entry)[0]);
      if (!Next) {
        EXPECT_EQ(Next.error(), FsErrorCode::IllegalByteSequence);
        NumIllegal += 1;
      } else if (!Next->has_value()) {
        break;
      }
    }
    EXPECT_EQ(NumIllegal, 1u);
  }
#endif
}

TEST_F(WasiP2FilesystemTest, PathsCannotEscapePreopen) {
  auto Up = openAt(RootRep, "../outside.txt", 1, 2);
  ASSERT_FALSE(Up);
  EXPECT_EQ(Up.error(), FsErrorCode::NotPermitted);
  EXPECT_FALSE(fs::exists(Root.parent_path() / "outside.txt"));

  // A NUL does not hide `..` from the resolution.
  auto Hidden = openAt(RootRep, std::string("..\0/outside.txt", 15), 1, 2);
  EXPECT_FALSE(Hidden);
  if (!Hidden) {
    EXPECT_EQ(Hidden.error(), FsErrorCode::Invalid);
  }
  EXPECT_FALSE(fs::exists(Root.parent_path() / "outside.txt"));
  fs::remove(Root.parent_path() / "outside.txt");

  // A link takes no absolute target, and an absolute target is not read back.
  auto Rooted = call(*Types, "[method]descriptor.symlink-at",
                     {self(RootRep), str("/etc"), str("rooted")});
  ASSERT_TRUE(Rooted);
  auto Made = Runtime::Component::Wit<FsStatus>::from((*Rooted)[0]);
  ASSERT_FALSE(Made);
  EXPECT_EQ(Made.error(), FsErrorCode::NotPermitted);
#if !WASMEDGE_OS_WINDOWS
  std::error_code NoLink;
  fs::create_symlink(fs::path("/etc"), Root / "outer", NoLink);
  if (!NoLink) {
    auto Link = call(*Types, "[method]descriptor.readlink-at",
                     {self(RootRep), str("outer")});
    ASSERT_TRUE(Link);
    auto Target =
        Runtime::Component::Wit<FsResult<std::string>>::from((*Link)[0]);
    ASSERT_FALSE(Target);
    EXPECT_EQ(Target.error(), FsErrorCode::NotPermitted);
  }
#endif
}

} // namespace
