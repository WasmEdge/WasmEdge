// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- test/host/wasi/WasiP3FilesystemTest.cpp - wasi:filesystem@0.3.3 ---===//

#include "common/component_variant.h"
#include "common/defines.h"
#include "common/filesystem.h"
#include "host/wasi/environ.h"
#include "host/wasi/p3/filesystem.h"
#include "hostcall.h"
#include "runtime/component/wit.h"

#include <gtest/gtest.h>

#if WASMEDGE_OS_LINUX || WASMEDGE_OS_MACOS
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace {

using namespace WasmEdge;
using namespace Host::WasiComponent;
using namespace Host::WasiP3;
using HostTest::call;
namespace fs = std::filesystem;

// A fresh directory preopened as the guest's root; it is relative, since a
// drive letter would split the `guest:host` preopen.
class WasiP3FilesystemTest : public testing::Test {
protected:
  void SetUp() override {
    Root = fs::path("wasmedge_p3_filesystem_test");
    fs::remove_all(Root);
    fs::create_directories(Root);
    const std::vector<std::string> Dirs{"/:" + Root.string()};
    Env.init(Dirs, "prog", {}, {});
    Insts = newFilesystemInstances(Env);
    Types = static_cast<FilesystemTypesInstance *>(Insts[0].get());
    auto Res = call(*Insts[1], "get-directories", {});
    ASSERT_TRUE(Res);
    auto Dirs2 = Runtime::Component::Wit<
        std::vector<std::tuple<Runtime::Component::Own<Host::WASI::VINode>,
                               std::string>>>::from((*Res)[0]);
    ASSERT_EQ(Dirs2.size(), 1u);
    EXPECT_EQ(std::get<1>(Dirs2[0]), "/");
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
  ComponentValVariant pathFlags(uint32_t Bits) {
    return Runtime::Component::Wit<PathFlags>::into(
        static_cast<PathFlags>(Bits));
  }
  // open-at on Dir with the given open and descriptor flags.
  FsResult<Runtime::Component::Own<Host::WASI::VINode>>
  openAt(uint64_t Dir, std::string Path, uint32_t Open, uint32_t Flags) {
    auto Res = call(
        *Types, "[method]descriptor.open-at",
        {self(Dir), pathFlags(0), str(std::move(Path)),
         Runtime::Component::Wit<OpenFlags>::into(static_cast<OpenFlags>(Open)),
         Runtime::Component::Wit<DescriptorFlags>::into(
             static_cast<DescriptorFlags>(Flags))});
    if (!Res) {
      return Unexpected<FsError>(FsError());
    }
    return Runtime::Component::Wit<
        FsResult<Runtime::Component::Own<Host::WASI::VINode>>>::from((*Res)[0]);
  }
  FsResult<DescriptorStat> stat(uint64_t Rep) {
    auto Res = call(*Types, "[method]descriptor.stat", {self(Rep)});
    if (!Res) {
      return Unexpected<FsError>(FsError());
    }
    return Runtime::Component::Wit<FsResult<DescriptorStat>>::from((*Res)[0]);
  }
  FsResult<Runtime::Component::WitUnit>
  status(std::string_view Name, std::vector<ComponentValVariant> Args) {
    auto Res = call(*Types, Name, std::move(Args));
    if (!Res) {
      return Unexpected<FsError>(FsError());
    }
    return Runtime::Component::Wit<FsResult<Runtime::Component::WitUnit>>::from(
        (*Res)[0]);
  }

  fs::path Root;
  Host::WASI::Environ Env;
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>> Insts;
  FilesystemTypesInstance *Types = nullptr;
  uint64_t RootRep = 0;
};

constexpr uint32_t OpenCreate = 1;
constexpr uint32_t OpenDirectory = 2;
constexpr uint32_t OpenExclusive = 4;
constexpr uint32_t OpenTruncate = 8;
constexpr uint32_t FlagRead = 1;
constexpr uint32_t FlagWrite = 2;
constexpr uint32_t FlagMutate = 32;

TEST_F(WasiP3FilesystemTest, InstancesAndTypes) {
  EXPECT_EQ(Insts[0]->getComponentName(), "wasi:filesystem/types@0.3.3");
  EXPECT_EQ(Insts[1]->getComponentName(), "wasi:filesystem/preopens@0.3.3");
  EXPECT_NE(Types->findTypeResource("descriptor"), nullptr);
  EXPECT_EQ(Insts[1]->findTypeResource("descriptor"),
            Types->findTypeResource("descriptor"));
  const auto *Err = Types->findType("error-code");
  ASSERT_NE(Err, nullptr);
  ASSERT_TRUE(Err->getDefValType().isVariantTy());
  ASSERT_EQ(Err->getDefValType().getVariant().Cases.size(), 37u);
  EXPECT_EQ(Err->getDefValType().getVariant().Cases[0].first, "access");
  EXPECT_EQ(Err->getDefValType().getVariant().Cases[36].first, "other");
  const auto *Instant = Types->findType("instant");
  ASSERT_NE(Instant, nullptr);
  EXPECT_TRUE(Instant->getDefValType().isRecordTy());
  const auto *Stat = Types->findType("descriptor-stat");
  ASSERT_NE(Stat, nullptr);
  ASSERT_TRUE(Stat->getDefValType().isRecordTy());
  EXPECT_EQ(Stat->getDefValType().getRecord().LabelTypes.size(), 6u);
  EXPECT_EQ(Types->getDescriptors().size(), 1u);
}

TEST_F(WasiP3FilesystemTest, Preopens) {
  // Test the preopened directories.
  //
  //   1.  The root is a directory, and it syncs.
  //   2.  A preopen keeps the name it was declared with.
  //   3.  A path does not leave its preopen, also when a NUL hides the `..`.
  //   4.  A link takes no absolute target, and an absolute target is not read
  //       back.

  // 1. The root that SetUp preopens as `/`.
  {
    auto S = stat(RootRep);
    ASSERT_TRUE(S);
    EXPECT_EQ(S->Type, DescriptorType::Directory);
    auto Ty = call(*Types, "[method]descriptor.get-type", {self(RootRep)});
    ASSERT_TRUE(Ty);
    auto T = Runtime::Component::Wit<FsResult<DescriptorType>>::from((*Ty)[0]);
    ASSERT_TRUE(T);
    EXPECT_EQ(*T, DescriptorType::Directory);
    // A directory that may change syncs.
    EXPECT_TRUE(status("[method]descriptor.sync", {self(RootRep)}));
    EXPECT_TRUE(status("[method]descriptor.sync-data", {self(RootRep)}));
  }

  // 2. Two names for the root, one absolute and one relative.
  {
    Host::WASI::Environ Named;
    const std::vector<std::string> Dirs{"/fixture:" + Root.string(),
                                        "scratch:" + Root.string()};
    Named.init(Dirs, "prog", {}, {});
    auto NamedInsts = newFilesystemInstances(Named);
    auto Res = call(*NamedInsts[1], "get-directories", {});
    ASSERT_TRUE(Res);
    auto Got = Runtime::Component::Wit<
        std::vector<std::tuple<Runtime::Component::Own<Host::WASI::VINode>,
                               std::string>>>::from((*Res)[0]);
    ASSERT_EQ(Got.size(), 2u);
    EXPECT_EQ(std::get<1>(Got[0]), "/fixture");
    EXPECT_EQ(std::get<1>(Got[1]), "scratch");
  }

  // 3. A file to create next to the root.
  {
    auto Up = openAt(RootRep, "../outside.txt", OpenCreate, FlagWrite);
    ASSERT_FALSE(Up);
    EXPECT_EQ(Up.error().Code, Host::WasiComponent::FsErrorCode::NotPermitted);
    EXPECT_FALSE(fs::exists(Root.parent_path() / "outside.txt"));
    auto Hidden = openAt(RootRep, std::string("..\0/outside.txt", 15),
                         OpenCreate, FlagWrite);
    EXPECT_FALSE(Hidden);
    if (!Hidden) {
      EXPECT_EQ(Hidden.error().Code, Host::WasiComponent::FsErrorCode::Invalid);
    }
    EXPECT_FALSE(fs::exists(Root.parent_path() / "outside.txt"));
    fs::remove(Root.parent_path() / "outside.txt");
  }

  // 4. A link to `/etc` that the guest asks for, then one the host made.
  {
    auto Rooted = status("[method]descriptor.symlink-at",
                         {self(RootRep), str("/etc"), str("rooted")});
    ASSERT_FALSE(Rooted);
    EXPECT_EQ(Rooted.error().Code,
              Host::WasiComponent::FsErrorCode::NotPermitted);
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
      EXPECT_EQ(Target.error().Code,
                Host::WasiComponent::FsErrorCode::NotPermitted);
    }
#endif
  }
}

TEST_F(WasiP3FilesystemTest, CreateStatResizeAndRemoveFile) {
  auto File =
      openAt(RootRep, "a.txt", OpenCreate | OpenTruncate, FlagRead | FlagWrite);
  ASSERT_TRUE(File);
  EXPECT_EQ(Types->getDescriptors().size(), 2u);
  EXPECT_TRUE(fs::exists(Root / "a.txt"));
  auto S = stat(File->Rep);
  ASSERT_TRUE(S);
  EXPECT_EQ(S->Type, DescriptorType::RegularFile);
  EXPECT_EQ(S->Size, 0u);
  EXPECT_EQ(S->LinkCount, 1u);
  EXPECT_TRUE(S->DataModification.has_value());
  EXPECT_GT(S->DataModification->Seconds, 1700000000);
  ASSERT_TRUE(status("[method]descriptor.set-size",
                     {self(File->Rep), ComponentValVariant{uint64_t(5)}}));
  EXPECT_EQ(stat(File->Rep)->Size, 5u);
  auto Fl = call(*Types, "[method]descriptor.get-flags", {self(File->Rep)});
  ASSERT_TRUE(Fl);
  auto F = Runtime::Component::Wit<FsResult<DescriptorFlags>>::from((*Fl)[0]);
  ASSERT_TRUE(F);
  EXPECT_EQ(static_cast<uint32_t>(*F) & (FlagRead | FlagWrite),
            FlagRead | FlagWrite);
  ASSERT_TRUE(status("[method]descriptor.sync", {self(File->Rep)}));
  ASSERT_TRUE(status("[method]descriptor.sync-data", {self(File->Rep)}));
  ASSERT_TRUE(
      status("[method]descriptor.advise",
             {self(File->Rep), ComponentValVariant{uint64_t(0)},
              ComponentValVariant{uint64_t(5)},
              Runtime::Component::Wit<Advice>::into(Advice::Sequential)}));
  auto St = call(*Types, "[method]descriptor.stat-at",
                 {self(RootRep), pathFlags(0), str("a.txt")});
  ASSERT_TRUE(St);
  auto At = Runtime::Component::Wit<FsResult<DescriptorStat>>::from((*St)[0]);
  ASSERT_TRUE(At);
  EXPECT_EQ(At->Size, 5u);
  Types->getDescriptors().remove(File->Rep);
  EXPECT_EQ(Types->getDescriptors().size(), 1u);
  ASSERT_TRUE(status("[method]descriptor.unlink-file-at",
                     {self(RootRep), str("a.txt")}));
  EXPECT_FALSE(fs::exists(Root / "a.txt"));
}

TEST_F(WasiP3FilesystemTest, OpenAtPermissions) {
  // Test the access an open asks for.
  //
  //   1.  An open reads unless it asks to write, and a creating open writes.
  //   2.  A directory reports `mutate-directory` when the open asked for it.
  //   3.  A read-only directory refuses every change.
  //   4.  The open of a FIFO does not wait for its other end.
  using Host::WasiComponent::FsErrorCode;
  auto GetFlags = [this](Runtime::Instance::ComponentInstance &Inst,
                         uint64_t Rep) {
    auto Res = call(Inst, "[method]descriptor.get-flags", {self(Rep)});
    EXPECT_TRUE(Res);
    auto Flags =
        Runtime::Component::Wit<FsResult<DescriptorFlags>>::from((*Res)[0]);
    EXPECT_TRUE(Flags);
    return Flags ? static_cast<uint32_t>(*Flags) : UINT32_MAX;
  };
  std::ofstream(Root / "kept.txt") << "kept";
  fs::create_directory(Root / "sub");

  // 1. An open reads unless it asks to write, and a creating open writes.
  for (const auto &[Path, Open, Flags, Got] :
       {std::tuple{"kept.txt", uint32_t(0), uint32_t(0), FlagRead},
        std::tuple{"kept.txt", OpenExclusive, uint32_t(0), FlagRead},
        std::tuple{"kept.txt", uint32_t(0), FlagWrite, FlagWrite},
        std::tuple{"kept.txt", OpenTruncate, uint32_t(0), FlagRead | FlagWrite},
        std::tuple{"new1.txt", OpenCreate, uint32_t(0), FlagRead | FlagWrite},
        std::tuple{"new2.txt", OpenCreate, FlagWrite, FlagWrite}}) {
    auto File = openAt(RootRep, Path, Open, Flags);
    ASSERT_TRUE(File) << Path << " " << Open << " " << Flags;
    EXPECT_EQ(GetFlags(*Types, File->Rep), Got)
        << Path << " " << Open << " " << Flags;
  }
  {
    auto File = openAt(RootRep, "kept.txt", 0, FlagRead);
    ASSERT_TRUE(File);
    auto Sized = status("[method]descriptor.set-size",
                        {self(File->Rep), ComponentValVariant{uint64_t(9)}});
    ASSERT_FALSE(Sized);
    EXPECT_EQ(Sized.error().Code, FsErrorCode::Invalid);
  }

  // 2. A directory reports `mutate-directory` when the open asked for it.
  {
    EXPECT_EQ(GetFlags(*Types, RootRep), FlagRead | FlagMutate);
    auto Plain = openAt(RootRep, "sub", 0, 0);
    ASSERT_TRUE(Plain);
    EXPECT_EQ(GetFlags(*Types, Plain->Rep), FlagRead);
    auto Full = openAt(RootRep, "sub", OpenDirectory, FlagMutate);
    ASSERT_TRUE(Full);
    EXPECT_EQ(GetFlags(*Types, Full->Rep), FlagRead | FlagMutate);
    auto File = openAt(RootRep, "kept.txt", 0, FlagMutate);
    ASSERT_TRUE(File);
    EXPECT_EQ(GetFlags(*Types, File->Rep), FlagRead);
  }

  // 3. A read-only directory refuses every change.
  {
    Host::WASI::Environ Fixed;
    const std::vector<std::string> Dirs{"/:" + Root.string() + ":readonly"};
    Fixed.init(Dirs, "prog", {}, {});
    auto FixedInsts = newFilesystemInstances(Fixed);
    auto &Inst = *FixedInsts[0];
    auto Listed = call(*FixedInsts[1], "get-directories", {});
    ASSERT_TRUE(Listed);
    const uint64_t Dir =
        std::get<0>(Runtime::Component::Wit<std::vector<
                        std::tuple<Runtime::Component::Own<Host::WASI::VINode>,
                                   std::string>>>::from((*Listed)[0])[0])
            .Rep;
    EXPECT_EQ(GetFlags(Inst, Dir), FlagRead);
    auto Open = [this, &Inst, Dir](std::string Path, uint32_t OFlags,
                                   uint32_t Flags) {
      auto Res = call(Inst, "[method]descriptor.open-at",
                      {self(Dir), pathFlags(0), str(std::move(Path)),
                       Runtime::Component::Wit<OpenFlags>::into(
                           static_cast<OpenFlags>(OFlags)),
                       Runtime::Component::Wit<DescriptorFlags>::into(
                           static_cast<DescriptorFlags>(Flags))});
      EXPECT_TRUE(Res);
      return Runtime::Component::
          Wit<FsResult<Runtime::Component::Own<Host::WASI::VINode>>>::from(
              (*Res)[0]);
    };
    ASSERT_TRUE(Open("kept.txt", 0, FlagRead));
    for (const auto &[Path, OFlags, Flags] :
         {std::tuple{"kept.txt", uint32_t(0), FlagWrite},
          std::tuple{"kept.txt", OpenTruncate, FlagRead},
          std::tuple{"made.txt", OpenCreate, FlagRead},
          std::tuple{"sub", uint32_t(0), FlagMutate},
          std::tuple{"sub", OpenDirectory, FlagRead | FlagMutate}}) {
      auto Refused = Open(Path, OFlags, Flags);
      ASSERT_FALSE(Refused) << Path << " " << OFlags << " " << Flags;
      EXPECT_EQ(Refused.error().Code, FsErrorCode::ReadOnly)
          << Path << " " << OFlags << " " << Flags;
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
              {self(Dir), pathFlags(0), str("kept.txt"), self(Dir),
               str("linked.txt")}},
             {"set-times-at",
              {self(Dir), pathFlags(0), str("kept.txt"), Stamp, Stamp}},
             {"set-times", {self(Dir), Stamp, Stamp}}}) {
      auto Res = call(Inst, std::string("[method]descriptor.") + Name, Args);
      ASSERT_TRUE(Res) << Name;
      auto Refused =
          Runtime::Component::Wit<FsResult<Runtime::Component::WitUnit>>::from(
              (*Res)[0]);
      ASSERT_FALSE(Refused) << Name;
      EXPECT_EQ(Refused.error().Code, FsErrorCode::ReadOnly) << Name;
    }
    // A time that does not fit, here one before the epoch, is told before the
    // directory is looked at.
    NewTimestamp Before;
    Before.Kind = NewTimestampKind::Timestamp;
    Before.Value.Seconds = -1;
    auto Late =
        call(Inst, "[method]descriptor.set-times",
             {self(Dir),
              Runtime::Component::Wit<NewTimestamp>::into(std::move(Before)),
              Stamp});
    ASSERT_TRUE(Late);
    auto Overflown =
        Runtime::Component::Wit<FsResult<Runtime::Component::WitUnit>>::from(
            (*Late)[0]);
    ASSERT_FALSE(Overflown);
    EXPECT_EQ(Overflown.error().Code, FsErrorCode::Overflow);
    EXPECT_EQ(fs::file_size(Root / "kept.txt"), 0u);
    EXPECT_TRUE(fs::is_directory(Root / "sub"));
    EXPECT_FALSE(fs::exists(Root / "made"));
  }

