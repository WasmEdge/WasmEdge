// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/executor/CoredumpTest.cpp - Coredump tests ----------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains tests of the generated coredump.
///
//===----------------------------------------------------------------------===//

#include "executor/coredump.h"
#include "common/filesystem.h"
#include "common/spdlog.h"
#include "executor/restore.h"
#include "gc/controller.h"
#include "loader/serialize.h"
#include "runtime/refheap.h"
#include "spdlog/sinks/sink.h"
#include "vm/vm.h"

#include "../common/subprocess.h"
#include "../spec/hostfunc.h"

#include <gtest/gtest.h>

#if WASMEDGE_OS_LINUX
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using namespace std::literals;
using namespace WasmEdge;

// Address of a private member, through an explicit instantiation.
struct TokenOwnerTag {
  using Type = std::thread::id GC::Controller::*;
  friend Type getMember(TokenOwnerTag) noexcept;
};
template <typename Tag, typename Tag::Type Member> struct MemberAccess {
  friend typename Tag::Type getMember(Tag) noexcept { return Member; }
};
template struct MemberAccess<TokenOwnerTag, &GC::Controller::TokenOwner>;
struct DriversTag {
  using Type = GC::DriverScope *GC::Controller::*;
  friend Type getMember(DriversTag) noexcept;
};
template struct MemberAccess<DriversTag, &GC::Controller::Drivers>;

// State of the replaced `operator new` and `operator delete` on this thread.
struct NewState {
  // Allocations that succeed before one fails, or a negative number.
  int64_t Allowed = -1;
  // Whether each later allocation fails too.
  bool KeepFailing = false;
  uint64_t News = 0;
  // With a controller, count the calls while this thread owns its token.
  GC::Controller *Watched = nullptr;
  uint64_t CallsInWindow = 0;
  // Called once in each allocation.
  void (*OnNew)() = nullptr;

  void noteCall() noexcept {
    if (Watched != nullptr &&
        Watched->*getMember(TokenOwnerTag()) == std::this_thread::get_id()) {
      ++CallsInWindow;
    }
  }
};
thread_local NewState Allocations;

} // namespace

#if defined(__SANITIZE_ADDRESS__)
#define COREDUMP_TEST_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define COREDUMP_TEST_ASAN 1
#endif
#endif

#if defined(__SANITIZE_THREAD__)
#define COREDUMP_TEST_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define COREDUMP_TEST_TSAN 1
#endif
#endif

// ThreadSanitizer defines these operators itself, so a program that defines
// them again does not link.
#if !defined(COREDUMP_TEST_TSAN)
#if defined(__GNUC__) && !defined(__clang__)
#define COREDUMP_TEST_NOINLINE __attribute__((noinline))
#else
#define COREDUMP_TEST_NOINLINE
#endif
COREDUMP_TEST_NOINLINE void *operator new(std::size_t Size) {
  auto &S = Allocations;
  ++S.News;
  S.noteCall();
  if (S.Allowed == 0) {
    S.Allowed = S.KeepFailing ? 0 : -1;
    throw std::bad_alloc();
  }
  if (S.Allowed > 0) {
    --S.Allowed;
  }
  if (auto *const Call = std::exchange(S.OnNew, nullptr)) {
    Call();
    S.OnNew = Call;
  }
  if (void *P = std::malloc(Size == 0 ? 1 : Size)) {
    return P;
  }
  throw std::bad_alloc();
}
COREDUMP_TEST_NOINLINE void operator delete(void *P) noexcept {
  Allocations.noteCall();
  std::free(P);
}
COREDUMP_TEST_NOINLINE void operator delete(void *P, std::size_t) noexcept {
  ::operator delete(P);
}
COREDUMP_TEST_NOINLINE void *operator new(std::size_t Size,
                                          const std::nothrow_t &) noexcept {
  try {
    return ::operator new(Size);
  } catch (const std::bad_alloc &) {
    return nullptr;
  }
}
COREDUMP_TEST_NOINLINE void *operator new[](std::size_t Size) {
  return ::operator new(Size);
}
COREDUMP_TEST_NOINLINE void *
operator new[](std::size_t Size, const std::nothrow_t &Tag) noexcept {
  return ::operator new(Size, Tag);
}
COREDUMP_TEST_NOINLINE void operator delete[](void *P) noexcept {
  ::operator delete(P);
}
COREDUMP_TEST_NOINLINE void operator delete[](void *P, std::size_t) noexcept {
  ::operator delete(P);
}
#endif

// On a host with a reservation for each memory, each grow and shrink of one is
// a call of `mmap`. The runtime of a sanitizer has its own one.
#if WASMEDGE_OS_LINUX && defined(__GLIBC__) &&                                 \
    (defined(__x86_64__) || defined(__aarch64__) ||                            \
     (defined(__riscv) && __riscv_xlen == 64)) &&                              \
    !defined(__SANITIZE_ADDRESS__) && !defined(COREDUMP_TEST_TSAN)
#if defined(__has_feature)
#if !__has_feature(address_sanitizer) && !__has_feature(memory_sanitizer)
#define COREDUMP_TEST_MMAP 1
#endif
#else
#define COREDUMP_TEST_MMAP 1
#endif
#endif

#if defined(COREDUMP_TEST_MMAP)
namespace {
// Called before each `mmap` of this thread. The call fails if it gives false.
thread_local std::function<bool(const void *Addr, int Prot)> OnMap;
} // namespace

extern "C" void *mmap(void *Addr, size_t Size, int Prot, int Flags, int File,
                      off_t Offset) noexcept {
  if (OnMap && !OnMap(Addr, Prot)) {
    errno = ENOMEM;
    return MAP_FAILED;
  }
  return reinterpret_cast<void *>(
      syscall(SYS_mmap, Addr, Size, Prot, Flags, File, Offset));
}
#endif

namespace {

// Reader of the coredump custom section content.
class CoredumpReader {
public:
  CoredumpReader(WasmEdge::Span<const WasmEdge::Byte> C) noexcept
      : Content(C) {}

  uint8_t readByte() noexcept {
    if (Pos >= Content.size()) {
      Failed = true;
      return 0;
    }
    return Content[Pos++];
  }

  uint32_t readU32() noexcept {
    uint32_t Result = 0;
    uint32_t Shift = 0;
    while (Pos < Content.size()) {
      const uint8_t B = Content[Pos++];
      Result |= static_cast<uint32_t>(B & 0x7FU) << Shift;
      if ((B & 0x80U) == 0) {
        return Result;
      }
      Shift += 7;
    }
    Failed = true;
    return 0;
  }

  uint64_t readU64() noexcept {
    uint64_t Result = 0;
    for (uint32_t Shift = 0; Shift < 64; Shift += 7) {
      const auto B = readByte();
      if (Failed || (Shift == 63 && B > 1)) {
        Failed = true;
        return 0;
      }
      Result |= static_cast<uint64_t>(B & 0x7FU) << Shift;
      if ((B & 0x80U) == 0) {
        return Result;
      }
    }
    Failed = true;
    return 0;
  }

  template <typename T> void expectType(const T &Type) {
    std::vector<Byte> Bytes;
    Loader::Serializer().serializeType(Type, Bytes);
    for (const auto B : Bytes) {
      EXPECT_EQ(readByte(), B);
    }
  }

  std::array<uint32_t, 3> readRef() noexcept {
    const auto Tag = readByte();
    if (Tag == 1) {
      const auto Instance = readU32();
      return {Tag, Instance, readU32()};
    }
    if (Tag > 2) {
      Failed = true;
    }
    return {Tag, 0, 0};
  }

  const Runtime::Instance::FunctionInstance *readFunction(
      Span<const Runtime::Instance::ModuleInstance *const> Modules) noexcept {
    const auto Ref = readRef();
    if (Ref[0] == 0) {
      return nullptr;
    }
    if (Ref[0] != 1 || Ref[1] >= Modules.size()) {
      Failed = true;
      return nullptr;
    }
    const auto Functions = Modules[Ref[1]]->getFunctionInstances();
    if (Ref[2] >= Functions.size()) {
      Failed = true;
      return nullptr;
    }
    return Functions[Ref[2]];
  }

  std::string readName() noexcept {
    const uint32_t Size = readU32();
    if (Pos + Size > Content.size()) {
      Failed = true;
      return {};
    }
    std::string Result(reinterpret_cast<const char *>(&Content[Pos]), Size);
    Pos += Size;
    return Result;
  }

  // Read a fixed width little endian integer of the wasmgdb dialect.
  template <typename T> T readFixed() noexcept {
    static_assert(std::is_integral_v<T>);
    if (Pos + sizeof(T) > Content.size()) {
      Failed = true;
      return 0;
    }
    uint64_t Result = 0;
    for (uint32_t Shift = 0; Shift < sizeof(T) * 8; Shift += 8) {
      Result |= static_cast<uint64_t>(Content[Pos++]) << Shift;
    }
    return static_cast<T>(Result);
  }

  int64_t readS64() noexcept {
    int64_t Result = 0;
    uint32_t Shift = 0;
    while (Pos < Content.size()) {
      const uint8_t B = Content[Pos++];
      Result |= static_cast<int64_t>(B & 0x7FU) << Shift;
      Shift += 7;
      if ((B & 0x80U) == 0) {
        if (Shift < 64 && (B & 0x40U) != 0) {
          Result |= -(INT64_C(1) << Shift);
        }
        return Result;
      }
    }
    Failed = true;
    return 0;
  }

  // Read one `value` and return its type tag. The canonical encoding of the
  // format uses LEB128 integers, wasmgdb expects fixed width integers.
  uint8_t readValue(bool ForWasmgdb, int64_t &Out) noexcept {
    const uint8_t Type = readByte();
    switch (Type) {
    case 0x01:
      Out = 0;
      return Type;
    case 0x7F:
      Out = ForWasmgdb ? readFixed<int32_t>() : readS64();
      return Type;
    case 0x7E:
      Out = ForWasmgdb ? readFixed<int64_t>() : readS64();
      return Type;
    case 0x7D:
      readFixed<int32_t>();
      Out = 0;
      return Type;
    case 0x7C:
      readFixed<int64_t>();
      Out = 0;
      return Type;
    default:
      Failed = true;
      return Type;
    }
  }

  bool isFailed() const noexcept { return Failed; }
  bool isEnd() const noexcept { return Pos == Content.size(); }

private:
  WasmEdge::Span<const WasmEdge::Byte> Content;
  size_t Pos = 0;
  bool Failed = false;
};

const AST::CustomSection *findCustomSection(const AST::Module &Mod,
                                            std::string_view Name) noexcept {
  for (const auto &Sec : Mod.getCustomSections()) {
    if (Sec.getName() == Name) {
      return &Sec;
    }
  }
  return nullptr;
}

// Restore the working directory when leaving the scope.
class ScopedWorkingDirectory {
public:
  ScopedWorkingDirectory(const std::filesystem::path &Path)
      : Origin(std::filesystem::current_path()) {
    std::filesystem::current_path(Path);
  }
  ~ScopedWorkingDirectory() {
    std::error_code Error;
    std::filesystem::current_path(Origin, Error);
  }

private:
  std::filesystem::path Origin;
};

// (module
//   (memory (export "mem") 1)
//   (global $g (mut i32) (i32.const 42))
//   (global $h f64 (f64.const 3.5))
//   (func $inner (param i32 i64) (result i32)
//     (local f32 f64 v128)
//     i32.const 7
//     local.get 0
//     i32.const 0
//     i32.store
//     drop
//     local.get 0)
//   (func (export "access_out_of_bounds") (result i32)
//     i32.const 16
//     i32.const 0xcafe
//     i32.store
//     i32.const 0x4522f0
//     i64.const 0x0123456789abcdef
//     call $inner))
std::array<WasmEdge::Byte, 162> CoredumpWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0b, 0x02, 0x60,
    0x02, 0x7f, 0x7e, 0x01, 0x7f, 0x60, 0x00, 0x01, 0x7f, 0x03, 0x03, 0x02,
    0x00, 0x01, 0x05, 0x03, 0x01, 0x00, 0x01, 0x06, 0x12, 0x02, 0x7f, 0x01,
    0x41, 0x2a, 0x0b, 0x7c, 0x00, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x0c, 0x40, 0x0b, 0x07, 0x1e, 0x02, 0x03, 0x6d, 0x65, 0x6d, 0x02, 0x00,
    0x14, 0x61, 0x63, 0x63, 0x65, 0x73, 0x73, 0x5f, 0x6f, 0x75, 0x74, 0x5f,
    0x6f, 0x66, 0x5f, 0x62, 0x6f, 0x75, 0x6e, 0x64, 0x73, 0x00, 0x01, 0x0a,
    0x33, 0x02, 0x14, 0x03, 0x01, 0x7d, 0x01, 0x7c, 0x01, 0x7b, 0x41, 0x07,
    0x20, 0x00, 0x41, 0x00, 0x36, 0x02, 0x00, 0x1a, 0x20, 0x00, 0x0b, 0x1c,
    0x00, 0x41, 0x10, 0x41, 0xfe, 0x95, 0x03, 0x36, 0x02, 0x00, 0x41, 0xf0,
    0xc5, 0x94, 0x02, 0x42, 0xef, 0x9b, 0xaf, 0xcd, 0xf8, 0xac, 0xd1, 0x91,
    0x01, 0x10, 0x00, 0x0b, 0x00, 0x18, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x01,
    0x08, 0x01, 0x00, 0x05, 0x69, 0x6e, 0x6e, 0x65, 0x72, 0x07, 0x07, 0x02,
    0x00, 0x01, 0x67, 0x01, 0x01, 0x68};

// Trap the module in an empty directory and parse the generated coredump.
void runCoredump(bool ForWasmgdb, AST::Module &Output) {
  const auto TempDir =
      std::filesystem::temp_directory_path() /
      u8path("wasmedge-coredump-"s + std::to_string(ForWasmgdb));
  std::error_code Error;
  std::filesystem::remove_all(TempDir, Error);
  ASSERT_TRUE(std::filesystem::create_directories(TempDir, Error));

  {
    ScopedWorkingDirectory Guard(TempDir);
    WasmEdge::Configure Conf;
    Conf.getRuntimeConfigure().setEnableCoredump(true);
    Conf.getRuntimeConfigure().setCoredumpWasmgdb(ForWasmgdb);
    WasmEdge::VM::VM VM(Conf);
    ASSERT_TRUE(VM.loadWasm(CoredumpWasm));
    ASSERT_TRUE(VM.validate());
    ASSERT_TRUE(VM.instantiate());
    const auto Result = VM.execute("access_out_of_bounds"sv);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
  }

  std::vector<std::filesystem::path> Dumps;
  for (const auto &Entry : std::filesystem::directory_iterator(TempDir)) {
    if (Entry.path().filename().string().rfind("coredump."s, 0) == 0) {
      Dumps.push_back(Entry.path());
    }
  }
  ASSERT_EQ(Dumps.size(), 1U);

  // The coredump must be a well-formed WASM module.
  WasmEdge::Configure LoadConf;
  WasmEdge::Loader::Loader LoadEngine(LoadConf);
  auto Mod = LoadEngine.parseModule(u8string(Dumps[0]));
  ASSERT_TRUE(Mod);
  Output = std::move(**Mod);
  std::filesystem::remove_all(TempDir, Error);
}

TEST(CoredumpTest, Sections) {
  AST::Module Mod;
  ASSERT_NO_FATAL_FAILURE(runCoredump(false, Mod));

  ASSERT_EQ(Mod.getCustomSections().size(), 7U);
  for (const auto Name : {"wasmedge.tables"sv, "wasmedge.globals"sv}) {
    const auto *Section = findCustomSection(Mod, Name);
    ASSERT_NE(Section, nullptr);
    CoredumpReader Reader(Section->getContent());
    EXPECT_EQ(Reader.readU32(), 1U);
    EXPECT_EQ(Reader.readU32(), 0U);
    EXPECT_FALSE(Reader.isFailed());
    EXPECT_TRUE(Reader.isEnd());
  }
  const auto *Extensions = findCustomSection(Mod, "wasmedge.instances"sv);
  ASSERT_NE(Extensions, nullptr);
  CoredumpReader ExtensionReader(Extensions->getContent());
  EXPECT_EQ(ExtensionReader.readU32(), 1U);
  EXPECT_EQ(ExtensionReader.readU32(), 1U);
  for (unsigned I = 0; I < 3; ++I) {
    EXPECT_EQ(ExtensionReader.readU32(), 0U);
  }
  EXPECT_FALSE(ExtensionReader.isFailed());
  EXPECT_TRUE(ExtensionReader.isEnd());

  ASSERT_EQ(Mod.getMemorySection().getContent().size(), 1U);
  EXPECT_EQ(Mod.getMemorySection().getContent()[0].getLimit().getMin(), 1U);

  // The runs of zeros of the linear memory are skipped, only the marker
  // written by the module is dumped.
  ASSERT_EQ(Mod.getDataSection().getContent().size(), 1U);
  const auto &Seg = Mod.getDataSection().getContent()[0];
  EXPECT_EQ(Seg.getMode(), AST::DataSegment::DataMode::Active);
  EXPECT_EQ(Seg.getIdx(), 0U);
  const auto &SegInstrs = Seg.getExpr().getInstrs();
  ASSERT_EQ(std::distance(SegInstrs.begin(), SegInstrs.end()), 2);
  EXPECT_EQ(SegInstrs.front().getOpCode(), OpCode::I32__const);
  EXPECT_EQ(SegInstrs.front().getNum().get<int32_t>(), 16);
  ASSERT_EQ(Seg.getData().size(), 2U);
  EXPECT_EQ(Seg.getData()[0], 0xFE);
  EXPECT_EQ(Seg.getData()[1], 0xCA);

  // The globals are dumped as constant globals holding their current values.
  ASSERT_EQ(Mod.getGlobalSection().getContent().size(), 2U);
  const auto &GlobI32 = Mod.getGlobalSection().getContent()[0];
  EXPECT_EQ(GlobI32.getGlobalType().getValMut(), ValMut::Const);
  EXPECT_EQ(GlobI32.getGlobalType().getValType().getCode(), TypeCode::I32);
  const auto &I32Instrs = GlobI32.getExpr().getInstrs();
  ASSERT_EQ(std::distance(I32Instrs.begin(), I32Instrs.end()), 2);
  EXPECT_EQ(I32Instrs.front().getOpCode(), OpCode::I32__const);
  EXPECT_EQ(I32Instrs.front().getNum().get<int32_t>(), 42);
  const auto &GlobF64 = Mod.getGlobalSection().getContent()[1];
  EXPECT_EQ(GlobF64.getGlobalType().getValMut(), ValMut::Const);
  const auto &F64Instrs = GlobF64.getExpr().getInstrs();
  ASSERT_EQ(std::distance(F64Instrs.begin(), F64Instrs.end()), 2);
  EXPECT_EQ(F64Instrs.front().getOpCode(), OpCode::F64__const);
  EXPECT_DOUBLE_EQ(F64Instrs.front().getNum().get<double>(), 3.5);

  // core ::= customsec(0x0 executable-name:name)
  const auto *Core = findCustomSection(Mod, "core"sv);
  ASSERT_NE(Core, nullptr);
  CoredumpReader CoreReader(Core->getContent());
  EXPECT_EQ(CoreReader.readByte(), 0x00);
  CoreReader.readName();
  EXPECT_FALSE(CoreReader.isFailed());
  EXPECT_TRUE(CoreReader.isEnd());

  // coremodules ::= customsec(vec(0x0 module-name:name))
  const auto *CoreModules = findCustomSection(Mod, "coremodules"sv);
  ASSERT_NE(CoreModules, nullptr);
  CoredumpReader ModuleReader(CoreModules->getContent());
  ASSERT_EQ(ModuleReader.readU32(), 1U);
  EXPECT_EQ(ModuleReader.readByte(), 0x00);
  ModuleReader.readName();
  EXPECT_FALSE(ModuleReader.isFailed());
  EXPECT_TRUE(ModuleReader.isEnd());

  // coreinstances ::= customsec(vec(0x0 moduleidx memories:vec globals:vec))
  const auto *CoreInstances = findCustomSection(Mod, "coreinstances"sv);
  ASSERT_NE(CoreInstances, nullptr);
  CoredumpReader InstanceReader(CoreInstances->getContent());
  ASSERT_EQ(InstanceReader.readU32(), 1U);
  EXPECT_EQ(InstanceReader.readByte(), 0x00);
  EXPECT_EQ(InstanceReader.readU32(), 0U);
  ASSERT_EQ(InstanceReader.readU32(), 1U);
  EXPECT_EQ(InstanceReader.readU32(), 0U);
  ASSERT_EQ(InstanceReader.readU32(), 2U);
  EXPECT_EQ(InstanceReader.readU32(), 0U);
  EXPECT_EQ(InstanceReader.readU32(), 1U);
  EXPECT_FALSE(InstanceReader.isFailed());
  EXPECT_TRUE(InstanceReader.isEnd());
}

TEST(CoredumpTest, StackFrames) {
  AST::Module Mod;
  ASSERT_NO_FATAL_FAILURE(runCoredump(false, Mod));

  const auto *CoreStack = findCustomSection(Mod, "corestack"sv);
  ASSERT_NE(CoreStack, nullptr);
  CoredumpReader Reader(CoreStack->getContent());
  EXPECT_EQ(Reader.readByte(), 0x00);
  EXPECT_EQ(Reader.readName(), "main"s);

  // The frames are listed from the youngest one to the oldest one, therefore
  // the trapping `$inner` comes before its caller.
  ASSERT_EQ(Reader.readU32(), 2U);

  int64_t Value = 0;
  EXPECT_EQ(Reader.readByte(), 0x00);
  EXPECT_EQ(Reader.readU32(), 0U);
  EXPECT_EQ(Reader.readU32(), 0U);
  // The code offset is relative to the first instruction of the function body,
  // the trapping `i32.store` of `$inner` follows three 2 byte instructions.
  EXPECT_EQ(Reader.readU32(), 6U);
  // `$inner` has the i32 and i64 parameters and the f32, f64, and v128 locals.
  // The format has no encoding for a v128 value, so it is dumped as missing.
  ASSERT_EQ(Reader.readU32(), 5U);
  EXPECT_EQ(Reader.readValue(false, Value), 0x7F);
  EXPECT_EQ(Value, INT64_C(0x4522f0));
  EXPECT_EQ(Reader.readValue(false, Value), 0x7E);
  EXPECT_EQ(Value, INT64_C(0x0123456789abcdef));
  EXPECT_EQ(Reader.readValue(false, Value), 0x7D);
  EXPECT_EQ(Reader.readValue(false, Value), 0x7C);
  EXPECT_EQ(Reader.readValue(false, Value), 0x01);
  // The operand stack values are untyped in the interpreter, hence they are
  // dumped as missing values.
  ASSERT_EQ(Reader.readU32(), 1U);
  EXPECT_EQ(Reader.readValue(false, Value), 0x01);

  EXPECT_EQ(Reader.readByte(), 0x00);
  EXPECT_EQ(Reader.readU32(), 0U);
  EXPECT_EQ(Reader.readU32(), 1U);
  // The `call` of the caller follows a 2 byte, a 4 byte, a 3 byte, a 5 byte and
  // a 10 byte instruction.
  EXPECT_EQ(Reader.readU32(), 24U);
  EXPECT_EQ(Reader.readU32(), 0U);
  EXPECT_EQ(Reader.readU32(), 0U);

  EXPECT_FALSE(Reader.isFailed());
  EXPECT_TRUE(Reader.isEnd());
}

TEST(CoredumpTest, Wasmgdb) {
  AST::Module Mod;
  ASSERT_NO_FATAL_FAILURE(runCoredump(true, Mod));
  EXPECT_TRUE(Mod.getTableSection().getContent().empty());
  for (const auto &Section : Mod.getCustomSections()) {
    EXPECT_NE(Section.getName().find("wasmedge."sv), 0U);
  }

  // The wasmgdb parser only reads the first data segment and pads it with the
  // offset, hence the whole memory must be dumped as a single segment.
  ASSERT_EQ(Mod.getDataSection().getContent().size(), 1U);
  const auto &Seg = Mod.getDataSection().getContent()[0];
  EXPECT_EQ(Seg.getExpr().getInstrs().front().getNum().get<int32_t>(), 0);
  ASSERT_EQ(Seg.getData().size(), UINT32_C(65536));
  EXPECT_EQ(Seg.getData()[16], 0xFE);
  EXPECT_EQ(Seg.getData()[17], 0xCA);

  const auto *CoreStack = findCustomSection(Mod, "corestack"sv);
  ASSERT_NE(CoreStack, nullptr);
  CoredumpReader Reader(CoreStack->getContent());
  EXPECT_EQ(Reader.readByte(), 0x00);
  EXPECT_EQ(Reader.readName(), "main"s);
  ASSERT_EQ(Reader.readU32(), 2U);

  // The wasmgdb parser expects both vector sizes before the values and never
  // reads the operand stack, hence the operand stack must be empty.
  int64_t Value = 0;
  EXPECT_EQ(Reader.readByte(), 0x00);
  EXPECT_EQ(Reader.readU32(), 0U);
  EXPECT_EQ(Reader.readU32(), 0U);
  EXPECT_EQ(Reader.readU32(), 6U);
  ASSERT_EQ(Reader.readU32(), 5U);
  EXPECT_EQ(Reader.readU32(), 0U);
  EXPECT_EQ(Reader.readValue(true, Value), 0x7F);
  EXPECT_EQ(Value, INT64_C(0x4522f0));
  EXPECT_EQ(Reader.readValue(true, Value), 0x7E);
  EXPECT_EQ(Value, INT64_C(0x0123456789abcdef));
  EXPECT_EQ(Reader.readValue(true, Value), 0x7D);
  EXPECT_EQ(Reader.readValue(true, Value), 0x7C);
  EXPECT_EQ(Reader.readValue(true, Value), 0x01);

  EXPECT_EQ(Reader.readByte(), 0x00);
  EXPECT_EQ(Reader.readU32(), 0U);
  EXPECT_EQ(Reader.readU32(), 1U);
  EXPECT_EQ(Reader.readU32(), 24U);
  EXPECT_EQ(Reader.readU32(), 0U);
  EXPECT_EQ(Reader.readU32(), 0U);

  EXPECT_FALSE(Reader.isFailed());
  EXPECT_TRUE(Reader.isEnd());
}

// (module
//   (memory (;0;) 1)
//   (global (;0;) (mut i32) i32.const 4660)
//   (data (;0;) (i32.const 0) "B")
// )
const std::array<WasmEdge::Byte, 31> CoredumpModuleB{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x05, 0x03, 0x01,
    0x00, 0x01, 0x06, 0x07, 0x01, 0x7f, 0x01, 0x41, 0xb4, 0x24, 0x0b,
    0x0b, 0x07, 0x01, 0x00, 0x41, 0x00, 0x0b, 0x01, 0x42};

// (module
//   (table 2 10 funcref) (memory 1)
//   (global (mut funcref) (ref.null func)) (global i32 (i32.const 7))
//   (func $f0) (func $f1) (func $f2)
//   (elem (i32.const 0) $f0)
//   (elem funcref (ref.func $f1) (ref.func $f2))
//   (elem funcref (ref.func $f0))
//   (data "ab") (data "cd")
//   (func (export "setup")
//     (table.set (i32.const 1) (ref.func $f2))
//     (drop (table.grow (ref.null func) (i32.const 2)))
//     (table.init 1 (i32.const 2) (i32.const 0) (i32.const 2))
//     (elem.drop 2) (data.drop 1)
//     (i32.store (i32.const 1024) (i32.const 0xCAFE))
//     (global.set 0 (ref.func $f0))))
const std::array<WasmEdge::Byte, 154> CoredumpReadBackWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
    0x00, 0x00, 0x03, 0x05, 0x04, 0x00, 0x00, 0x00, 0x00, 0x04, 0x05, 0x01,
    0x70, 0x01, 0x02, 0x0a, 0x05, 0x03, 0x01, 0x00, 0x01, 0x06, 0x0b, 0x02,
    0x70, 0x01, 0xd0, 0x70, 0x0b, 0x7f, 0x00, 0x41, 0x07, 0x0b, 0x07, 0x09,
    0x01, 0x05, 0x73, 0x65, 0x74, 0x75, 0x70, 0x00, 0x03, 0x09, 0x16, 0x03,
    0x00, 0x41, 0x00, 0x0b, 0x01, 0x00, 0x05, 0x70, 0x02, 0xd2, 0x01, 0x0b,
    0xd2, 0x02, 0x0b, 0x05, 0x70, 0x01, 0xd2, 0x00, 0x0b, 0x0c, 0x01, 0x02,
    0x0a, 0x39, 0x04, 0x02, 0x00, 0x0b, 0x02, 0x00, 0x0b, 0x02, 0x00, 0x0b,
    0x2e, 0x00, 0x41, 0x01, 0xd2, 0x02, 0x26, 0x00, 0xd0, 0x70, 0x41, 0x02,
    0xfc, 0x0f, 0x00, 0x1a, 0x41, 0x02, 0x41, 0x00, 0x41, 0x02, 0xfc, 0x0c,
    0x01, 0x00, 0xfc, 0x0d, 0x02, 0xfc, 0x09, 0x01, 0x41, 0x80, 0x08, 0x41,
    0xfe, 0x95, 0x03, 0x36, 0x02, 0x00, 0xd2, 0x00, 0x24, 0x00, 0x0b, 0x0b,
    0x09, 0x02, 0x01, 0x02, 0x61, 0x62, 0x01, 0x02, 0x63, 0x64};

