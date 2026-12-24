// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "loadertest.h"

#include "common/configure.h"
#include "common/defines.h"
#include "common/filesystem.h"
#include "common/spdlog.h"
#include "gc/controller.h"
#include "plugin/plugin.h"
#include "runtime/callingframe.h"
#include "runtime/hostfunc.h"
#include "runtime/instance/component/component.h"
#include "runtime/instance/module.h"
#include "runtime/refheap.h"
#include "runtime/sharedstate.h"
#include "runtime/typetable.h"
#include "vm/vm.h"
#include "wasmedge/wasmedge.h"

#include "../../common/subprocess.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <gtest/gtest.h>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#if WASMEDGE_OS_LINUX || WASMEDGE_OS_MACOS
#include <dlfcn.h>
#include <sys/stat.h>
#endif
#if WASMEDGE_OS_LINUX
#include <sched.h>
#include <sys/mount.h>
#include <sys/syscall.h>
#endif
#if WASMEDGE_OS_WINDOWS
#include "../../common/logcapture.h"
#include "system/winapi.h"
#endif

namespace {

using namespace std::literals;
using WasmEdge::LoaderPluginTest::makeCallback;
using WasmEdge::LoaderPluginTest::makePath;
using WasmEdge::LoaderPluginTest::TestPlugin;
using WasmEdge::Plugin::Plugin;
namespace LoaderPluginTest = WasmEdge::LoaderPluginTest;

const char kShared[] = "wasmedgePluginLoader";
const char kSharedC[] = "wasmedgePluginLoaderC";
const char kCopy[] = "wasmedgePluginLoaderCopy";
const char kUsedCopy[] = "wasmedgePluginLoaderUsedCopy";

/// Call `Body` and get what it writes to the log.
template <typename Fn> std::string getLog(Fn &&Body) {
#if WASMEDGE_OS_WINDOWS
  // The log keeps the console handle, so a capture of the output misses it.
  const WasmEdge::LogCapture Capture;
  Body();
  return WasmEdge::LogCapture::join(Capture.Warnings) +
         WasmEdge::LogCapture::join(Capture.Errors);
#else
  testing::internal::CaptureStdout();
  Body();
  return testing::internal::GetCapturedStdout();
#endif
}

/// The loader refuses the plug-in for `Reason` and calls no factory of it.
void checkRefused(const TestPlugin &Plug, std::string_view Reason) {
  const auto Log = getLog([&] { EXPECT_FALSE(Plugin::load(Plug.getPath())); });
  EXPECT_NE(Log.find(Reason), std::string::npos) << Log;
  EXPECT_EQ(Plugin::find(Plug.getName()), nullptr);
  EXPECT_EQ(Plug->Creates, 0U);
}

/// Whether a library of this path is in the process.
[[maybe_unused]] bool isMapped(const std::filesystem::path &Path) {
#if WASMEDGE_OS_WINDOWS
  WasmEdge::winapi::HMODULE_ Handle = nullptr;
  return WasmEdge::winapi::GetModuleHandleExW(
             WasmEdge::winapi::GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT_,
             Path.filename().c_str(), &Handle) != 0;
#else
  if (void *Handle = ::dlopen(Path.c_str(), RTLD_LAZY | RTLD_NOLOAD)) {
    ::dlclose(Handle);
    return true;
  }
  return false;
#endif
}

/// One signal between threads.
class Latch {
public:
  void open() { Promise.set_value(); }
  /// Returns false if the latch does not open in time.
  bool wait() const {
    return Future.wait_for(30s) == std::future_status::ready;
  }

private:
  std::promise<void> Promise;
  const std::shared_future<void> Future{Promise.get_future()};
};

/// A thread that calls the loader while another load runs. It has a registered
/// stack if it gets a controller.
class LoadThread {
public:
  explicit LoadThread(std::filesystem::path Path,
                      WasmEdge::GC::Controller *Ctrl = nullptr)
      : Thread([this, File = std::move(Path), Ctrl] {
          std::vector<WasmEdge::ValVariant> Stack;
          std::optional<WasmEdge::GC::Registration> Registered;
          if (Ctrl != nullptr) {
            Registered.emplace(*Ctrl, Stack, nullptr);
          }
#if WASMEDGE_OS_LINUX
          Tid = static_cast<int>(::syscall(SYS_gettid));
#endif
          IsLoaded = Plugin::load(File);
        }) {
  }
  ~LoadThread() {
    if (Thread.joinable()) {
      Thread.join();
    }
  }
  LoadThread(const LoadThread &) = delete;
  LoadThread &operator=(const LoadThread &) = delete;