#if WASMEDGE_OS_LINUX || WASMEDGE_OS_MACOS
  // 4. A writer opens the FIFO after five seconds if the open still waits.
  {
    const fs::path Fifo = Root / "fifo";
    ASSERT_EQ(::mkfifo(Fifo.c_str(), 0600), 0);
    std::atomic<bool> IsOpened{false};
    std::atomic<bool> IsLate{false};
    std::thread Guard([&IsOpened, &IsLate, &Fifo]() {
      for (uint32_t I = 0; I < 500 && !IsOpened; ++I) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
      if (!IsOpened) {
        IsLate = true;
        const int Writer = ::open(Fifo.c_str(), O_WRONLY);
        if (Writer >= 0) {
          ::close(Writer);
        }
      }
    });
    auto File = openAt(RootRep, "fifo", 0, FlagRead);
    IsOpened = true;
    Guard.join();
    EXPECT_TRUE(File);
    EXPECT_FALSE(IsLate);
  }
#endif
}

TEST_F(WasiP3FilesystemTest, BadDescriptorsAndPaths) {
  // Test the calls that meet a missing object or the other kind of descriptor.
  //
  //   1.  A missing file is no entry, the 20th case of the 0.3 variant.
  //   2.  An unknown descriptor is a bad descriptor.
  //   3.  A path starts at a directory, never at a file.
  //   4.  A directory takes no advice and no size.
  using Host::WasiComponent::FsErrorCode;

  // 1. The open of `missing.txt`, also as the value it lowers to.
  {
    auto File = openAt(RootRep, "missing.txt", 0, FlagRead);
    ASSERT_FALSE(File);
    EXPECT_EQ(File.error().Code, FsErrorCode::NoEntry);
    auto Res = call(
        *Types, "[method]descriptor.open-at",
        {self(RootRep), pathFlags(0), str("missing.txt"),
         Runtime::Component::Wit<OpenFlags>::into(static_cast<OpenFlags>(0)),
         Runtime::Component::Wit<DescriptorFlags>::into(
             static_cast<DescriptorFlags>(FlagRead))});
    ASSERT_TRUE(Res);
    const auto &Payload = getComponentVal<ResultVal>((*Res)[0]).Payload;
    ASSERT_TRUE(Payload.has_value());
    // no-entry is the 20th case of the 0.3 variant.
    const auto &Val = Runtime::Component::WitVariant::value(*Payload);
    EXPECT_EQ(Val.Case, 19u);
  }

  // 2. A handle that was never given out.
  {
    auto S = stat(999);
    ASSERT_FALSE(S);
    EXPECT_EQ(S.error().Code, FsErrorCode::BadDescriptor);
  }

  // 3. A file open to read and write.
  {
    std::ofstream(Root / "kept.txt") << "kept";
    auto File = openAt(RootRep, "kept.txt", 0, FlagRead | FlagWrite);
    ASSERT_TRUE(File);
    for (const char *Path : {"x", "."}) {
      auto Res = call(*Types, "[method]descriptor.stat-at",
                      {self(File->Rep), pathFlags(0), str(Path)});
      ASSERT_TRUE(Res);
      auto At =
          Runtime::Component::Wit<FsResult<DescriptorStat>>::from((*Res)[0]);
      ASSERT_FALSE(At) << Path;
      EXPECT_EQ(At.error().Code, FsErrorCode::NotDirectory) << Path;
    }
    auto Under = openAt(File->Rep, "x", OpenCreate, FlagRead);
    ASSERT_FALSE(Under);
    EXPECT_EQ(Under.error().Code, FsErrorCode::NotDirectory);
    auto Made = status("[method]descriptor.create-directory-at",
                       {self(File->Rep), str("made")});
    ASSERT_FALSE(Made);
    EXPECT_EQ(Made.error().Code, FsErrorCode::NotDirectory);
  }

  // 4. Advice and a new size for the root.
  {
    auto Advised =
        status("[method]descriptor.advise",
               {self(RootRep), ComponentValVariant{uint64_t(0)},
                ComponentValVariant{uint64_t(0)},
                Runtime::Component::Wit<Advice>::into(Advice::Normal)});
    ASSERT_FALSE(Advised);
    EXPECT_EQ(Advised.error().Code, FsErrorCode::BadDescriptor);
    auto Sized = status("[method]descriptor.set-size",
                        {self(RootRep), ComponentValVariant{uint64_t(0)}});
    ASSERT_FALSE(Sized);
    EXPECT_EQ(Sized.error().Code, FsErrorCode::BadDescriptor);
  }
}