// (module
//   (type $f (func))
//   (func $f0)
//   (table (export "t") 1 (ref null $f))
//   (global (export "g") (mut (ref null $f)) (ref.null $f))
//   (elem declare func $f0)
//   (func (export "setup")
//     (table.set 0 (i32.const 0) (ref.func $f0))
//     (global.set 0 (ref.func $f0))))
const std::array<WasmEdge::Byte, 80> CoredumpTypeOwnerWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
    0x00, 0x00, 0x03, 0x03, 0x02, 0x00, 0x00, 0x04, 0x05, 0x01, 0x63, 0x00,
    0x00, 0x01, 0x06, 0x07, 0x01, 0x63, 0x00, 0x01, 0xd0, 0x00, 0x0b, 0x07,
    0x11, 0x03, 0x01, 0x74, 0x01, 0x00, 0x01, 0x67, 0x03, 0x00, 0x05, 0x73,
    0x65, 0x74, 0x75, 0x70, 0x00, 0x01, 0x09, 0x05, 0x01, 0x03, 0x00, 0x01,
    0x00, 0x0a, 0x11, 0x02, 0x02, 0x00, 0x0b, 0x0c, 0x00, 0x41, 0x00, 0xd2,
    0x00, 0x26, 0x00, 0xd2, 0x00, 0x24, 0x00, 0x0b};

// (module
//   (type $s (struct))
//   (type $f (func))
//   (import "owner" "t" (table 1 (ref null $f)))
//   (import "owner" "g" (global (mut (ref null $f)))))
const std::array<WasmEdge::Byte, 44> CoredumpTypeImporterWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06, 0x02,
    0x5f, 0x00, 0x60, 0x00, 0x00, 0x02, 0x1a, 0x02, 0x05, 0x6f, 0x77,
    0x6e, 0x65, 0x72, 0x01, 0x74, 0x01, 0x63, 0x01, 0x00, 0x01, 0x05,
    0x6f, 0x77, 0x6e, 0x65, 0x72, 0x01, 0x67, 0x03, 0x63, 0x01, 0x01};

// The VM of one dump test with the WASI module and coredumps enabled, and the
// scratch directory holding its dumps until the test ends.
class CoredumpState {
public:
  CoredumpState() {
    Dir = std::filesystem::temp_directory_path() /
          u8path("wasmedge-coredump-state-"s +
                 testing::UnitTest::GetInstance()->current_test_info()->name());
    std::error_code Error;
    std::filesystem::remove_all(Dir, Error);
    EXPECT_TRUE(std::filesystem::create_directories(Dir, Error));
    Path = Dir / "state.core";
    Conf.addHostRegistration(HostRegistration::Wasi);
    Conf.getRuntimeConfigure().setEnableCoredump(true);
    VM = std::make_unique<WasmEdge::VM::VM>(Conf);
  }
  ~CoredumpState() {
    std::error_code Error;
    std::filesystem::remove_all(Dir, Error);
  }

  // Dump the modules of Req to a new file, since the loader keeps the previous
  // dump mapped and Windows refuses to rewrite a mapped file, then parse it.
  void generate(Coredump::Request Req, AST::Module &Output) {
    Path = Dir / ("state-"s + std::to_string(++Generated) + ".core");
    Req.Path = Path;
    const auto Result = Coredump::generate(Req);
    ASSERT_TRUE(Result);
    EXPECT_EQ(*Result, Path);
    EXPECT_TRUE(std::filesystem::exists(Path));
    auto Mod = VM->getLoader().parseModule(Path);
    ASSERT_TRUE(Mod);
    ASSERT_TRUE(VM->getValidator().validate(**Mod));
    Output = std::move(**Mod);
  }

  Configure Conf;
  std::unique_ptr<WasmEdge::VM::VM> VM;
  std::filesystem::path Dir;
  std::filesystem::path Path;
  unsigned Generated = 0;
};

TEST(CoredumpTest, Modules) {
  // Test the modules of a coredump.
  //
  //   1.  Modules only.
  //   2.  Registered module.
  //   3.  Empty and duplicate modules.
  //   4.  Stack modules appended.
  //   5.  Registered and built in modules.

  // Modules only.
  {
    CoredumpState State;
    ASSERT_TRUE(State.VM->registerModule("B"sv, CoredumpModuleB));
    ASSERT_TRUE(State.VM->loadWasm(CoredumpWasm));
    ASSERT_TRUE(State.VM->validate());
    ASSERT_TRUE(State.VM->instantiate());
    const auto *Active = State.VM->getActiveModule();
    ASSERT_NE(Active, nullptr);
    const std::array Modules{Active};
    for (const bool ForWasmgdb : {false, true}) {
      SCOPED_TRACE(ForWasmgdb);
      Coredump::Request Req;
      Req.Modules = Modules;
      Req.ForWasmgdb = ForWasmgdb;
      AST::Module Mod;
      ASSERT_NO_FATAL_FAILURE(State.generate(Req, Mod));
      ASSERT_EQ(Mod.getCustomSections().size(), ForWasmgdb ? 4U : 7U);
      for (const auto Name :
           {"core"sv, "coremodules"sv, "coreinstances"sv, "corestack"sv}) {
        ASSERT_NE(findCustomSection(Mod, Name), nullptr);
      }
      CoredumpReader Reader(
          findCustomSection(Mod, "corestack"sv)->getContent());
      EXPECT_EQ(Reader.readByte(), 0U);
      EXPECT_EQ(Reader.readName(), "main"s);
      EXPECT_EQ(Reader.readU32(), 0U);
      EXPECT_FALSE(Reader.isFailed());
      EXPECT_TRUE(Reader.isEnd());
      ASSERT_EQ(Mod.getMemorySection().getContent().size(), 1U);
      EXPECT_EQ(Mod.getMemorySection().getContent()[0].getLimit().getMin(), 1U);
      const auto Memories = Active->getMemoryInstances();
      ASSERT_EQ(Memories.size(), 1U);
      const auto Memory = Memories[0]->getBytes(0, Memories[0]->getSize());
      ASSERT_TRUE(Memory);
      std::vector<Byte> Restored(Memory->size(), 0);
      const auto &Segments = Mod.getDataSection().getContent();
      EXPECT_EQ(Segments.size(), ForWasmgdb ? 1U : 0U);
      for (const auto &Seg : Segments) {
        EXPECT_EQ(Seg.getIdx(), 0U);
        const auto Offset =
            Seg.getExpr().getInstrs().front().getNum().get<uint32_t>();
        ASSERT_LE(Offset + Seg.getData().size(), Restored.size());
        std::copy(Seg.getData().begin(), Seg.getData().end(),
                  Restored.begin() + Offset);
      }
      EXPECT_EQ(Restored, (std::vector<Byte>(Memory->begin(), Memory->end())));
      const auto Globals = Active->getGlobalInstances();
      const auto &DumpGlobals = Mod.getGlobalSection().getContent();
      ASSERT_EQ(DumpGlobals.size(), Globals.size());
      ASSERT_EQ(DumpGlobals.size(), 2U);
      EXPECT_EQ(
          DumpGlobals[0].getExpr().getInstrs().front().getNum().get<int32_t>(),
          Globals[0]->getValue().get<int32_t>());
      EXPECT_DOUBLE_EQ(
          DumpGlobals[1].getExpr().getInstrs().front().getNum().get<double>(),
          Globals[1]->getValue().get<double>());
    }
  }

  // Registered module.
  {
    CoredumpState State;
    ASSERT_TRUE(State.VM->registerModule("B"sv, CoredumpModuleB));
    ASSERT_TRUE(State.VM->loadWasm(CoredumpWasm));
    ASSERT_TRUE(State.VM->validate());
    ASSERT_TRUE(State.VM->instantiate());
    const auto *Active = State.VM->getActiveModule();
    const auto *B = State.VM->getStoreManager().findModule("B"sv);
    ASSERT_NE(Active, nullptr);
    ASSERT_NE(B, nullptr);
    const std::array Modules{Active, B};
    Coredump::Request Req;
    Req.Modules = Modules;
    AST::Module Mod;
    ASSERT_NO_FATAL_FAILURE(State.generate(Req, Mod));
    const auto *CoreModules = findCustomSection(Mod, "coremodules"sv);
    ASSERT_NE(CoreModules, nullptr);
    CoredumpReader Reader(CoreModules->getContent());
    ASSERT_EQ(Reader.readU32(), 2U);
    for (const auto *Module : Modules) {
      EXPECT_EQ(Reader.readByte(), 0U);
      EXPECT_EQ(Reader.readName(), Module->getModuleName());
    }
    EXPECT_FALSE(Reader.isFailed());
    EXPECT_TRUE(Reader.isEnd());
    const auto *Instances = findCustomSection(Mod, "coreinstances"sv);
    ASSERT_NE(Instances, nullptr);
    CoredumpReader InstanceReader(Instances->getContent());
    ASSERT_EQ(InstanceReader.readU32(), 2U);
    for (uint32_t I = 0; I < 2; ++I) {
      EXPECT_EQ(InstanceReader.readByte(), 0U);
      EXPECT_EQ(InstanceReader.readU32(), I);
      ASSERT_EQ(InstanceReader.readU32(), 1U);
      EXPECT_EQ(InstanceReader.readU32(), I);
      ASSERT_EQ(InstanceReader.readU32(), I == 0 ? 2U : 1U);
      EXPECT_EQ(InstanceReader.readU32(), I == 0 ? 0U : 2U);
      if (I == 0) {
        EXPECT_EQ(InstanceReader.readU32(), 1U);
      }
    }
    EXPECT_FALSE(InstanceReader.isFailed());
    EXPECT_TRUE(InstanceReader.isEnd());
    ASSERT_EQ(Mod.getGlobalSection().getContent().size(), 3U);
    const auto &Global = Mod.getGlobalSection().getContent()[2];
    EXPECT_EQ(Global.getExpr().getInstrs().front().getNum().get<int32_t>(),
              0x1234);
    ASSERT_EQ(Mod.getMemorySection().getContent().size(), 2U);
    ASSERT_EQ(Mod.getDataSection().getContent().size(), 1U);
    const auto &Seg = Mod.getDataSection().getContent()[0];
    EXPECT_EQ(Seg.getIdx(), 1U);
    EXPECT_EQ(Seg.getExpr().getInstrs().front().getNum().get<int32_t>(), 0);
    ASSERT_EQ(Seg.getData().size(), 1U);
    EXPECT_EQ(Seg.getData()[0], 0x42);

    ScopedWorkingDirectory Guard(State.Dir);
    const auto Result = State.VM->execute("access_out_of_bounds"sv);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), ErrCode::Value::MemoryOutOfBounds);
    size_t Dumps = 0;
    for (const auto &Entry : std::filesystem::directory_iterator(State.Dir)) {
      if (Entry.path().filename().string().rfind("coredump."s, 0) != 0) {
        continue;
      }
      ++Dumps;
      auto Trap = State.VM->getLoader().parseModule(Entry.path());
      ASSERT_TRUE(Trap);
      const auto *Section = findCustomSection(**Trap, "coremodules"sv);
      ASSERT_NE(Section, nullptr);
      CoredumpReader TrapReader(Section->getContent());
      EXPECT_EQ(TrapReader.readU32(), 1U);
      EXPECT_EQ(TrapReader.readByte(), 0U);
      EXPECT_EQ(TrapReader.readName(), Active->getModuleName());
      EXPECT_FALSE(TrapReader.isFailed());
      EXPECT_TRUE(TrapReader.isEnd());
    }
    EXPECT_EQ(Dumps, 1U);
  }

  // Empty and duplicate modules.
  {
    CoredumpState State;
    ASSERT_TRUE(State.VM->registerModule("B"sv, CoredumpModuleB));
    ASSERT_TRUE(State.VM->loadWasm(CoredumpWasm));
    Coredump::Request Req;
    Req.Path = State.Path;
    auto Result = Coredump::generate(Req);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), ErrCode::Value::IllegalPath);
    EXPECT_FALSE(std::filesystem::exists(State.Path));
    const std::array<const Runtime::Instance::ModuleInstance *, 1> NullModules{
        nullptr};
    Req.Modules = NullModules;
    Result = Coredump::generate(Req);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), ErrCode::Value::IllegalPath);
    EXPECT_FALSE(std::filesystem::exists(State.Path));

    ASSERT_TRUE(State.VM->validate());
    ASSERT_TRUE(State.VM->instantiate());
    const auto *Active = State.VM->getActiveModule();
    const std::array<const Runtime::Instance::ModuleInstance *, 3> Modules{
        nullptr, Active, Active};
    Req.Modules = Modules;
    AST::Module Mod;
    ASSERT_NO_FATAL_FAILURE(State.generate(Req, Mod));
    const auto *Section = findCustomSection(Mod, "coremodules"sv);
    ASSERT_NE(Section, nullptr);
    CoredumpReader Reader(Section->getContent());
    EXPECT_EQ(Reader.readU32(), 1U);
    EXPECT_EQ(Reader.readByte(), 0U);
    EXPECT_EQ(Reader.readName(), Active->getModuleName());
    EXPECT_FALSE(Reader.isFailed());
    EXPECT_TRUE(Reader.isEnd());
    ASSERT_EQ(Mod.getMemorySection().getContent().size(), 1U);
    ASSERT_EQ(Mod.getGlobalSection().getContent().size(), 2U);
  }

  // Stack modules appended.
  {
    CoredumpState State;
    ASSERT_TRUE(State.VM->registerModule("B"sv, CoredumpModuleB));
    ASSERT_TRUE(State.VM->loadWasm(CoredumpWasm));
    ASSERT_TRUE(State.VM->validate());
    ASSERT_TRUE(State.VM->instantiate());
    const auto *Active = State.VM->getActiveModule();
    const auto *B = State.VM->getStoreManager().findModule("B"sv);
    const std::array Modules{B};
    Runtime::StackManager Stack;
    Stack.pushFrame(Active, AST::Instruction());
    Coredump::Request Req;
    Req.Modules = Modules;
    Req.Stack = &Stack;
    AST::Module Mod;
    ASSERT_NO_FATAL_FAILURE(State.generate(Req, Mod));
    const auto *Section = findCustomSection(Mod, "coremodules"sv);
    ASSERT_NE(Section, nullptr);
    CoredumpReader Reader(Section->getContent());
    EXPECT_EQ(Reader.readU32(), 2U);
    EXPECT_EQ(Reader.readByte(), 0U);
    EXPECT_EQ(Reader.readName(), "B"s);
    EXPECT_EQ(Reader.readByte(), 0U);
    EXPECT_EQ(Reader.readName(), Active->getModuleName());
    EXPECT_FALSE(Reader.isFailed());
    EXPECT_TRUE(Reader.isEnd());
    const auto *Core = findCustomSection(Mod, "core"sv);
    ASSERT_NE(Core, nullptr);
    CoredumpReader CoreReader(Core->getContent());
    EXPECT_EQ(CoreReader.readByte(), 0U);
    EXPECT_EQ(CoreReader.readName(), "B"s);
    EXPECT_FALSE(CoreReader.isFailed());
    EXPECT_TRUE(CoreReader.isEnd());
    const auto *Frames = findCustomSection(Mod, "corestack"sv);
    ASSERT_NE(Frames, nullptr);
    CoredumpReader FrameReader(Frames->getContent());
    EXPECT_EQ(FrameReader.readByte(), 0U);
    EXPECT_EQ(FrameReader.readName(), "main"s);
    EXPECT_EQ(FrameReader.readU32(), 1U);
    EXPECT_EQ(FrameReader.readByte(), 0U);
    EXPECT_EQ(FrameReader.readU32(), 1U);
    for (unsigned I = 0; I < 4; ++I) {
      EXPECT_EQ(FrameReader.readU32(), 0U);
    }
    EXPECT_FALSE(FrameReader.isFailed());
    EXPECT_TRUE(FrameReader.isEnd());
  }

  // Registered and built in modules.
  {
    CoredumpState State;
    ASSERT_TRUE(State.VM->registerModule("B"sv, CoredumpModuleB));
    ASSERT_TRUE(State.VM->loadWasm(CoredumpWasm));
    const auto *B = State.VM->getStoreManager().findModule("B"sv);
    const Runtime::Instance::ModuleInstance *Wasi =
        State.VM->getImportModule(HostRegistration::Wasi);
    ASSERT_NE(B, nullptr);
    ASSERT_NE(Wasi, nullptr);
    ASSERT_EQ(State.VM->getActiveModule(), nullptr);
    std::vector<const Runtime::Instance::ModuleInstance *> Modules{B, Wasi};
    for (const bool Instantiate : {false, true}) {
      SCOPED_TRACE(Instantiate);
      if (Instantiate) {
        ASSERT_TRUE(State.VM->validate());
        ASSERT_TRUE(State.VM->instantiate());
        Modules.insert(Modules.begin(), State.VM->getActiveModule());
      }
      Coredump::Request Req;
      Req.Modules = Modules;
      AST::Module Mod;
      ASSERT_NO_FATAL_FAILURE(State.generate(Req, Mod));
      const auto *Section = findCustomSection(Mod, "coremodules"sv);
      ASSERT_NE(Section, nullptr);
      CoredumpReader Reader(Section->getContent());
      EXPECT_EQ(Reader.readU32(), Modules.size());
      for (const auto *Module : Modules) {
        EXPECT_EQ(Reader.readByte(), 0U);
        EXPECT_EQ(Reader.readName(), Module->getModuleName());
      }
      EXPECT_FALSE(Reader.isFailed());
      EXPECT_TRUE(Reader.isEnd());
    }
  }
}

TEST(CoredumpTest, InvalidPath) {
  CoredumpState State;
  ASSERT_TRUE(State.VM->registerModule("B"sv, CoredumpModuleB));
  ASSERT_TRUE(State.VM->loadWasm(CoredumpWasm));
  ASSERT_TRUE(State.VM->validate());
  ASSERT_TRUE(State.VM->instantiate());
  const std::array Modules{State.VM->getActiveModule()};
  Coredump::Request Req;
  Req.Modules = Modules;
  const auto MissingPath = State.Dir / "missing" / "state.core";
  Req.Path = MissingPath;
  const auto Result = Coredump::generate(Req);
  ASSERT_FALSE(Result);
  EXPECT_EQ(Result.error(), ErrCode::Value::IllegalPath);
  EXPECT_TRUE(std::filesystem::is_empty(State.Dir));
}

TEST(CoredumpTest, Tables) {
  // Test the tables and the segments of a coredump.
  //
  //   1.  Tables and segments.
  //   2.  Shared table.
  //   3.  Externref table.
  //   4.  Empty segments.

  // Tables and segments.
  {
    CoredumpState State;
    // (module
    //   (table 2 10 funcref) (memory 1)
    //   (func $f0) (func $f1) (func $f2)
    //   (elem (i32.const 0) $f0)
    //   (elem funcref (ref.func $f1) (ref.func $f2))
    //   (elem funcref (ref.func $f0))
    //   (data "ab") (data "cd")
    //   (func (export "setup")
    //     (table.set (i32.const 1) (ref.func $f2))
    //     (drop (table.grow (ref.null func) (i32.const 2)))
    //     (table.init 1 (i32.const 2) (i32.const 0) (i32.const 2))
    //     (elem.drop 2) (data.drop 1)))
    std::array<WasmEdge::Byte, 127> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
        0x00, 0x00, 0x03, 0x05, 0x04, 0x00, 0x00, 0x00, 0x00, 0x04, 0x05, 0x01,
        0x70, 0x01, 0x02, 0x0a, 0x05, 0x03, 0x01, 0x00, 0x01, 0x07, 0x09, 0x01,
        0x05, 0x73, 0x65, 0x74, 0x75, 0x70, 0x00, 0x03, 0x09, 0x16, 0x03, 0x00,
        0x41, 0x00, 0x0b, 0x01, 0x00, 0x05, 0x70, 0x02, 0xd2, 0x01, 0x0b, 0xd2,
        0x02, 0x0b, 0x05, 0x70, 0x01, 0xd2, 0x00, 0x0b, 0x0c, 0x01, 0x02, 0x0a,
        0x2b, 0x04, 0x02, 0x00, 0x0b, 0x02, 0x00, 0x0b, 0x02, 0x00, 0x0b, 0x20,
        0x00, 0x41, 0x01, 0xd2, 0x02, 0x26, 0x00, 0xd0, 0x70, 0x41, 0x02, 0xfc,
        0x0f, 0x00, 0x1a, 0x41, 0x02, 0x41, 0x00, 0x41, 0x02, 0xfc, 0x0c, 0x01,
        0x00, 0xfc, 0x0d, 0x02, 0xfc, 0x09, 0x01, 0x0b, 0x0b, 0x09, 0x02, 0x01,
        0x02, 0x61, 0x62, 0x01, 0x02, 0x63, 0x64};
    ASSERT_TRUE(State.VM->loadWasm(Wasm));
    ASSERT_TRUE(State.VM->validate());
    ASSERT_TRUE(State.VM->instantiate());
    ASSERT_TRUE(State.VM->execute("setup"sv));
    const std::array Modules{State.VM->getActiveModule()};
    Coredump::Request Req;
    Req.Modules = Modules;
    AST::Module Mod;
    ASSERT_NO_FATAL_FAILURE(State.generate(Req, Mod));
    ASSERT_EQ(Mod.getTableSection().getContent().size(), 1U);
    const auto &Type = Mod.getTableSection().getContent()[0].getTableType();
    EXPECT_EQ(Type.getRefType(), ValType(TypeCode::FuncRef));
    EXPECT_EQ(Type.getLimit().getMin(), 4U);
    ASSERT_TRUE(Type.getLimit().hasMax());
    EXPECT_EQ(Type.getLimit().getMax(), 10U);
    const auto *Section = findCustomSection(Mod, "wasmedge.tables"sv);
    ASSERT_NE(Section, nullptr);
    CoredumpReader Tables(Section->getContent());
    EXPECT_EQ(Tables.readU32(), 1U);
    EXPECT_EQ(Tables.readU32(), 1U);
    Tables.expectType(Modules[0]->getTableInstances()[0]->getTableType());
    EXPECT_EQ(Tables.readU64(), 4U);
    EXPECT_EQ(Tables.readU32(), 4U);
    for (const uint32_t Idx : {0U, 2U, 1U, 2U}) {
      EXPECT_EQ(Tables.readRef(), (std::array<uint32_t, 3>{1, 0, Idx}));
    }
    EXPECT_FALSE(Tables.isFailed());
    EXPECT_TRUE(Tables.isEnd());
    Section = findCustomSection(Mod, "wasmedge.instances"sv);
    ASSERT_NE(Section, nullptr);
    CoredumpReader Instances(Section->getContent());
    EXPECT_EQ(Instances.readU32(), 1U);
    EXPECT_EQ(Instances.readU32(), 1U);
    EXPECT_EQ(Instances.readU32(), 1U);
    EXPECT_EQ(Instances.readU32(), 0U);
    EXPECT_EQ(Instances.readU32(), 2U);
    EXPECT_EQ(Instances.readByte(), 0U);
    EXPECT_EQ(Instances.readByte(), 1U);
    EXPECT_EQ(Instances.readU32(), 3U);
    for (const uint32_t Flag : {1U, 0U, 1U}) {
      EXPECT_EQ(Instances.readByte(), Flag);
    }
    EXPECT_FALSE(Instances.isFailed());
    EXPECT_TRUE(Instances.isEnd());
    Section = findCustomSection(Mod, "wasmedge.globals"sv);
    ASSERT_NE(Section, nullptr);
    CoredumpReader Globals(Section->getContent());
    EXPECT_EQ(Globals.readU32(), 1U);
    EXPECT_EQ(Globals.readU32(), 0U);
    EXPECT_FALSE(Globals.isFailed());
    EXPECT_TRUE(Globals.isEnd());
    Req.ForWasmgdb = true;
    ASSERT_NO_FATAL_FAILURE(State.generate(Req, Mod));
    EXPECT_TRUE(Mod.getTableSection().getContent().empty());
    for (const auto &Sec : Mod.getCustomSections()) {
      EXPECT_NE(Sec.getName().find("wasmedge."sv), 0U);
    }
  }

  // Shared table.
  Subprocess::runWithPendingModules([] {
    CoredumpState State;
    // (module (table (export "table") 1 funcref))
    std::array<WasmEdge::Byte, 25> B{0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00,
                                     0x00, 0x04, 0x04, 0x01, 0x70, 0x00, 0x01,
                                     0x07, 0x09, 0x01, 0x05, 0x74, 0x61, 0x62,
                                     0x6c, 0x65, 0x01, 0x00};
    // (module
    //   (import "tables" "table" (table 1 funcref))
    //   (func $f) (elem declare func $f)
    //   (func (export "setup") (table.set (i32.const 0) (ref.func $f))))
    std::array<WasmEdge::Byte, 72> A{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
        0x00, 0x00, 0x02, 0x12, 0x01, 0x06, 0x74, 0x61, 0x62, 0x6c, 0x65, 0x73,
        0x05, 0x74, 0x61, 0x62, 0x6c, 0x65, 0x01, 0x70, 0x00, 0x01, 0x03, 0x03,
        0x02, 0x00, 0x00, 0x07, 0x09, 0x01, 0x05, 0x73, 0x65, 0x74, 0x75, 0x70,
        0x00, 0x01, 0x09, 0x05, 0x01, 0x03, 0x00, 0x01, 0x00, 0x0a, 0x0d, 0x02,
        0x02, 0x00, 0x0b, 0x08, 0x00, 0x41, 0x00, 0xd2, 0x00, 0x26, 0x00, 0x0b};
    ASSERT_TRUE(State.VM->registerModule("tables"sv, B));
    ASSERT_TRUE(State.VM->loadWasm(A));
    ASSERT_TRUE(State.VM->validate());
    ASSERT_TRUE(State.VM->instantiate());
    ASSERT_TRUE(State.VM->execute("setup"sv));
    const std::array Modules{
        State.VM->getActiveModule(),
        State.VM->getStoreManager().findModule("tables"sv)};
    ASSERT_EQ(Modules[0]->getTableInstances()[0],
              Modules[1]->getTableInstances()[0]);
    Coredump::Request Req;
    Req.Modules = Modules;
    AST::Module Mod;
    ASSERT_NO_FATAL_FAILURE(State.generate(Req, Mod));
    ASSERT_EQ(Mod.getTableSection().getContent().size(), 1U);
    const auto *Section = findCustomSection(Mod, "wasmedge.tables"sv);
    ASSERT_NE(Section, nullptr);
    CoredumpReader Tables(Section->getContent());
    EXPECT_EQ(Tables.readU32(), 1U);
    EXPECT_EQ(Tables.readU32(), 1U);
    Tables.expectType(Modules[0]->getTableInstances()[0]->getTableType());
    EXPECT_EQ(Tables.readU64(), 1U);
    EXPECT_EQ(Tables.readU32(), 1U);
    EXPECT_EQ(Tables.readRef(), (std::array<uint32_t, 3>{1, 0, 0}));
    EXPECT_FALSE(Tables.isFailed());
    EXPECT_TRUE(Tables.isEnd());
    Section = findCustomSection(Mod, "wasmedge.instances"sv);
    ASSERT_NE(Section, nullptr);
    CoredumpReader Instances(Section->getContent());
    EXPECT_EQ(Instances.readU32(), 1U);
    EXPECT_EQ(Instances.readU32(), 2U);
    for (unsigned I = 0; I < 2; ++I) {
      EXPECT_EQ(Instances.readU32(), 1U);
      EXPECT_EQ(Instances.readU32(), 0U);
      EXPECT_EQ(Instances.readU32(), 0U);
      EXPECT_EQ(Instances.readU32(), I == 0 ? 1U : 0U);
      if (I == 0) {
        EXPECT_EQ(Instances.readByte(), 1U);
      }
    }
    EXPECT_FALSE(Instances.isFailed());
    EXPECT_TRUE(Instances.isEnd());
  });

  // Externref table.
  {
    CoredumpState State;
    Runtime::Instance::ModuleInstance Host("host"sv);
    auto Table = std::make_unique<Runtime::Instance::TableInstance>(
        AST::TableType(ValType(TypeCode::ExternRef), AST::Limit(2)));
    int Value = 42;
    ASSERT_TRUE(Table->setRefAddr(0, RefVariant::makeExtern(&Value)));
    ASSERT_TRUE(Host.addHostTable("table"sv, std::move(Table)));
    const std::array<const Runtime::Instance::ModuleInstance *, 1> Modules{
        &Host};
    Coredump::Request Req;
    Req.Modules = Modules;
    AST::Module Mod;
    ASSERT_NO_FATAL_FAILURE(State.generate(Req, Mod));
    const auto *Section = findCustomSection(Mod, "wasmedge.tables"sv);
    ASSERT_NE(Section, nullptr);
    CoredumpReader Tables(Section->getContent());
    EXPECT_EQ(Tables.readU32(), 1U);
    EXPECT_EQ(Tables.readU32(), 1U);
    Tables.expectType(Host.getTableInstances()[0]->getTableType());
    EXPECT_EQ(Tables.readU64(), 2U);
    EXPECT_EQ(Tables.readU32(), 2U);
    EXPECT_EQ(Tables.readRef(), (std::array<uint32_t, 3>{2, 0, 0}));
    EXPECT_EQ(Tables.readRef(), (std::array<uint32_t, 3>{0, 0, 0}));
    EXPECT_FALSE(Tables.isFailed());
    EXPECT_TRUE(Tables.isEnd());
  }

  // Empty segments.
  {
    CoredumpState State;
    // (module
    //   (memory 1) (data "") (data (i32.const 0) "")
    //   (elem funcref) (elem declare funcref)
    //   (func (export "setup") (data.drop 0) (elem.drop 0)))
    std::array<WasmEdge::Byte, 68> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
        0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x05, 0x03, 0x01, 0x00, 0x01, 0x07,
        0x09, 0x01, 0x05, 0x73, 0x65, 0x74, 0x75, 0x70, 0x00, 0x00, 0x09, 0x07,
        0x02, 0x05, 0x70, 0x00, 0x07, 0x70, 0x00, 0x0c, 0x01, 0x02, 0x0a, 0x0a,
        0x01, 0x08, 0x00, 0xfc, 0x09, 0x00, 0xfc, 0x0d, 0x00, 0x0b, 0x0b, 0x08,
        0x02, 0x01, 0x00, 0x00, 0x41, 0x00, 0x0b, 0x00};
    ASSERT_TRUE(State.VM->loadWasm(Wasm));
    ASSERT_TRUE(State.VM->validate());
    ASSERT_TRUE(State.VM->instantiate());
    const std::array Modules{State.VM->getActiveModule()};
    for (const bool Setup : {false, true}) {
      if (Setup) {
        ASSERT_TRUE(State.VM->execute("setup"sv));
      }
      Coredump::Request Req;
      Req.Modules = Modules;
      AST::Module Mod;
      ASSERT_NO_FATAL_FAILURE(State.generate(Req, Mod));
      const auto *Section = findCustomSection(Mod, "wasmedge.instances"sv);
      ASSERT_NE(Section, nullptr);
      CoredumpReader Reader(Section->getContent());
      EXPECT_EQ(Reader.readU32(), 1U);
      EXPECT_EQ(Reader.readU32(), 1U);
      EXPECT_EQ(Reader.readU32(), 0U);
      for (unsigned I = 0; I < 2; ++I) {
        EXPECT_EQ(Reader.readU32(), 2U);
        EXPECT_EQ(Reader.readByte(), Setup);
        EXPECT_EQ(Reader.readByte(), 1U);
      }
      EXPECT_FALSE(Reader.isFailed());
      EXPECT_TRUE(Reader.isEnd());
    }
  }
}