  /// Wait until the thread sleeps. Returns whether the host can tell that.
  bool waitUntilAsleep() const {
#if WASMEDGE_OS_LINUX
    const auto Deadline = std::chrono::steady_clock::now() + 30s;
    for (uint32_t Count = 0; Count < 5;) {
      if (std::chrono::steady_clock::now() > Deadline) {
        return false;
      }
      std::this_thread::sleep_for(2ms);
      std::ifstream Stat("/proc/self/task/" + std::to_string(Tid) + "/stat");
      std::string Line;
      std::getline(Stat, Line);
      const auto Name = Line.rfind(") ");
      const bool IsAsleep =
          Name != std::string::npos && Line.compare(Name + 2, 1, "S") == 0;
      Count = IsAsleep ? Count + 1 : 0;
    }
    return true;
#else
    std::this_thread::sleep_for(200ms);
    return false;
#endif
  }
  bool join() {
    Thread.join();
    return IsLoaded;
  }

private:
  std::atomic<int> Tid{0};
  bool IsLoaded = false;
  std::thread Thread;
};

/// A symbolic link to a file, if the host can make one.
class FileLink {
public:
  explicit FileLink(const std::filesystem::path &Target)
      : Path(makePath(WASMEDGE_LIB_EXTENSION)) {
    std::error_code Error;
    std::filesystem::create_symlink(Target.filename(), Path, Error);
    IsMade = !Error;
  }
  ~FileLink() {
    std::error_code Error;
    std::filesystem::remove(Path, Error);
  }
  FileLink(const FileLink &) = delete;
  FileLink &operator=(const FileLink &) = delete;
  explicit operator bool() const { return IsMade; }
  const std::filesystem::path &getPath() const { return Path; }

private:
  const std::filesystem::path Path;
  bool IsMade;
};

/// A state that a test gives to a plug-in as the one of its runtime.
const void *FakeState = nullptr;
std::atomic<uint32_t> FakeAttaches{0};
const void *getFakeState() noexcept { return FakeState; }
uint32_t attachFakeState(const void *Envelope) noexcept {
  ++FakeAttaches;
  FakeState = Envelope;
  return 0;
}
uint32_t failAttach(const void *) noexcept {
  ++FakeAttaches;
  return static_cast<uint32_t>(WasmEdge::Runtime::AttachResult::Transient);
}

#if WASMEDGE_OS_LINUX || WASMEDGE_OS_MACOS
/// Load a plug-in whose dependency is only in a directory next to it. Returns
/// the exit code of a child process.
int loadByOrigin() {
  const auto Dir = makePath("");
  const char *const Dependency =
      WASMEDGE_LIB_PREFIX "wasmedgePluginLoaderDecoy" WASMEDGE_LIB_EXTENSION;
  const auto File = Dir / ("plugin" WASMEDGE_LIB_EXTENSION);
  std::error_code Error;
  std::filesystem::create_directories(Dir / "dependency", Error);
  std::filesystem::copy_file(Dependency, Dir / "dependency" / Dependency,
                             Error);
  std::filesystem::copy_file(
      WASMEDGE_LIB_PREFIX "wasmedgePluginLoaderOrigin" WASMEDGE_LIB_EXTENSION,
      File, Error);
  EXPECT_FALSE(Error);
  EXPECT_TRUE(Plugin::load(File));
  EXPECT_NE(Plugin::find("loader_plugin"sv), nullptr);
  EXPECT_TRUE(isMapped(File));
  // The loader knows the file also by another path.
  const auto Link = Dir / ("link" WASMEDGE_LIB_EXTENSION);
  std::filesystem::create_symlink(File.filename(), Link, Error);
  EXPECT_TRUE(Plugin::load(Link));
  std::filesystem::remove_all(Dir, Error);
  return 0;
}
#endif

std::unique_ptr<WasmEdge::Runtime::Instance::ModuleInstance> createModuleC() {
  using namespace std::literals::string_view_literals;
  WasmEdge::Plugin::Plugin::load(
      WasmEdge::u8path("./" WASMEDGE_LIB_PREFIX
                       "wasmedgePluginTestModuleC" WASMEDGE_LIB_EXTENSION));
  if (const auto *Plugin =
          WasmEdge::Plugin::Plugin::find("wasmedge_plugintest_c"sv)) {
    if (const auto *Module =
            Plugin->findModule("wasmedge_plugintest_c_module"sv)) {
      return Module->create();
    }
  }
  return {};
}

std::unique_ptr<WasmEdge::Runtime::Instance::ModuleInstance> createModuleCPP() {
  using namespace std::literals::string_view_literals;
  WasmEdge::Plugin::Plugin::load(
      WasmEdge::u8path("./" WASMEDGE_LIB_PREFIX
                       "wasmedgePluginTestModuleCPP" WASMEDGE_LIB_EXTENSION));
  if (const auto *Plugin =
          WasmEdge::Plugin::Plugin::find("wasmedge_plugintest_cpp"sv)) {
    WasmEdge::PO::ArgumentParser Parser;
    Plugin->registerOptions(Parser);
    Parser.set_raw_value<std::string>("name"sv, std::string("test_name"));
    Parser.set_raw_value<std::vector<std::string>>(
        "arg"sv, std::vector<std::string>({"arg0", "arg1", "arg2", "arg3"}));
    Parser.set_raw_value("opt"sv);
    if (const auto *Module =
            Plugin->findModule("wasmedge_plugintest_cpp_module"sv)) {
      return Module->create();
    }
  }
  return {};
}
} // namespace

TEST(PluginCPPTest, CanonicalTypeIds) {
  auto TestModCPP = createModuleCPP();
  ASSERT_TRUE(TestModCPP);
  const auto *FuncInst = TestModCPP->findFuncExports("arg_len");
  ASSERT_NE(FuncInst, nullptr);
  const uint32_t PluginId =
      TestModCPP->getCanonicalTypeId(FuncInst->getTypeIndex());

  auto &Table = WasmEdge::Runtime::CanonicalTypeTable::getGlobal();
  const auto Size = Table.size();
  const WasmEdge::AST::SubType Type(FuncInst->getFuncType());
  const WasmEdge::AST::SubType *Group[] = {&Type};
  const auto HostId = Table.registerRecGroup(Group, 0, {});
  ASSERT_TRUE(HostId);
  EXPECT_EQ(*HostId, PluginId);
  EXPECT_EQ(Table.size(), Size);
}

TEST(PluginCPPTest, Run) {
  // Create the wasmedge_plugintest_cpp_module module instance.
  auto TestModCPP = createModuleCPP();
  ASSERT_TRUE(TestModCPP);

  WasmEdge::Runtime::Instance::ModuleInstance Mod("");
  WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);
  std::array<WasmEdge::ValVariant, 1> RetVal;

  // Get the function "arg_len".
  auto *FuncInst1 = TestModCPP->findFuncExports("arg_len");
  EXPECT_NE(FuncInst1, nullptr);
  EXPECT_TRUE(FuncInst1->isHostFunction());
  auto &HostFuncInst1 = FuncInst1->getHostFunc();

  // Test: Run function successfully.
  EXPECT_TRUE(HostFuncInst1.run(CallFrame, {}, RetVal));
  EXPECT_EQ(RetVal[0].get<int32_t>(), 4);

  // Get the function "name_size".
  auto *FuncInst2 = TestModCPP->findFuncExports("name_size");
  EXPECT_NE(FuncInst2, nullptr);
  EXPECT_TRUE(FuncInst2->isHostFunction());
  auto &HostFuncInst2 = FuncInst2->getHostFunc();

  // Test: Run function successfully.
  EXPECT_TRUE(HostFuncInst2.run(CallFrame, {}, RetVal));
  EXPECT_EQ(RetVal[0].get<int32_t>(), 9);

  // Get the function "opt".
  auto *FuncInst3 = TestModCPP->findFuncExports("opt");
  EXPECT_NE(FuncInst3, nullptr);
  EXPECT_TRUE(FuncInst3->isHostFunction());
  auto &HostFuncInst3 = FuncInst3->getHostFunc();

  // Test: Run function successfully.
  EXPECT_TRUE(HostFuncInst3.run(CallFrame, {}, RetVal));
  EXPECT_EQ(RetVal[0].get<int32_t>(), 1);

  // Create the wasmedge_plugintest_c_module module instance.
  auto TestModC = createModuleC();
  ASSERT_TRUE(TestModC);
  // The host functions are implemented in the C API.
  // Therefore not test to invoke them here.
}

