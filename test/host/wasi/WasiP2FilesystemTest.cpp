// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- test/host/wasi/WasiP2FilesystemTest.cpp - wasi:filesystem@0.2.12 --===//

#include "common/component_variant.h"
#include "common/defines.h"
#include "common/filesystem.h"
#include "host/wasi/environ.h"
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
using namespace Host::WasiComponent;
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
    return Runtime::Component::
        Wit<Runtime::Component::Borrow<Host::WASI::VINode>>::into(
            Runtime::Component::Borrow<Host::WASI::VINode>{Rep});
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
  Host::WASI::Environ Env;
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
  const auto *Err = Types->findType("error-code");
  ASSERT_NE(Err, nullptr);
  ASSERT_TRUE(Err->getDefValType().isEnumTy());
  EXPECT_EQ(Err->getDefValType().getEnum().Labels.size(), 37u);
  EXPECT_EQ(Err->getDefValType().getEnum().Labels[1], "would-block");
  const auto *Ty = Types->findType("descriptor-type");
  ASSERT_TRUE(Ty->getDefValType().isEnumTy());
  EXPECT_EQ(Ty->getDefValType().getEnum().Labels[0], "unknown");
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
  auto Wrote = call(
      *IoInsts[2], "[method]output-stream.blocking-write-and-flush",
      {Runtime::Component::Wit<Runtime::Component::Borrow<OutputStream>>::into(
           Runtime::Component::Borrow<OutputStream>{Out->Rep}),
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
  auto Rest = call(
      *IoInsts[2], "[method]input-stream.blocking-read",
      {Runtime::Component::Wit<Runtime::Component::Borrow<InputStream>>::into(
           Runtime::Component::Borrow<InputStream>{Input->Rep}),
       ComponentValVariant{uint64_t(100)}});
  ASSERT_TRUE(Rest);
  EXPECT_EQ(*Runtime::Component::Wit<IoResult<std::vector<uint8_t>>>::from(
                (*Rest)[0]),
            (std::vector<uint8_t>{'b', 'c', 'd', 'e'}));
  auto Eof = call(
      *IoInsts[2], "[method]input-stream.blocking-read",
      {Runtime::Component::Wit<Runtime::Component::Borrow<InputStream>>::into(
           Runtime::Component::Borrow<InputStream>{Input->Rep}),
       ComponentValVariant{uint64_t(100)}});
  ASSERT_TRUE(Eof);
  EXPECT_TRUE(
      Runtime::Component::Wit<IoResult<std::vector<uint8_t>>>::from((*Eof)[0])
          .error()
          .isClosed());
  std::ifstream Check(Root / "p2.txt", std::ios::binary);
  std::string Content((std::istreambuf_iterator<char>(Check)),
                      std::istreambuf_iterator<char>());
  EXPECT_EQ(Content, "abcde");
}

TEST_F(WasiP2FilesystemTest, OpenAtPermissions) {
  // Test the access an open asks for.
  //
  //   1.  A creating or a truncating open writes.
  //   2.  An open reads unless it asks to write.
  //   3.  A directory is not created by an open.
  //   4.  A directory reports `mutate-directory` when the open asked for it.
  //   5.  A read-only directory refuses every change.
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
  const uint32_t Exclusive = static_cast<uint32_t>(OpenFlags::Exclusive);
  const uint32_t Read = static_cast<uint32_t>(DescriptorFlags::Read);
  const uint32_t Write = static_cast<uint32_t>(DescriptorFlags::Write);
  const uint32_t Mutate =
      static_cast<uint32_t>(DescriptorFlags::MutateDirectory);

  // A creating or a truncating open writes.
  {
    auto Made = openAt(RootRep, "kept.txt", Create, Read);
    ASSERT_TRUE(Made);
    EXPECT_EQ(GetFlags(Made->Rep) & (Read | Write), Read | Write);
    std::ofstream(Root / "kept.txt") << "kept";
    auto Cut = openAt(RootRep, "kept.txt", Truncate, Read);
    ASSERT_TRUE(Cut);
    EXPECT_EQ(GetFlags(Cut->Rep) & (Read | Write), Read | Write);
    EXPECT_EQ(fs::file_size(Root / "kept.txt"), 0u);
  }

  // An open reads unless it asks to write.
  {
    for (const auto &[OFlags, Flags, Got] :
         {std::tuple{uint32_t(0), uint32_t(0), Read},
          std::tuple{Exclusive, uint32_t(0), Read},
          std::tuple{uint32_t(0), Write, Write}}) {
      auto File = openAt(RootRep, "kept.txt", OFlags, Flags);
      ASSERT_TRUE(File) << OFlags << " " << Flags;
      EXPECT_EQ(GetFlags(File->Rep), Got) << OFlags << " " << Flags;
    }
    auto File = openAt(RootRep, "kept.txt", 0, Read);
    ASSERT_TRUE(File);
    auto Sized = call(*Types, "[method]descriptor.set-size",
                      {self(File->Rep), ComponentValVariant{uint64_t(9)}});
    ASSERT_TRUE(Sized);
    auto Refused =
        Runtime::Component::Wit<FsResult<Runtime::Component::WitUnit>>::from(
            (*Sized)[0]);
    ASSERT_FALSE(Refused);
    EXPECT_EQ(Refused.error(), FsErrorCode::Invalid);
  }

  // A directory is not created by an open.
  {
    auto Both = openAt(RootRep, "made", Create | Directory, Read);
    ASSERT_FALSE(Both);
    EXPECT_EQ(Both.error(), FsErrorCode::Invalid);
    EXPECT_FALSE(fs::exists(Root / "made"));
  }

  // A directory reports `mutate-directory` when the open asked for it.
  {
    fs::create_directory(Root / "sub");
    EXPECT_EQ(GetFlags(RootRep), Read | Mutate);
    auto Plain = openAt(RootRep, "sub", 0, 0);
    ASSERT_TRUE(Plain);
    EXPECT_EQ(GetFlags(Plain->Rep), Read);
    auto Full = openAt(RootRep, "sub", Directory, Mutate);
    ASSERT_TRUE(Full);
    EXPECT_EQ(GetFlags(Full->Rep), Read | Mutate);
    // What opened without the flag changes its directory all the same.
    auto Under = openAt(Plain->Rep, "new.txt", Create, Write);
    ASSERT_TRUE(Under);
    EXPECT_TRUE(fs::exists(Root / "sub" / "new.txt"));
  }

  // A read-only directory refuses every change.
  {
    std::ofstream(Root / "kept.txt") << "kept";
    Host::WASI::Environ Fixed;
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
          std::pair{Truncate, Read}, std::pair{Create, Read},
          std::pair{uint32_t(0), Mutate}}) {
      auto Refused = Open("kept.txt", OFlags, Flags);
      ASSERT_FALSE(Refused) << OFlags << " " << Flags;
      EXPECT_EQ(Refused.error(), FsErrorCode::ReadOnly)
          << OFlags << " " << Flags;
    }
    NewTimestamp Now;
    Now.Kind = NewTimestampKind::Now;
    const auto Stamp =
        Runtime::Component::Wit<NewTimestamp>::into(NewTimestamp(Now));
    for (const auto &[Name, Args] :
         std::vector<std::pair<const char *, std::vector<ComponentValVariant>>>{
             {"create-directory-at", {self(Dir), str("made")}},
             {"unlink-file-at", {self(Dir), str("kept.txt")}},
             {"remove-directory-at", {self(Dir), str("sub")}},
             {"symlink-at", {self(Dir), str("kept.txt"), str("link")}},
             {"rename-at",
              {self(Dir), str("kept.txt"), self(Dir), str("moved.txt")}},
             {"link-at",
              {self(Dir),
               Runtime::Component::Wit<PathFlags>::into(PathFlags(0)),
               str("kept.txt"), self(Dir), str("linked.txt")}},
             {"set-times-at",
              {self(Dir),
               Runtime::Component::Wit<PathFlags>::into(PathFlags(0)),
               str("kept.txt"), Stamp, Stamp}},
             {"set-times", {self(Dir), Stamp, Stamp}}}) {
      auto Res =
          call(*FixedInsts[0], std::string("[method]descriptor.") + Name, Args);
      ASSERT_TRUE(Res) << Name;
      auto Refused =
          Runtime::Component::Wit<FsResult<Runtime::Component::WitUnit>>::from(
              (*Res)[0]);
      ASSERT_FALSE(Refused) << Name;
      EXPECT_EQ(Refused.error(), FsErrorCode::ReadOnly) << Name;
    }
    // A time that does not fit is told before the directory is looked at.
    NewTimestamp Far;
    Far.Kind = NewTimestampKind::Timestamp;
    Far.Value.Seconds = UINT64_MAX;
    auto Late = call(
        *FixedInsts[0], "[method]descriptor.set-times",
        {self(Dir), Runtime::Component::Wit<NewTimestamp>::into(std::move(Far)),
         Stamp});
    ASSERT_TRUE(Late);
    auto Overflown =
        Runtime::Component::Wit<FsResult<Runtime::Component::WitUnit>>::from(
            (*Late)[0]);
    ASSERT_FALSE(Overflown);
    EXPECT_EQ(Overflown.error(), FsErrorCode::Overflow);
    EXPECT_EQ(fs::file_size(Root / "kept.txt"), 4u);
    EXPECT_TRUE(fs::is_directory(Root / "sub"));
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
  // A directory is no file to unlink, and the root syncs.
  auto Unlinked = call(*Types, "[method]descriptor.unlink-file-at",
                       {self(RootRep), str("sub")});
  ASSERT_TRUE(Unlinked);
  auto NotFile =
      Runtime::Component::Wit<FsResult<Runtime::Component::WitUnit>>::from(
          (*Unlinked)[0]);
  ASSERT_FALSE(NotFile);
  EXPECT_EQ(NotFile.error(), FsErrorCode::IsDirectory);
  auto Synced = call(*Types, "[method]descriptor.sync", {self(RootRep)});
  ASSERT_TRUE(Synced);
  EXPECT_TRUE(
      Runtime::Component::Wit<FsResult<Runtime::Component::WitUnit>>::from(
          (*Synced)[0]));
  // A directory takes no advice and no size, and a path starts at no file.
  {
    auto Advised =
        call(*Types, "[method]descriptor.advise",
             {self(RootRep), ComponentValVariant{uint64_t(0)},
              ComponentValVariant{uint64_t(0)},
              Runtime::Component::Wit<Advice>::into(Advice::Normal)});
    ASSERT_TRUE(Advised);
    auto NoAdvice =
        Runtime::Component::Wit<FsResult<Runtime::Component::WitUnit>>::from(
            (*Advised)[0]);
    ASSERT_FALSE(NoAdvice);
    EXPECT_EQ(NoAdvice.error(), FsErrorCode::BadDescriptor);
    auto Sized = call(*Types, "[method]descriptor.set-size",
                      {self(RootRep), ComponentValVariant{uint64_t(0)}});
    ASSERT_TRUE(Sized);
    auto NoSize =
        Runtime::Component::Wit<FsResult<Runtime::Component::WitUnit>>::from(
            (*Sized)[0]);
    ASSERT_FALSE(NoSize);
    EXPECT_EQ(NoSize.error(), FsErrorCode::BadDescriptor);
    auto File = openAt(RootRep, "one.txt", 0, 1);
    ASSERT_TRUE(File);
    auto At = call(*Types, "[method]descriptor.stat-at",
                   {self(File->Rep),
                    Runtime::Component::Wit<PathFlags>::into(PathFlags(0)),
                    str("x")});
    ASSERT_TRUE(At);
    auto NoPath =
        Runtime::Component::Wit<FsResult<DescriptorStat>>::from((*At)[0]);
    ASSERT_FALSE(NoPath);
    EXPECT_EQ(NoPath.error(), FsErrorCode::NotDirectory);
    // A file opened for writing only is no directory to list either.
    auto WriteOnly = openAt(RootRep, "one.txt", 0, 2);
    ASSERT_TRUE(WriteOnly);
    auto Listed = call(*Types, "[method]descriptor.read-directory",
                       {self(WriteOnly->Rep)});
    ASSERT_TRUE(Listed);
    auto NoList = Runtime::Component::
        Wit<FsResult<Runtime::Component::Own<DirectoryEntryStream>>>::from(
            (*Listed)[0]);
    ASSERT_FALSE(NoList);
    EXPECT_EQ(NoList.error(), FsErrorCode::NotDirectory);
  }
  // The error of a file stream has a code; that of another stream has none.
  auto Sealed = openAt(RootRep, "two.txt", 0, 1);
  ASSERT_TRUE(Sealed);
  auto Out = call(*Types, "[method]descriptor.write-via-stream",
                  {self(Sealed->Rep), ComponentValVariant{uint64_t(0)}});
  ASSERT_TRUE(Out);
  auto OutStream = Runtime::Component::Wit<
      FsResult<Runtime::Component::Own<OutputStream>>>::from((*Out)[0]);
  ASSERT_TRUE(OutStream);
  auto Wrote = call(
      *IoInsts[2], "[method]output-stream.write",
      {Runtime::Component::Wit<Runtime::Component::Borrow<OutputStream>>::into(
           Runtime::Component::Borrow<OutputStream>{OutStream->Rep}),
       Runtime::Component::Wit<std::vector<uint8_t>>::into({'x'})});
  ASSERT_TRUE(Wrote);
  auto Failed =
      Runtime::Component::Wit<IoResult<Runtime::Component::WitUnit>>::from(
          (*Wrote)[0]);
  ASSERT_FALSE(Failed);
  ASSERT_FALSE(Failed.error().isClosed());
  const uint64_t OtherRep = Io->getErrors().add(
      std::make_unique<IoError>(IoError{__WASI_ERRNO_NOENT, "x"}));
  for (const auto &[ErrRep, HasCode] :
       {std::pair{*Failed.error().ErrorRep, true},
        std::pair{OtherRep, false}}) {
    auto Code = call(
        *Types, "filesystem-error-code",
        {Runtime::Component::Wit<Runtime::Component::Borrow<IoError>>::into(
            Runtime::Component::Borrow<IoError>{ErrRep})});
    ASSERT_TRUE(Code);
    const auto Named =
        Runtime::Component::Wit<std::optional<FsErrorCode>>::from((*Code)[0]);
    EXPECT_EQ(Named.has_value(), HasCode);
    // A file that is not open for writing is a bad descriptor to its stream.
    if (HasCode && Named) {
      EXPECT_EQ(*Named, FsErrorCode::BadDescriptor);
    }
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

  // The data of a file moves only through a file opened for the direction:
  // a directory has no stream to read, and is no descriptor to write to.
  {
    auto ReadOnly = openAt(RootRep, "one.txt", 0, 1);
    ASSERT_TRUE(ReadOnly);
    for (const auto &[Name, Rep, Code] :
         std::vector<std::tuple<const char *, uint64_t, FsErrorCode>>{
             {"[method]descriptor.read-via-stream", RootRep,
              FsErrorCode::IsDirectory},
             {"[method]descriptor.write-via-stream", RootRep,
              FsErrorCode::BadDescriptor}}) {
      auto Made =
          call(*Types, Name, {self(Rep), ComponentValVariant{uint64_t(0)}});
      ASSERT_TRUE(Made) << Name;
      // Both stream results carry the error the same way.
      auto NoData = Runtime::Component::Wit<
          FsResult<Runtime::Component::Own<InputStream>>>::from((*Made)[0]);
      ASSERT_FALSE(NoData) << Name;
      EXPECT_EQ(NoData.error(), Code) << Name;
    }
    auto Appended =
        call(*Types, "[method]descriptor.append-via-stream", {self(RootRep)});
    ASSERT_TRUE(Appended);
    auto NoStream = Runtime::Component::Wit<
        FsResult<Runtime::Component::Own<OutputStream>>>::from((*Appended)[0]);
    ASSERT_FALSE(NoStream);
    EXPECT_EQ(NoStream.error(), FsErrorCode::BadDescriptor);
    auto Written = call(*Types, "[method]descriptor.write",
                        {self(ReadOnly->Rep),
                         Runtime::Component::Wit<std::vector<uint8_t>>::into(
                             std::vector<uint8_t>{'x'}),
                         ComponentValVariant{uint64_t(0)}});
    ASSERT_TRUE(Written);
    auto Count =
        Runtime::Component::Wit<FsResult<uint64_t>>::from((*Written)[0]);
    ASSERT_FALSE(Count);
    EXPECT_EQ(Count.error(), FsErrorCode::BadDescriptor);
  }
}

TEST_F(WasiP2FilesystemTest, Preopens) {
  // Test the preopened directories.
  //
  //   1.  A preopen keeps the name it was declared with.
  //   2.  A path does not leave its preopen, also when a NUL hides the `..`.
  //   3.  A link takes no absolute target, and an absolute target is not read
  //       back.

  // 1. Two names for the root, one absolute and one relative.
  {
    Host::WASI::Environ Named;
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

  // 2. A file to create next to the root.
  {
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
  }

  // 3. A link to `/etc` that the guest asks for, then one the host made.
  {
    auto Rooted = call(*Types, "[method]descriptor.symlink-at",
                       {self(RootRep), str("/etc"), str("rooted")});
    ASSERT_TRUE(Rooted);
    auto Made =
        Runtime::Component::Wit<FsResult<Runtime::Component::WitUnit>>::from(
            (*Rooted)[0]);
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
}

} // namespace