TEST(CoredumpTest, Memory64) {
  // Test coredump data segments for 64-bit memory.
  //
  //   1.  Encode the segment offset with i64.const.
  //   2.  Restore the data at the original offset.

  // The segments of a 64-bit memory have i64.const offsets.
  CoredumpState State;
  // (module (memory i64 1) (data (i64.const 1024) "\fe\ca"))
  const std::array<WasmEdge::Byte, 24> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x05, 0x03, 0x01, 0x04,
      0x01, 0x0b, 0x09, 0x01, 0x00, 0x42, 0x80, 0x08, 0x0b, 0x02, 0xfe, 0xca};
  ASSERT_TRUE(State.VM->loadWasm(Wasm));
  ASSERT_TRUE(State.VM->validate());
  ASSERT_TRUE(State.VM->instantiate());
  const std::array Modules{State.VM->getActiveModule()};
  Coredump::Request Req;
  Req.Modules = Modules;
  AST::Module Mod;
  ASSERT_NO_FATAL_FAILURE(State.generate(Req, Mod));
  ASSERT_EQ(Mod.getDataSection().getContent().size(), 1U);
  const auto &Seg = Mod.getDataSection().getContent()[0];
  const auto &SegInstrs = Seg.getExpr().getInstrs();
  ASSERT_EQ(std::distance(SegInstrs.begin(), SegInstrs.end()), 2);
  EXPECT_EQ(SegInstrs.front().getOpCode(), OpCode::I64__const);
  EXPECT_EQ(SegInstrs.front().getNum().get<uint64_t>(), 1024U);

  // A restore puts the data back at its offset.
  auto *Target = const_cast<Runtime::Instance::ModuleInstance *>(Modules[0]);
  auto &Mem = *Target->getMemoryInstances()[0];
  ASSERT_TRUE(Mem.fillBytes(0xA5, 0, Mem.getSize()));
  const std::array Targets{Target};
  ASSERT_TRUE(Coredump::restore({Targets, State.Path}));
  const auto Bytes = Mem.getBytes(1024, 2);
  ASSERT_TRUE(Bytes);
  EXPECT_EQ((*Bytes)[0], 0xFE);
  EXPECT_EQ((*Bytes)[1], 0xCA);
}

TEST(CoredumpTest, References) {
  // Test the references of a coredump.
  //
  //   1.  Foreign function.
  //   2.  Funcref global.
  //   3.  Typed references.
  //   4.  Reference hierarchies.
  //   5.  Missing GC references.
  //   6.  Wasmgdb reference global.
  //   7.  Imported type owner.

  // Foreign function.
  {
    SpecTestModule Spectest;
    CoredumpState State;
    // (module
    //   (import "spectest" "print" (func $print)) (table 1 funcref)
    //   (elem declare func $print)
    //   (func (export "setup") (table.set (i32.const 0) (ref.func $print))))
    std::array<WasmEdge::Byte, 74> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01,
        0x60, 0x00, 0x00, 0x02, 0x12, 0x01, 0x08, 0x73, 0x70, 0x65, 0x63,
        0x74, 0x65, 0x73, 0x74, 0x05, 0x70, 0x72, 0x69, 0x6e, 0x74, 0x00,
        0x00, 0x03, 0x02, 0x01, 0x00, 0x04, 0x04, 0x01, 0x70, 0x00, 0x01,
        0x07, 0x09, 0x01, 0x05, 0x73, 0x65, 0x74, 0x75, 0x70, 0x00, 0x01,
        0x09, 0x05, 0x01, 0x03, 0x00, 0x01, 0x00, 0x0a, 0x0a, 0x01, 0x08,
        0x00, 0x41, 0x00, 0xd2, 0x00, 0x26, 0x00, 0x0b};
    State.Conf.addProposal(Proposal::Threads);
    State.Conf.addProposal(Proposal::Memory64);
    State.VM = std::make_unique<WasmEdge::VM::VM>(State.Conf);
    ASSERT_TRUE(State.VM->registerModule(Spectest));
    ASSERT_TRUE(State.VM->loadWasm(Wasm));
    ASSERT_TRUE(State.VM->validate());
    ASSERT_TRUE(State.VM->instantiate());
    ASSERT_TRUE(State.VM->execute("setup"sv));
    const auto *Active = State.VM->getActiveModule();
    const auto Functions = Spectest.getFunctionInstances();
    const auto *Print = Spectest.findFuncExports("print"sv);
    const auto It = std::find(Functions.begin(), Functions.end(), Print);
    ASSERT_NE(It, Functions.end());
    const auto PrintIdx = static_cast<uint32_t>(It - Functions.begin());
    Runtime::Instance::ModuleInstance Holder("holder"sv);
    auto Table = std::make_unique<Runtime::Instance::TableInstance>(
        AST::TableType(ValType(TypeCode::FuncRef), AST::Limit(1)));
    const auto Ref = Active->getTableInstances()[0]->getRefAddr(0);
    ASSERT_TRUE(Ref);
    ASSERT_TRUE(Table->setRefAddr(0, *Ref));
    ASSERT_TRUE(Holder.addHostTable("table"sv, std::move(Table)));
    for (unsigned Case = 0; Case < 3; ++Case) {
      SCOPED_TRACE(Case);
      std::vector<const Runtime::Instance::ModuleInstance *> Modules{Active};
      std::array<uint32_t, 3> Expected{1, 0, 0};
      if (Case == 1) {
        Modules.push_back(&Spectest);
        Expected = {1, 1, PrintIdx};
      } else if (Case == 2) {
        Modules = {&Holder};
        Expected = {2, 0, 0};
      }
      Coredump::Request Req;
      Req.Modules = Modules;
      AST::Module Mod;
      ASSERT_NO_FATAL_FAILURE(State.generate(Req, Mod));
      const auto *Section = findCustomSection(Mod, "wasmedge.tables"sv);
      ASSERT_NE(Section, nullptr);
      CoredumpReader Reader(Section->getContent());
      EXPECT_EQ(Reader.readU32(), 1U);
      EXPECT_EQ(Reader.readU32(), Case == 1 ? 3U : 1U);
      Reader.expectType(Active->getTableInstances()[0]->getTableType());
      EXPECT_EQ(Reader.readU64(), 1U);
      EXPECT_EQ(Reader.readU32(), 1U);
      EXPECT_EQ(Reader.readRef(), Expected);
      if (Case == 1) {
        for (unsigned I = 0; I < 2; ++I) {
          Reader.expectType(Spectest.getTableInstances()[I]->getTableType());
          EXPECT_EQ(Reader.readU64(), 10U);
          EXPECT_EQ(Reader.readU32(), 10U);
          for (unsigned J = 0; J < 10; ++J) {
            EXPECT_EQ(Reader.readRef(), (std::array<uint32_t, 3>{0, 0, 0}));
          }
        }
      }
      EXPECT_FALSE(Reader.isFailed());
      EXPECT_TRUE(Reader.isEnd());
    }
  }

  // Funcref global.
  {
    CoredumpState State;
    // (module
    //   (global (mut funcref) (ref.null func)) (global i32 (i32.const 7))
    //   (func $f0) (elem declare func $f0)
    //   (func (export "setup") (global.set 0 (ref.func $f0))))
    std::array<WasmEdge::Byte, 63> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01,
        0x60, 0x00, 0x00, 0x03, 0x03, 0x02, 0x00, 0x00, 0x06, 0x0b, 0x02,
        0x70, 0x01, 0xd0, 0x70, 0x0b, 0x7f, 0x00, 0x41, 0x07, 0x0b, 0x07,
        0x09, 0x01, 0x05, 0x73, 0x65, 0x74, 0x75, 0x70, 0x00, 0x01, 0x09,
        0x05, 0x01, 0x03, 0x00, 0x01, 0x00, 0x0a, 0x0b, 0x02, 0x02, 0x00,
        0x0b, 0x06, 0x00, 0xd2, 0x00, 0x24, 0x00, 0x0b};
    ASSERT_TRUE(State.VM->loadWasm(Wasm));
    ASSERT_TRUE(State.VM->validate());
    ASSERT_TRUE(State.VM->instantiate());
    const std::array Modules{State.VM->getActiveModule()};
    for (const bool Setup : {false, true}) {
      if (Setup) {
        ASSERT_TRUE(State.VM->execute("setup"sv));
      }
      Coredump::Request Req;
      Req.Modules = Modules;
      AST::Module Mod;
      ASSERT_NO_FATAL_FAILURE(State.generate(Req, Mod));
      ASSERT_EQ(Mod.getGlobalSection().getContent().size(), 2U);
      const auto &Init =
          Mod.getGlobalSection().getContent()[0].getExpr().getInstrs().front();
      EXPECT_EQ(Init.getOpCode(), OpCode::Ref__null);
      EXPECT_EQ(Init.getValType(), ValType(TypeCode::FuncRef));
      const auto *Section = findCustomSection(Mod, "wasmedge.globals"sv);
      ASSERT_NE(Section, nullptr);
      CoredumpReader Reader(Section->getContent());
      EXPECT_EQ(Reader.readU32(), 1U);
      EXPECT_EQ(Reader.readU32(), 1U);
      EXPECT_EQ(Reader.readU32(), 0U);
      Reader.expectType(Modules[0]->getGlobalInstances()[0]->getGlobalType());
      EXPECT_EQ(Reader.readRef(),
                (std::array<uint32_t, 3>{Setup ? 1U : 0U, 0, 0}));
      EXPECT_FALSE(Reader.isFailed());
      EXPECT_TRUE(Reader.isEnd());
    }
  }

  // Typed references.
  {
    CoredumpState State;
    // (module
    //   (type $s (struct (field i32))) (type $f (func))
    //   (func $f0 (type $f))
    //   (table 1 (ref null $s))
    //   (table 1 (ref $f) (ref.func $f0))
    //   (table 1 (ref func) (ref.func $f0))
    //   (global (mut (ref null $s)) (ref.null $s))
    //   (global (ref $f) (ref.func $f0))
    //   (global (mut funcref) (ref.null func)))
    std::array<WasmEdge::Byte, 73> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02,
        0x5f, 0x01, 0x7f, 0x00, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x01,
        0x04, 0x17, 0x03, 0x63, 0x00, 0x00, 0x01, 0x40, 0x00, 0x64, 0x01,
        0x00, 0x01, 0xd2, 0x00, 0x0b, 0x40, 0x00, 0x64, 0x70, 0x00, 0x01,
        0xd2, 0x00, 0x0b, 0x06, 0x12, 0x03, 0x63, 0x00, 0x01, 0xd0, 0x00,
        0x0b, 0x64, 0x01, 0x00, 0xd2, 0x00, 0x0b, 0x70, 0x01, 0xd0, 0x70,
        0x0b, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b};
    // (module (type $f (func)) (table 1 (ref null $f)))
    std::array<WasmEdge::Byte, 21> B{0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00,
                                     0x00, 0x01, 0x04, 0x01, 0x60, 0x00, 0x00,
                                     0x04, 0x05, 0x01, 0x63, 0x00, 0x00, 0x01};
    ASSERT_TRUE(State.VM->registerModule("typed-b"sv, B));
    ASSERT_TRUE(State.VM->loadWasm(Wasm));
    ASSERT_TRUE(State.VM->validate());
    ASSERT_TRUE(State.VM->instantiate());
    const auto *Active = State.VM->getActiveModule();
    const auto *Other = State.VM->getStoreManager().findModule("typed-b"sv);
    ASSERT_NE(Other, nullptr);
    for (const bool Multiple : {false, true}) {
      SCOPED_TRACE(Multiple);
      std::vector<const Runtime::Instance::ModuleInstance *> Modules{Active};
      if (Multiple) {
        Modules.push_back(Other);
      }
      Coredump::Request Req;
      Req.Modules = Modules;
      AST::Module Mod;
      ASSERT_NO_FATAL_FAILURE(State.generate(Req, Mod));
      const auto &Tables = Mod.getTableSection().getContent();
      ASSERT_EQ(Tables.size(), Multiple ? 4U : 3U);
      const auto *Section = findCustomSection(Mod, "wasmedge.tables"sv);
      ASSERT_NE(Section, nullptr);
      CoredumpReader TableReader(Section->getContent());
      EXPECT_EQ(TableReader.readU32(), 1U);
      EXPECT_EQ(TableReader.readU32(), Tables.size());
      for (size_t I = 0; I < Tables.size(); ++I) {
        EXPECT_EQ(Tables[I].getTableType().getRefType(),
                  ValType(I == 0 ? TypeCode::AnyRef : TypeCode::FuncRef));
        const auto *Table = I < 3 ? Active->getTableInstances()[I]
                                  : Other->getTableInstances()[0];
        TableReader.expectType(Table->getTableType());
        EXPECT_EQ(TableReader.readU64(), 1U);
        EXPECT_EQ(TableReader.readU32(), 1U);
        EXPECT_EQ(TableReader.readRef(),
                  (std::array<uint32_t, 3>{I == 1 || I == 2 ? 1U : 0U, 0, 0}));
      }
      EXPECT_FALSE(TableReader.isFailed());
      EXPECT_TRUE(TableReader.isEnd());
      const auto &Globals = Mod.getGlobalSection().getContent();
      ASSERT_EQ(Globals.size(), 3U);
      Section = findCustomSection(Mod, "wasmedge.globals"sv);
      ASSERT_NE(Section, nullptr);
      CoredumpReader GlobalReader(Section->getContent());
      EXPECT_EQ(GlobalReader.readU32(), 1U);
      EXPECT_EQ(GlobalReader.readU32(), 3U);
      for (uint32_t I = 0; I < 3; ++I) {
        const ValType Top(I == 0 ? TypeCode::AnyRef : TypeCode::FuncRef);
        EXPECT_EQ(Globals[I].getGlobalType().getValType(), Top);
        EXPECT_EQ(Globals[I].getGlobalType().getValMut(), ValMut::Const);
        const auto &Instrs = Globals[I].getExpr().getInstrs();
        const auto &Init = Instrs.front();
        EXPECT_EQ(Init.getOpCode(), OpCode::Ref__null);
        EXPECT_EQ(Init.getValType(), Top);
        EXPECT_EQ(GlobalReader.readU32(), I);
        GlobalReader.expectType(
            Active->getGlobalInstances()[I]->getGlobalType());
        EXPECT_EQ(GlobalReader.readRef(),
                  (std::array<uint32_t, 3>{I == 1 ? 1U : 0U, 0, 0}));
      }
      EXPECT_FALSE(GlobalReader.isFailed());
      EXPECT_TRUE(GlobalReader.isEnd());
      Section = findCustomSection(Mod, "wasmedge.instances"sv);
      ASSERT_NE(Section, nullptr);
      CoredumpReader Instances(Section->getContent());
      EXPECT_EQ(Instances.readU32(), 1U);
      EXPECT_EQ(Instances.readU32(), Modules.size());
      EXPECT_EQ(Instances.readU32(), 3U);
      for (uint32_t I = 0; I < 3; ++I) {
        EXPECT_EQ(Instances.readU32(), I);
      }
      EXPECT_EQ(Instances.readU32(), 0U);
      EXPECT_EQ(Instances.readU32(), 0U);
      if (Multiple) {
        EXPECT_EQ(Instances.readU32(), 1U);
        EXPECT_EQ(Instances.readU32(), 3U);
        EXPECT_EQ(Instances.readU32(), 0U);
        EXPECT_EQ(Instances.readU32(), 0U);
      }
      EXPECT_FALSE(Instances.isFailed());
      EXPECT_TRUE(Instances.isEnd());
    }
  }

  // Reference hierarchies.
  {
    CoredumpState State;
    State.Conf.addProposal(Proposal::ExceptionHandling);
    State.VM = std::make_unique<WasmEdge::VM::VM>(State.Conf);
    const std::array Types{
        ValType(TypeCode::NullFuncRef), ValType(TypeCode::NullExternRef),
        ValType(TypeCode::EqRef),       ValType(TypeCode::I31Ref),
        ValType(TypeCode::StructRef),   ValType(TypeCode::ArrayRef),
        ValType(TypeCode::NullRef),     ValType(TypeCode::ExnRef),
        ValType(TypeCode::NullExnRef),  ValType(TypeCode::RefNull, 0U)};
    const std::array Tops{TypeCode::FuncRef, TypeCode::ExternRef,
                          TypeCode::AnyRef,  TypeCode::AnyRef,
                          TypeCode::AnyRef,  TypeCode::AnyRef,
                          TypeCode::AnyRef,  TypeCode::ExnRef,
                          TypeCode::ExnRef,  TypeCode::AnyRef};
    struct TypedModule : Runtime::Instance::ModuleInstance {
      using ModuleInstance::addDefinedType;
      using ModuleInstance::ModuleInstance;
    } Host("hierarchies"sv);
    AST::SubType Struct;
    Struct.getCompositeType().setStructType({});
    ASSERT_TRUE(Host.addDefinedType(Struct));
    for (size_t I = 0; I < Types.size(); ++I) {
      ASSERT_TRUE(Host.addHostTable(
          std::to_string(I),
          std::make_unique<Runtime::Instance::TableInstance>(
              &Host, AST::TableType(Types[I], AST::Limit(130)), RefVariant())));
      ASSERT_TRUE(Host.addHostGlobal(
          std::to_string(I),
          std::make_unique<Runtime::Instance::GlobalInstance>(
              &Host, AST::GlobalType(Types[I], ValMut::Var), RefVariant())));
    }
    const std::array<const Runtime::Instance::ModuleInstance *, 1> Modules{
        &Host};
    Coredump::Request Req;
    Req.Modules = Modules;
    AST::Module Mod;
    ASSERT_NO_FATAL_FAILURE(State.generate(Req, Mod));
    ASSERT_EQ(Mod.getTableSection().getContent().size(), Types.size());
    ASSERT_EQ(Mod.getGlobalSection().getContent().size(), Types.size());
    const auto *Section = findCustomSection(Mod, "wasmedge.tables"sv);
    ASSERT_NE(Section, nullptr);
    CoredumpReader Tables(Section->getContent());
    EXPECT_EQ(Tables.readU32(), 1U);
    EXPECT_EQ(Tables.readU32(), Types.size());
    Section = findCustomSection(Mod, "wasmedge.globals"sv);
    ASSERT_NE(Section, nullptr);
    CoredumpReader Globals(Section->getContent());
    EXPECT_EQ(Globals.readU32(), 1U);
    EXPECT_EQ(Globals.readU32(), Types.size());
    for (size_t I = 0; I < Types.size(); ++I) {
      SCOPED_TRACE(I);
      EXPECT_EQ(
          Mod.getTableSection().getContent()[I].getTableType().getRefType(),
          ValType(Tops[I]));
      EXPECT_EQ(
          Mod.getGlobalSection().getContent()[I].getGlobalType().getValType(),
          ValType(Tops[I]));
      Tables.expectType(Host.getTableInstances()[I]->getTableType());
      EXPECT_EQ(Tables.readU64(), 130U);
      EXPECT_EQ(Tables.readU32(), 130U);
      for (unsigned J = 0; J < 130; ++J) {
        EXPECT_EQ(Tables.readRef(), (std::array<uint32_t, 3>{0, 0, 0}));
      }
      EXPECT_EQ(Globals.readU32(), I);
      Globals.expectType(Host.getGlobalInstances()[I]->getGlobalType());
      EXPECT_EQ(Globals.readRef(), (std::array<uint32_t, 3>{0, 0, 0}));
    }
    EXPECT_FALSE(Tables.isFailed());
    EXPECT_TRUE(Tables.isEnd());
    EXPECT_FALSE(Globals.isFailed());
    EXPECT_TRUE(Globals.isEnd());
  }

  // Missing GC references.
  {
    CoredumpState State;
    // (module
    //   (type $s (struct (field i32)))
    //   (table 1 (ref null $s))
    //   (global (mut (ref null $s)) (ref.null $s))
    //   (func (export "setup")
    //     (global.set 0 (struct.new $s (i32.const 7)))
    //     (table.set (i32.const 0) (global.get 0))))
    std::array<WasmEdge::Byte, 68> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x5f,
        0x01, 0x7f, 0x00, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x01, 0x04, 0x05,
        0x01, 0x63, 0x00, 0x00, 0x01, 0x06, 0x07, 0x01, 0x63, 0x00, 0x01, 0xd0,
        0x00, 0x0b, 0x07, 0x09, 0x01, 0x05, 0x73, 0x65, 0x74, 0x75, 0x70, 0x00,
        0x00, 0x0a, 0x11, 0x01, 0x0f, 0x00, 0x41, 0x07, 0xfb, 0x00, 0x00, 0x24,
        0x00, 0x41, 0x00, 0x23, 0x00, 0x26, 0x00, 0x0b};
    ASSERT_TRUE(State.VM->loadWasm(Wasm));
    ASSERT_TRUE(State.VM->validate());
    ASSERT_TRUE(State.VM->instantiate());
    ASSERT_TRUE(State.VM->execute("setup"sv));
    const auto *Active = State.VM->getActiveModule();
    const std::array Modules{Active};
    Coredump::Request Req;
    Req.Modules = Modules;
    AST::Module Mod;
    ASSERT_NO_FATAL_FAILURE(State.generate(Req, Mod));
    const auto *Section = findCustomSection(Mod, "wasmedge.tables"sv);
    ASSERT_NE(Section, nullptr);
    CoredumpReader Tables(Section->getContent());
    EXPECT_EQ(Tables.readU32(), 1U);
    EXPECT_EQ(Tables.readU32(), 1U);
    Tables.expectType(Active->getTableInstances()[0]->getTableType());
    EXPECT_EQ(Tables.readU64(), 1U);
    EXPECT_EQ(Tables.readU32(), 1U);
    EXPECT_EQ(Tables.readRef(), (std::array<uint32_t, 3>{2, 0, 0}));
    EXPECT_FALSE(Tables.isFailed());
    EXPECT_TRUE(Tables.isEnd());
    Section = findCustomSection(Mod, "wasmedge.globals"sv);
    ASSERT_NE(Section, nullptr);
    CoredumpReader Globals(Section->getContent());
    EXPECT_EQ(Globals.readU32(), 1U);
    EXPECT_EQ(Globals.readU32(), 1U);
    EXPECT_EQ(Globals.readU32(), 0U);
    Globals.expectType(Active->getGlobalInstances()[0]->getGlobalType());
    EXPECT_EQ(Globals.readRef(), (std::array<uint32_t, 3>{2, 0, 0}));
    EXPECT_FALSE(Globals.isFailed());
    EXPECT_TRUE(Globals.isEnd());
  }

  // Wasmgdb reference global.
  {
    CoredumpState State;
    Runtime::Instance::ModuleInstance Host("host"sv);
    ASSERT_TRUE(Host.addHostGlobal(
        "ref"sv,
        std::make_unique<Runtime::Instance::GlobalInstance>(
            AST::GlobalType(TypeCode::StructRef, ValMut::Var), RefVariant())));
    const std::array<const Runtime::Instance::ModuleInstance *, 1> Modules{
        &Host};
    Coredump::Request Req;
    Req.Modules = Modules;
    for (const bool ForWasmgdb : {false, true}) {
      Req.ForWasmgdb = ForWasmgdb;
      AST::Module Mod;
      ASSERT_NO_FATAL_FAILURE(State.generate(Req, Mod));
      ASSERT_EQ(Mod.getGlobalSection().getContent().size(), 1U);
      const auto &Global = Mod.getGlobalSection().getContent()[0];
      const ValType Expected(ForWasmgdb ? TypeCode::StructRef
                                        : TypeCode::AnyRef);
      EXPECT_EQ(Global.getGlobalType().getValType(), Expected);
      const auto &Instrs = Global.getExpr().getInstrs();
      EXPECT_EQ(Instrs.front().getOpCode(), OpCode::Ref__null);
      EXPECT_EQ(Instrs.front().getValType(), Expected);
      EXPECT_EQ(Mod.getCustomSections().size(), ForWasmgdb ? 4U : 7U);
    }
  }

  // Imported type owner.
  {
    CoredumpState State;
    State.Conf.addProposal(Proposal::GC);
    State.Conf.addProposal(Proposal::FunctionReferences);
    State.VM = std::make_unique<WasmEdge::VM::VM>(State.Conf);
    ASSERT_TRUE(State.VM->registerModule("owner", CoredumpTypeOwnerWasm));
    ASSERT_TRUE(State.VM->loadWasm(CoredumpTypeImporterWasm));
    ASSERT_TRUE(State.VM->validate());
    ASSERT_TRUE(State.VM->instantiate());
    ASSERT_TRUE(State.VM->snapshot(State.Path));
    const auto Dump = State.VM->getLoader().parseModule(State.Path);
    ASSERT_TRUE(Dump);
    const auto &Tables = (*Dump)->getTableSection().getContent();
    ASSERT_EQ(Tables.size(), 1U);
    EXPECT_EQ(Tables[0].getTableType().getRefType(),
              ValType(TypeCode::FuncRef));
    const auto &Globals = (*Dump)->getGlobalSection().getContent();
    ASSERT_EQ(Globals.size(), 1U);
    EXPECT_EQ(Globals[0].getGlobalType().getValType(),
              ValType(TypeCode::FuncRef));
  }
}