TEST(PluginCPPTest, Module) {
  // Create the wasmedge_plugintest_cpp_module module instance.
  auto TestModCPP = createModuleCPP();
  ASSERT_TRUE(TestModCPP);
  EXPECT_EQ(TestModCPP->getFuncExportNum(), 5U);
  EXPECT_NE(TestModCPP->findFuncExports("add"), nullptr);
  EXPECT_NE(TestModCPP->findFuncExports("sub"), nullptr);
  EXPECT_NE(TestModCPP->findFuncExports("arg_len"), nullptr);
  EXPECT_NE(TestModCPP->findFuncExports("opt"), nullptr);
  EXPECT_NE(TestModCPP->findFuncExports("name_size"), nullptr);

  // Create the wasmedge_plugintest_c_module module instance.
  auto TestModC = createModuleC();
  ASSERT_TRUE(TestModC);
  EXPECT_EQ(TestModC->getFuncExportNum(), 2U);
  EXPECT_NE(TestModC->findFuncExports("add"), nullptr);
  EXPECT_NE(TestModC->findFuncExports("sub"), nullptr);
}

TEST(PluginCPPTest, Component) {
  using namespace std::literals::string_view_literals;
  // Test a plug-in that has a component and links to the shared library alone.
  //
  //   1.  The shared library has each symbol that the plug-in needs.
  //   2.  The plug-in creates a component, and ends it.
  const auto Path =
      WasmEdge::u8path("./" WASMEDGE_LIB_PREFIX
                       "wasmedgePluginTestComponentCPP" WASMEDGE_LIB_EXTENSION);

  // 1.
#if WASMEDGE_OS_LINUX || WASMEDGE_OS_MACOS
  {
    // The loader binds lazily, so it does not find a symbol that is missing.
    void *const Handle = ::dlopen(Path.c_str(), RTLD_NOW | RTLD_LOCAL);
    ASSERT_NE(Handle, nullptr) << ::dlerror();
    ::dlclose(Handle);
  }
#endif

  // 2.
  {
    WasmEdge::Plugin::Plugin::load(Path);
    const auto *Plugin =
        WasmEdge::Plugin::Plugin::find("wasmedge_plugintest_component"sv);
    ASSERT_NE(Plugin, nullptr);
    const auto *Component =
        Plugin->findComponent("wasmedge:plugintest/component"sv);
    ASSERT_NE(Component, nullptr);
    const auto Comp = Component->create();
    ASSERT_TRUE(Comp);
    EXPECT_EQ(Comp->getComponentName(), "wasmedge:plugintest/component"sv);
  }
}

TEST(PluginCPPTest, OldAttachHookIsRefused) {
  // Test a plug-in that has its own copy of the runtime and only the attach
  // hook of earlier releases, which does nothing.
  TEST_PLUGIN(Plug, kCopy);
  *Plug->RuntimeAttach = nullptr;
  const auto Hook =
      Plug.get<bool(void *, void *)>("wasmedge_plugin_refheap_attach");
  ASSERT_TRUE(Hook);
  EXPECT_FALSE(Hook(WasmEdge::Runtime::RefHeap::getGlobal(),
                    &WasmEdge::Runtime::CanonicalTypeTable::getGlobal()));
  checkRefused(Plug, "has no attach function"sv);
  EXPECT_NE((*Plug->RuntimeProbe)(), WasmEdge::Runtime::getBoundState());
}

TEST(PluginCPPTest, HiddenDescriptorRuntimeIsRefused) {
  // Test a plug-in that links the shared library, while its descriptor belongs
  // to a hidden copy of the runtime.
  //
  //   1.  The copy does not attach.
  //   2.  The attach gives success, but the copy keeps its state.
#if defined(WASMEDGE_TEST_STATIC_PLUGINS)
  GTEST_SKIP() << "the plug-ins link no shared library";
#else

  // The copy does not attach.
  {
    TEST_PLUGIN(Plug, kCopy);
    EXPECT_EQ(Plug->GetLibraryState(), WasmEdge_RuntimeGetBoundState());
    EXPECT_NE((*Plug->RuntimeProbe)(), Plug->GetLibraryState());
    *Plug->RuntimeAttach = nullptr;
    checkRefused(Plug, "uses another copy of the runtime"sv);
  }

  // The attach gives success, but the copy keeps its state.
  {
    TEST_PLUGIN(Plug, kCopy);
    *Plug->RuntimeAttach = [](const void *) noexcept { return uint32_t{0}; };
    checkRefused(Plug, "still uses another copy of the runtime"sv);
  }
#endif
}

TEST(PluginCPPTest, NullProbeIsRefused) {
  // Test a plug-in whose descriptor has no probe, in C and in C++.
  for (const char *Library : {kSharedC, kShared}) {
    SCOPED_TRACE(Library);
    TEST_PLUGIN(Plug, Library);
    *Plug->RuntimeProbe = nullptr;
    checkRefused(Plug, "has no runtime probe"sv);
    EXPECT_EQ(Plug->Attaches, 0U);
  }
}

TEST(PluginCPPTest, StaticCxxPluginIsRefused) {
  // Test a plug-in that links the runtime of the host and a static C++ runtime.
#if defined(WASMEDGE_TEST_STATIC_PLUGINS)
  GTEST_SKIP() << "the plug-ins link no shared library";
#elif WASMEDGE_OS_LINUX && defined(WASMEDGE_TEST_STATIC_CXX_COPY)
  TEST_PLUGIN(Plug, "wasmedgePluginLoaderStatic");
  EXPECT_EQ((*Plug->RuntimeProbe)(), WasmEdge::Runtime::getBoundState());
  EXPECT_EQ(Plug->CXX->Fingerprint, WasmEdge::getABIFingerprint());
  checkRefused(Plug, "allocation domain"sv);
  EXPECT_EQ(Plug->Attaches, 0U);
#else
  GTEST_SKIP() << "this host has no static C++ runtime";
#endif
}

#if defined(_MSC_VER)
TEST(PluginCPPTest, StaticCRTPluginIsRefused) {
  // Test a plug-in that links the static C runtime.
  TEST_PLUGIN(Plug, "wasmedgePluginLoaderStatic");
  checkRefused(Plug, "allocation domain"sv);
}
#endif