TEST_F(WasiP3FilesystemTest, DirectoriesLinksAndRenames) {
  ASSERT_TRUE(status("[method]descriptor.create-directory-at",
                     {self(RootRep), str("sub")}));
  EXPECT_TRUE(fs::is_directory(Root / "sub"));
  auto Sub = openAt(RootRep, "sub", OpenDirectory, FlagRead);
  ASSERT_TRUE(Sub) << static_cast<int>(Sub.error().Code);
  EXPECT_EQ(stat(Sub->Rep)->Type, DescriptorType::Directory);
  // A directory that may change syncs through a handle of its own.
  EXPECT_TRUE(status("[method]descriptor.sync", {self(Sub->Rep)}));
  EXPECT_TRUE(status("[method]descriptor.sync-data", {self(Sub->Rep)}));

  auto File = openAt(Sub->Rep, "b.txt", OpenCreate, FlagRead | FlagWrite);
  ASSERT_TRUE(File);
  auto Sym = status("[method]descriptor.symlink-at",
                    {self(Sub->Rep), str("b.txt"), str("link")});
  ASSERT_TRUE(Sym) << static_cast<int>(Sym.error().Code);
  auto Link = call(*Types, "[method]descriptor.readlink-at",
                   {self(Sub->Rep), str("link")});
  ASSERT_TRUE(Link);
  auto Target =
      Runtime::Component::Wit<FsResult<std::string>>::from((*Link)[0]);
  ASSERT_TRUE(Target);
  EXPECT_EQ(*Target, "b.txt");
#if !WASMEDGE_OS_WINDOWS
  // The target of a link that is no UTF-8 is no string, where one can be made.
  std::error_code NoLink;
  fs::create_symlink(fs::path("\xff\xfe"), Root / "sub" / "bad", NoLink);
  if (!NoLink) {
    auto Bad = call(*Types, "[method]descriptor.readlink-at",
                    {self(Sub->Rep), str("bad")});
    ASSERT_TRUE(Bad);
    auto BadTarget =
        Runtime::Component::Wit<FsResult<std::string>>::from((*Bad)[0]);
    ASSERT_FALSE(BadTarget);
    EXPECT_EQ(BadTarget.error().Code,
              Host::WasiComponent::FsErrorCode::IllegalByteSequence);
    fs::remove(Root / "sub" / "bad");
  }
#endif
  auto Via = call(*Types, "[method]descriptor.stat-at",
                  {self(Sub->Rep), pathFlags(0), str("link")});
  ASSERT_TRUE(Via);
  EXPECT_EQ(
      Runtime::Component::Wit<FsResult<DescriptorStat>>::from((*Via)[0])->Type,
      DescriptorType::SymbolicLink);
  auto Followed = call(*Types, "[method]descriptor.stat-at",
                       {self(Sub->Rep), pathFlags(1), str("link")});
  ASSERT_TRUE(Followed);
  EXPECT_EQ(
      Runtime::Component::Wit<FsResult<DescriptorStat>>::from((*Followed)[0])
          ->Type,
      DescriptorType::RegularFile);

  ASSERT_TRUE(status("[method]descriptor.link-at",
                     {self(Sub->Rep), pathFlags(0), str("b.txt"), self(RootRep),
                      str("c.txt")}));
  auto Other = openAt(RootRep, "c.txt", 0, FlagRead);
  ASSERT_TRUE(Other);
  auto Same = call(*Types, "[method]descriptor.is-same-object",
                   {self(File->Rep), self(Other->Rep)});
  ASSERT_TRUE(Same);
  EXPECT_TRUE(std::get<bool>((*Same)[0]));
  auto NotSame = call(*Types, "[method]descriptor.is-same-object",
                      {self(File->Rep), self(Sub->Rep)});
  ASSERT_TRUE(NotSame);
  EXPECT_FALSE(std::get<bool>((*NotSame)[0]));
  auto HashA =
      call(*Types, "[method]descriptor.metadata-hash", {self(File->Rep)});
  auto HashB = call(*Types, "[method]descriptor.metadata-hash-at",
                    {self(RootRep), pathFlags(0), str("c.txt")});
  ASSERT_TRUE(HashA);
  ASSERT_TRUE(HashB);
  auto HA =
      Runtime::Component::Wit<FsResult<MetadataHashValue>>::from((*HashA)[0]);
  auto HB =
      Runtime::Component::Wit<FsResult<MetadataHashValue>>::from((*HashB)[0]);
  ASSERT_TRUE(HA);
  ASSERT_TRUE(HB);
  EXPECT_EQ(HA->Lower, HB->Lower);
  EXPECT_EQ(HA->Upper, HB->Upper);
  EXPECT_EQ(stat(File->Rep)->LinkCount, 2u);
  // The hash follows the size of the file.
  ASSERT_TRUE(status("[method]descriptor.set-size",
                     {self(File->Rep), ComponentValVariant{uint64_t(7)}}));
  auto HashC =
      call(*Types, "[method]descriptor.metadata-hash", {self(File->Rep)});
  ASSERT_TRUE(HashC);
  auto HC =
      Runtime::Component::Wit<FsResult<MetadataHashValue>>::from((*HashC)[0]);
  ASSERT_TRUE(HC);
  EXPECT_TRUE(HC->Lower != HA->Lower || HC->Upper != HA->Upper);

  ASSERT_TRUE(
      status("[method]descriptor.rename-at",
             {self(RootRep), str("c.txt"), self(Sub->Rep), str("d.txt")}));
  EXPECT_TRUE(fs::exists(Root / "sub" / "d.txt"));
  EXPECT_FALSE(fs::exists(Root / "c.txt"));

  NewTimestamp Now;
  Now.Kind = NewTimestampKind::Now;
  NewTimestamp Fixed;
  Fixed.Kind = NewTimestampKind::Timestamp;
  Fixed.Value = Instant{1700000000, 0};
  ASSERT_TRUE(status(
      "[method]descriptor.set-times",
      {self(File->Rep),
       Runtime::Component::Wit<NewTimestamp>::into(NewTimestamp(Now)),
       Runtime::Component::Wit<NewTimestamp>::into(NewTimestamp(Fixed))}));
  EXPECT_EQ(stat(File->Rep)->DataModification->Seconds, 1700000000);
  ASSERT_TRUE(
      status("[method]descriptor.set-times-at",
             {self(Sub->Rep), pathFlags(1), str("d.txt"),
              Runtime::Component::Wit<NewTimestamp>::into(NewTimestamp(Fixed)),
              Runtime::Component::Wit<NewTimestamp>::into(NewTimestamp(Now))}));
  EXPECT_GT(stat(File->Rep)->DataModification->Seconds, 1700000000);

  auto NotEmpty = status("[method]descriptor.remove-directory-at",
                         {self(RootRep), str("sub")});
  ASSERT_FALSE(NotEmpty);
  EXPECT_EQ(NotEmpty.error().Code, Host::WasiComponent::FsErrorCode::NotEmpty);
  ASSERT_TRUE(status("[method]descriptor.unlink-file-at",
                     {self(Sub->Rep), str("link")}));
  ASSERT_TRUE(status("[method]descriptor.unlink-file-at",
                     {self(Sub->Rep), str("b.txt")}));
  ASSERT_TRUE(status("[method]descriptor.unlink-file-at",
                     {self(Sub->Rep), str("d.txt")}));
  ASSERT_TRUE(status("[method]descriptor.remove-directory-at",
                     {self(RootRep), str("sub")}));
  EXPECT_FALSE(fs::exists(Root / "sub"));

  // Two listings of one descriptor each read every entry once, and the
  // result of a listing comes after its last entry.
  for (uint32_t I = 0; I < 400; ++I) {
    std::ofstream(Root / ("f" + std::to_string(I)));
  }
  Configure Conf;
  Executor::Executor Core(Conf);
  Executor::ComponentExecutor Exec(Core);
  std::array<std::vector<std::string>, 2> Names;
  std::array<size_t, 2> NumRead{0, 0};
  std::array<bool, 2> IsOver{false, false};
  for (uint32_t I = 0; I < 2; ++I) {
    auto Listed = call(Exec, *Types, "[method]descriptor.read-directory",
                       {self(RootRep)});
    ASSERT_TRUE(Listed);
    const auto Ends = Runtime::Component::Wit<std::tuple<
        Runtime::Component::Stream<DirectoryEntry>,
        Runtime::Component::Future<FsResult<Runtime::Component::WitUnit>>>>::
        from((*Listed)[0]);
    ASSERT_TRUE(Exec.setCopyBody(
        *Types, std::get<0>(Ends).HandleIdx,
        [&Names, &IsOver, I](Executor::ComponentExecutor &,
                             Runtime::Instance::Component::StreamBuffer &Buffer,
                             bool IsPeerGone) -> Expect<bool> {
          for (const auto &Val : Buffer.HostVals) {
            Names[I].push_back(
                Runtime::Component::Wit<DirectoryEntry>::from(Val).Name);
          }
          IsOver[I] = IsPeerGone;
          return !IsPeerGone;
        }));
    ASSERT_TRUE(
        Exec.setCopyBody(*Types, std::get<1>(Ends).HandleIdx,
                         [&Names, &NumRead,
                          I](Executor::ComponentExecutor &,
                             Runtime::Instance::Component::StreamBuffer &Buffer,
                             bool IsPeerGone) -> Expect<bool> {
                           if (!Buffer.HostVals.empty()) {
                             NumRead[I] = Names[I].size();
                           }
                           return !IsPeerGone;
                         }));
  }
  EXPECT_TRUE(
      Exec.runTasks(*Types, [&IsOver]() { return IsOver[0] && IsOver[1]; }));
  for (uint32_t I = 0; I < 2; ++I) {
    std::sort(Names[I].begin(), Names[I].end());
    EXPECT_EQ(Names[I].size(), 400u);
    EXPECT_EQ(std::unique(Names[I].begin(), Names[I].end()), Names[I].end());
    EXPECT_EQ(NumRead[I], 400u);
  }
}

} // namespace