TEST(CoredumpTest, ReadBack) {
  CoredumpState State;
  ASSERT_TRUE(State.VM->loadWasm(CoredumpReadBackWasm));
  ASSERT_TRUE(State.VM->validate());
  ASSERT_TRUE(State.VM->instantiate());
  const auto *Active = State.VM->getActiveModule();
  const std::array Modules{Active};
  for (const bool Setup : {false, true}) {
    SCOPED_TRACE(Setup);
    if (Setup) {
      ASSERT_TRUE(State.VM->execute("setup"sv));
    }
    Coredump::Request Req;
    Req.Modules = Modules;
    AST::Module Mod;
    ASSERT_NO_FATAL_FAILURE(State.generate(Req, Mod));
    const auto *Section = findCustomSection(Mod, "coreinstances"sv);
    ASSERT_NE(Section, nullptr);
    CoredumpReader Core(Section->getContent());
    ASSERT_EQ(Core.readU32(), 1U);
    EXPECT_EQ(Core.readByte(), 0U);
    EXPECT_EQ(Core.readU32(), 0U);
    ASSERT_EQ(Core.readU32(), 1U);
    const auto MemoryIdx = Core.readU32();
    ASSERT_LT(MemoryIdx, Mod.getMemorySection().getContent().size());
    ASSERT_EQ(Core.readU32(), 2U);
    const auto RefGlobalIdx = Core.readU32();
    const auto NumGlobalIdx = Core.readU32();
    EXPECT_FALSE(Core.isFailed());
    EXPECT_TRUE(Core.isEnd());
    const auto *Memory = Active->getMemoryInstances()[0];
    EXPECT_EQ(
        Mod.getMemorySection().getContent()[MemoryIdx].getLimit().getMin(),
        Memory->getPageSize());
    std::vector<Byte> Bytes(Memory->getSize(), 0);
    for (const auto &Seg : Mod.getDataSection().getContent()) {
      EXPECT_EQ(Seg.getIdx(), MemoryIdx);
      const auto Offset =
          Seg.getExpr().getInstrs().front().getNum().get<uint32_t>();
      ASSERT_LE(Offset + Seg.getData().size(), Bytes.size());
      std::copy(Seg.getData().begin(), Seg.getData().end(),
                Bytes.begin() + Offset);
    }
    const auto LiveBytes = Memory->getBytes(0, Memory->getSize());
    ASSERT_TRUE(LiveBytes);
    EXPECT_EQ(Bytes, (std::vector<Byte>(LiveBytes->begin(), LiveBytes->end())));
    EXPECT_EQ(Bytes[1024], Setup ? 0xFE : 0);
    EXPECT_EQ(Bytes[1025], Setup ? 0xCA : 0);
    const auto &Globals = Mod.getGlobalSection().getContent();
    ASSERT_LT(NumGlobalIdx, Globals.size());
    const auto &NumInstrs = Globals[NumGlobalIdx].getExpr().getInstrs();
    EXPECT_EQ(NumInstrs.front().getNum().get<int32_t>(),
              Active->getGlobalInstances()[1]->getValue().get<int32_t>());
    Section = findCustomSection(Mod, "wasmedge.globals"sv);
    ASSERT_NE(Section, nullptr);
    CoredumpReader GlobalReader(Section->getContent());
    EXPECT_EQ(GlobalReader.readU32(), 1U);
    ASSERT_EQ(GlobalReader.readU32(), 1U);
    EXPECT_EQ(GlobalReader.readU32(), RefGlobalIdx);
    GlobalReader.expectType(Active->getGlobalInstances()[0]->getGlobalType());
    const auto *GlobalFunc = GlobalReader.readFunction(Modules);
    EXPECT_EQ(GlobalFunc, Active->getGlobalInstances()[0]
                              ->getValue()
                              .get<RefVariant>()
                              .getFuncInst());
    EXPECT_EQ(GlobalFunc, Setup ? Active->getFunctionInstances()[0] : nullptr);
    EXPECT_FALSE(GlobalReader.isFailed());
    EXPECT_TRUE(GlobalReader.isEnd());

    Section = findCustomSection(Mod, "wasmedge.tables"sv);
    ASSERT_NE(Section, nullptr);
    CoredumpReader Tables(Section->getContent());
    EXPECT_EQ(Tables.readU32(), 1U);
    ASSERT_EQ(Tables.readU32(), 1U);
    const auto *Table = Active->getTableInstances()[0];
    Tables.expectType(Table->getTableType());
    const auto Size = Tables.readU64();
    ASSERT_EQ(Size, Table->getSize());
    EXPECT_EQ(Size, Setup ? 4U : 2U);
    ASSERT_EQ(Mod.getTableSection().getContent().size(), 1U);
    EXPECT_EQ(Mod.getTableSection()
                  .getContent()[0]
                  .getTableType()
                  .getLimit()
                  .getMin(),
              Size);
    ASSERT_EQ(Tables.readU32(), Size);
    const auto Refs = Table->getRefs(0, Size);
    ASSERT_TRUE(Refs);
    for (const auto &Ref : *Refs) {
      EXPECT_EQ(Tables.readFunction(Modules), Ref.getFuncInst());
    }
    if (!Setup) {
      EXPECT_TRUE((*Refs)[1].isNull());
    }
    EXPECT_FALSE(Tables.isFailed());
    EXPECT_TRUE(Tables.isEnd());

    Section = findCustomSection(Mod, "wasmedge.instances"sv);
    ASSERT_NE(Section, nullptr);
    CoredumpReader Instances(Section->getContent());
    EXPECT_EQ(Instances.readU32(), 1U);
    ASSERT_EQ(Instances.readU32(), Modules.size());
    const std::array DumpTables{Table};
    ASSERT_EQ(Instances.readU32(), Active->getTableInstances().size());
    const auto TableIdx = Instances.readU32();
    ASSERT_LT(TableIdx, DumpTables.size());
    EXPECT_EQ(DumpTables[TableIdx], Active->getTableInstances()[0]);
    const auto Data = Active->getOwnedDataInstances();
    ASSERT_EQ(Instances.readU32(), Data.size());
    for (size_t I = 0; I < Data.size(); ++I) {
      const auto Flag = Instances.readByte();
      EXPECT_EQ(Flag, Data[I]->isDropped());
      EXPECT_EQ(Flag, Setup && I == 1);
    }
    const auto Elems = Active->getElemInstances();
    ASSERT_EQ(Instances.readU32(), Elems.size());
    for (size_t I = 0; I < Elems.size(); ++I) {
      const auto Flag = Instances.readByte();
      EXPECT_EQ(Flag, Elems[I]->isDropped());
      EXPECT_EQ(Flag, I == 0 || (Setup && I == 2));
    }
    EXPECT_FALSE(Instances.isFailed());
    EXPECT_TRUE(Instances.isEnd());
  }
}

GC::Controller &getController() {
  return *(*Runtime::RefHeap::tryGetGlobal())->getController();
}

TEST(CoredumpTest, Restore) {
  // Test restoring a coredump.
  //
  //   1.  Preflight.
  //   2.  Round trip.
  //   3.  Rejections.
  //   4.  Dropped segments.
  //   5.  Memory grow and limits.
  //   6.  Table grow and limits.
  //   7.  Shared instances.
  //   8.  Extern references.
  //   9.  Imported type context.
  //   10. Numeric globals.

  // Preflight.
  {
    CoredumpState State;
    ASSERT_TRUE(State.VM->loadWasm(CoredumpReadBackWasm));
    ASSERT_TRUE(State.VM->validate());
    ASSERT_TRUE(State.VM->instantiate());
    ASSERT_TRUE(State.VM->execute("setup"sv));
    auto *Active = const_cast<Runtime::Instance::ModuleInstance *>(
        State.VM->getActiveModule());
    const std::array Modules{Active};
    Coredump::Request Req;
    const std::array<const Runtime::Instance::ModuleInstance *, 1> Sources{
        Active};
    Req.Modules = Sources;
    AST::Module Dump;
    ASSERT_NO_FATAL_FAILURE(State.generate(Req, Dump));
    const auto Plan =
        Coredump::Detail::preflight({Modules, State.Path}, getController());
    ASSERT_TRUE(Plan);
    ASSERT_EQ(Plan->Memories.size(), 1U);
    EXPECT_EQ(Plan->Memories[0].Instance, Active->getMemoryInstances()[0]);
    EXPECT_EQ(Plan->Memories[0].Pages, 1U);
    ASSERT_EQ(Plan->Memories[0].Segments.size(), 1U);
    EXPECT_EQ(Plan->Memories[0].Segments[0].first, 1024U);
    ASSERT_EQ(Plan->Tables.size(), 1U);
    EXPECT_EQ(Plan->Tables[0].Refs.size(), 4U);
    EXPECT_EQ(Plan->Globals.size(), 2U);
    EXPECT_TRUE(Plan->DataDrops.empty());
    EXPECT_TRUE(Plan->ElemDrops.empty());
    const auto WrongCount =
        Coredump::Detail::preflight({{}, State.Path}, getController());
    ASSERT_FALSE(WrongCount);
    EXPECT_EQ(WrongCount.error(), ErrCode::Value::CoredumpMismatch);
    Req.ForWasmgdb = true;
    ASSERT_NO_FATAL_FAILURE(State.generate(Req, Dump));
    const auto Wasmgdb =
        Coredump::Detail::preflight({Modules, State.Path}, getController());
    ASSERT_FALSE(Wasmgdb);
    EXPECT_EQ(Wasmgdb.error(), ErrCode::Value::CoredumpMalformed);
  }

  // Round trip.
  {
    CoredumpState State;
    ASSERT_TRUE(State.VM->loadWasm(CoredumpReadBackWasm));
    ASSERT_TRUE(State.VM->validate());
    ASSERT_TRUE(State.VM->instantiate());
    ASSERT_TRUE(State.VM->execute("setup"sv));
    auto *Active = const_cast<Runtime::Instance::ModuleInstance *>(
        State.VM->getActiveModule());
    const std::array Modules{Active};
    const std::array<const Runtime::Instance::ModuleInstance *, 1> Sources{
        Active};
    Coredump::Request Req;
    Req.Modules = Sources;
    AST::Module Dump;
    ASSERT_NO_FATAL_FAILURE(State.generate(Req, Dump));
    const auto Saved = Loader::Loader::loadFile(State.Path);
    ASSERT_TRUE(Saved);
    const auto SavedPath = State.Path;
    auto &Mem = *Active->getMemoryInstances()[0];
    auto &Table = *Active->getTableInstances()[0];
    for (const bool Grow : {true, false}) {
      if (Grow) {
        ASSERT_TRUE(Mem.growPage(2));
        ASSERT_TRUE(Table.growTable(2));
      } else {
        ASSERT_TRUE(Mem.shrinkPage(1));
        ASSERT_TRUE(Table.shrinkTable(3));
      }
      ASSERT_TRUE(Mem.fillBytes(0xA5, 0, Mem.getSize()));
      ASSERT_TRUE(Table.fillRefs(RefVariant(), 0, Table.getSize()));
      Active->getGlobalInstances()[0]->setValue(RefVariant());
      Active->getGlobalInstances()[1]->setValue(uint32_t(99));
      ASSERT_TRUE(Coredump::restore({Modules, SavedPath}));
      ASSERT_NO_FATAL_FAILURE(State.generate(Req, Dump));
      const auto Restored = Loader::Loader::loadFile(State.Path);
      ASSERT_TRUE(Restored);
      EXPECT_EQ(*Saved, *Restored);
    }
    ASSERT_TRUE(Mem.growPage(2));
    const auto Bytes = Mem.getBytes(Mem.kPageSize, 2 * Mem.kPageSize);
    ASSERT_TRUE(Bytes);
    EXPECT_TRUE(std::all_of(Bytes->begin(), Bytes->end(),
                            [](Byte B) { return B == 0; }));
  }

  // Rejections.
  {
    CoredumpState State;
    ASSERT_TRUE(State.VM->loadWasm(CoredumpReadBackWasm));
    ASSERT_TRUE(State.VM->validate());
    ASSERT_TRUE(State.VM->instantiate());
    ASSERT_TRUE(State.VM->execute("setup"sv));
    auto *Active = const_cast<Runtime::Instance::ModuleInstance *>(
        State.VM->getActiveModule());
    const std::array Modules{Active};
    const std::array<const Runtime::Instance::ModuleInstance *, 1> Sources{
        Active};
    Coredump::Request Req;
    Req.Modules = Sources;
    AST::Module Original;
    ASSERT_NO_FATAL_FAILURE(State.generate(Req, Original));
    auto &Memory = *Active->getMemoryInstances()[0];
    ASSERT_TRUE(Memory.fillBytes(0xA5, 0, Memory.getSize()));
    Active->getGlobalInstances()[1]->setValue(uint32_t(99));
    AST::Module Before;
    ASSERT_NO_FATAL_FAILURE(State.generate(Req, Before));
    const auto BeforeBytes = Loader::Loader::loadFile(State.Path);
    ASSERT_TRUE(BeforeBytes);
    using Edit = std::function<void(AST::Module &)>;
    const auto Custom = [](AST::Module &Dump,
                           std::string_view Name) -> std::vector<Byte> & {
      for (auto &Section : Dump.getCustomSections()) {
        if (Section.getName() == Name)
          return Section.getContent();
      }
      std::abort();
    };
    const std::vector<std::pair<ErrCode::Value, Edit>> Cases{
        {ErrCode::Value::CoredumpMalformed,
         [&](auto &D) { Custom(D, "wasmedge.tables")[0] = 2; }},
        {ErrCode::Value::CoredumpMalformed,
         [&](auto &D) { Custom(D, "wasmedge.instances")[0] = 2; }},
        {ErrCode::Value::CoredumpMalformed,
         [&](auto &D) { Custom(D, "wasmedge.globals")[0] = 2; }},
        {ErrCode::Value::CoredumpMalformed,
         [](auto &D) { D.getCustomSections().pop_back(); }},
        {ErrCode::Value::CoredumpMalformed,
         [](auto &D) {
           D.getCustomSections().push_back(D.getCustomSections().back());
         }},
        {ErrCode::Value::CoredumpMalformed,
         [&](auto &D) { Custom(D, "wasmedge.tables").pop_back(); }},
        {ErrCode::Value::CoredumpMalformed,
         [&](auto &D) { Custom(D, "wasmedge.instances").push_back(0); }},
        {ErrCode::Value::CoredumpMalformed,
         [&](auto &D) { Custom(D, "coreinstances")[4] = 9; }},
        {ErrCode::Value::CoredumpMalformed,
         [&](auto &D) { Custom(D, "wasmedge.globals").back() = 99; }},
        {ErrCode::Value::CoredumpMalformed,
         [](auto &D) {
           auto &Instrs =
               D.getDataSection().getContent()[0].getExpr().getInstrs();
           Instrs.clear();
           Instrs.appendNum(OpCode::I32__const, uint32_t(65536));
           Instrs.append(OpCode::End);
         }},
        {ErrCode::Value::CoredumpMalformed,
         [](auto &D) {
           auto Seg = D.getDataSection().getContent()[0];
           D.getDataSection().getContent().push_back(Seg);
         }},
        {ErrCode::Value::CoredumpMismatch,
         [](auto &D) {
           D.getGlobalSection().getContent()[1].getGlobalType().setValType(
               TypeCode::I64);
         }},
        {ErrCode::Value::CoredumpMismatch,
         [&](auto &D) { Custom(D, "wasmedge.tables")[2] = 0x6F; }},
        {ErrCode::Value::CoredumpMismatch,
         [](auto &D) {
           D.getMemorySection().getContent()[0].getLimit().setMin(65537);
         }},
        {ErrCode::Value::CoredumpUnsupported,
         [&](auto &D) {
           auto &B = Custom(D, "wasmedge.globals");
           B.resize(6);
           B[5] = Coredump::kRefMissing;
         }},
        {ErrCode::Value::CoredumpUnsupported, [](auto &D) {
           D.getMemorySection().getContent()[0] =
               AST::MemoryType(AST::Limit(1, 3, false, true));
         }}};
    unsigned Case = 0;
    for (const auto &[Expected, Mutate] : Cases) {
      SCOPED_TRACE(Case++);
      auto Dump = Original;
      Mutate(Dump);
      const auto Bytes = Loader::Serializer().serializeModule(Dump);
      ASSERT_TRUE(Bytes);
      const auto InputPath = State.Dir / "invalid.core";
      {
        std::ofstream Output(InputPath, std::ios::binary);
        Output.write(reinterpret_cast<const char *>(Bytes->data()),
                     static_cast<std::streamsize>(Bytes->size()));
        ASSERT_TRUE(Output.good());
      }
      const auto Result = Coredump::restore({Modules, InputPath});
      ASSERT_FALSE(Result);
      EXPECT_EQ(Result.error(), Expected);
      AST::Module After;
      ASSERT_NO_FATAL_FAILURE(State.generate(Req, After));
      const auto AfterBytes = Loader::Loader::loadFile(State.Path);
      ASSERT_TRUE(AfterBytes);
      EXPECT_EQ(*BeforeBytes, *AfterBytes);
    }
  }

  // Dropped segments.
  {
    CoredumpState State;
    ASSERT_TRUE(State.VM->loadWasm(CoredumpReadBackWasm));
    ASSERT_TRUE(State.VM->validate());
    ASSERT_TRUE(State.VM->instantiate());
    auto *Active = const_cast<Runtime::Instance::ModuleInstance *>(
        State.VM->getActiveModule());
    const std::array Modules{Active};
    const std::array<const Runtime::Instance::ModuleInstance *, 1> Sources{
        Active};
    Coredump::Request Req;
    Req.Modules = Sources;
    AST::Module Dump;
    ASSERT_NO_FATAL_FAILURE(State.generate(Req, Dump));
    const auto BeforeDrop = State.Path;
    ASSERT_TRUE(State.VM->execute("setup"sv));
    ASSERT_NO_FATAL_FAILURE(State.generate(Req, Dump));
    const auto DroppedPath = State.Path;
    const auto Saved = Loader::Loader::loadFile(State.Path);
    ASSERT_TRUE(Saved);
    const auto Result = Coredump::restore({Modules, BeforeDrop});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), ErrCode::Value::CoredumpUnsupported);
    ASSERT_NO_FATAL_FAILURE(State.generate(Req, Dump));
    const auto After = Loader::Loader::loadFile(State.Path);
    ASSERT_TRUE(After);
    EXPECT_EQ(*Saved, *After);
    WasmEdge::VM::VM Fresh(State.Conf);
    ASSERT_TRUE(Fresh.loadWasm(CoredumpReadBackWasm));
    ASSERT_TRUE(Fresh.validate());
    ASSERT_TRUE(Fresh.instantiate());
    auto *Target = const_cast<Runtime::Instance::ModuleInstance *>(
        Fresh.getActiveModule());
    const std::array Targets{Target};
    ASSERT_FALSE(Target->getOwnedDataInstances()[1]->isDropped());
    ASSERT_FALSE(Target->getElemInstances()[2]->isDropped());
    ASSERT_TRUE(Coredump::restore({Targets, DroppedPath}));
    EXPECT_TRUE(Target->getOwnedDataInstances()[1]->isDropped());
    EXPECT_TRUE(Target->getElemInstances()[2]->isDropped());
    EXPECT_FALSE(Target->getOwnedDataInstances()[0]->isDropped());
    EXPECT_FALSE(Target->getElemInstances()[1]->isDropped());
  }

  // Memory grow and limits.
  {
    CoredumpState State;
    Runtime::Instance::ModuleInstance Source("source");
    Runtime::Instance::ModuleInstance Target("different-name");
    ASSERT_TRUE(Source.addHostMemory(
        "m", std::make_unique<Runtime::Instance::MemoryInstance>(
                 AST::MemoryType(3, 3))));
    ASSERT_TRUE(Target.addHostMemory(
        "m", std::make_unique<Runtime::Instance::MemoryInstance>(
                 AST::MemoryType(1, 3))));
    auto &Memory = *Source.getMemoryInstances()[0];
    ASSERT_TRUE(Memory.fillBytes(0xA5, Memory.kPageSize * 2, Memory.kPageSize));
    Coredump::Request Req;
    const std::array<const Runtime::Instance::ModuleInstance *, 1> Sources{
        &Source};
    Req.Modules = Sources;
    AST::Module Dump;
    ASSERT_NO_FATAL_FAILURE(State.generate(Req, Dump));
    const std::array Targets{&Target};
    ASSERT_TRUE(Coredump::restore({Targets, State.Path}));
    EXPECT_EQ(Target.getMemoryInstances()[0]->getPageSize(), 3U);
    const auto Bytes = Target.getMemoryInstances()[0]->getBytes(
        Memory.kPageSize * 2, Memory.kPageSize);
    ASSERT_TRUE(Bytes);
    EXPECT_TRUE(std::all_of(Bytes->begin(), Bytes->end(),
                            [](Byte B) { return B == 0xA5; }));
    for (const bool ConfigLimit : {false, true}) {
      Runtime::Instance::ModuleInstance Limited("limited");
      ASSERT_TRUE(Limited.addHostMemory(
          "m",
          std::make_unique<Runtime::Instance::MemoryInstance>(
              AST::MemoryType(1, ConfigLimit ? 3 : 2), ConfigLimit ? 2 : 3)));
      const std::array LimitedModules{&Limited};
      const auto Result = Coredump::restore({LimitedModules, State.Path});
      ASSERT_FALSE(Result);
      EXPECT_EQ(Result.error(), ErrCode::Value::CoredumpMismatch);
      EXPECT_EQ(Limited.getMemoryInstances()[0]->getPageSize(), 1U);
    }
  }

  // Table grow and limits.
  {
    CoredumpState State;
    Runtime::Instance::ModuleInstance Source("source");
    Runtime::Instance::ModuleInstance Target("different-name");
    ASSERT_TRUE(Source.addHostTable(
        "t", std::make_unique<Runtime::Instance::TableInstance>(
                 AST::TableType(TypeCode::FuncRef, 3, 3))));
    ASSERT_TRUE(Target.addHostTable(
        "t", std::make_unique<Runtime::Instance::TableInstance>(
                 AST::TableType(TypeCode::FuncRef, 1, 3))));
    Coredump::Request Req;
    const std::array<const Runtime::Instance::ModuleInstance *, 1> Sources{
        &Source};
    Req.Modules = Sources;
    AST::Module Dump;
    ASSERT_NO_FATAL_FAILURE(State.generate(Req, Dump));
    const std::array Targets{&Target};
    ASSERT_TRUE(Coredump::restore({Targets, State.Path}));
    EXPECT_EQ(Target.getTableInstances()[0]->getSize(), 3U);
    Runtime::Instance::ModuleInstance Limited("limited");
    ASSERT_TRUE(Limited.addHostTable(
        "t", std::make_unique<Runtime::Instance::TableInstance>(
                 AST::TableType(TypeCode::FuncRef, 1, 3), 2)));
    const std::array LimitedModules{&Limited};
    const auto Result = Coredump::restore({LimitedModules, State.Path});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), ErrCode::Value::CoredumpMismatch);
    EXPECT_EQ(Limited.getTableInstances()[0]->getSize(), 1U);
  }

  // Shared instances.
  {
    CoredumpState State;
    // (module
    //   (import "owner" "memory" (memory (;0;) 1 3))
    //   (import "owner" "table" (table (;0;) 1 4 funcref))
    // )
    std::array<WasmEdge::Byte, 45> Imports{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x02, 0x23, 0x02, 0x05,
        0x6f, 0x77, 0x6e, 0x65, 0x72, 0x06, 0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79,
        0x02, 0x01, 0x01, 0x03, 0x05, 0x6f, 0x77, 0x6e, 0x65, 0x72, 0x05, 0x74,
        0x61, 0x62, 0x6c, 0x65, 0x01, 0x70, 0x01, 0x01, 0x04};
    Runtime::Instance::ModuleInstance Owner("owner");
    ASSERT_TRUE(Owner.addHostMemory(
        "memory", std::make_unique<Runtime::Instance::MemoryInstance>(
                      AST::MemoryType(1, 3))));
    ASSERT_TRUE(Owner.addHostTable(
        "table", std::make_unique<Runtime::Instance::TableInstance>(
                     AST::TableType(TypeCode::FuncRef, 1, 4))));
    WasmEdge::VM::VM First(State.Conf), Second(State.Conf);
    for (auto *Instance : {&First, &Second}) {
      ASSERT_TRUE(Instance->registerModule(Owner));
      ASSERT_TRUE(Instance->loadWasm(Imports));
      ASSERT_TRUE(Instance->validate());
      ASSERT_TRUE(Instance->instantiate());
    }
    auto *A = const_cast<Runtime::Instance::ModuleInstance *>(
        First.getActiveModule());
    auto *B = const_cast<Runtime::Instance::ModuleInstance *>(
        Second.getActiveModule());
    const std::array Modules{A, B};
    const std::array<const Runtime::Instance::ModuleInstance *, 2> Sources{A,
                                                                           B};
    Coredump::Request Req;
    Req.Modules = Sources;
    AST::Module Dump;
    auto &Mem = *Owner.getMemoryInstances()[0];
    ASSERT_TRUE(Mem.fillBytes(42, 0, 1));
    ASSERT_NO_FATAL_FAILURE(State.generate(Req, Dump));
    ASSERT_TRUE(Mem.fillBytes(99, 0, 1));
    ASSERT_TRUE(Owner.getTableInstances()[0]->growTable(2));
    ASSERT_TRUE(Coredump::restore({Modules, State.Path}));
    EXPECT_EQ(A->getMemoryInstances()[0], B->getMemoryInstances()[0]);
    EXPECT_EQ(A->getTableInstances()[0], B->getTableInstances()[0]);
    EXPECT_EQ(Mem.getBytes(0, 1)->front(), 42);
    EXPECT_EQ(Owner.getTableInstances()[0]->getSize(), 1U);
    Runtime::Instance::ModuleInstance Independent("independent");
    ASSERT_TRUE(Independent.addHostMemory(
        "memory", std::make_unique<Runtime::Instance::MemoryInstance>(
                      AST::MemoryType(1, 3))));
    ASSERT_TRUE(Independent.addHostTable(
        "table", std::make_unique<Runtime::Instance::TableInstance>(
                     AST::TableType(TypeCode::FuncRef, 1, 4))));
    const std::array WrongModules{A, &Independent};
    const auto Result = Coredump::restore({WrongModules, State.Path});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), ErrCode::Value::CoredumpMismatch);
    EXPECT_EQ(Mem.getBytes(0, 1)->front(), 42);
    const std::array<const Runtime::Instance::ModuleInstance *, 2> Separate{
        A, &Independent};
    Req.Modules = Separate;
    ASSERT_NO_FATAL_FAILURE(State.generate(Req, Dump));
    const auto Reverse = Coredump::restore({Modules, State.Path});
    ASSERT_FALSE(Reverse);
    EXPECT_EQ(Reverse.error(), ErrCode::Value::CoredumpMismatch);
  }

  // Extern references.
  {
    CoredumpState State;
    Runtime::Instance::ModuleInstance Host("host");
    ASSERT_TRUE(Host.addHostTable(
        "table", std::make_unique<Runtime::Instance::TableInstance>(
                     AST::TableType(TypeCode::ExternRef, 1, 2))));
    ASSERT_TRUE(Host.addHostGlobal(
        "global",
        std::make_unique<Runtime::Instance::GlobalInstance>(
            AST::GlobalType(TypeCode::ExternRef, ValMut::Var), RefVariant())));
    const std::array Modules{&Host};
    const std::array<const Runtime::Instance::ModuleInstance *, 1> Sources{
        &Host};
    Coredump::Request Req;
    Req.Modules = Sources;
    AST::Module Dump;
    ASSERT_NO_FATAL_FAILURE(State.generate(Req, Dump));
    int Value = 42;
    ASSERT_TRUE(Host.getTableInstances()[0]->setRefAddr(
        0, RefVariant::makeExtern(&Value)));
    Host.getGlobalInstances()[0]->setValue(RefVariant::makeExtern(&Value));
    ASSERT_TRUE(Coredump::restore({Modules, State.Path}));
    EXPECT_TRUE(Host.getTableInstances()[0]->getRefAddr(0)->isNull());
    EXPECT_TRUE(
        Host.getGlobalInstances()[0]->getValue().get<RefVariant>().isNull());
    for (const bool Table : {false, true}) {
      if (Table) {
        ASSERT_TRUE(Host.getTableInstances()[0]->setRefAddr(
            0, RefVariant::makeExtern(&Value)));
        Host.getGlobalInstances()[0]->setValue(RefVariant());
      } else {
        Host.getGlobalInstances()[0]->setValue(RefVariant::makeExtern(&Value));
      }
      ASSERT_NO_FATAL_FAILURE(State.generate(Req, Dump));
      const auto Result = Coredump::restore({Modules, State.Path});
      ASSERT_FALSE(Result);
      EXPECT_EQ(Result.error(), ErrCode::Value::CoredumpUnsupported);
    }
  }

  // Imported type context.
  {
    CoredumpState State;
    State.Conf.addProposal(Proposal::GC);
    State.Conf.addProposal(Proposal::FunctionReferences);
    State.VM = std::make_unique<WasmEdge::VM::VM>(State.Conf);
    ASSERT_TRUE(State.VM->registerModule("owner", CoredumpTypeOwnerWasm));
    ASSERT_TRUE(State.VM->loadWasm(CoredumpTypeImporterWasm));
    ASSERT_TRUE(State.VM->validate());
    ASSERT_TRUE(State.VM->instantiate());
    const auto NullPath = State.Dir / "null.core";
    ASSERT_TRUE(State.VM->snapshot(NullPath));
    ASSERT_TRUE(State.VM->execute("owner", "setup"));
    ASSERT_TRUE(State.VM->snapshot(State.Path));
    ASSERT_TRUE(State.VM->restore(NullPath));
    EXPECT_TRUE(State.VM->getActiveModule()
                    ->getGlobalInstances()[0]
                    ->getValue()
                    .get<RefVariant>()
                    .isNull());
    ASSERT_TRUE(State.VM->restore(State.Path));
    const auto Ref =
        State.VM->getActiveModule()->getTableInstances()[0]->getRefAddr(0);
    ASSERT_TRUE(Ref);
    EXPECT_FALSE(Ref->isNull());
    EXPECT_TRUE(Ref->isSameRef(State.VM->getActiveModule()
                                   ->getGlobalInstances()[0]
                                   ->getValue()
                                   .get<RefVariant>()));
  }

  // Numeric globals.
  {
    // (module
    //   (global (mut i64) (i64.const 1))
    //   (global (mut f32) (f32.const 1.5))
    //   (global (mut f64) (f64.const 2.5))
    //   (global (mut v128) (v128.const i64x2 3 4)))
    std::array<WasmEdge::Byte, 57> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x06, 0x2f, 0x04, 0x7e,
        0x01, 0x42, 0x01, 0x0b, 0x7d, 0x01, 0x43, 0x00, 0x00, 0xc0, 0x3f, 0x0b,
        0x7c, 0x01, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x40, 0x0b,
        0x7b, 0x01, 0xfd, 0x0c, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0b};
    CoredumpState State;
    ASSERT_TRUE(State.VM->loadWasm(Wasm));
    ASSERT_TRUE(State.VM->validate());
    ASSERT_TRUE(State.VM->instantiate());
    ASSERT_TRUE(State.VM->snapshot(State.Path));
    auto *Active = const_cast<Runtime::Instance::ModuleInstance *>(
        State.VM->getActiveModule());
    const auto Globals = Active->getGlobalInstances();
    ASSERT_EQ(Globals.size(), 4U);
    for (auto *Global : Globals) {
      Global->setValue(uint128_t(0U));
    }
    ASSERT_TRUE(State.VM->restore(State.Path));
    EXPECT_EQ(Globals[0]->getValue().get<uint64_t>(), UINT64_C(1));
    EXPECT_FLOAT_EQ(Globals[1]->getValue().get<float>(), 1.5F);
    EXPECT_DOUBLE_EQ(Globals[2]->getValue().get<double>(), 2.5);
    const auto Vector = Globals[3]->getValue().get<uint128_t>();
    EXPECT_EQ(static_cast<uint64_t>(Vector), UINT64_C(3));
    EXPECT_EQ(static_cast<uint64_t>(Vector >> 64), UINT64_C(4));
  }
}