TEST(PluginCPPTest, OldAPIVersionIsRefused) {
  // Test a plug-in of the previous version of the plug-in API, in C++ and in C.
  // The loader reads no other field of the descriptor.
  for (const char *Library : {kShared, kSharedC}) {
    SCOPED_TRACE(Library);
    TEST_PLUGIN(Plug, Library);
    --*Plug->APIVersion;
    Plug->Poison();
    checkRefused(Plug, "plugin API version"sv);
    EXPECT_EQ(Plug->Descriptors, 1U);
  }
}

TEST(PluginCPPTest, OtherFingerprintIsRefused) {
  // Test a plug-in of another C++ ABI that links the runtime of the host. It
  // has a module in the first round and a component in the second one.
  for (const bool IsModule : {true, false}) {
    SCOPED_TRACE(IsModule);
    for (const bool IsOther : {true, false}) {
      TEST_PLUGIN(Plug, kShared);
      auto &Desc = *Plug->CXX;
      (IsModule ? Desc.ComponentCount : Desc.ModuleCount) = 0;
      if (IsOther) {
        ++Desc.Fingerprint;
        checkRefused(Plug, "fingerprint"sv);
        continue;
      }
      EXPECT_TRUE(Plugin::load(Plug.getPath()));
      const auto *Loaded = Plugin::find(Plug.getName());
      ASSERT_NE(Loaded, nullptr);
      EXPECT_EQ(Loaded->modules().size(), IsModule ? 1U : 0U);
      EXPECT_EQ(Loaded->components().size(), IsModule ? 0U : 1U);
    }
  }
}

TEST(PluginCPPTest, RegisterPluginChecksDescriptor) {
  // Test the registrations that get no file.
  //
  //   1.  A descriptor gets the same checks as a file.
  //   2.  The adapter of a C descriptor keeps the probe and the attach function
  //       of the plug-in.
  const auto Expect = [](const TestPlugin &Plug, std::string_view Reason) {
    const auto Log =
        getLog([&] { EXPECT_FALSE(Plugin::registerPlugin(Plug->CXX)); });
    EXPECT_NE(Log.find(Reason), std::string::npos) << Log;
    EXPECT_EQ(Plugin::find(Plug.getName()), nullptr);
  };

  // A descriptor gets the same checks as a file.
  {
    TEST_PLUGIN(Plug, kShared);
    auto &Desc = *Plug->CXX;
    const auto Good = Desc;
    --Desc.APIVersion;
    Expect(Plug, "plugin API version"sv);
    Desc = Good;
    Desc.RuntimeProbe = nullptr;
    Expect(Plug, "has no runtime probe"sv);
    Desc = Good;
    ++Desc.Fingerprint;
    Expect(Plug, "fingerprint"sv);
    Desc = Good;
    Desc.Allocation = []() noexcept { return WasmEdge::AllocationDomain{}; };
    Expect(Plug, "allocation domain"sv);
    Desc.Allocation = nullptr;
    Expect(Plug, "allocation domain"sv);
    Desc = Good;
    Plug.keep();
    EXPECT_TRUE(Plugin::registerPlugin(&Desc));
    EXPECT_NE(Plugin::find(Plug.getName()), nullptr);
    EXPECT_FALSE(Plugin::registerPlugin(&Desc));
  }

  // The adapter of a C descriptor keeps the probe and the attach function of
  // the plug-in.
  {
    TEST_PLUGIN(Plug, kSharedC);
    FakeState = &FakeState;
    FakeAttaches = 0;
    *Plug->RuntimeProbe = getFakeState;
    *Plug->RuntimeAttach = attachFakeState;
    EXPECT_TRUE(Plugin::load(Plug.getPath()));
    EXPECT_EQ(FakeAttaches, 1U);
    EXPECT_EQ(FakeState, WasmEdge::Runtime::getBoundState());
  }
}

TEST(PluginCPPTest, SecondDescriptorIsFallback) {
  // Test a library with a C++ and a C descriptor.
  //
  //   1.  The C++ one is refused for now. A later load tries it again.
  //   2.  The C++ one is refused for good. The loader uses the C one.

  // The C++ one is refused for now. A later load tries it again.
  {
    TEST_PLUGIN(Plug, kShared);
    WasmEdge_PluginDescriptor Second{};
    Second.Name = Plug.getName();
    Second.APIVersion = WasmEdge_Plugin_CurrentAPIVersion;
    Plug->SecondC = &Second;
    FakeState = &FakeState;
    *Plug->RuntimeProbe = getFakeState;
    *Plug->RuntimeAttach = failAttach;
    checkRefused(Plug, "the attach of its copy of the runtime failed"sv);
    *Plug->RuntimeAttach = attachFakeState;
    EXPECT_TRUE(Plugin::load(Plug.getPath()));
    const auto *Loaded = Plugin::find(Plug.getName());
    ASSERT_NE(Loaded, nullptr);
    EXPECT_EQ(Loaded->modules().size(), 1U);
  }

  // The C++ one is refused for good. The loader uses the C one.
  {
    TEST_PLUGIN(Plug, kShared);
    WasmEdge_PluginDescriptor Second{};
    Second.Name = Plug.getName();
    Second.APIVersion = WasmEdge_Plugin_CurrentAPIVersion;
    Second.RuntimeProbe = *Plug->RuntimeProbe;
    Second.RuntimeAttach = *Plug->RuntimeAttach;
    Plug->SecondC = &Second;
    ++Plug->CXX->Fingerprint;
    EXPECT_TRUE(Plugin::load(Plug.getPath()));
    const auto *Loaded = Plugin::find(Plug.getName());
    ASSERT_NE(Loaded, nullptr);
    EXPECT_EQ(Loaded->modules().size(), 0U);
  }
}

TEST(PluginCPPTest, DescriptorAttachIsUsed) {
  // Test a plug-in with a hidden copy of the runtime, whose dependency exports
  // an attach function. The loader calls the one of the descriptor.
#if WASMEDGE_OS_LINUX
  TEST_PLUGIN(Plug, kCopy);
  const auto GetDecoyCalls = Plug.get<uint32_t()>("getDecoyCalls");
  const auto Exported =
      Plug.get<uint32_t(const void *)>("wasmedge_plugin_runtime_attach_v1");
  ASSERT_TRUE(GetDecoyCalls && Exported);
  const uint32_t Calls = GetDecoyCalls();
  EXPECT_EQ(Exported(nullptr), 0U);
  ASSERT_EQ(GetDecoyCalls(), Calls + 1) << "the lookup finds another function";

  EXPECT_NE((*Plug->RuntimeProbe)(), WasmEdge::Runtime::getBoundState());
  EXPECT_TRUE(Plugin::load(Plug.getPath()));
  EXPECT_EQ((*Plug->RuntimeProbe)(), WasmEdge::Runtime::getBoundState());
  EXPECT_EQ(Plug->Attaches, 1U);
  EXPECT_EQ(GetDecoyCalls(), Calls + 1);
  const auto *Loaded = Plugin::find(Plug.getName());
  ASSERT_NE(Loaded, nullptr);
  EXPECT_NE(Loaded->findModule("loader_module")->create(), nullptr);
  EXPECT_EQ(Plug->Creates, 1U);
#else
  GTEST_SKIP() << "only an ELF host finds the symbols of a dependency so";
#endif
}

TEST(PluginCPPTest, RefusedPluginWorkersStop) {
  // Test the exit of a process that refused a plug-in whose own copy of the
  // runtime has workers. The exit stops them.
#if !WASMEDGE_OS_WINDOWS
  const auto Res = WasmEdge::Subprocess::runChild(
      [] {
        // It exists before the plug-in, so it ends after the guard of it.
        static bool (*HasWorkers)() noexcept = nullptr;
        static const struct AtEnd {
          ~AtEnd() {
            if (HasWorkers != nullptr && HasWorkers()) {
              _exit(3);
            }
          }
        } Last;
        TestPlugin Plug(kUsedCopy);
        if (!Plug) {
          return 2;
        }
        HasWorkers = Plug->HasWorkers;
        --*Plug->APIVersion;
        checkRefused(Plug, "plugin API version"sv);
        EXPECT_TRUE(HasWorkers());
        return 0;
      },
      60s);
  EXPECT_FALSE(Res.TimedOut);
  EXPECT_EQ(Res.ExitCode, 0) << Res.Output;
#else
  GTEST_SKIP() << "the child process needs a POSIX host";
#endif
}

TEST(PluginCPPTest, RefusedPluginStaysMapped) {
  // Test a plug-in whose static initializer ran a collection and started the
  // workers of its own copy of the runtime. After a refusal, the library and
  // its workers stay.
  //
  //   1.  A refusal before the attach, for the version.
  //   2.  A refusal by the attach.
  for (const bool IsAttached : {false, true}) {
    SCOPED_TRACE(IsAttached);
    // The initializer runs on a thread that ends. A live thread that has
    // thread-local objects of a library keeps the library.
    std::optional<TestPlugin> Opened;
    std::thread([&Opened] { Opened.emplace(kUsedCopy); }).join();
    auto &Plug = *Opened;
    ASSERT_TRUE(Plug);
    ASSERT_TRUE(Plug->HasWorkers());
    if (!IsAttached) {
      --*Plug->APIVersion;
    }
    checkRefused(Plug, IsAttached ? "cannot attach to the host"sv
                                  : "plugin API version"sv);
    EXPECT_EQ(Plug->Attaches, IsAttached ? 1U : 0U);
    Plug.release();
    ASSERT_TRUE(isMapped(Plug.getPath()));
    EXPECT_TRUE(Plug->HasWorkers());
  }
}

TEST(PluginCPPTest, OneHandlePerRefusedFile) {
  // Test the loads of one file that the loader refuses.
  //
  //   1.  Later loads, also through a link, open no handle.
  //   2.  Two loads at once of a file that is refused for good.
  //   3.  Two loads at once of a file that is refused for now. A later load
  //       tries again.
  //   4.  Two loads at once of a file that is no library. A later load of a
  //       good file at the path succeeds. Best-effort race.

  // Later loads, also through a link, open no handle.
#if WASMEDGE_OS_LINUX
  {
    // The file is refused until the process exits, and the test unloads it.
    const auto Res = WasmEdge::Subprocess::runChild(
        [] {
          TestPlugin Plug(kSharedC);
          const FileLink Link(Plug.getPath());
          if (!Plug || !Link) {
            return 2;
          }
          --*Plug->APIVersion;
          for (uint32_t I = 0; I < 5; ++I) {
            checkRefused(Plug, "plugin API version"sv);
            EXPECT_FALSE(Plugin::load(Link.getPath()));
          }
          EXPECT_EQ(Plug->Descriptors, 1U);
          Plug.release();
          void *const Handle =
              ::dlopen(Plug.getPath().c_str(), RTLD_LAZY | RTLD_NOLOAD);
          if (Handle == nullptr) {
            return 3;
          }
          ::dlclose(Handle);
          EXPECT_TRUE(isMapped(Plug.getPath()));
          ::dlclose(Handle);
          EXPECT_FALSE(isMapped(Plug.getPath()));
          return 0;
        },
        60s);
    EXPECT_FALSE(Res.TimedOut);
    EXPECT_EQ(Res.ExitCode, 0) << Res.Output;
  }
#endif

  // Two loads at once of a file that is refused for good.
  {
    TEST_PLUGIN(Plug, kShared);
    const FileLink Link(Plug.getPath());
    Latch InDescriptor, Continue;
    auto Pause = [&] {
      InDescriptor.open();
      EXPECT_TRUE(Continue.wait());
    };
    ++Plug->CXX->Fingerprint;
    Plug->OnDescriptor = makeCallback(Pause);
    LoadThread First(Plug.getPath());
    ASSERT_TRUE(InDescriptor.wait());
    LoadThread Second(Link ? Link.getPath() : Plug.getPath());
    Second.waitUntilAsleep();
    Continue.open();
    EXPECT_FALSE(First.join());
    EXPECT_FALSE(Second.join());
    EXPECT_EQ(Plug->Descriptors, 1U);
    checkRefused(Plug, "fingerprint"sv);
    EXPECT_EQ(Plug->Descriptors, 1U);
  }

  // Two loads at once of a file that is refused for now. A later load tries
  // again.
  {
    TEST_PLUGIN(Plug, kShared);
    const FileLink Link(Plug.getPath());
    Latch InDescriptor, Continue;
    auto Pause = [&] {
      InDescriptor.open();
      EXPECT_TRUE(Continue.wait());
    };
    FakeState = &FakeState;
    FakeAttaches = 0;
    *Plug->RuntimeProbe = getFakeState;
    *Plug->RuntimeAttach = failAttach;
    Plug->OnDescriptor = makeCallback(Pause);
    LoadThread First(Plug.getPath());
    ASSERT_TRUE(InDescriptor.wait());
    LoadThread Second(Link ? Link.getPath() : Plug.getPath());
    const bool IsShared = Second.waitUntilAsleep();
    Plug->OnDescriptor = {};
    Continue.open();
    EXPECT_FALSE(First.join());
    EXPECT_FALSE(Second.join());
    const uint32_t Opened = Plug->Descriptors;
    EXPECT_LE(Opened, IsShared ? 1U : 2U);
    EXPECT_EQ(FakeAttaches, Opened);
    *Plug->RuntimeAttach = attachFakeState;
    EXPECT_TRUE(Plugin::load(Plug.getPath()));
    EXPECT_EQ(Plug->Descriptors, Opened + 1);
    EXPECT_TRUE(Plugin::load(Plug.getPath()));
    EXPECT_TRUE(!Link || Plugin::load(Link.getPath()));
    EXPECT_EQ(Plug->Descriptors, Opened + 1);
  }

  // Two loads at once of a file that is no library. A later load of a good file
  // at the path succeeds.
  {
    const auto Path = makePath(WASMEDGE_LIB_EXTENSION);
    std::ofstream(Path) << "no library";
    {
      const FileLink Link(Path);
      LoadThread First(Path);
      LoadThread Second(Link ? Link.getPath() : Path);
      EXPECT_FALSE(First.join());
      EXPECT_FALSE(Second.join());
    }
    std::error_code Error;
    std::filesystem::remove(Path, Error);
    ASSERT_FALSE(Error);
    TEST_PLUGIN(Plug, kShared, Path);
    EXPECT_TRUE(Plugin::load(Path));
  }
}