using Coredump::Detail::SizeState;
using Runtime::Instance::GlobalInstance;
using Runtime::Instance::MemoryInstance;
using Runtime::Instance::ModuleInstance;
using Runtime::Instance::TableInstance;
using ConstModules = std::vector<const ModuleInstance *>;
using Bytes = std::vector<Byte>;

#if defined(COREDUMP_TEST_TSAN)
#define COREDUMP_TEST_NEEDS_NEW()                                              \
  GTEST_SKIP() << "ThreadSanitizer owns operator new"
#else
#define COREDUMP_TEST_NEEDS_NEW() static_assert(true)
#endif
// The constructors of the containers of the Microsoft library allocate and are
// noexcept, so a failure there ends the process.
#if defined(_MSC_VER)
constexpr bool kFailingNewEndsProcess = true;
#define COREDUMP_TEST_NEEDS_FAILING_NEW()                                      \
  if (kFailingNewEndsProcess)                                                  \
  GTEST_SKIP() << "a failed allocation ends the process with this library"
#else
#define COREDUMP_TEST_NEEDS_FAILING_NEW() COREDUMP_TEST_NEEDS_NEW()
#endif

#if defined(COREDUMP_TEST_MMAP)
// Whether a page of the memory above its first one is at the address.
bool isInMemory(const MemoryInstance &Mem, const void *Addr) {
  const auto Begin = reinterpret_cast<uintptr_t>(Mem.getDataPtr());
  const auto Pos = reinterpret_cast<uintptr_t>(Addr);
  return Pos > Begin && Pos - Begin < 4 * MemoryInstance::kPageSize;
}
#endif

// Set the state of the replaced operators for one scope.
class AllocationScope {
public:
  explicit AllocationScope(const NewState &State) noexcept {
    Allocations = State;
  }
  ~AllocationScope() noexcept { Allocations = NewState(); }
  AllocationScope(const AllocationScope &) = delete;
  AllocationScope &operator=(const AllocationScope &) = delete;
  uint64_t getNews() const noexcept { return Allocations.News; }
  uint64_t getCallsInWindow() const noexcept {
    return Allocations.CallsInWindow;
  }
};

MemoryInstance &addMemory(ModuleInstance &Mod, std::string_view Name,
                          uint64_t Min, uint64_t Max, bool Shared = false) {
  EXPECT_TRUE(
      Mod.addHostMemory(Name, std::make_unique<MemoryInstance>(AST::MemoryType(
                                  AST::Limit(Min, Max, false, Shared)))));
  return *Mod.getMemoryInstances().back();
}

TableInstance &addTable(ModuleInstance &Mod, std::string_view Name,
                        uint32_t Min, uint32_t Max) {
  EXPECT_TRUE(
      Mod.addHostTable(Name, std::make_unique<TableInstance>(
                                 AST::TableType(TypeCode::FuncRef, Min, Max))));
  return *Mod.getTableInstances().back();
}

void fill(MemoryInstance &Mem, Byte Value) {
  ASSERT_TRUE(Mem.fillBytes(Value, 0, static_cast<uint32_t>(Mem.getSize())));
}

// Whether each byte from `Begin` to `End` has the value.
bool hasOnly(const MemoryInstance &Mem, uint64_t Begin, uint64_t End,
             Byte Value) {
  const Byte *const Data = Mem.getDataPtr();
  return std::all_of(Data + Begin, Data + End,
                     [Value](Byte B) { return B == Value; });
}

Expect<AST::Module>
capture(const ConstModules &Modules, bool ForWasmgdb = false,
        GC::ExclusiveState Window = GC::ExclusiveState::HostReader) {
  Coredump::Request Req;
  Req.Modules = Modules;
  Req.ForWasmgdb = ForWasmgdb;
  return Coredump::captureModule(Req, Window);
}

// The content of the dump of the modules, to compare two states.
Bytes encode(const Expect<AST::Module> &Dump) {
  EXPECT_TRUE(Dump);
  if (!Dump) {
    return {};
  }
  auto Content = Loader::Serializer().serializeModule(*Dump);
  EXPECT_TRUE(Content);
  return Content.value_or(Bytes());
}

std::filesystem::path writeDump(CoredumpState &State,
                                const Expect<AST::Module> &Dump) {
  const auto Path =
      State.Dir / ("dump-"s + std::to_string(++State.Generated) + ".core");
  const auto Content = encode(Dump);
  std::ofstream Output(Path, std::ios::binary);
  Output.write(reinterpret_cast<const char *>(Content.data()),
               static_cast<std::streamsize>(Content.size()));
  EXPECT_TRUE(Output.good());
  return Path;
}

Bytes &getCustom(AST::Module &Dump, std::string_view Name) {
  for (auto &Section : Dump.getCustomSections()) {
    if (Section.getName() == Name) {
      return Section.getContent();
    }
  }
  std::abort();
}

// An instance of a module in a VM of its own.
struct Guest {
  Guest(const Configure &Conf, Span<const Byte> Wasm,
        const ModuleInstance *Import = nullptr)
      : VM(Conf) {
    if (Import != nullptr) {
      EXPECT_TRUE(VM.registerModule(*Import));
    }
    EXPECT_TRUE(VM.loadWasm(Wasm));
    EXPECT_TRUE(VM.validate());
    EXPECT_TRUE(VM.instantiate());
  }
  ModuleInstance *get() {
    return const_cast<ModuleInstance *>(VM.getActiveModule());
  }
  WasmEdge::VM::VM VM;
};

// A sink of the default logger that gives each log line to the function of one
// scope. It holds no lock while the function runs.
class HookSink final : public spdlog::sinks::sink {
public:
  using Function = std::function<void(std::string_view)>;

  // Add the sink to the default logger. Call it before another thread can log.
  static void install() {
    if (!Instance) {
      Instance = std::make_shared<HookSink>();
      spdlog::default_logger_raw()->sinks().push_back(Instance);
    }
  }
  static HookSink &get() { return *Instance; }

  // Give the lines from the info level to `F` only, until `stop`.
  void start(Function F) {
    {
      const std::lock_guard Lock(Mutex);
      EXPECT_EQ(Target, nullptr);
      Target = std::make_shared<const Function>(std::move(F));
    }
    auto *Logger = spdlog::default_logger_raw();
    for (const auto &Sink : Logger->sinks()) {
      if (Sink.get() != this) {
        SinkLevels.push_back(Sink->level());
        Sink->set_level(spdlog::level::off);
      }
    }
    LoggerLevel = Logger->level();
    Logger->set_level(spdlog::level::info);
  }

  // Also wait for the calls of the function on other threads.
  void stop() {
    auto *Logger = spdlog::default_logger_raw();
    Logger->set_level(LoggerLevel);
    auto Level = SinkLevels.begin();
    for (const auto &Sink : Logger->sinks()) {
      if (Sink.get() != this) {
        Sink->set_level(*Level++);
      }
    }
    SinkLevels.clear();
    std::unique_lock Lock(Mutex);
    Target.reset();
    Idle.wait(Lock, [this] { return Running == 0; });
  }

  void log(const spdlog::details::log_msg &Msg) override {
    std::shared_ptr<const Function> F;
    {
      const std::lock_guard Lock(Mutex);
      if (!Target) {
        return;
      }
      F = Target;
      ++Running;
    }
    (*F)(std::string_view(Msg.payload.data(), Msg.payload.size()));
    F.reset();
    const std::lock_guard Lock(Mutex);
    if (--Running == 0) {
      Idle.notify_all();
    }
  }
  void flush() override {}
  void set_pattern(const std::string &) override {}
  void set_formatter(std::unique_ptr<spdlog::formatter>) override {}

private:
  static inline std::shared_ptr<HookSink> Instance;
  std::mutex Mutex;
  std::condition_variable Idle;
  std::shared_ptr<const Function> Target;
  uint32_t Running = 0;
  spdlog::level::level_enum LoggerLevel = spdlog::level::info;
  std::vector<spdlog::level::level_enum> SinkLevels;
};

// The sink goes in before a test starts a thread that can log.
class HookSinkEnvironment : public testing::Environment {
  void SetUp() override { HookSink::install(); }
};
const auto *const HookSinkSetUp =
    testing::AddGlobalTestEnvironment(new HookSinkEnvironment);

// Collect the log of one scope.
class LogCapture {
public:
  LogCapture() {
    HookSink::get().start([this](std::string_view Line) {
      const std::lock_guard Lock(Mutex);
      Text.append(Line);
      Text.push_back('\n');
    });
  }
  ~LogCapture() { HookSink::get().stop(); }
  LogCapture(const LogCapture &) = delete;
  LogCapture &operator=(const LogCapture &) = delete;
  bool has(std::string_view Part) const {
    const std::lock_guard Lock(Mutex);
    return Text.find(Part) != std::string::npos;
  }
  std::string Text;

private:
  mutable std::mutex Mutex;
};

// Modules that a restore of `getDump` changes in each way: it grows and shrinks
// tables and memories, writes references and numbers, and drops segments.
struct MixedModules {
  explicit MixedModules(const Configure &Conf)
      : Wasm(Conf, CoredumpReadBackWasm), Host("host") {
    Grown = &addMemory(Host, "grown", 1, 4);
    Shrunk = &addMemory(Host, "shrunk", 3, 4);
    GrownTable = &addTable(Host, "grown-table", 1, 8);
    ShrunkTable = &addTable(Host, "shrunk-table", 6, 8);
    EXPECT_TRUE(Grown->fillBytes(0x11, 65000, 536));
    EXPECT_TRUE(Shrunk->fillBytes(0x22, 65000, 1000));
  }
  // Make this the source of the dump.
  void change() {
    EXPECT_TRUE(Wasm.VM.execute("setup"sv));
    EXPECT_TRUE(Grown->growPage(2));
    EXPECT_TRUE(Shrunk->shrinkPage(2));
    EXPECT_TRUE(GrownTable->growTable(4));
    EXPECT_TRUE(ShrunkTable->shrinkTable(4));
    const auto Func =
        RefVariant::makeFunc(Wasm.get()->getFunctionInstances()[1]);
    EXPECT_TRUE(GrownTable->setRefAddr(4, Func));
    EXPECT_TRUE(ShrunkTable->setRefAddr(0, Func));
    EXPECT_TRUE(Grown->fillBytes(0x33, 131000, 1000));
    fill(*Shrunk, 0);
    EXPECT_TRUE(Shrunk->fillBytes(0x44, 100, 50));
  }
  std::array<ModuleInstance *, 2> get() { return {Wasm.get(), &Host}; }
  Bytes getState() { return encode(capture({Wasm.get(), &Host})); }

  Guest Wasm;
  ModuleInstance Host;
  MemoryInstance *Grown, *Shrunk;
  TableInstance *GrownTable, *ShrunkTable;
};

// Write the dump of the changed modules.
std::filesystem::path writeMixedDump(CoredumpState &State, Bytes &Content) {
  MixedModules Source(State.Conf);
  Source.change();
  const auto Dump = capture({Source.Wasm.get(), &Source.Host});
  Content = encode(Dump);
  return writeDump(State, Dump);
}

TEST(CoredumpTest, RestoreGrowsSmallerTable) {
  // Test a restore into a live table smaller than the dump. The resize and the
  // writes of the references complete.
  CoredumpState State;
  Guest Source(State.Conf, CoredumpReadBackWasm);
  ASSERT_TRUE(Source.VM.execute("setup"sv));
  const auto Dump = capture({Source.get()});
  const auto Path = writeDump(State, Dump);

  Guest Target(State.Conf, CoredumpReadBackWasm);
  const auto &Table = *Target.get()->getTableInstances()[0];
  ASSERT_EQ(Table.getSize(), 2U);
  const std::array Targets{Target.get()};
  ASSERT_TRUE(Coredump::restore({Targets, Path}));
  ASSERT_EQ(Table.getSize(), 4U);
  const auto Functions = Target.get()->getFunctionInstances();
  for (const auto &[Idx, Func] : {std::pair(0U, 0U), std::pair(1U, 2U),
                                  std::pair(2U, 1U), std::pair(3U, 2U)}) {
    EXPECT_EQ(Table.getRefAddr(Idx)->getFuncInst(), Functions[Func]);
  }
  EXPECT_EQ(Target.get()
                ->getGlobalInstances()[0]
                ->getValue()
                .get<RefVariant>()
                .getFuncInst(),
            Functions[0]);
  EXPECT_EQ(encode(capture({Target.get()})), encode(Dump));
}

TEST(CoredumpTest, RestoreMarksEscaped) {
  // Test the escape check of the references that a restore writes.
  //
  //   1.  A module whose functions go only into its own table and global does
  //       not escape.
  //   2.  A module whose function goes into a table of another module escapes.
  Subprocess::runWithPendingModules([] {
    CoredumpState State;
    const auto IsEscaped = [](const ModuleInstance &Mod) {
      return Mod.getNode()->Word.load().Escaped;
    };

    // The functions go only into the containers of their module.
    {
      Guest Source(State.Conf, CoredumpReadBackWasm);
      ASSERT_TRUE(Source.VM.execute("setup"sv));
      const auto Path = writeDump(State, capture({Source.get()}));
      Guest Target(State.Conf, CoredumpReadBackWasm);
      const std::array Targets{Target.get()};
      ASSERT_TRUE(Coredump::restore({Targets, Path}));
      EXPECT_FALSE(IsEscaped(*Target.get()));
    }

    // A function goes into a table of another module.
    {
      Bytes Content;
      const auto Path = writeMixedDump(State, Content);
      MixedModules Target(State.Conf);
      EXPECT_FALSE(IsEscaped(*Target.Wasm.get()));
      const auto Targets = Target.get();
      ASSERT_TRUE(Coredump::restore({Targets, Path}));
      EXPECT_TRUE(IsEscaped(*Target.Wasm.get()));
      EXPECT_FALSE(IsEscaped(Target.Host));
    }
  });
}

TEST(CoredumpTest, RestoreUndoesEarlierGrows) {
  // Test a table grow that fails after two memories and a table grew. Each of
  // them returns to its old size, and the restore gives the error of the grow.
  // An entry above the table limit makes the grow fail.
  CoredumpState State;
  ModuleInstance Source("source"), Target("target");
  for (auto *const Mod : {&Source, &Target}) {
    const bool IsSource = Mod == &Source;
    addMemory(*Mod, "m0", IsSource ? 3 : 1, 4);
    addMemory(*Mod, "m1", IsSource ? 4 : 2, 4);
    addTable(*Mod, "t0", IsSource ? 4 : 1, 4);
    addTable(*Mod, "t1", IsSource ? 4 : 1, 4);
  }
  for (auto *const Mem : Target.getMemoryInstances()) {
    fill(*Mem, 0x5A);
  }
  const auto Path = writeDump(State, capture({&Source}));
  const auto Before = encode(capture({&Target}));
  const std::array Targets{&Target};
  auto &Ctrl = getController();
  auto Plan = Coredump::Detail::preflight({Targets, Path}, Ctrl);
  ASSERT_TRUE(Plan);
  ASSERT_EQ(Plan->Tables.size(), 2U);
  Plan->Tables[1].Refs.resize(5);
  const auto Res = Coredump::Detail::applyPlan(*Plan, Ctrl);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::CoredumpAllocationFailed);
  EXPECT_FALSE(Plan->Committed);
  for (const auto &Memory : Plan->Memories) {
    EXPECT_EQ(Memory.State, SizeState::Unchanged);
  }
  for (const auto &Table : Plan->Tables) {
    EXPECT_EQ(Table.State, SizeState::Unchanged);
  }
  EXPECT_EQ(encode(capture({&Target})), Before);

  // The targets stay usable.
  EXPECT_TRUE(Coredump::restore({Targets, Path}));
  EXPECT_EQ(Target.getTableInstances()[1]->getSize(), 4U);
  EXPECT_EQ(Target.getMemoryInstances()[1]->getPageSize(), 4U);
}

TEST(CoredumpTest, RestoreGrowsAndShrinks) {
  // Test a restore that grows and shrinks tables and memories and drops
  // segments. If a grow fails, nothing changes.
  Subprocess::runWithPendingModules([] {
    CoredumpState State;
    Bytes Content;
    const auto Path = writeMixedDump(State, Content);
    auto &Ctrl = getController();
    MixedModules Target(State.Conf);
    const auto Before = Target.getState();
    ASSERT_NE(Before, Content);

    // The grow of the last table fails.
    {
      const auto Targets = Target.get();
      auto Plan = Coredump::Detail::preflight({Targets, Path}, Ctrl);
      ASSERT_TRUE(Plan);
      Plan->Tables[1].Refs.resize(9);
      const auto Res = Coredump::Detail::applyPlan(*Plan, Ctrl);
      ASSERT_FALSE(Res);
      EXPECT_EQ(Res.error(), ErrCode::Value::CoredumpAllocationFailed);
      EXPECT_EQ(Target.getState(), Before);
    }
    // Success.
    {
      const auto Targets = Target.get();
      auto Plan = Coredump::Detail::preflight({Targets, Path}, Ctrl);
      ASSERT_TRUE(Plan);
      EXPECT_FALSE(Plan->ElemDrops.empty());
      EXPECT_FALSE(Plan->DataDrops.empty());
      EXPECT_TRUE(Coredump::Detail::applyPlan(*Plan, Ctrl));
      EXPECT_TRUE(Plan->Committed);
      EXPECT_EQ(Target.Grown->getPageSize(), 3U);
      EXPECT_EQ(Target.Shrunk->getPageSize(), 1U);
      EXPECT_EQ(Target.GrownTable->getSize(), 5U);
      EXPECT_EQ(Target.ShrunkTable->getSize(), 2U);
      EXPECT_TRUE(Target.Wasm.get()->getElemInstances()[2]->isDropped());
      EXPECT_EQ(Target.getState(), Content);
    }
    // A second restore of the same dump changes nothing.
    {
      const auto Targets = Target.get();
      EXPECT_TRUE(Coredump::restore({Targets, Path}));
      EXPECT_EQ(Target.getState(), Content);
    }
  });
}

TEST(CoredumpTest, RestoreRefusesSharedShrink) {
  // Test a dump that needs a shared memory to shrink. The preflight refuses it,
  // and the other targets stay too.
  CoredumpState State;
  ModuleInstance Source("source"), Target("target");
  addMemory(Source, "grown", 2, 4);
  addMemory(Source, "shared", 1, 4);
  addTable(Source, "t", 3, 4);
  addMemory(Target, "grown", 1, 4);
  addMemory(Target, "shared", 2, 4, true);
  addTable(Target, "t", 1, 4);
  for (auto *const Mem : Target.getMemoryInstances()) {
    fill(*Mem, 0x5A);
  }
  const auto Path = writeDump(State, capture({&Source}));
  const auto Before = encode(capture({&Target}));
  const std::array Targets{&Target};
  const auto Res = Coredump::restore({Targets, Path});
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::CoredumpUnsupported);
  EXPECT_EQ(encode(capture({&Target})), Before);

  // A grow of the shared memory is fine.
  ASSERT_TRUE(Source.getMemoryInstances()[1]->growPage(2));
  const auto Larger = writeDump(State, capture({&Source}));
  ASSERT_TRUE(Coredump::restore({Targets, Larger}));
  const auto &Shared = *Target.getMemoryInstances()[1];
  EXPECT_EQ(Shared.getPageSize(), 3U);
  EXPECT_TRUE(hasOnly(Shared, 0, Shared.getSize(), 0));
}

TEST(CoredumpTest, PreflightAllocationFailures) {
  // Test a failure of each allocation of the preflight, alone and with each
  // later one. The last one is the reservation of the roots.
  COREDUMP_TEST_NEEDS_FAILING_NEW();
  Subprocess::runWithPendingModules([] {
    CoredumpState State;
    Bytes Content;
    const auto Path = writeMixedDump(State, Content);
    auto &Ctrl = getController();
    MixedModules Target(State.Conf);
    const auto Targets = Target.get();
    const Coredump::RestoreRequest Req{Targets, Path};
    const auto Before = Target.getState();
    for (const bool KeepFailing : {false, true}) {
      SCOPED_TRACE(KeepFailing);
      int64_t Allowed = 0;
      for (bool Done = false; !Done; ++Allowed) {
        SCOPED_TRACE(Allowed);
        ErrCode Error = ErrCode::Value::Success;
        {
          NewState Failing;
          Failing.Allowed = Allowed;
          Failing.KeepFailing = KeepFailing;
          const AllocationScope Scope(Failing);
          const auto Plan = Coredump::Detail::preflight(Req, Ctrl);
          Done = Plan.has_value();
          if (!Plan) {
            Error = Plan.error();
          }
        }
        EXPECT_EQ(Error, Done ? ErrCode::Value::Success
                              : ErrCode::Value::CoredumpAllocationFailed);
        ASSERT_EQ(Target.getState(), Before);
      }
      EXPECT_GT(Allowed, 10);
    }
  });
}

TEST(CoredumpTest, RestoreKeepsGrownSharedMemory) {
  // Test a table grow that fails after a shared memory grew. The memory cannot
  // shrink, so it keeps its larger size with its old bytes.
  CoredumpState State;
  ModuleInstance Source("source"), Target("target");
  addMemory(Source, "m", 3, 4);
  addTable(Source, "t", 4, 4);
  auto *const SharedMem = &addMemory(Target, "m", 1, 4, true);
  auto *const Table = &addTable(Target, "t", 2, 4);
  fill(*SharedMem, 0xAA);
  const auto OldTableSize = Table->getSize();
  const auto Path = writeDump(State, capture({&Source}));
  const std::array Targets{&Target};
  auto &Ctrl = getController();
  auto Plan = Coredump::Detail::preflight({Targets, Path}, Ctrl);
  ASSERT_TRUE(Plan);
  Plan->Tables[0].Refs.resize(5);
  const LogCapture Log;
  const auto Res = Coredump::Detail::applyPlan(*Plan, Ctrl);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::RestorePartial);
  EXPECT_EQ(SharedMem->getPageSize(), 3U);
  EXPECT_EQ(SharedMem->getBytes(0, 4).value()[0], 0xAA);
  EXPECT_EQ(SharedMem->getBytes(65536, 1).value()[0], 0x00);
  EXPECT_EQ(Table->getSize(), OldTableSize);
  EXPECT_TRUE(hasOnly(*SharedMem, 0, 65536, 0xAA));
  EXPECT_TRUE(hasOnly(*SharedMem, 65536, SharedMem->getSize(), 0));
  EXPECT_FALSE(Plan->Committed);
  EXPECT_EQ(Plan->Memories[0].State, SizeState::Grown);
  EXPECT_EQ(Plan->Tables[0].State, SizeState::Unchanged);
  EXPECT_TRUE(Log.has("Memory 0 has 3 pages")) << Log.Text;
  EXPECT_TRUE(Log.has("were not written")) << Log.Text;
  EXPECT_FALSE(Log.has("Table 0")) << Log.Text;
}