TEST(PluginCPPTest, ReplacedFileIsCheckedAgain) {
  // Test a refused file that another file replaces by a rename. The identity of
  // the path changes, but glibc gives the old library for the same path.
#if WASMEDGE_OS_LINUX
  if (!std::ifstream("/proc/self/maps")) {
    GTEST_SKIP() << "the loader needs procfs to find the old library";
  }
  TEST_PLUGIN(Old, kSharedC);
  TEST_PLUGIN(New, kSharedC);
  --*Old->APIVersion;
  checkRefused(Old, "plugin API version"sv);
  const auto Other = makePath(WASMEDGE_LIB_EXTENSION);
  std::error_code Error;
  std::filesystem::create_hard_link(New.getPath(), Other, Error);
  if (Error) {
    GTEST_SKIP() << "the file system has no hard links";
  }
  std::filesystem::rename(New.getPath(), Old.getPath(), Error);
  ASSERT_FALSE(Error);
  bool IsLoaded = false;
  const auto Log = getLog([&] { IsLoaded = Plugin::load(Old.getPath()); });
  EXPECT_TRUE(IsLoaded || Log.find("was replaced") != std::string::npos) << Log;
  EXPECT_EQ(Old->Descriptors, 1U);
  // The result for the old library is not a result for the new file.
  EXPECT_TRUE(Plugin::load(Other));
  EXPECT_NE(Plugin::find(New.getName()), nullptr);
  std::filesystem::remove(Other, Error);
#else
  GTEST_SKIP() << "the rename over a loaded library needs a Linux host";
#endif
}

TEST(PluginCPPTest, AttachCallsLoader) {
  // Test an attach function that calls the plug-in loader.
  //
  //   1.  It loads another file.
  //   2.  It loads its own file, which fails at once.
  //   3.  Two threads load two files, each of which loads the other one. A
  //       thread that loads a file does not wait for another one.
  //   4.  The function for the options of a plug-in calls the loader too.

  // It loads another file.
  {
    TEST_PLUGIN(Plug, kCopy);
    TEST_PLUGIN(Other, kShared);
    auto LoadOther = [&] { EXPECT_TRUE(Plugin::load(Other.getPath())); };
    Plug->OnAttach = makeCallback(LoadOther);
    EXPECT_TRUE(Plugin::load(Plug.getPath()));
    EXPECT_EQ(Plug->Attaches, 1U);
    EXPECT_NE(Plugin::find(Plug.getName()), nullptr);
    EXPECT_NE(Plugin::find(Other.getName()), nullptr);
  }

  // It loads its own file, which fails at once.
  {
    TEST_PLUGIN(Plug, kCopy);
    auto LoadSelf = [&] {
      const auto Log =
          getLog([&] { EXPECT_FALSE(Plugin::load(Plug.getPath())); });
      EXPECT_NE(Log.find("calls the loader for the same file"),
                std::string::npos)
          << Log;
    };
    Plug->OnAttach = makeCallback(LoadSelf);
    EXPECT_TRUE(Plugin::load(Plug.getPath()));
    EXPECT_EQ(Plug->Descriptors, 1U);
  }

  // Two threads load two files, each of which loads the other one. A thread
  // that loads a file does not wait for another one.
  {
    TEST_PLUGIN(Plug, kShared);
    TEST_PLUGIN(Other, kShared);
    std::array<Latch, 2> InDescriptor, IsTried;
    const auto LoadInner = [&](size_t Self, const TestPlugin &Inner) {
      InDescriptor[Self].open();
      EXPECT_TRUE(InDescriptor[1 - Self].wait());
      EXPECT_FALSE(Plugin::load(Inner.getPath()));
      IsTried[Self].open();
      EXPECT_TRUE(IsTried[1 - Self].wait());
    };
    auto LoadOther = [&] { LoadInner(0, Other); };
    auto LoadPlug = [&] { LoadInner(1, Plug); };
    Plug->OnDescriptor = makeCallback(LoadOther);
    Other->OnDescriptor = makeCallback(LoadPlug);
    LoadThread First(Plug.getPath());
    LoadThread Second(Other.getPath());
    EXPECT_TRUE(First.join());
    EXPECT_TRUE(Second.join());
  }

  // The function for the options of a plug-in calls the loader too.
  {
    TEST_PLUGIN(Plug, kShared);
    TEST_PLUGIN(Other, kShared);
    static const TestPlugin *Next;
    Next = &Other;
    Plug->CXX->AddOptions = [](const Plugin::PluginDescriptor *,
                               WasmEdge::PO::ArgumentParser &) noexcept {
      EXPECT_TRUE(Plugin::load(Next->getPath()));
    };
    EXPECT_TRUE(Plugin::load(Plug.getPath()));
    WasmEdge::PO::ArgumentParser Parser;
    Plugin::addPluginOptions(Parser);
    EXPECT_NE(Plugin::find(Other.getName()), nullptr);
    Plug->CXX->AddOptions = nullptr;
    Next = nullptr;
  }
}