TEST(CoredumpTest, RestoreMergesAliases) {
  // Test a dump of separate instances that is restored to modules that share
  // them.
  //
  //   1.  Same contents.
  //   2.  Zero bytes in a segment of one entry only.
  //   3.  Conflicts.
  CoredumpState State;
  // (module
  //   (import "o" "m" (memory 1 3))
  //   (import "o" "t" (table 1 4 funcref))
  //   (import "o" "g" (global (mut i32)))
  //   (import "o" "f" (global (mut funcref))))
  const std::array<Byte, 42> Importer{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x02, 0x20, 0x04,
      0x01, 0x6f, 0x01, 0x6d, 0x02, 0x01, 0x01, 0x03, 0x01, 0x6f, 0x01,
      0x74, 0x01, 0x70, 0x01, 0x01, 0x04, 0x01, 0x6f, 0x01, 0x67, 0x03,
      0x7f, 0x01, 0x01, 0x6f, 0x01, 0x66, 0x03, 0x70, 0x01};
  const auto Fill = [](ModuleInstance &Mod, uint32_t Size, uint32_t Number) {
    auto &Mem = addMemory(Mod, "m", Size, 3);
    EXPECT_TRUE(Mem.fillBytes(0x5A, 100, 10));
    addTable(Mod, "t", Size, 4);
    EXPECT_TRUE(Mod.addHostGlobal(
        "g", std::make_unique<GlobalInstance>(
                 AST::GlobalType(TypeCode::I32, ValMut::Var), Number)));
    EXPECT_TRUE(Mod.addHostGlobal(
        "f",
        std::make_unique<GlobalInstance>(
            AST::GlobalType(TypeCode::FuncRef, ValMut::Var), RefVariant())));
  };
  ModuleInstance Owner("o"), SourceA("a"), SourceB("b");
  Fill(Owner, 1, 1);
  Fill(SourceA, 2, 7);
  Fill(SourceB, 2, 7);
  Guest A(State.Conf, Importer, &Owner), B(State.Conf, Importer, &Owner);
  const std::array Targets{A.get(), B.get()};
  auto &Ctrl = getController();
  const auto Before = encode(capture({&Owner}));
  const auto Original = capture({&SourceA, &SourceB});
  ASSERT_TRUE(Original);

  // Conflicts.
  using Edit = std::function<void(AST::Module &)>;
  const std::vector<Edit> Conflicts{
      [](auto &D) {
        D.getDataSection().getContent()[1].getData().back() = 0x5B;
      },
      [](auto &D) { D.getDataSection().getContent().pop_back(); },
      [](auto &D) {
        auto &Instrs = D.getDataSection().getContent()[0].getExpr().getInstrs();
        Instrs.clear();
        Instrs.appendNum(OpCode::I32__const, uint32_t(101));
        Instrs.append(OpCode::End);
      },
      [](auto &D) {
        D.getMemorySection().getContent()[1].getLimit().setMin(3);
      },
      [](auto &D) {
        auto &Instrs =
            D.getGlobalSection().getContent()[2].getExpr().getInstrs();
        Instrs.clear();
        Instrs.appendNum(OpCode::I32__const, uint32_t(8));
        Instrs.append(OpCode::End);
      }};
  for (size_t I = 0; I < Conflicts.size(); ++I) {
    SCOPED_TRACE(I);
    auto Dump = *Original;
    Conflicts[I](Dump);
    const auto Res = Coredump::restore({Targets, writeDump(State, Dump)});
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::CoredumpMismatch);
    EXPECT_EQ(encode(capture({&Owner})), Before);
  }
  ASSERT_TRUE(SourceB.getTableInstances()[0]->growTable(1));
  const auto LongTable = Coredump::restore(
      {Targets, writeDump(State, capture({&SourceA, &SourceB}))});
  ASSERT_FALSE(LongTable);
  EXPECT_EQ(LongTable.error(), ErrCode::Value::CoredumpMismatch);
  EXPECT_EQ(encode(capture({&Owner})), Before);

  // Same contents, with and without zero bytes in a segment.
  for (const bool Zeros : {false, true}) {
    SCOPED_TRACE(Zeros);
    auto Dump = *Original;
    if (Zeros) {
      Dump.getDataSection().getContent()[1].getData().resize(20, 0);
      fill(*Owner.getMemoryInstances()[0], 0x77);
    }
    const auto Path = writeDump(State, Dump);
    auto Plan = Coredump::Detail::preflight({Targets, Path}, Ctrl);
    ASSERT_TRUE(Plan);
    EXPECT_EQ(Plan->Memories.size(), 1U);
    EXPECT_EQ(Plan->Tables.size(), 1U);
    EXPECT_EQ(Plan->Globals.size(), 2U);
    Plan = Unexpect(ErrCode::Value::Success);
    ASSERT_TRUE(Coredump::restore({Targets, Path}));
    const auto &Mem = *Owner.getMemoryInstances()[0];
    ASSERT_EQ(Mem.getPageSize(), 2U);
    EXPECT_TRUE(hasOnly(Mem, 0, 100, 0));
    EXPECT_TRUE(hasOnly(Mem, 100, 110, 0x5A));
    EXPECT_TRUE(hasOnly(Mem, 110, Mem.getSize(), 0));
    EXPECT_EQ(Owner.getTableInstances()[0]->getSize(), 2U);
    EXPECT_EQ(Owner.getGlobalInstances()[0]->getValue().get<uint32_t>(), 7U);
  }

  // Two instances cannot take one entry of the dump.
  const auto Joined = capture({A.get(), B.get()});
  const std::array Separate{&SourceA, &SourceB};
  const auto Split = Coredump::restore({Separate, writeDump(State, Joined)});
  ASSERT_FALSE(Split);
  EXPECT_EQ(Split.error(), ErrCode::Value::CoredumpMismatch);
}

// A plan entry that names a shared memory gives a shrink that always fails. The
// preflight refuses such a target, so the tests below swap it in after it.

TEST(CoredumpTest, RestoreZeroFillsKeptPages) {
  // Test a memory that keeps its size because the shrink fails. Each byte below
  // the size of the dump has the value of the dump, and the rest stays.
  CoredumpState State;
  ModuleInstance Source("source"), Target("target"), Other("other");
  auto &From = addMemory(Source, "m", 2, 4);
  ASSERT_TRUE(From.fillBytes(0x11, 10, 10));
  ASSERT_TRUE(From.fillBytes(0x22, 50000, 10));
  addMemory(Target, "m", 3, 4);
  auto &Kept = addMemory(Other, "m", 3, 4, true);
  fill(Kept, 0x5A);
  const auto Path = writeDump(State, capture({&Source}));
  const std::array Targets{&Target};
  auto &Ctrl = getController();
  auto Plan = Coredump::Detail::preflight({Targets, Path}, Ctrl);
  ASSERT_TRUE(Plan);
  Plan->Memories[0].Instance = &Kept;
  const LogCapture Log;
  const auto Res = Coredump::Detail::applyPlan(*Plan, Ctrl);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::RestorePartial);
  EXPECT_TRUE(Plan->Committed);
  EXPECT_EQ(Plan->Memories[0].State, SizeState::Larger);
  ASSERT_EQ(Kept.getPageSize(), 3U);
  EXPECT_TRUE(std::equal(From.getDataPtr(), From.getDataPtr() + From.getSize(),
                         Kept.getDataPtr()));
  EXPECT_TRUE(hasOnly(Kept, From.getSize(), Kept.getSize(), 0x5A));
  EXPECT_TRUE(Log.has("Memory 0 has 3 pages")) << Log.Text;
  EXPECT_TRUE(Log.has("were written")) << Log.Text;
}

TEST(CoredumpTest, RestoreShrinksEachMemory) {
  // Test two memories when the first one cannot shrink. The second one still
  // does, after the commit and in the undo of the grows.
  CoredumpState State;
  auto &Ctrl = getController();

  // After the commit.
  {
    ModuleInstance Source("source"), Target("target"), Other("other");
    fill(addMemory(Source, "m0", 1, 4), 0x11);
    fill(addMemory(Source, "m1", 1, 4), 0x22);
    addMemory(Target, "m0", 3, 4);
    auto &Second = addMemory(Target, "m1", 3, 4);
    auto &First = addMemory(Other, "m0", 3, 4, true);
    fill(First, 0x5A);
    fill(Second, 0x5A);
    const std::array Targets{&Target};
    auto Plan = Coredump::Detail::preflight(
        {Targets, writeDump(State, capture({&Source}))}, Ctrl);
    ASSERT_TRUE(Plan);
    Plan->Memories[0].Instance = &First;
    const auto Res = Coredump::Detail::applyPlan(*Plan, Ctrl);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::RestorePartial);
    EXPECT_TRUE(Plan->Committed);
    EXPECT_EQ(Plan->Memories[0].State, SizeState::Larger);
    EXPECT_EQ(Plan->Memories[1].State, SizeState::AtTarget);
    ASSERT_EQ(First.getPageSize(), 3U);
    EXPECT_TRUE(hasOnly(First, 0, 65536, 0x11));
    EXPECT_TRUE(hasOnly(First, 65536, First.getSize(), 0x5A));
    ASSERT_EQ(Second.getPageSize(), 1U);
    EXPECT_TRUE(hasOnly(Second, 0, 65536, 0x22));
  }
  // In the undo. It starts with the last memory, so the one that cannot shrink
  // is that one in the second run.
  for (const size_t SharedIdx : {0U, 1U}) {
    SCOPED_TRACE(SharedIdx);
    ModuleInstance Source("source"), Target("target");
    addMemory(Source, "m0", 3, 4);
    addMemory(Source, "m1", 3, 4);
    addTable(Source, "t", 2, 4);
    addMemory(Target, "m0", 1, 4, SharedIdx == 0);
    addMemory(Target, "m1", 1, 4, SharedIdx == 1);
    addTable(Target, "t", 1, 4);
    const std::array Targets{&Target};
    auto Plan = Coredump::Detail::preflight(
        {Targets, writeDump(State, capture({&Source}))}, Ctrl);
    ASSERT_TRUE(Plan);
    Plan->Tables[0].Refs.resize(5);
    const auto Res = Coredump::Detail::applyPlan(*Plan, Ctrl);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::RestorePartial);
    EXPECT_FALSE(Plan->Committed);
    const auto Memories = Target.getMemoryInstances();
    EXPECT_EQ(Memories[SharedIdx]->getPageSize(), 3U);
    EXPECT_EQ(Plan->Memories[SharedIdx].State, SizeState::Grown);
    EXPECT_EQ(Memories[1 - SharedIdx]->getPageSize(), 1U);
    EXPECT_EQ(Plan->Memories[1 - SharedIdx].State, SizeState::Unchanged);
  }
#if defined(COREDUMP_TEST_MMAP)
  // In the undo, with a shrink that the system refuses.
  for (const size_t Victim : {0U, 1U}) {
    SCOPED_TRACE(Victim);
    ModuleInstance Source("source"), Target("target");
    for (const auto *const Name : {"m0", "m1"}) {
      addMemory(Source, Name, 3, 4);
      fill(addMemory(Target, Name, 1, 4), 0x5A);
    }
    addTable(Source, "t", 2, 4);
    addTable(Target, "t", 1, 4);
    const std::array Targets{&Target};
    auto Plan = Coredump::Detail::preflight(
        {Targets, writeDump(State, capture({&Source}))}, Ctrl);
    ASSERT_TRUE(Plan);
    Plan->Tables[0].Refs.resize(5);
    const auto Memories = Target.getMemoryInstances();
    int Refused = 0;
    OnMap = [&](const void *Addr, int Prot) {
      if (Prot != PROT_NONE || !isInMemory(*Memories[Victim], Addr)) {
        return true;
      }
      ++Refused;
      return false;
    };
    const auto Res = Coredump::Detail::applyPlan(*Plan, Ctrl);
    OnMap = nullptr;
    EXPECT_EQ(Refused, 1);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::RestorePartial);
    EXPECT_FALSE(Plan->Committed);
    EXPECT_EQ(Plan->Memories[Victim].State, SizeState::Larger);
    ASSERT_EQ(Memories[Victim]->getPageSize(), 3U);
    EXPECT_TRUE(hasOnly(*Memories[Victim], 0, 65536, 0x5A));
    EXPECT_TRUE(hasOnly(*Memories[Victim], 65536, 3 * 65536, 0));
    EXPECT_EQ(Plan->Memories[1 - Victim].State, SizeState::Unchanged);
    ASSERT_EQ(Memories[1 - Victim]->getPageSize(), 1U);
    EXPECT_TRUE(hasOnly(*Memories[1 - Victim], 0, 65536, 0x5A));
    EXPECT_EQ(Plan->Tables[0].State, SizeState::Unchanged);
    EXPECT_EQ(Target.getTableInstances()[0]->getSize(), 1U);
  }
#endif
}

TEST(CoredumpTest, RestoreAllocationFailures) {
  // Test a failure of each allocation of a restore.
  //
  //   1.  A whole restore.
  //   2.  The log of a partial one.
  COREDUMP_TEST_NEEDS_FAILING_NEW();
  Subprocess::runWithPendingModules([] {
    CoredumpState State;
    Bytes Content;
    const auto Path = writeMixedDump(State, Content);

    // A whole restore.
    for (const bool KeepFailing : {false, true}) {
      SCOPED_TRACE(KeepFailing);
      MixedModules Target(State.Conf);
      const auto Targets = Target.get();
      const auto Before = Target.getState();
      const Coredump::RestoreRequest Req{Targets, Path};
      int64_t Allowed = 0;
      for (bool Done = false; !Done; ++Allowed) {
        SCOPED_TRACE(Allowed);
        ErrCode Error = ErrCode::Value::Success;
        {
          NewState Failing;
          Failing.Allowed = Allowed;
          Failing.KeepFailing = KeepFailing;
          const AllocationScope Scope(Failing);
          const auto Res = Coredump::restore(Req);
          Done = Res.has_value();
          if (!Res) {
            Error = Res.error();
          }
        }
        EXPECT_EQ(Error, Done ? ErrCode::Value::Success
                              : ErrCode::Value::CoredumpAllocationFailed);
        ASSERT_EQ(Target.getState(), Done ? Content : Before);
      }
      EXPECT_GT(Allowed, 10);
    }

    // The log of a partial one.
    ModuleInstance Source("source"), Target("target");
    addMemory(Source, "m", 3, 4);
    addTable(Source, "t", 2, 4);
    auto &Shared = addMemory(Target, "m", 1, 4, true);
    addTable(Target, "t", 1, 4);
    const auto SharedPath = writeDump(State, capture({&Source}));
    auto &Ctrl = getController();
    const std::array Targets{&Target};
    for (const int64_t Allowed : {0, 1, 2, 3}) {
      SCOPED_TRACE(Allowed);
      auto Plan = Coredump::Detail::preflight({Targets, SharedPath}, Ctrl);
      ASSERT_TRUE(Plan);
      Plan->Tables[0].Refs.resize(5);
      // Only the first run grows the memory, so the others start from a state
      // that says so.
      Plan->Memories[0].State = SizeState::Grown;
      NewState Failing;
      Failing.Allowed = Allowed;
      Failing.KeepFailing = true;
      ErrCode Error = ErrCode::Value::Success;
      {
        const AllocationScope Scope(Failing);
        const auto Res = Coredump::Detail::applyPlan(*Plan, Ctrl);
        if (!Res) {
          Error = Res.error();
        }
      }
      EXPECT_EQ(Error, ErrCode::Value::RestorePartial);
      EXPECT_EQ(Shared.getPageSize(), 3U);
    }
  });
}

TEST(CoredumpTest, RestoreUnderAddressLimit) {
  // Test a restore that grows a memory and then has no address space for a
  // large table. The limit rises until the restore has enough, so the failure
  // is first in the preflight and then in the grow.
#if WASMEDGE_OS_LINUX
  if (!Subprocess::hasAddressSpaceLimit()) {
    GTEST_SKIP() << "the sanitizer maps more than the address space limit";
  }
  for (const bool IsShared : {false, true}) {
    SCOPED_TRACE(IsShared);
    const auto Child = Subprocess::runChild(
        [IsShared] {
          constexpr uint32_t kSize = 1 << 16;
          constexpr size_t kTables = 8;
          CoredumpState State;
          std::filesystem::path Path;
          {
            ModuleInstance Source("source");
            addMemory(Source, "m", 3, 4);
            for (size_t I = 0; I < kTables; ++I) {
              addTable(Source, "t" + std::to_string(I), kSize, kSize);
            }
            Path = writeDump(State, capture({&Source}));
          }
          auto &Ctrl = getController();
          int InPreflight = 0, InGrow = 0;
          for (uint64_t Room = 0;; Room += UINT64_C(1) << 18) {
            ModuleInstance Target("target");
            auto &Mem = addMemory(Target, "m", 1, 4, IsShared);
            fill(Mem, 0xAA);
            for (size_t I = 0; I < kTables; ++I) {
              addTable(Target, "t" + std::to_string(I), 1, kSize);
            }
            const std::array Targets{&Target};
            Subprocess::ChildLimits Limits;
            Limits.AddressSpace = Room;
            EXPECT_TRUE(Subprocess::Detail::applyLimits(Limits));
            // A separate preflight tells which phase fails. The freed memory
            // stays in the process, so one call of the two can fail alone.
            auto Plan = Coredump::Detail::preflight({Targets, Path}, Ctrl);
            const bool HasPlan = Plan.has_value();
            const auto Res = HasPlan ? Coredump::Detail::applyPlan(*Plan, Ctrl)
                                     : Unexpect(Plan.error());
            Plan = Unexpect(ErrCode::Value::Success);
            const auto Whole = Coredump::restore({Targets, Path});
            EXPECT_TRUE(Subprocess::raiseLimit(RLIMIT_AS));
            const size_t Tables = Target.getTableInstances().size();
            for (size_t I = 0; I < Tables; ++I) {
              EXPECT_EQ(Target.getTableInstances()[I]->getSize(),
                        Res || Whole ? kSize : 1U);
            }
            if (Whole) {
              EXPECT_EQ(Mem.getPageSize(), 3U);
              EXPECT_TRUE(hasOnly(Mem, 0, Mem.getSize(), 0));
              if (Res) {
                break;
              }
              continue;
            }
            if (Res) {
              continue;
            }
            EXPECT_TRUE(hasOnly(Mem, 0, 65536, 0xAA));
            if (!HasPlan) {
              // Under the lowest limits, the file does not map.
              EXPECT_TRUE(Res.error() ==
                              ErrCode::Value::CoredumpAllocationFailed ||
                          Res.error() == ErrCode::Value::IllegalPath);
              ++InPreflight;
            } else if (IsShared) {
              EXPECT_EQ(Res.error(), ErrCode::Value::RestorePartial);
              EXPECT_EQ(Mem.getPageSize(), 3U);
              ++InGrow;
            } else {
              EXPECT_EQ(Res.error(), ErrCode::Value::CoredumpAllocationFailed);
              EXPECT_EQ(Mem.getPageSize(), 1U);
              ++InGrow;
            }
          }
          EXPECT_GT(InPreflight, 0);
          EXPECT_GT(InGrow, 0);
          return 0;
        },
        120s);
    EXPECT_FALSE(Child.TimedOut);
    EXPECT_EQ(Child.ExitCode, 0) << Child.Output;
  }
#else
  GTEST_SKIP() << "the address space limit needs Linux";
#endif
}

TEST(CoredumpTest, RestoreEmptyDump) {
  // Test a dump with no table, memory, and global.
  CoredumpState State;
  ModuleInstance Source("source"), Target("target");
  const auto Path = writeDump(State, capture({&Source}));
  const std::array Targets{&Target};
  EXPECT_TRUE(Coredump::restore({Targets, Path}));
  auto &Ctrl = getController();
  auto Plan = Coredump::Detail::preflight({Targets, Path}, Ctrl);
  ASSERT_TRUE(Plan);
  EXPECT_TRUE(Plan->Memories.empty());
  EXPECT_TRUE(Plan->Tables.empty());
  EXPECT_TRUE(Plan->Globals.empty());
  EXPECT_FALSE(Plan->Committed);
  EXPECT_TRUE(Coredump::Detail::applyPlan(*Plan, Ctrl));
  EXPECT_TRUE(Plan->Committed);
}

TEST(CoredumpTest, OmittedMemoryMarker) {
  // Test the list of the omitted memories.
  //
  //   1.  Capture.
  //   2.  Refused restores.
  //   3.  An empty list.
  CoredumpState State;
  ModuleInstance Source("source"), Target("target");
  Guest Wasm(State.Conf, CoredumpReadBackWasm);
  for (auto *const Mod : {&Source, &Target}) {
    auto &Shared = addMemory(*Mod, "shared", 1, 4, true);
    ASSERT_TRUE(Shared.growPage(1));
    fill(Shared, 0x11);
    fill(addMemory(*Mod, "plain", 1, 4), 0x22);
    addTable(*Mod, "t", Mod == &Source ? 3 : 1, 4);
  }

  // Capture.
  for (const bool ForWasmgdb : {false, true}) {
    for (const auto Window :
         {GC::ExclusiveState::Stopping, GC::ExclusiveState::HostReader}) {
      const bool Omits = Window == GC::ExclusiveState::Stopping;
      SCOPED_TRACE(ForWasmgdb);
      SCOPED_TRACE(Omits);
      const auto Dump = capture({&Source}, ForWasmgdb, Window);
      ASSERT_TRUE(Dump);
      const auto &Memories = Dump->getMemorySection().getContent();
      ASSERT_EQ(Memories.size(), 2U);
      EXPECT_TRUE(Memories[0].getLimit().isShared());
      EXPECT_EQ(Memories[0].getLimit().getMin(), 2U);
      EXPECT_FALSE(Memories[1].getLimit().isShared());
      std::array<size_t, 2> Sizes{};
      for (const auto &Seg : Dump->getDataSection().getContent()) {
        Sizes[Seg.getIdx()] += Seg.getData().size();
      }
      EXPECT_EQ(Sizes[0], Omits ? 0U : 2 * 65536U);
      EXPECT_EQ(Sizes[1], 65536U);
      const auto *Section = findCustomSection(*Dump, "wasmedge.memories"sv);
      ASSERT_EQ(Section != nullptr, Omits);
      if (Omits) {
        CoredumpReader Reader(Section->getContent());
        EXPECT_EQ(Reader.readU32(), Coredump::kMemoriesVersion);
        EXPECT_EQ(Reader.readU32(), 1U);
        EXPECT_EQ(Reader.readU32(), 0U);
        EXPECT_FALSE(Reader.isFailed());
        EXPECT_TRUE(Reader.isEnd());
      }
    }
  }
  const auto Plain = capture({Wasm.get()}, false, GC::ExclusiveState::Stopping);
  ASSERT_TRUE(Plain);
  EXPECT_EQ(findCustomSection(*Plain, "wasmedge.memories"sv), nullptr);

  // Refused restores. The target has segments that the dump dropped.
  Guest Changed(State.Conf, CoredumpReadBackWasm);
  ASSERT_TRUE(Changed.VM.execute("setup"sv));
  const auto Omitted =
      capture({&Source, Changed.get()}, false, GC::ExclusiveState::Stopping);
  ASSERT_TRUE(Omitted);
  const std::array Targets{&Target, Wasm.get()};
  const auto Before = encode(capture({&Target, Wasm.get()}));
  using Edit = std::function<void(AST::Module &)>;
  const auto Get = [](AST::Module &D) -> Bytes & {
    return getCustom(D, "wasmedge.memories");
  };
  const std::vector<std::pair<ErrCode::Value, Edit>> Cases{
      {ErrCode::Value::CoredumpUnsupported, [](auto &) {}},
      {ErrCode::Value::CoredumpUnsupported,
       [](auto &D) { D.getCustomSections().pop_back(); }},
      // The marker refuses the dump also without the shared flag.
      {ErrCode::Value::CoredumpUnsupported,
       [](auto &D) {
         D.getMemorySection().getContent()[0] = AST::MemoryType(2, 4);
       }},
      {ErrCode::Value::CoredumpMalformed, [&](auto &D) { Get(D)[0] = 2; }},
      {ErrCode::Value::CoredumpMalformed, [&](auto &D) { Get(D)[2] = 9; }},
      {ErrCode::Value::CoredumpMalformed,
       [&](auto &D) { Get(D).push_back(0); }},
      {ErrCode::Value::CoredumpMalformed, [&](auto &D) { Get(D).pop_back(); }},
      {ErrCode::Value::CoredumpMalformed, [](auto &D) {
         D.getCustomSections().push_back(D.getCustomSections().back());
       }}};
  for (size_t I = 0; I < Cases.size(); ++I) {
    SCOPED_TRACE(I);
    auto Dump = *Omitted;
    Cases[I].second(Dump);
    const auto Path = writeDump(State, Dump);
    const auto Res = Coredump::restore({Targets, Path});
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), Cases[I].first);
    EXPECT_EQ(encode(capture({&Target, Wasm.get()})), Before);
  }

  // An empty list.
  auto Empty = *Plain;
  AST::CustomSection Section;
  Section.setName("wasmedge.memories"sv);
  Section.getContent() = {static_cast<Byte>(Coredump::kMemoriesVersion), 0};
  Section.setStartOffset(5);
  Empty.getCustomSections().push_back(Section);
  const std::array WasmTarget{Wasm.get()};
  EXPECT_TRUE(Coredump::restore({WasmTarget, writeDump(State, Empty)}));
}

TEST(CoredumpTest, CaptureMatchesGenerate) {
  // Test that a capture gives the bytes of a generated dump.
  //
  //   1.  Modules with references and shared instances.
  //   2.  Frames with locals.
  //   3.  Requests with no module.
  Subprocess::runWithPendingModules([] {
    CoredumpState State;
    const auto Compare = [&State](Coredump::Request Req) {
      for (const bool ForWasmgdb : {false, true}) {
        SCOPED_TRACE(ForWasmgdb);
        Req.ForWasmgdb = ForWasmgdb;
        Req.Path = State.Dir /
                   ("state-"s + std::to_string(++State.Generated) + ".core");
        ASSERT_TRUE(Coredump::generate(Req));
        const auto Expected = Loader::Loader::loadFile(Req.Path);
        ASSERT_TRUE(Expected);
        for (const auto Window :
             {GC::ExclusiveState::HostReader, GC::ExclusiveState::Stopping}) {
          EXPECT_EQ(encode(Coredump::captureModule(Req, Window)), *Expected);
        }
      }
    };

    // Modules with references and shared instances.
    {
      State.Conf.addProposal(Proposal::GC);
      State.Conf.addProposal(Proposal::FunctionReferences);
      State.VM = std::make_unique<WasmEdge::VM::VM>(State.Conf);
      ASSERT_TRUE(State.VM->registerModule("owner", CoredumpTypeOwnerWasm));
      ASSERT_TRUE(State.VM->loadWasm(CoredumpTypeImporterWasm));
      ASSERT_TRUE(State.VM->validate());
      ASSERT_TRUE(State.VM->instantiate());
      ASSERT_TRUE(State.VM->execute("owner", "setup"));
      MixedModules Mixed(State.Conf);
      Mixed.change();
      // A function of no module in the dump.
      ASSERT_TRUE(Mixed.GrownTable->setRefAddr(
          1, RefVariant::makeFunc(State.VM->getStoreManager()
                                      .findModule("owner"sv)
                                      ->getFunctionInstances()[0])));
      const auto *const Importer = State.VM->getActiveModule();
      const auto *const Owner =
          State.VM->getStoreManager().findModule("owner"sv);
      for (const auto &Modules :
           {ConstModules{Mixed.Wasm.get()},
            ConstModules{&Mixed.Host, Mixed.Wasm.get(), &Mixed.Host},
            ConstModules{Importer}, ConstModules{Importer, nullptr, Owner},
            ConstModules{Owner, Importer, &Mixed.Host, Mixed.Wasm.get()}}) {
        Coredump::Request Req;
        Req.Modules = Modules;
        ASSERT_NO_FATAL_FAILURE(Compare(Req));
      }
    }
    // Frames with locals.
    {
      Guest Wasm(State.Conf, CoredumpWasm), Other(State.Conf, CoredumpModuleB);
      const auto Functions = Wasm.get()->getFunctionInstances();
      const auto &Inner = Functions[0]->getInstrs();
      const auto &Outer = Functions[1]->getInstrs();
      Runtime::StackManager Stack;
      Stack.pushFrame(nullptr, AST::Instruction());
      Stack.pushFrame(Wasm.get(), AST::Instruction());
      Stack.push(uint32_t(0x4522f0));
      Stack.push(uint64_t(1));
      Stack.push(2.5F);
      Stack.push(3.5);
      Stack.push(uint128_t(5U));
      Stack.pushFrame(Wasm.get(), std::next(Outer.begin(), 5), 5, 1);
      Stack.push(uint32_t(7));
      const std::array Modules{
          static_cast<const ModuleInstance *>(Other.get())};
      const std::array<AST::Instruction, 3> Counters{
          std::next(Inner.begin(), 3), Inner.begin(), AST::Instruction()};
      for (const auto PC : Counters) {
        Coredump::Request Req;
        Req.Modules = Modules;
        Req.Stack = &Stack;
        Req.PC = PC;
        ASSERT_NO_FATAL_FAILURE(Compare(Req));
      }
    }
    // Requests with no module.
    for (const auto &Modules : {ConstModules{}, ConstModules{nullptr}}) {
      const auto Dump = capture(Modules);
      ASSERT_FALSE(Dump);
      EXPECT_EQ(Dump.error(), ErrCode::Value::IllegalPath);
    }
  });
}

TEST(CoredumpTest, StaleFunctionIsMissing) {
  // Test a table entry of a deleted function whose slot has a function of a
  // captured module.
  CoredumpState State;
  ModuleInstance Host("host"sv);
  auto &Table = addTable(Host, "t"sv, 2, 2);
  auto Func = Runtime::Instance::FunctionInstance::create(
      std::make_unique<SpecTestPrint>());
  ASSERT_TRUE(Func);
  const auto Slot = Runtime::RefHeap::getSlotOffset(Func->getOffset());
  ASSERT_TRUE(Table.setRefAddr(0, RefVariant::makeFunc(Func->get())));
  Func->reset();
  Func = Runtime::Instance::FunctionInstance::create(
      std::make_unique<SpecTestPrint>());
  ASSERT_TRUE(Func);
  ASSERT_EQ(Runtime::RefHeap::getSlotOffset(Func->getOffset()), Slot);
  ASSERT_TRUE(Table.setRefAddr(1, RefVariant::makeFunc(Func->get())));
  ASSERT_TRUE(Host.addHostFunc("f"sv, std::move(*Func)));

  const ConstModules Modules{&Host};
  Coredump::Request Req;
  Req.Modules = Modules;
  AST::Module Generated;
  ASSERT_NO_FATAL_FAILURE(State.generate(Req, Generated));
  auto Captured = capture(Modules);
  ASSERT_TRUE(Captured);
  for (const auto *Mod : {&Generated, &*Captured}) {
    SCOPED_TRACE(Mod == &Generated ? "generate" : "capture");
    const auto *Section = findCustomSection(*Mod, "wasmedge.tables"sv);
    ASSERT_NE(Section, nullptr);
    CoredumpReader Tables(Section->getContent());
    EXPECT_EQ(Tables.readU32(), 1U);
    EXPECT_EQ(Tables.readU32(), 1U);
    Tables.expectType(Table.getTableType());
    EXPECT_EQ(Tables.readU64(), 2U);
    EXPECT_EQ(Tables.readU32(), 2U);
    EXPECT_EQ(Tables.readRef(),
              (std::array<uint32_t, 3>{Coredump::kRefMissing, 0, 0}));
    EXPECT_EQ(Tables.readRef(),
              (std::array<uint32_t, 3>{Coredump::kRefFunction, 0, 0}));
    EXPECT_FALSE(Tables.isFailed());
    EXPECT_TRUE(Tables.isEnd());
  }
}

TEST(CoredumpTest, WindowsCallNoOperatorNew) {
  // Test that a thread with the exclusive token neither allocates nor frees
  // through the operators, in a capture with a stack and in the phases of a
  // restore.
  COREDUMP_TEST_NEEDS_NEW();
  Subprocess::runWithPendingModules([] {
    CoredumpState State;
    Bytes Content;
    const auto Path = writeMixedDump(State, Content);
    auto &Ctrl = getController();
    NewState Watching;
    Watching.Watched = &Ctrl;

    // The count works.
    {
      const AllocationScope Scope(Watching);
      const auto Window =
          GC::ExclusiveWindow::enter(Ctrl, GC::ExclusiveState::HostReader);
      ASSERT_TRUE(Window);
      ::operator delete(::operator new(1));
      EXPECT_EQ(Scope.getCallsInWindow(), 2U);
    }
    // Capture, with the frames and the locals of a stack.
    MixedModules Target(State.Conf);
    Runtime::StackManager Stack;
    Stack.push(uint32_t(1));
    Stack.pushFrame(Target.Wasm.get(), AST::Instruction(), 1);
    for (const auto Window :
         {GC::ExclusiveState::HostReader, GC::ExclusiveState::Stopping}) {
      const ConstModules Modules{Target.Wasm.get(), &Target.Host};
      Coredump::Request Req;
      Req.Modules = Modules;
      Req.Stack = &Stack;
      Req.PC =
          Target.Wasm.get()->getFunctionInstances()[3]->getInstrs().begin();
      const AllocationScope Scope(Watching);
      const auto Dump = Coredump::captureModule(Req, Window);
      ASSERT_TRUE(Dump);
      CoredumpReader Reader(
          findCustomSection(*Dump, "corestack"sv)->getContent());
      EXPECT_EQ(Reader.readByte(), 0U);
      EXPECT_EQ(Reader.readName(), "main"s);
      EXPECT_EQ(Reader.readU32(), 1U);
      EXPECT_GT(Scope.getNews(), 0U);
      EXPECT_EQ(Scope.getCallsInWindow(), 0U);
    }
    // Restore. The phases after the preflight call no operator at all.
    const auto Targets = Target.get();
    {
      auto Plan = Coredump::Detail::preflight({Targets, Path}, Ctrl);
      ASSERT_TRUE(Plan);
      const AllocationScope Scope(Watching);
      EXPECT_TRUE(Coredump::Detail::applyPlan(*Plan, Ctrl));
      EXPECT_EQ(Scope.getNews(), 0U);
      EXPECT_EQ(Scope.getCallsInWindow(), 0U);
    }
    EXPECT_EQ(Target.getState(), Content);
  });
}

// The table that grows in an allocation of a capture, and the number of that
// allocation.
TableInstance *GrowingTable = nullptr;
uint64_t GrowAt = 0;

TEST(CoredumpTest, CaptureReservesAgain) {
  // Test a table that grows between the windows of a capture. The capture
  // reserves again, and gives up if the table grows each time.
  COREDUMP_TEST_NEEDS_NEW();
  // One grow above the margin, in each allocation in turn. The dump has one of
  // the two sizes.
  bool Grew = true;
  for (GrowAt = 1; Grew; ++GrowAt) {
    SCOPED_TRACE(GrowAt);
    ModuleInstance Mod("grower");
    GrowingTable = &addTable(Mod, "t", 1000, 1 << 20);
    const ConstModules Modules{&Mod};
    NewState Growing;
    Growing.OnNew = [] {
      if (Allocations.News == GrowAt) {
        EXPECT_TRUE(GrowingTable->growTable(1000));
      }
    };
    Expect<AST::Module> Dump;
    {
      const AllocationScope Scope(Growing);
      Dump = capture(Modules);
    }
    ASSERT_TRUE(Dump);
    const auto &Tables = Dump->getTableSection().getContent();
    ASSERT_EQ(Tables.size(), 1U);
    const uint64_t Size = Tables[0].getTableType().getLimit().getMin();
    EXPECT_TRUE(Size == 1000 || Size == 2000) << Size;
    Grew = GrowingTable->getSize() != 1000;
  }
  EXPECT_GT(GrowAt, 10U);
  // A grow each time.
  {
    ModuleInstance Mod("grower");
    GrowingTable = &addTable(Mod, "t", 1000, 1 << 20);
    const ConstModules Modules{&Mod};
    NewState Growing;
    Growing.OnNew = [] { EXPECT_TRUE(GrowingTable->growTable(1000)); };
    ErrCode Error = ErrCode::Value::Success;
    {
      const AllocationScope Scope(Growing);
      const auto Dump = capture(Modules);
      if (!Dump) {
        Error = Dump.error();
      }
    }
    EXPECT_EQ(Error, ErrCode::Value::CoredumpAllocationFailed);
  }
  GrowingTable = nullptr;
}

// Add a table, a memory, and a global.
void addInstances(ModuleInstance &Mod, std::string_view Name) {
  addTable(Mod, Name, 1, 1);
  addMemory(Mod, Name, 1, 1);
  EXPECT_TRUE(Mod.addHostGlobal(
      Name, std::make_unique<GlobalInstance>(
                AST::GlobalType(TypeCode::I32, ValMut::Const), uint32_t(1))));
}

// The module that gets more instances during a capture.
ModuleInstance *ExtendedModule = nullptr;

TEST(CoredumpTest, CaptureIgnoresLateInstances) {
  // Test a host module that gets a table, a memory, and a global after the
  // capture numbered the instances. The dump has only the earlier ones, and the
  // ranges of the next module do not move.
  COREDUMP_TEST_NEEDS_NEW();
  for (const bool ForWasmgdb : {false, true}) {
    SCOPED_TRACE(ForWasmgdb);
    ModuleInstance First("first"), Second("second");
    addInstances(First, "a");
    addInstances(Second, "a");
    const ConstModules Modules{&First, &Second};
    const auto Before = encode(capture(Modules, ForWasmgdb));
    ExtendedModule = &First;
    NewState Extending;
    // The capture has a DriverScope from the end of the numbering to the copy.
    Extending.OnNew = [] {
      if (ExtendedModule != nullptr &&
          getController().*getMember(DriversTag()) != nullptr) {
        addInstances(*std::exchange(ExtendedModule, nullptr), "b");
      }
    };
    Expect<AST::Module> Dump;
    {
      const AllocationScope Scope(Extending);
      Dump = capture(Modules, ForWasmgdb);
    }
    EXPECT_EQ(First.getTableInstances().size(), 2U);
    EXPECT_EQ(encode(Dump), Before);
  }
  ExtendedModule = nullptr;
}

TEST(CoredumpTest, CaptureAllocationFailures) {
  // Test a failure of each allocation of a capture.
  COREDUMP_TEST_NEEDS_FAILING_NEW();
  Subprocess::runWithPendingModules([] {
    CoredumpState State;
    MixedModules Source(State.Conf);
    Source.change();
    const auto Expected = Source.getState();
    Runtime::StackManager Stack;
    Stack.push(uint32_t(1));
    Stack.pushFrame(Source.Wasm.get(), AST::Instruction(), 1);
    const ConstModules Modules{Source.Wasm.get(), &Source.Host};
    Coredump::Request Req;
    Req.Modules = Modules;
    Req.Stack = &Stack;
    Req.PC = Source.Wasm.get()->getFunctionInstances()[3]->getInstrs().begin();
    for (const bool KeepFailing : {false, true}) {
      SCOPED_TRACE(KeepFailing);
      int64_t Allowed = 0;
      for (bool Done = false; !Done; ++Allowed) {
        NewState Failing;
        Failing.Allowed = Allowed;
        Failing.KeepFailing = KeepFailing;
        ErrCode Error = ErrCode::Value::Success;
        {
          const AllocationScope Scope(Failing);
          const auto Dump =
              Coredump::captureModule(Req, GC::ExclusiveState::HostReader);
          Done = Dump.has_value();
          if (!Dump) {
            Error = Dump.error();
          }
        }
        ASSERT_EQ(Error, Done ? ErrCode::Value::Success
                              : ErrCode::Value::CoredumpAllocationFailed)
            << Allowed;
      }
      EXPECT_GT(Allowed, 10);
    }
    EXPECT_EQ(Source.getState(), Expected);
  });
}

TEST(CoredumpTest, RefusedAfterShutdown) {
  // Test the calls after the shutdown of the collector. Each one gives the
  // error of a late call and changes nothing.
#if !WASMEDGE_OS_WINDOWS
  // The functions of both guests are in tables of the hosts, or were checked
  // for them, so the guests stay pending.
  Subprocess::runWithPendingModules(
      [] {
        CoredumpState State;
        Bytes Content;
        const auto Path = writeMixedDump(State, Content);
        MixedModules Target(State.Conf);
        const auto Targets = Target.get();
        auto &Ctrl = getController();
        auto Plan = Coredump::Detail::preflight({Targets, Path}, Ctrl);
        EXPECT_TRUE(Plan);
        Ctrl.shutdown();
        const auto Applied = Coredump::Detail::applyPlan(*Plan, Ctrl);
        EXPECT_FALSE(Applied);
        EXPECT_EQ(Applied.error(), ErrCode::Value::RuntimeInitFailed);
        EXPECT_FALSE(Plan->Committed);
        const auto Restored = Coredump::restore({Targets, Path});
        EXPECT_FALSE(Restored);
        EXPECT_EQ(Restored.error(), ErrCode::Value::RuntimeInitFailed);
        // The check is before the preflight, which refuses the path.
        const auto Missing =
            Coredump::restore({Targets, State.Dir / "missing.core"});
        EXPECT_FALSE(Missing);
        EXPECT_EQ(Missing.error(), ErrCode::Value::RuntimeInitFailed);
        const auto Dump = capture({&Target.Host});
        EXPECT_FALSE(Dump);
        EXPECT_EQ(Dump.error(), ErrCode::Value::RuntimeInitFailed);
        EXPECT_EQ(Target.Grown->getPageSize(), 1U);
        EXPECT_EQ(Target.Shrunk->getPageSize(), 3U);
        EXPECT_EQ(Target.GrownTable->getSize(), 1U);
        EXPECT_EQ(Target.ShrunkTable->getSize(), 6U);
        EXPECT_TRUE(hasOnly(*Target.Shrunk, 65000, 66000, 0x22));
      },
      60s);
#else
  GTEST_SKIP() << "the child process needs POSIX";
#endif
}

TEST(CoredumpTest, ShutdownDuringRestore) {
  // Test a shutdown of the collector after the restore changed a size.
  //
  //   1.  In a grow. The commit window is refused, and nothing is undone.
  //   2.  In the first shrink. The second shrink is refused.
  //   3.  In a memory grow of Coredump::restore. The table grow after it is
  //       refused, and the restore gives RestorePartial.
#if defined(COREDUMP_TEST_MMAP)
  const auto Run = [](bool InShrink) {
    CoredumpState State;
    ModuleInstance Source("source"), Target("target");
    for (const auto *const Name : {"m0", "m1"}) {
      fill(addMemory(Source, Name, InShrink ? 1 : 3, 4), 0x11);
      fill(addMemory(Target, Name, InShrink ? 3 : 1, 4), 0x5A);
    }
    const auto Memories = Target.getMemoryInstances();
    const std::array Targets{&Target};
    auto &Ctrl = getController();
    auto Plan = Coredump::Detail::preflight(
        {Targets, writeDump(State, capture({&Source}))}, Ctrl);
    EXPECT_TRUE(Plan);
    // The grow of the last memory is the last one.
    const auto &Watched = *Memories[InShrink ? 0 : 1];
    int Calls = 0;
    OnMap = [&](const void *Addr, int Prot) {
      if ((Prot == PROT_NONE) == InShrink && isInMemory(Watched, Addr)) {
        ++Calls;
        Ctrl.shutdown();
      }
      return true;
    };
    const auto Res = Coredump::Detail::applyPlan(*Plan, Ctrl);
    OnMap = nullptr;
    EXPECT_EQ(Calls, 1);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::RestorePartial);
    EXPECT_EQ(Plan->Committed, InShrink);
    if (InShrink) {
      EXPECT_EQ(Plan->Memories[0].State, SizeState::AtTarget);
      EXPECT_EQ(Memories[0]->getPageSize(), 1U);
      EXPECT_EQ(Plan->Memories[1].State, SizeState::Larger);
      EXPECT_EQ(Memories[1]->getPageSize(), 3U);
      EXPECT_TRUE(hasOnly(*Memories[0], 0, 65536, 0x11));
      EXPECT_TRUE(hasOnly(*Memories[1], 0, 65536, 0x11));
      EXPECT_TRUE(hasOnly(*Memories[1], 65536, 3 * 65536, 0x5A));
    } else {
      for (size_t I = 0; I < 2; ++I) {
        EXPECT_EQ(Plan->Memories[I].State, SizeState::Grown);
        EXPECT_EQ(Memories[I]->getPageSize(), 3U);
        EXPECT_TRUE(hasOnly(*Memories[I], 0, 65536, 0x5A));
        EXPECT_TRUE(hasOnly(*Memories[I], 65536, 3 * 65536, 0));
      }
    }
    return 0;
  };
  for (const bool InShrink : {false, true}) {
    SCOPED_TRACE(InShrink);
    const auto Res = Subprocess::runChild([&] { return Run(InShrink); }, 60s);
    EXPECT_FALSE(Res.TimedOut);
    EXPECT_EQ(Res.ExitCode, 0) << Res.Output;
  }
  // Case 3.
  const auto Res = Subprocess::runChild(
      [] {
        CoredumpState State;
        ModuleInstance Source("source"), Target("target");
        fill(addMemory(Source, "m", 3, 4), 0x11);
        addTable(Source, "t", 3, 4);
        auto &Memory = addMemory(Target, "m", 1, 4);
        fill(Memory, 0x5A);
        auto &Table = addTable(Target, "t", 1, 4);
        const std::array Targets{&Target};
        auto &Ctrl = getController();
        const auto Path = writeDump(State, capture({&Source}));
        int Calls = 0;
        OnMap = [&](const void *Addr, int Prot) {
          if (Prot != PROT_NONE && isInMemory(Memory, Addr)) {
            ++Calls;
            Ctrl.shutdown();
          }
          return true;
        };
        const auto Restored = Coredump::restore({Targets, Path});
        OnMap = nullptr;
        EXPECT_EQ(Calls, 1);
        EXPECT_FALSE(Restored);
        EXPECT_EQ(Restored.error(), ErrCode::Value::RestorePartial);
        EXPECT_EQ(Memory.getPageSize(), 3U);
        EXPECT_TRUE(hasOnly(Memory, 0, 65536, 0x5A));
        EXPECT_EQ(Table.getSize(), 1U);
        return 0;
      },
      60s);
  EXPECT_FALSE(Res.TimedOut);
  EXPECT_EQ(Res.ExitCode, 0) << Res.Output;
#else
  GTEST_SKIP() << "the test needs its own mmap on 64-bit Linux";
#endif
}

// (module
//   (import "env" "table" (table $t 1 100000 funcref))
//   (import "env" "memory" (memory $m 1 256))
//   (import "env" "global" (global $g (mut funcref)))
//   (elem declare func $f)
//   (func $f (export "f"))
//   (func (export "trap") unreachable)
//   (func (export "grow-table") (param $n i32)
//     (loop $l
//       (drop (table.grow $t (ref.func $f) (i32.const 1)))
//       (table.set $t (i32.const 0) (ref.null func))
//       (table.set $t (i32.const 0) (ref.func $f))
//       (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1))))))
//   (func (export "grow-memory") (param $n i32) (local $p i32)
//     (loop $l
//       (local.set $p (memory.grow (i32.const 1)))
//       (memory.fill (i32.mul (local.get $p) (i32.const 65536))
//         (local.get $p) (i32.const 65536))
//       (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))))
const std::array<Byte, 207> RacerWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x60,
    0x00, 0x00, 0x60, 0x01, 0x7f, 0x00, 0x02, 0x30, 0x03, 0x03, 0x65, 0x6e,
    0x76, 0x05, 0x74, 0x61, 0x62, 0x6c, 0x65, 0x01, 0x70, 0x01, 0x01, 0xa0,
    0x8d, 0x06, 0x03, 0x65, 0x6e, 0x76, 0x06, 0x6d, 0x65, 0x6d, 0x6f, 0x72,
    0x79, 0x02, 0x01, 0x01, 0x80, 0x02, 0x03, 0x65, 0x6e, 0x76, 0x06, 0x67,
    0x6c, 0x6f, 0x62, 0x61, 0x6c, 0x03, 0x70, 0x01, 0x03, 0x05, 0x04, 0x00,
    0x00, 0x01, 0x01, 0x07, 0x27, 0x04, 0x01, 0x66, 0x00, 0x00, 0x04, 0x74,
    0x72, 0x61, 0x70, 0x00, 0x01, 0x0a, 0x67, 0x72, 0x6f, 0x77, 0x2d, 0x74,
    0x61, 0x62, 0x6c, 0x65, 0x00, 0x02, 0x0b, 0x67, 0x72, 0x6f, 0x77, 0x2d,
    0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x00, 0x03, 0x09, 0x05, 0x01, 0x03,
    0x00, 0x01, 0x00, 0x0a, 0x52, 0x04, 0x02, 0x00, 0x0b, 0x03, 0x00, 0x00,
    0x0b, 0x22, 0x00, 0x03, 0x40, 0xd2, 0x00, 0x41, 0x01, 0xfc, 0x0f, 0x00,
    0x1a, 0x41, 0x00, 0xd0, 0x70, 0x26, 0x00, 0x41, 0x00, 0xd2, 0x00, 0x26,
    0x00, 0x20, 0x00, 0x41, 0x01, 0x6b, 0x22, 0x00, 0x0d, 0x00, 0x0b, 0x0b,
    0x26, 0x01, 0x01, 0x7f, 0x03, 0x40, 0x41, 0x01, 0x40, 0x00, 0x21, 0x01,
    0x20, 0x01, 0x41, 0x80, 0x80, 0x04, 0x6c, 0x20, 0x01, 0x41, 0x80, 0x80,
    0x04, 0xfc, 0x0b, 0x00, 0x20, 0x00, 0x41, 0x01, 0x6b, 0x22, 0x00, 0x0d,
    0x00, 0x0b, 0x0b};

// (module
//   (import "env" "shared" (memory 1 1 shared))
//   (func (export "trap") unreachable)
//   (func (export "write") (param $n i32)
//     (loop $l
//       (i32.store (i32.const 0) (local.get $n))
//       (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))))
const std::array<Byte, 88> SharedWriterWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02,
    0x60, 0x00, 0x00, 0x60, 0x01, 0x7f, 0x00, 0x02, 0x10, 0x01, 0x03,
    0x65, 0x6e, 0x76, 0x06, 0x73, 0x68, 0x61, 0x72, 0x65, 0x64, 0x02,
    0x03, 0x01, 0x01, 0x03, 0x03, 0x02, 0x00, 0x01, 0x07, 0x10, 0x02,
    0x04, 0x74, 0x72, 0x61, 0x70, 0x00, 0x00, 0x05, 0x77, 0x72, 0x69,
    0x74, 0x65, 0x00, 0x01, 0x0a, 0x1b, 0x02, 0x03, 0x00, 0x00, 0x0b,
    0x15, 0x00, 0x03, 0x40, 0x41, 0x00, 0x20, 0x00, 0x36, 0x02, 0x00,
    0x20, 0x00, 0x41, 0x01, 0x6b, 0x22, 0x00, 0x0d, 0x00, 0x0b, 0x0b};

// (module
//   (type $s (struct (field i32)))
//   (global $g (export "g") (mut anyref) (ref.null any))
//   (func (export "keep")
//     (global.set $g (struct.new $s (i32.const 7)))
//     unreachable)
//   (func (export "clear") (global.set $g (ref.null any))))
const std::array<Byte, 74> KeepWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02,
    0x5f, 0x01, 0x7f, 0x00, 0x60, 0x00, 0x00, 0x03, 0x03, 0x02, 0x01,
    0x01, 0x06, 0x06, 0x01, 0x6e, 0x01, 0xd0, 0x6e, 0x0b, 0x07, 0x14,
    0x03, 0x01, 0x67, 0x03, 0x00, 0x04, 0x6b, 0x65, 0x65, 0x70, 0x00,
    0x00, 0x05, 0x63, 0x6c, 0x65, 0x61, 0x72, 0x00, 0x01, 0x0a, 0x13,
    0x02, 0x0a, 0x00, 0x41, 0x07, 0xfb, 0x00, 0x00, 0x24, 0x00, 0x00,
    0x0b, 0x06, 0x00, 0xd0, 0x6e, 0x24, 0x00, 0x0b};

// The module "env" of the racer modules.
struct RaceHost {
  RaceHost() : Mod(*new ModuleInstance("env")) {
    Table = &addTable(Mod, "table", 1, 100000);
    Memory = &addMemory(Mod, "memory", 1, 256);
    Shared = &addMemory(Mod, "shared", 1, 1, true);
    EXPECT_TRUE(Mod.addHostGlobal(
        "global",
        std::make_unique<GlobalInstance>(
            AST::GlobalType(TypeCode::FuncRef, ValMut::Var), RefVariant())));
    Global = Mod.getGlobalInstances().back();
  }
  ~RaceHost() { Mod.terminate(); }
  RaceHost(const RaceHost &) = delete;
  RaceHost &operator=(const RaceHost &) = delete;
  ModuleInstance &Mod;
  TableInstance *Table;
  MemoryInstance *Memory, *Shared;
  GlobalInstance *Global;
};

// Run an export with one i32 argument.
Expect<void> run(Guest &G, std::string_view Name, uint32_t Arg) {
  const std::array<ValVariant, 1> Args{Arg};
  const std::array<ValType, 1> Types{ValType(TypeCode::I32)};
  EXPECTED_TRY(G.VM.execute(Name, Args, Types));
  return {};
}

// Whether the export "trap" traps with no other error.
bool traps(Guest &G) {
  const auto Res = G.VM.execute("trap"sv);
  return !Res && Res.error() == ErrCode::Value::Unreachable;
}

template <typename Fn> bool waitUntil(Fn &&Done) {
  const auto End = std::chrono::steady_clock::now() + 10s;
  while (!Done()) {
    if (std::chrono::steady_clock::now() > End) {
      return false;
    }
    std::this_thread::sleep_for(1ms);
  }
  return true;
}

template <typename T> bool isReady(const std::future<T> &F) {
  return F.wait_for(0s) == std::future_status::ready;
}

// The automatic dumps in the directory.
std::vector<std::filesystem::path> findDumps(const std::filesystem::path &Dir) {
  std::vector<std::filesystem::path> Dumps;
  for (const auto &Entry : std::filesystem::directory_iterator(Dir)) {
    if (u8string(Entry.path().filename()).rfind("coredump.", 0) == 0) {
      Dumps.push_back(Entry.path());
    }
  }
  return Dumps;
}

Expect<AST::Module> parseDump(Span<const Byte> Content) {
  Configure Conf;
  Conf.addProposal(Proposal::Threads);
  EXPECTED_TRY(auto Mod, Loader::Loader(Conf).parseModule(Content));
  return std::move(*Mod);
}

// Read the only dump in the directory and remove it.
Expect<AST::Module> takeDump(const std::filesystem::path &Dir) {
  const auto Dumps = findDumps(Dir);
  EXPECT_EQ(Dumps.size(), 1U);
  if (Dumps.size() != 1) {
    return Unexpect(ErrCode::Value::IllegalPath);
  }
  auto Content = Loader::Loader::loadFile(Dumps[0]);
  std::filesystem::remove(Dumps[0]);
  EXPECTED_TRY(Content);
  return parseDump(*Content);
}

// The tags of the entries of the first table of a dump.
std::vector<std::array<uint32_t, 3>> readTable(const AST::Module &Dump) {
  const auto *Section = findCustomSection(Dump, "wasmedge.tables"sv);
  EXPECT_NE(Section, nullptr);
  const auto &Tables = Dump.getTableSection().getContent();
  if (Section == nullptr || Tables.empty()) {
    return {};
  }
  CoredumpReader Reader(Section->getContent());
  EXPECT_EQ(Reader.readU32(), Coredump::kTablesVersion);
  EXPECT_EQ(Reader.readU32(), Tables.size());
  Reader.expectType(Tables[0].getTableType());
  const auto Size = Reader.readU64();
  EXPECT_EQ(Reader.readU32(), Size);
  std::vector<std::array<uint32_t, 3>> Refs;
  for (uint64_t I = 0; I < Size && !Reader.isFailed(); ++I) {
    Refs.push_back(Reader.readRef());
  }
  EXPECT_FALSE(Reader.isFailed());
  return Refs;
}

// The reference of the only reference global of a dump.
std::array<uint32_t, 3> readGlobal(const AST::Module &Dump,
                                   const AST::GlobalType &Type) {
  const auto *Section = findCustomSection(Dump, "wasmedge.globals"sv);
  EXPECT_NE(Section, nullptr);
  if (Section == nullptr) {
    return {};
  }
  CoredumpReader Reader(Section->getContent());
  EXPECT_EQ(Reader.readU32(), Coredump::kGlobalsVersion);
  EXPECT_EQ(Reader.readU32(), 1U);
  Reader.readU32();
  Reader.expectType(Type);
  const auto Ref = Reader.readRef();
  EXPECT_FALSE(Reader.isFailed());
  EXPECT_TRUE(Reader.isEnd());
  return Ref;
}

// Call a function at each log line that has a text, until the scope ends.
class LogHook {
public:
  LogHook(std::string_view Part, std::function<void()> F)
      : LogHook(Part, [Call = std::move(F)](std::string_view) { Call(); }) {}
  LogHook(std::string_view Part, std::function<void(std::string_view)> F) {
    HookSink::get().start([Part, Call = std::move(F)](std::string_view Line) {
      if (Line.find(Part) != std::string_view::npos) {
        Call(Line);
      }
    });
  }
  ~LogHook() { HookSink::get().stop(); }
  LogHook(const LogHook &) = delete;
  LogHook &operator=(const LogHook &) = delete;
};

// Count the cycles that start until the scope ends.
class CycleCounter {
public:
  explicit CycleCounter(std::function<void()> F = {}) {
    GC::Allocator::Hooks H;
    H.PreCycle = [this, Call = std::move(F)] {
      ++Cycles;
      if (Call) {
        Call();
      }
    };
    setHooks(std::move(H));
  }
  ~CycleCounter() { setHooks({}); }
  CycleCounter(const CycleCounter &) = delete;
  CycleCounter &operator=(const CycleCounter &) = delete;
  std::atomic<int> Cycles{0};

private:
  // The window keeps the cycles of the workers out.
  static void setHooks(GC::Allocator::Hooks H) {
    auto &Ctrl = getController();
    const auto Window =
        GC::ExclusiveWindow::enter(Ctrl, GC::ExclusiveState::HostReader);
    EXPECT_TRUE(Window);
    Ctrl.getAllocator().setHooks(std::move(H));
  }
};

#if WASMEDGE_OS_LINUX
pid_t getThreadId() noexcept { return static_cast<pid_t>(syscall(SYS_gettid)); }

// Wait until the thread waits in an open call, as a writer of a FIFO with no
// reader does.
bool waitInOpen(const std::atomic<pid_t> &Tid) {
  return waitUntil([&] {
    if (Tid == 0) {
      return false;
    }
    std::ifstream Status("/proc/self/task/" + std::to_string(Tid.load()) +
                         "/syscall");
    long Number = -1;
    Status >> Number;
#if defined(SYS_open)
    if (Number == SYS_open) {
      return true;
    }
#endif
    return Number == SYS_openat;
  });
}