TEST(PluginCPPTest, LoadLetsHandshakePass) {
  // Test a load on a thread with a registered stack, and a thread with one that
  // waits for the load. A handshake of the collector waits for neither.
  auto &Ctrl = *WasmEdge::Runtime::RefHeap::getGlobal()->getController();
  TEST_PLUGIN(Plug, kShared);
  Latch InDescriptor, Continue;
  auto Pause = [&] {
    InDescriptor.open();
    EXPECT_TRUE(Continue.wait());
  };
  Plug->OnDescriptor = makeCallback(Pause);
  LoadThread First(Plug.getPath(), &Ctrl);
  ASSERT_TRUE(InDescriptor.wait());
  LoadThread Second(Plug.getPath(), &Ctrl);
  Second.waitUntilAsleep();
  auto Handshake = std::async(std::launch::async, [&Ctrl] {
    EXPECT_TRUE(WasmEdge::GC::ExclusiveWindow::enter(
        Ctrl, WasmEdge::GC::ExclusiveState::Grow));
  });
  EXPECT_EQ(Handshake.wait_for(10s), std::future_status::ready);
  Continue.open();
  EXPECT_TRUE(First.join());
  EXPECT_TRUE(Second.join());
}

TEST(PluginCPPTest, ListRacesLoad) {
  // Test that a thread lists the plug-ins while another one loads some.
  // Best-effort race.
  TEST_PLUGIN(First, kSharedC);
  TEST_PLUGIN(Second, kSharedC);
  std::atomic<bool> IsDone{false};
  std::thread Reader([&] {
    size_t Last = 0;
    while (!IsDone) {
      const auto List = Plugin::getPlugins();
      EXPECT_GE(List.size(), Last);
      Last = List.size();
      for (const auto *Loaded : List) {
        EXPECT_EQ(Plugin::find(Loaded->name()), Loaded);
      }
    }
  });
  EXPECT_TRUE(Plugin::load(First.getPath()));
  EXPECT_TRUE(Plugin::load(Second.getPath()));
  IsDone = true;
  Reader.join();
  EXPECT_EQ(Plugin::getPlugins().back()->name(), Second.getName());
}

TEST(PluginCPPTest, LoadInsideCallbackFailsFast) {
  // Test a thread that another thread can wait for. It does not wait for the
  // load of a file on that other thread. The failure is not cached.
  //
  //   1.  A thread that runs a finalizer, and one that holds a long lock.
  //   2.  A thread in a host function of a VM. The other thread then calls
  //       into the VM.
  const auto Body = [] {
    class Call : public WasmEdge::Runtime::HostFunction<Call> {
    public:
      explicit Call(LoaderPluginTest::Callback C) noexcept : Func(C) {}
      WasmEdge::Expect<void> body(const WasmEdge::Runtime::CallingFrame &) {
        Func();
        return {};
      }

    private:
      const LoaderPluginTest::Callback Func;
    };
    // (module
    //   (import "host" "call" (func $call))
    //   (func (export "run") (call $call)))
    static constexpr std::array<WasmEdge::Byte, 50> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04,
        0x01, 0x60, 0x00, 0x00, 0x02, 0x0d, 0x01, 0x04, 0x68, 0x6f,
        0x73, 0x74, 0x04, 0x63, 0x61, 0x6c, 0x6c, 0x00, 0x00, 0x03,
        0x02, 0x01, 0x00, 0x07, 0x07, 0x01, 0x03, 0x72, 0x75, 0x6e,
        0x00, 0x01, 0x0a, 0x06, 0x01, 0x04, 0x00, 0x10, 0x00, 0x0b};

    TestPlugin Plug(kShared);
    if (!Plug) {
      return 2;
    }
    const auto ExpectFailure = [&Plug] {
      const auto Log =
          getLog([&] { EXPECT_FALSE(Plugin::load(Plug.getPath())); });
      EXPECT_NE(Log.find("cannot wait for it"), std::string::npos) << Log;
    };

    Latch InDescriptor, Continue;
    auto InCallback = [&] {
      EXPECT_NE(WasmEdge::GC::Controller::getLockDepth(), 0U);
      ExpectFailure();
      Continue.open();
    };
    WasmEdge::Runtime::Instance::ModuleInstance Host("host");
    Host.addHostFunc("call", std::make_unique<Call>(makeCallback(InCallback)));
    WasmEdge::VM::VM TestVM{WasmEdge::Configure()};
    if (!TestVM.registerModule(Host) || !TestVM.loadWasm(Wasm) ||
        !TestVM.validate() || !TestVM.instantiate()) {
      return 3;
    }
    auto CallVM = [&] {
      InDescriptor.open();
      EXPECT_TRUE(Continue.wait());
      EXPECT_TRUE(TestVM.registerModule("other", Wasm));
    };
    Plug->OnDescriptor = makeCallback(CallVM);
    LoadThread Loader(Plug.getPath());
    if (!InDescriptor.wait()) {
      return 4;
    }

    // A thread that runs a finalizer, and one that holds a long lock.
    {
      const WasmEdge::GC::FinalizerScope Scope;
      ExpectFailure();
    }
    {
      const WasmEdge::GC::LockDepthScope Scope;
      ExpectFailure();
    }

    // A thread in a host function of a VM. The other thread then calls into the
    // VM.
    EXPECT_TRUE(TestVM.execute("run"));
    EXPECT_TRUE(Loader.join());
    EXPECT_EQ(Plug->Descriptors, 1U);
    EXPECT_TRUE(Plugin::load(Plug.getPath()));
    return 0;
  };
#if WASMEDGE_OS_WINDOWS
  EXPECT_EQ(Body(), 0);
#else
  const auto Res = WasmEdge::Subprocess::runChild(Body, 60s);
  EXPECT_FALSE(Res.TimedOut);
  EXPECT_EQ(Res.ExitCode, 0) << Res.Output;
#endif
}

TEST(PluginCPPTest, OriginDependencyLoads) {
  // Test a plug-in that finds a library by its own directory.
#if WASMEDGE_OS_LINUX || WASMEDGE_OS_MACOS
  const auto Res = WasmEdge::Subprocess::runChild(loadByOrigin, 60s);
  EXPECT_FALSE(Res.TimedOut);
  EXPECT_EQ(Res.ExitCode, 0) << Res.Output;
#else
  GTEST_SKIP() << "Windows has no path from the directory of the library";
#endif
}