// Read the FIFOs, which lets a writer that waits for a reader go on, until
// `Done` and the end of the data.
Bytes drainFifos(Span<const std::filesystem::path> Paths,
                 const std::function<bool()> &Done) {
  std::vector<int> Files;
  for (const auto &Path : Paths) {
    if (const int File = open(Path.c_str(), O_RDONLY | O_NONBLOCK); File >= 0) {
      Files.push_back(File);
    }
  }
  Bytes Content;
  std::vector<char> Buffer(1 << 16);
  for (bool Last = false; !Last;) {
    Last = Done();
    bool Read = false;
    for (const int File : Files) {
      ssize_t Size;
      while ((Size = read(File, Buffer.data(), Buffer.size())) > 0) {
        Content.insert(Content.end(), Buffer.data(), Buffer.data() + Size);
        Read = true;
      }
    }
    if (Read) {
      Last = false;
    } else if (!Last) {
      std::this_thread::sleep_for(1ms);
    }
  }
  for (const int File : Files) {
    close(File);
  }
  return Content;
}

// FIFOs with the names of the automatic dumps of the next ten minutes, in the
// working directory. A dump waits in the open of its file until `drain`.
class StalledDumps {
public:
  StalledDumps() : First(std::time(nullptr)) {
    for (auto T = First; T < First + 600; ++T) {
      EXPECT_EQ(mkfifo(name(T).c_str(), 0600), 0);
    }
  }
  Bytes drain(const std::function<bool()> &Done) const {
    std::vector<std::filesystem::path> Paths;
    for (auto T = First; T <= std::time(nullptr); ++T) {
      Paths.push_back(name(T));
    }
    return drainFifos(Paths, Done);
  }

private:
  static std::string name(std::time_t T) {
    return "coredump." + std::to_string(static_cast<uint64_t>(T));
  }
  std::time_t First;
};
#endif

TEST(CoredumpTest, SnapshotWriteStallsNobody) {
  // Test a snapshot whose file write stalls. Another thread grows a table of
  // the snapshot, and then a shutdown runs. Neither waits for the write, and
  // the file has the table size of the window.
#if WASMEDGE_OS_LINUX
  const auto Res = Subprocess::runChild(
      [] {
        CoredumpState State;
        RaceHost Host;
        Guest Snapped(State.Conf, RacerWasm, &Host.Mod);
        const auto Path = State.Dir / "stalled.core";
        EXPECT_EQ(mkfifo(Path.c_str(), 0600), 0);
        std::atomic<pid_t> Tid{0};
        auto Snapshot = std::async(std::launch::async, [&] {
          Tid = getThreadId();
          return Snapped.VM.snapshot(Path);
        });
        if (!waitInOpen(Tid)) {
          return 1;
        }
        auto Others = std::async(std::launch::async, [&] {
          const bool Grown = Host.Table->growTable(5).has_value();
          getController().shutdown();
          return Grown;
        });
        EXPECT_EQ(Others.wait_for(10s), std::future_status::ready);
        const std::array Paths{Path};
        const auto Content =
            drainFifos(Paths, [&] { return isReady(Snapshot); });
        EXPECT_TRUE(Others.get());
        const auto Written = Snapshot.get();
        EXPECT_TRUE(Written);
        const auto Dump = parseDump(Content);
        EXPECT_TRUE(Dump);
        if (Dump) {
          EXPECT_EQ(readTable(*Dump).size(), 1U);
        }
        EXPECT_EQ(Host.Table->getSize(), 6U);
        return 0;
      },
      60s);
  EXPECT_FALSE(Res.TimedOut);
  EXPECT_EQ(Res.ExitCode, 0) << Res.Output;
#else
  GTEST_SKIP() << "the test needs a FIFO and the syscall state of Linux";
#endif
}

TEST(CoredumpTest, DumpWriteStallsNobody) {
  // Test an automatic dump whose file write stalls. Another executor grows a
  // table, which stops each thread with guest code, and runs a cycle.
#if WASMEDGE_OS_LINUX
  Subprocess::runWithPendingModules([] {
    CoredumpState State;
    RaceHost Host;
    Guest Trapper(State.Conf, RacerWasm, &Host.Mod);
    Guest Other(Configure(), RacerWasm, &Host.Mod);
    const ScopedWorkingDirectory Cwd(State.Dir);
    const StalledDumps Stall;
    std::atomic<pid_t> Tid{0};
    auto Trap = std::async(std::launch::async, [&] {
      Tid = getThreadId();
      return traps(Trapper);
    });
    ASSERT_TRUE(waitInOpen(Tid));
    auto Runs = std::async(std::launch::async, [&] {
      return run(Other, "grow-table"sv, 100) && getController().collect();
    });
    EXPECT_EQ(Runs.wait_for(10s), std::future_status::ready);
    const auto Content = Stall.drain([&] { return isReady(Trap); });
    EXPECT_TRUE(Runs.get());
    EXPECT_TRUE(Trap.get());
    EXPECT_TRUE(parseDump(Content));
    EXPECT_EQ(Host.Table->getSize(), 101U);
  });
#else
  GTEST_SKIP() << "the test needs a FIFO and the syscall state of Linux";
#endif
}

// Trap, and take the dump of the trap. A dump whose state outgrew its
// reservation each time writes no file and logs the allocation failure, which
// is legal, and then nothing is returned.
std::optional<AST::Module> trapAndTake(Guest &G,
                                       const std::filesystem::path &Dir) {
  bool Failed = false;
  {
    const LogHook Hook(
        "Failed to generate coredump"sv, [&Failed](std::string_view Line) {
          Failed = Line.find("allocation failed"sv) != std::string_view::npos;
        });
    EXPECT_TRUE(traps(G));
  }
  if (findDumps(Dir).empty()) {
    EXPECT_TRUE(Failed);
    return std::nullopt;
  }
  EXPECT_FALSE(Failed);
  auto Dump = takeDump(Dir);
  EXPECT_TRUE(Dump);
  if (!Dump) {
    return std::nullopt;
  }
  return std::move(*Dump);
}

TEST(CoredumpTest, DumpRacesTableGrow) {
  // Test automatic dumps while another executor grows a table of the dumps and
  // writes its entries. Each dump file has one size of the table, and each
  // entry is null or a function that the dump cannot name. Best-effort race: no
  // seam holds the grow in a dump, and a dump that outgrows its reservations
  // writes no file, so only some dumps need a file.
  Subprocess::runWithPendingModules([] {
    CoredumpState State;
    RaceHost Host;
    Guest Trapper(State.Conf, RacerWasm, &Host.Mod);
    Guest Grower(Configure(), RacerWasm, &Host.Mod);
    const ScopedWorkingDirectory Cwd(State.Dir);
    auto Grow = std::async(std::launch::async, [&] {
      return bool(run(Grower, "grow-table"sv, 2000));
    });
    int Written = 0, Missed = 0;
    for (int I = 0; I < 50 && (I < 5 || !isReady(Grow)); ++I) {
      const auto Dump = trapAndTake(Trapper, State.Dir);
      if (!Dump) {
        ++Missed;
        continue;
      }
      ++Written;
      const auto Refs = readTable(*Dump);
      EXPECT_GE(Refs.size(), 1U);
      EXPECT_LE(Refs.size(), 2001U);
      for (const auto &Ref : Refs) {
        EXPECT_TRUE(Ref[0] == Coredump::kRefNull ||
                    Ref[0] == Coredump::kRefMissing);
      }
    }
    EXPECT_TRUE(Grow.get());
    EXPECT_EQ(Host.Table->getSize(), 2001U);
    EXPECT_GT(Written, 0);
    std::cout << "[          ] " << Missed << " of " << Written + Missed
              << " dumps wrote no file\n";
  });
}

TEST(CoredumpTest, DumpRacesSharedMemory) {
  // Test automatic dumps while another executor writes a shared memory of the
  // dumps in a loop. Each dump omits the memory. Best-effort race: no seam
  // holds the writer in a dump.
  CoredumpState State;
  State.Conf.addProposal(Proposal::Threads);
  Configure Conf;
  Conf.addProposal(Proposal::Threads);
  RaceHost Host;
  Guest Trapper(State.Conf, SharedWriterWasm, &Host.Mod);
  Guest Writer(Conf, SharedWriterWasm, &Host.Mod);
  const ScopedWorkingDirectory Cwd(State.Dir);
  auto Write = std::async(std::launch::async, [&] {
    return bool(run(Writer, "write"sv, 1000000));
  });
  for (int I = 0; I < 50 && (I < 5 || !isReady(Write)); ++I) {
    ASSERT_TRUE(traps(Trapper));
    const auto Dump = takeDump(State.Dir);
    ASSERT_TRUE(Dump);
    const auto &Memories = Dump->getMemorySection().getContent();
    ASSERT_EQ(Memories.size(), 1U);
    EXPECT_TRUE(Memories[0].getLimit().isShared());
    EXPECT_TRUE(Dump->getDataSection().getContent().empty());
    const auto *Section = findCustomSection(*Dump, "wasmedge.memories"sv);
    ASSERT_NE(Section, nullptr);
    CoredumpReader Reader(Section->getContent());
    EXPECT_EQ(Reader.readU32(), Coredump::kMemoriesVersion);
    EXPECT_EQ(Reader.readU32(), 1U);
    EXPECT_EQ(Reader.readU32(), 0U);
    EXPECT_TRUE(Reader.isEnd());
  }
  EXPECT_TRUE(Write.get());
  EXPECT_TRUE(hasOnly(*Host.Shared, 0, 1, 1));
  EXPECT_TRUE(hasOnly(*Host.Shared, 1, 4, 0));
}

TEST(CoredumpTest, DumpSurvivesModuleRelease) {
  // Test the release of a module of an automatic dump, by another thread after
  // the windows of the dump and before its file write. The file does not
  // change.
#if WASMEDGE_OS_LINUX
  // (module (func (export "trap") unreachable))
  const std::array<Byte, 35> ProviderWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
      0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x07, 0x08, 0x01, 0x04, 0x74, 0x72,
      0x61, 0x70, 0x00, 0x00, 0x0a, 0x05, 0x01, 0x03, 0x00, 0x00, 0x0b};
  // (module
  //   (import "provider" "trap" (func $trap))
  //   (func (export "run") (call $trap)))
  const std::array<Byte, 54> ImporterWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01,
      0x60, 0x00, 0x00, 0x02, 0x11, 0x01, 0x08, 0x70, 0x72, 0x6f, 0x76,
      0x69, 0x64, 0x65, 0x72, 0x04, 0x74, 0x72, 0x61, 0x70, 0x00, 0x00,
      0x03, 0x02, 0x01, 0x00, 0x07, 0x07, 0x01, 0x03, 0x72, 0x75, 0x6e,
      0x00, 0x01, 0x0a, 0x06, 0x01, 0x04, 0x00, 0x10, 0x00, 0x0b};
  CoredumpState State;
  auto Owner = std::make_unique<WasmEdge::VM::VM>(Configure());
  ASSERT_TRUE(Owner->registerModule("provider"sv, ProviderWasm));
  const auto *Provider = Owner->getStoreManager().findModule("provider"sv);
  ASSERT_NE(Provider, nullptr);
  ASSERT_TRUE(State.VM->registerModule(*Provider));
  ASSERT_TRUE(State.VM->loadWasm(ImporterWasm));
  ASSERT_TRUE(State.VM->validate());
  ASSERT_TRUE(State.VM->instantiate());
  const ScopedWorkingDirectory Cwd(State.Dir);
  const StalledDumps Stall;
  const auto Dump = [&](bool Release) {
    std::atomic<pid_t> Tid{0};
    auto Trap = std::async(std::launch::async, [&] {
      Tid = getThreadId();
      const auto Res = State.VM->execute("run"sv);
      return !Res && Res.error() == ErrCode::Value::Unreachable;
    });
    EXPECT_TRUE(waitInOpen(Tid));
    std::future<void> Released;
    if (Release) {
      Released = std::async(std::launch::async, [&] { Owner.reset(); });
      EXPECT_EQ(Released.wait_for(10s), std::future_status::ready);
    }
    auto Content = Stall.drain([&] { return isReady(Trap); });
    EXPECT_TRUE(Trap.get());
    return Content;
  };
  const auto Expected = Dump(false);
  const auto Dumped = parseDump(Expected);
  ASSERT_TRUE(Dumped);
  CoredumpReader Modules(
      findCustomSection(*Dumped, "coremodules"sv)->getContent());
  EXPECT_EQ(Modules.readU32(), 2U);
  EXPECT_EQ(Dump(true), Expected);
  EXPECT_EQ(Owner, nullptr);
#else
  GTEST_SKIP() << "the test needs a FIFO and the syscall state of Linux";
#endif
}

TEST(CoredumpTest, DumpServicesTrigger) {
  // Test a cycle that a thread asks for when an automatic dump starts. It runs
  // after the dump, with the workers and with no worker. With no worker, the
  // next allocation runs it at the latest.
  const auto Check = [](bool Workers) {
    CoredumpState State;
    RaceHost Host;
    Guest Trapper(State.Conf, RacerWasm, &Host.Mod);
    Guest Keeper(Configure(), KeepWasm);
    const ScopedWorkingDirectory Cwd(State.Dir);
    auto &Ctrl = getController();
    const CycleCounter Counter;
    for (int I = 0; I < 5; ++I) {
      {
        const LogHook Hook("Generating coredump"sv,
                           [&Ctrl] { Ctrl.requestCycle(); });
        EXPECT_TRUE(traps(Trapper));
      }
      if (!Workers) {
        const auto Res = Keeper.VM.execute("keep"sv);
        EXPECT_FALSE(Res);
      }
      EXPECT_TRUE(waitUntil(
          [&] { return !Ctrl.isCycleRequested() && Counter.Cycles > I; }));
    }
    EXPECT_EQ(Ctrl.getWorkerState() == GC::WorkerState::Running, Workers);
    return 0;
  };
#if !WASMEDGE_OS_WINDOWS && !defined(COREDUMP_TEST_ASAN) &&                    \
    !defined(COREDUMP_TEST_TSAN)
  constexpr int kNoLimit = 77;
  Subprocess::ChildLimits Limits;
  Limits.Threads = 1;
  const auto Res = Subprocess::runChild(
      [&] {
        try {
          std::thread([] {}).join();
          return kNoLimit;
        } catch (const std::system_error &) {
        }
        return Check(false);
      },
      60s, Limits);
  if (Res.ExitCode == kNoLimit) {
    std::cout << "[          ] no thread limit here, so no case without "
                 "workers\n";
  } else {
    EXPECT_FALSE(Res.TimedOut);
    EXPECT_EQ(Res.ExitCode, 0) << Res.Output;
  }
#endif
  Check(true);
}

TEST(CoredumpTest, DumpAllocationFailures) {
  // Test a failure of each allocation of an automatic dump, also one in its
  // serializer. Each run gives the error of the trap and writes no file.
  // Another executor that the windows stop goes on, and a later table grow
  // takes the token.
  COREDUMP_TEST_NEEDS_FAILING_NEW();
  CoredumpState State;
  RaceHost Host;
  Guest Trapper(State.Conf, RacerWasm, &Host.Mod);
  Guest Other(Configure(), RacerWasm, &Host.Mod);
  const ScopedWorkingDirectory Cwd(State.Dir);
  std::atomic<bool> Stop{false};
  auto Spin = std::async(std::launch::async, [&] {
    bool Ran = true;
    while (!Stop) {
      Ran = Ran && Other.VM.execute("f"sv);
    }
    return Ran;
  });
  int64_t Allowed = 0;
  int SerializeFailures = 0;
  for (bool Done = false; !Done; ++Allowed) {
    SCOPED_TRACE(Allowed);
    {
      const AllocationScope Scope(NewState{});
      const LogHook Hook(
          "coredump"sv, [Allowed, &SerializeFailures](std::string_view Line) {
            if (Line.find("Generating coredump"sv) != std::string_view::npos) {
              Allocations.Allowed = Allowed;
            } else if (Line.find("serialize"sv) != std::string_view::npos) {
              ++SerializeFailures;
            }
          });
      const bool IsTrapped = traps(Trapper);
      // The checks after the run allocate too.
      Allocations.Allowed = -1;
      ASSERT_TRUE(IsTrapped);
    }
    const auto Dumps = findDumps(State.Dir);
    Done = !Dumps.empty();
    for (const auto &Path : Dumps) {
      std::filesystem::remove(Path);
    }
    ASSERT_TRUE(Host.Table->growTable(1));
  }
  EXPECT_GT(Allowed, 10);
  EXPECT_GT(SerializeFailures, 0);
  Stop = true;
  EXPECT_TRUE(Spin.get());
}

// Allocations of the reservations of the dumps of this thread, and the table
// that the first one grows, if any.
uint64_t ReserveNews = 0;
TableInstance *TableToGrow = nullptr;

TEST(CoredumpTest, DumpReservesAgain) {
  // Test an automatic dump whose table grows between its count and its copy.
  // It reserves again and writes the grown table.
  COREDUMP_TEST_NEEDS_NEW();
  CoredumpState State;
  RaceHost Host;
  Guest Trapper(State.Conf, RacerWasm, &Host.Mod);
  const ScopedWorkingDirectory Cwd(State.Dir);
  NewState Counting;
  // The dump has a DriverScope from the end of the count to the copy.
  Counting.OnNew = [] {
    if (getController().*getMember(DriversTag()) != nullptr) {
      if (ReserveNews++ == 0 && TableToGrow != nullptr) {
        EXPECT_TRUE(TableToGrow->growTable(5000));
      }
    }
  };
  const auto Count = [&](TableInstance *Grown) {
    ReserveNews = 0;
    TableToGrow = Grown;
    {
      const AllocationScope Scope(Counting);
      EXPECT_TRUE(traps(Trapper));
    }
    TableToGrow = nullptr;
    auto Dump = takeDump(State.Dir);
    EXPECT_TRUE(Dump);
    return std::make_pair(ReserveNews, Dump ? readTable(*Dump).size() : 0);
  };
  const auto [Plain, PlainSize] = Count(nullptr);
  EXPECT_GT(Plain, 0U);
  EXPECT_EQ(PlainSize, 1U);
  const auto [Again, Size] = Count(Host.Table);
  EXPECT_GT(Again, Plain);
  EXPECT_EQ(Size, 5001U);
}

TEST(CoredumpTest, DumpToUnwritableDirectory) {
  // Test an automatic dump in a directory that the process cannot write. The
  // trap gives its error, and a log line tells why the dump has no file.
#if !WASMEDGE_OS_LINUX
  GTEST_SKIP() << "the test needs the permissions of Linux";
#else
  if (geteuid() == 0) {
    GTEST_SKIP() << "root writes each directory";
  }
  CoredumpState State;
  RaceHost Host;
  Guest Trapper(State.Conf, RacerWasm, &Host.Mod);
  const auto Dir = State.Dir / "unwritable";
  ASSERT_TRUE(std::filesystem::create_directories(Dir));
  std::filesystem::permissions(Dir, std::filesystem::perms::owner_read |
                                        std::filesystem::perms::owner_exec);
  {
    const ScopedWorkingDirectory Cwd(Dir);
    const LogCapture Log;
    EXPECT_TRUE(traps(Trapper));
    EXPECT_TRUE(Log.has("Failed to open the coredump file"));
  }
  EXPECT_TRUE(findDumps(Dir).empty());
  std::filesystem::permissions(Dir, std::filesystem::perms::owner_all);
#endif
}

TEST(CoredumpTest, DumpRacesMemoryGrow) {
  // Test automatic dumps while another executor grows a memory of the dumps by
  // one page and fills the page. Each dump file has a memory size from before
  // or after a grow, and the bytes of that size. Best-effort race: the dump
  // window runs no callback, so no seam holds a thread in it, and a dump that
  // outgrows its reservations writes no file, so only some dumps need a file.
  CoredumpState State;
  RaceHost Host;
  Guest Trapper(State.Conf, RacerWasm, &Host.Mod);
  Guest Grower(Configure(), RacerWasm, &Host.Mod);
  const ScopedWorkingDirectory Cwd(State.Dir);
  auto Grow = std::async(std::launch::async, [&] {
    return bool(run(Grower, "grow-memory"sv, 200));
  });
  int Written = 0, Missed = 0;
  for (int I = 0; I < 50 && (I < 5 || !isReady(Grow)); ++I) {
    const auto Dump = trapAndTake(Trapper, State.Dir);
    if (!Dump) {
      ++Missed;
      continue;
    }
    ++Written;
    const auto &Memories = Dump->getMemorySection().getContent();
    ASSERT_EQ(Memories.size(), 1U);
    const uint64_t Size = Memories[0].getLimit().getMin() * 65536;
    EXPECT_GE(Size, 65536U);
    EXPECT_LE(Size, 201U * 65536);
    for (const auto &Seg : Dump->getDataSection().getContent()) {
      const uint64_t Offset =
          Seg.getExpr().getInstrs().front().getNum().get<uint32_t>();
      const auto &Data = Seg.getData();
      ASSERT_LE(Offset + Data.size(), Size);
      for (size_t J = 0; J < Data.size(); ++J) {
        ASSERT_EQ(Data[J], static_cast<Byte>((Offset + J) / 65536));
      }
    }
  }
  EXPECT_TRUE(Grow.get());
  EXPECT_EQ(Host.Memory->getPageSize(), 201U);
  EXPECT_GT(Written, 0);
  std::cout << "[          ] " << Missed << " of " << Written + Missed
            << " dumps wrote no file\n";
}

TEST(CoredumpTest, DumpRacesHostWriters) {
  // Test automatic dumps while a host thread writes a reference global and a
  // table entry of the dumps in a loop. Each dumped reference is the old or the
  // new one, and ThreadSanitizer finds no race. Best-effort race: no seam.
  Subprocess::runWithPendingModules([] {
    CoredumpState State;
    RaceHost Host;
    Guest Trapper(State.Conf, RacerWasm, &Host.Mod);
    const ScopedWorkingDirectory Cwd(State.Dir);
    const auto Func = RefVariant::makeFunc(Trapper.get()->findFuncExports("f"));
    std::atomic<bool> Stop{false};
    auto Write = std::async(std::launch::async, [&] {
      bool Written = true;
      for (uint32_t I = 0; !Stop; ++I) {
        const GC::MutatorScope Scope;
        const auto Value = I % 2 ? Func : RefVariant();
        Written = Written && Host.Table->setRefAddr(0, Value);
        Host.Global->setValue(Value);
      }
      return Written;
    });
    const auto IsOldOrNew = [](const std::array<uint32_t, 3> &Ref) {
      return Ref == std::array<uint32_t, 3>{Coredump::kRefNull, 0, 0} ||
             Ref == std::array<uint32_t, 3>{Coredump::kRefFunction, 0, 0};
    };
    for (int I = 0; I < 20; ++I) {
      ASSERT_TRUE(traps(Trapper));
      const auto Dump = takeDump(State.Dir);
      ASSERT_TRUE(Dump);
      const auto Refs = readTable(*Dump);
      ASSERT_EQ(Refs.size(), 1U);
      EXPECT_TRUE(IsOldOrNew(Refs[0]));
      EXPECT_TRUE(IsOldOrNew(
          readGlobal(*Dump, AST::GlobalType(TypeCode::FuncRef, ValMut::Var))));
    }
    Stop = true;
    EXPECT_TRUE(Write.get());
  });
}

TEST(CoredumpTest, DumpKeepsNoRoot) {
  // Test an automatic dump of a global whose struct has no other root. While
  // the file write stalls, another thread clears the global and runs a cycle,
  // which frees the struct. The file has the struct as a reference that it
  // cannot name.
#if WASMEDGE_OS_LINUX
  CoredumpState State;
  Guest Keeper(State.Conf, KeepWasm);
  const ScopedWorkingDirectory Cwd(State.Dir);
  const StalledDumps Stall;
  std::atomic<pid_t> Tid{0};
  auto Trap = std::async(std::launch::async, [&] {
    Tid = getThreadId();
    const auto Res = Keeper.VM.execute("keep"sv);
    return !Res && Res.error() == ErrCode::Value::Unreachable;
  });
  ASSERT_TRUE(waitInOpen(Tid));
  auto &Heap = *Runtime::RefHeap::getGlobal();
  auto Clear = std::async(std::launch::async, [&] {
    const auto *Global = Keeper.get()->findGlobalExports("g");
    const uint64_t Offset = Global->getValue().get<RefVariant>().getOffset();
    const bool Kept = Offset != 0 && Heap.isLiveObject(Offset);
    auto &Ctrl = getController();
    const bool Cleared =
        Keeper.VM.execute("clear"sv) && Ctrl.collect() && Ctrl.collect();
    return Kept && Cleared && !Heap.isLiveObject(Offset);
  });
  EXPECT_EQ(Clear.wait_for(10s), std::future_status::ready);
  const auto Content = Stall.drain([&] { return isReady(Trap); });
  EXPECT_TRUE(Clear.get());
  EXPECT_TRUE(Trap.get());
  const auto Dump = parseDump(Content);
  ASSERT_TRUE(Dump);
  EXPECT_EQ(readGlobal(*Dump, AST::GlobalType(
                                  ValType(TypeCode::RefNull, TypeCode::AnyRef),
                                  ValMut::Var))[0],
            Coredump::kRefMissing);
#else
  GTEST_SKIP() << "the test needs a FIFO and the syscall state of Linux";
#endif
}

// The global that a cycle sets, and whether a capture asked for the cycle.
GlobalInstance *CycleMark = nullptr;
bool CycleRequested = false;

TEST(CoredumpTest, CaptureDefersCycle) {
  // Test a cycle that a thread asks for between the windows of a capture that
  // reserves again. It starts once, after the last window, so the dump does not
  // have the global that the cycle sets. This thread runs no guest, so a worker
  // runs the cycle.
  COREDUMP_TEST_NEEDS_NEW();
  ASSERT_TRUE(getController().tryStartWorkers(true));
  ModuleInstance Mod("grower");
  GrowingTable = &addTable(Mod, "t", 1000, 1 << 20);
  ASSERT_TRUE(Mod.addHostGlobal(
      "g", std::make_unique<GlobalInstance>(
               AST::GlobalType(TypeCode::I32, ValMut::Var), uint32_t(0))));
  CycleMark = Mod.getGlobalInstances().back();
  const ConstModules Modules{&Mod};
  CycleRequested = false;
  NewState Asking;
  // The capture has a DriverScope from the end of the numbering to the copy.
  Asking.OnNew = [] {
    if (getController().*getMember(DriversTag()) != nullptr &&
        !std::exchange(CycleRequested, true)) {
      EXPECT_TRUE(GrowingTable->growTable(1000));
      getController().requestCycle();
    }
  };
  Expect<AST::Module> Dump;
  {
    const CycleCounter Counter([] { CycleMark->setValue(uint32_t(1)); });
    {
      const AllocationScope Scope(Asking);
      Dump = capture(Modules);
    }
    EXPECT_TRUE(waitUntil([&] { return Counter.Cycles > 0; }));
    EXPECT_EQ(Counter.Cycles, 1);
  }
  ASSERT_TRUE(Dump);
  EXPECT_TRUE(CycleRequested);
  EXPECT_EQ(CycleMark->getValue().get<uint32_t>(), 1U);
  const auto &Globals = Dump->getGlobalSection().getContent();
  ASSERT_EQ(Globals.size(), 1U);
  EXPECT_EQ(Globals[0].getExpr().getInstrs().front().getNum().get<uint32_t>(),
            0U);
  GrowingTable = nullptr;
  CycleMark = nullptr;
}

TEST(CoredumpTest, RestoreDefersCycle) {
  // Test a cycle that a thread asks for in the first window of a restore. It
  // starts once, after the window that writes the contents.
#if defined(COREDUMP_TEST_MMAP)
  CoredumpState State;
  ModuleInstance Source("source"), Target("target");
  fill(addMemory(Source, "m", 3, 4), 0x11);
  const auto &Watched = addMemory(Target, "m", 1, 4);
  const std::array Targets{&Target};
  auto &Ctrl = getController();
  auto Plan = Coredump::Detail::preflight(
      {Targets, writeDump(State, capture({&Source}))}, Ctrl);
  ASSERT_TRUE(Plan);
  bool Requested = false;
  OnMap = [&](const void *Addr, int Prot) {
    if (Prot != PROT_NONE && isInMemory(Watched, Addr) &&
        !std::exchange(Requested, true)) {
      Ctrl.requestCycle();
    }
    return true;
  };
  std::atomic<bool> Committed{false};
  Expect<void> Res;
  {
    const CycleCounter Counter([&] { Committed = Plan->Committed; });
    Res = Coredump::Detail::applyPlan(*Plan, Ctrl);
    EXPECT_TRUE(waitUntil([&] { return Counter.Cycles > 0; }));
    EXPECT_EQ(Counter.Cycles, 1);
  }
  OnMap = nullptr;
  EXPECT_TRUE(Res);
  EXPECT_TRUE(Requested);
  EXPECT_TRUE(Committed);
  EXPECT_TRUE(hasOnly(Watched, 0, 3 * 65536, 0x11));
#else
  GTEST_SKIP() << "the test needs its own mmap on 64-bit Linux";
#endif
}

} // namespace