TEST(PluginCPPTest, OriginLoadsWithoutProcfs) {
  // Test the same plug-in in a namespace that hides procfs.
#if WASMEDGE_OS_LINUX
  constexpr int kForbidden = 77;
  const auto Res = WasmEdge::Subprocess::runChild(
      [] {
        if (::unshare(CLONE_NEWUSER | CLONE_NEWNS) != 0 ||
            ::mount("none", "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0 ||
            ::mount("none", "/proc", "tmpfs", 0, nullptr) != 0) {
          return kForbidden;
        }
        EXPECT_FALSE(std::filesystem::exists("/proc/self/maps"));
        return loadByOrigin();
      },
      60s);
  EXPECT_FALSE(Res.TimedOut);
  if (Res.ExitCode == kForbidden) {
    GTEST_SKIP() << "the host forbids a user namespace";
  }
  EXPECT_EQ(Res.ExitCode, 0) << Res.Output;
#else
  GTEST_SKIP() << "only a Linux host has such a namespace";
#endif
}

TEST(PluginCPPTest, RefusalRetriesAfterStartup) {
  // Test a load while the host cannot create its heap. A later load of the file
  // tries again.
  //
  //   1.  A plug-in that uses the runtime of the host.
  //   2.  A plug-in with a copy of the runtime, which attaches.
#if !WASMEDGE_OS_WINDOWS
  if (!WasmEdge::Subprocess::hasAddressSpaceLimit()) {
    GTEST_SKIP() << "the test needs a limit of the address space";
  }
  for (const char *Library : {kShared, kCopy}) {
    SCOPED_TRACE(Library);
    const auto Res = WasmEdge::Subprocess::runChild(
        [Library] {
          TestPlugin Plug(Library);
          if (!Plug) {
            return 2;
          }
          WasmEdge::Subprocess::ChildLimits Limits;
          Limits.AddressSpace = UINT64_C(1) << 18;
          if (!WasmEdge::Subprocess::Detail::applyLimits(Limits)) {
            return 3;
          }
          checkRefused(Plug, "cannot create its reference heap"sv);
          checkRefused(Plug, "cannot create its reference heap"sv);
          EXPECT_EQ(Plug->Descriptors, 2U);
          EXPECT_EQ(Plug->Attaches, 0U);
          EXPECT_TRUE(WasmEdge::Subprocess::raiseLimit(RLIMIT_AS));
          EXPECT_TRUE(Plugin::load(Plug.getPath()));
          EXPECT_EQ((*Plug->RuntimeProbe)(),
                    WasmEdge::Runtime::getBoundState());
          EXPECT_NE(Plugin::find(Plug.getName()), nullptr);
          return 0;
        },
        60s);
    EXPECT_FALSE(Res.TimedOut);
    EXPECT_EQ(Res.ExitCode, 0) << Res.Output;
  }
#else
  GTEST_SKIP() << "the child process needs a POSIX host";
#endif
}

TEST(PluginCPPTest, DirectoryWithBadFiles) {
  // Test a directory with entries that are no plug-in. The scan finds the good
  // plug-ins next to them and below them, and follows no link to a directory.
  const auto Dir = makePath("");
  const auto Outside = makePath("");
  std::error_code Error;
  std::filesystem::create_directories(Dir / "a" / "b", Error);
  ASSERT_FALSE(Error);
  std::filesystem::create_directories(Outside, Error);
  ASSERT_FALSE(Error);
  std::filesystem::create_directory_symlink(".." / Outside.filename(),
                                            Dir / "9linked", Error);
  {
    const std::string Name = "wasm" WASMEDGE_LIB_EXTENSION;
    for (const auto &Path : {Dir, Dir / "a"}) {
      std::ofstream(Path / ("0text" WASMEDGE_LIB_EXTENSION)) << "no library";
      std::ofstream(Path / ("1empty" WASMEDGE_LIB_EXTENSION));
      std::ofstream(Path / "2notes.txt") << "no library";
      std::filesystem::create_directory(
          Path / ("3directory" WASMEDGE_LIB_EXTENSION), Error);
      std::filesystem::create_symlink(
          "missing", Path / ("4broken" WASMEDGE_LIB_EXTENSION), Error);
      std::filesystem::create_symlink("5self" WASMEDGE_LIB_EXTENSION,
                                      Path / ("5self" WASMEDGE_LIB_EXTENSION),
                                      Error);
      std::filesystem::create_directory_symlink(".", Path / "6loop", Error);
      const auto Secret = Path / ("7secret" WASMEDGE_LIB_EXTENSION);
      std::ofstream(Secret) << "no library";
      std::filesystem::permissions(Secret, std::filesystem::perms::none, Error);
      std::filesystem::create_directory(Path / "8closed", Error);
      std::filesystem::permissions(Path / "8closed",
                                   std::filesystem::perms::none, Error);
    }
    TEST_PLUGIN(Top, kShared, Dir / Name);
    TEST_PLUGIN(Below, kSharedC, Dir / "a" / "b" / Name);
    TEST_PLUGIN(Refused, kSharedC, Dir / "a" / ("old" WASMEDGE_LIB_EXTENSION));
    --*Refused->APIVersion;
    TEST_PLUGIN(Linked, kSharedC, Outside / Name);
    EXPECT_TRUE(Plugin::load(Dir));
    EXPECT_EQ(Linked->Descriptors, 0U);
    EXPECT_EQ(Top->Descriptors, 1U);
    EXPECT_EQ(Below->Descriptors, 1U);
    EXPECT_EQ(Refused->Descriptors, 1U);
  }
  for (const auto &Path : {Dir, Dir / "a"}) {
    std::filesystem::permissions(Path / "8closed", std::filesystem::perms::all,
                                 Error);
  }
  std::filesystem::remove_all(Dir, Error);
  std::filesystem::remove_all(Outside, Error);
}

GTEST_API_ int main(int argc, char **argv) {
  testing::InitGoogleTest(&argc, argv);
#if !WASMEDGE_OS_LINUX
  // This program and the shared library are two copies of the runtime. The load
  // attaches the library before a test uses it.
  if (!WasmEdge::Plugin::Plugin::load(WasmEdge::u8path(
          "./" WASMEDGE_LIB_PREFIX
          "wasmedgePluginTestModuleCPP" WASMEDGE_LIB_EXTENSION))) {
    return EXIT_FAILURE;
  }
#endif
  return RUN_ALL_TESTS();
}
