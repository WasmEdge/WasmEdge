// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "plugin/plugin.h"
#include "common/config.h"
#include "common/errcode.h"
#include "common/filesystem.h"
#include "common/version.h"
#include "gc/controller.h"
#include "loader/shared_library.h"
#include "runtime/refheap.h"
#include "runtime/sharedstate.h"
#include "wasmedge/wasmedge.h"

// BUILTIN-PLUGIN: Headers for built-in plug-ins.
#include "plugin/wasi_logging/module.h"

#include <algorithm>
#include <cinttypes>
#include <condition_variable>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <variant>

#if WASMEDGE_OS_LINUX || WASMEDGE_OS_MACOS
#include <dlfcn.h>
#include <fcntl.h>
#include <pwd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#elif WASMEDGE_OS_WINDOWS
#include "system/winapi.h"

/// Path of the module that has the address.
static bool GetAddressModuleFileName(const void *Address,
                                     std::filesystem::path &Path) {
  WasmEdge::winapi::HMODULE_ Module = nullptr;

  if (!WasmEdge::winapi::GetModuleHandleExW(
          WasmEdge::winapi::GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS_ |
              WasmEdge::winapi::GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT_,
          static_cast<WasmEdge::winapi::LPCWSTR_>(Address), &Module)) {
    return false;
  }

  std::vector<wchar_t> Buffer;
  WasmEdge::winapi::DWORD_ CopiedSize;
  do {
    Buffer.resize(Buffer.size() + WasmEdge::winapi::MAX_PATH_);
    CopiedSize = WasmEdge::winapi::GetModuleFileNameW(
        Module, Buffer.data(),
        static_cast<WasmEdge::winapi::DWORD_>(Buffer.size()));
    if (CopiedSize == 0) {
      return false;
    }
  } while (CopiedSize >= Buffer.size());

  Path.assign(std::wstring_view(Buffer.data(), CopiedSize));
  return true;
}
#endif

namespace WasmEdge {

namespace PO {
template <> struct Parser<WasmEdge_String> {
  static cxx20::expected<WasmEdge_String, Error>
  parse(std::string Value) noexcept {
    if (!Value.empty()) {
      const uint32_t Length = static_cast<uint32_t>(Value.size());
      char *Buf = new char[Value.size()];
      std::copy_n(Value.data(), Value.size(), Buf);
      return WasmEdge_String{/* Length */ Length, /* Buf */ Buf};
    }
    return WasmEdge_String{/* Length */ 0, /* Buf */ nullptr};
  }
};
} // namespace PO

namespace Plugin {

LoadScope::Ids LoadScope::getIds() noexcept {
  return {GC::getThreadRecord().LoadId, Runtime::getSharedState().LastLoadId};
}

std::unique_ptr<Runtime::Instance::ModuleInstance>
PluginModule::create() const noexcept {
  using namespace std::literals;
  assuming(Desc);
  std::unique_ptr<Runtime::Instance::ModuleInstance> Mod(Desc->Create(Desc));
  if (Mod) {
    if (const auto Err = Mod->getHostAddError()) {
      spdlog::error(*Err);
      spdlog::error("Plugin module {} lacks a host function."sv, Desc->Name);
      return nullptr;
    }
  }
  return Mod;
}

namespace {

class CAPIPluginRegister {
public:
  CAPIPluginRegister(const CAPIPluginRegister &) = delete;
  CAPIPluginRegister &operator=(const CAPIPluginRegister &) = delete;

  ~CAPIPluginRegister() noexcept {
    // Remove this register's entries from the static lookup so that a discarded
    // register (failed registration) leaves no dangling keys behind.
    const std::lock_guard Lock(LookupMutex);
    for (const auto &ModuleDesc : ModuleDescriptions) {
      DescriptionLookup.erase(&ModuleDesc);
    }
  }

  /// The caller checked the API version of `Desc`.
  CAPIPluginRegister(const WasmEdge_PluginDescriptor *Desc) noexcept {
    const std::lock_guard Lock(LookupMutex);
    ModuleDescriptions.resize(Desc->ModuleCount);
    for (size_t I = 0; I < ModuleDescriptions.size(); ++I) {
      ModuleDescriptions[I].Name = Desc->ModuleDescriptions[I].Name;
      ModuleDescriptions[I].Description =
          Desc->ModuleDescriptions[I].Description;
      ModuleDescriptions[I].Create = &createWrapper;
      DescriptionLookup.emplace(&ModuleDescriptions[I],
                                &Desc->ModuleDescriptions[I]);
    }

    Descriptor.Name = Desc->Name;
    Descriptor.Description = Desc->Description;
    Descriptor.APIVersion = Desc->APIVersion;
    Descriptor.Version.Major = Desc->Version.Major;
    Descriptor.Version.Minor = Desc->Version.Minor;
    Descriptor.Version.Patch = Desc->Version.Patch;
    Descriptor.Version.Build = Desc->Version.Build;
    Descriptor.ModuleCount = Desc->ModuleCount;
    Descriptor.ModuleDescriptions = ModuleDescriptions.data();
    Descriptor.AddOptions = &addOptionsWrapper;
    // The other runtime fields keep the values of the host. A C plugin passes
    // only handles, so it has no C++ ABI to check.
    Descriptor.RuntimeProbe = Desc->RuntimeProbe;
    Descriptor.RuntimeAttach = Desc->RuntimeAttach;

    for (size_t I = 0; I < Desc->ProgramOptionCount; ++I) {
      const auto *OptionDesc = &Desc->ProgramOptions[I];
      auto Emplace = [OptionDesc, this](auto InPlaceType, auto *Storage,
                                        auto *DefaultValue) {
        Options.emplace_back(
            std::piecewise_construct, std::tuple{OptionDesc},
            std::tuple{InPlaceType, PO::Description(OptionDesc->Description),
                       Storage, DefaultValue});
      };
      switch (Desc->ProgramOptions[I].Type) {
      case WasmEdge_ProgramOptionType_None:
        break;
      case WasmEdge_ProgramOptionType_Toggle:
        Emplace(std::in_place_type<PO::Option<PO::Toggle *>>,
                static_cast<bool *>(OptionDesc->Storage),
                static_cast<const bool *>(OptionDesc->DefaultValue));
        break;
      case WasmEdge_ProgramOptionType_Int8:
        Emplace(std::in_place_type<PO::Option<int8_t *>>,
                static_cast<int8_t *>(OptionDesc->Storage),
                static_cast<const int8_t *>(OptionDesc->DefaultValue));
        break;
      case WasmEdge_ProgramOptionType_Int16:
        Emplace(std::in_place_type<PO::Option<int16_t *>>,
                static_cast<int16_t *>(OptionDesc->Storage),
                static_cast<const int16_t *>(OptionDesc->DefaultValue));
        break;
      case WasmEdge_ProgramOptionType_Int32:
        Emplace(std::in_place_type<PO::Option<int32_t *>>,
                static_cast<int32_t *>(OptionDesc->Storage),
                static_cast<const int32_t *>(OptionDesc->DefaultValue));
        break;
      case WasmEdge_ProgramOptionType_Int64:
        Emplace(std::in_place_type<PO::Option<int64_t *>>,
                static_cast<int64_t *>(OptionDesc->Storage),
                static_cast<const int64_t *>(OptionDesc->DefaultValue));
        break;
      case WasmEdge_ProgramOptionType_UInt8:
        Emplace(std::in_place_type<PO::Option<uint8_t *>>,
                static_cast<uint8_t *>(OptionDesc->Storage),
                static_cast<const uint8_t *>(OptionDesc->DefaultValue));
        break;
      case WasmEdge_ProgramOptionType_UInt16:
        Emplace(std::in_place_type<PO::Option<uint16_t *>>,
                static_cast<uint16_t *>(OptionDesc->Storage),
                static_cast<const uint16_t *>(OptionDesc->DefaultValue));
        break;
      case WasmEdge_ProgramOptionType_UInt32:
        Emplace(std::in_place_type<PO::Option<uint32_t *>>,
                static_cast<uint32_t *>(OptionDesc->Storage),
                static_cast<const uint32_t *>(OptionDesc->DefaultValue));
        break;
      case WasmEdge_ProgramOptionType_UInt64:
        Emplace(std::in_place_type<PO::Option<uint64_t *>>,
                static_cast<uint64_t *>(OptionDesc->Storage),
                static_cast<const uint64_t *>(OptionDesc->DefaultValue));
        break;
      case WasmEdge_ProgramOptionType_Float:
        Emplace(std::in_place_type<PO::Option<float *>>,
                static_cast<float *>(OptionDesc->Storage),
                static_cast<const float *>(OptionDesc->DefaultValue));
        break;
      case WasmEdge_ProgramOptionType_Double:
        Emplace(std::in_place_type<PO::Option<double *>>,
                static_cast<double *>(OptionDesc->Storage),
                static_cast<const double *>(OptionDesc->DefaultValue));
        break;
      case WasmEdge_ProgramOptionType_String:
        Emplace(std::in_place_type<PO::Option<WasmEdge_String *>>,
                static_cast<WasmEdge_String *>(OptionDesc->Storage),
                static_cast<const WasmEdge_String *>(OptionDesc->DefaultValue));
        break;
      }
    }
  }
  const Plugin::PluginDescriptor *descriptor() const noexcept {
    return &Descriptor;
  }

private:
  static Runtime::Instance::ModuleInstance *
  createWrapper(const PluginModule::ModuleDescriptor *Descriptor) noexcept {
    static_assert(std::is_standard_layout_v<CAPIPluginRegister>);
    const WasmEdge_ModuleDescriptor *Source = nullptr;
    {
      const std::lock_guard Lock(LookupMutex);
      if (auto Iter = DescriptionLookup.find(Descriptor);
          likely(Iter != DescriptionLookup.end())) {
        Source = Iter->second;
      }
    }
    return likely(Source != nullptr)
               ? reinterpret_cast<Runtime::Instance::ModuleInstance *>(
                     Source->Create(Source))
               : nullptr;
  }
  static void addOptionsWrapper(const Plugin::PluginDescriptor *Descriptor,
                                PO::ArgumentParser &Parser
                                [[maybe_unused]]) noexcept {
    const CAPIPluginRegister *This =
        reinterpret_cast<const CAPIPluginRegister *>(
            reinterpret_cast<uintptr_t>(Descriptor) -
            offsetof(CAPIPluginRegister, Descriptor));
    for (auto &Option : This->Options) {
      std::visit(
          [&Option, &Parser](auto &POOption) {
            Parser.add_option(Option.first->Name, POOption);
          },
          Option.second);
    }
  }

  Plugin::PluginDescriptor Descriptor;
  mutable std::vector<std::pair<
      const WasmEdge_ProgramOption *,
      std::variant<PO::Option<PO::Toggle *>, PO::Option<int8_t *>,
                   PO::Option<int16_t *>, PO::Option<int32_t *>,
                   PO::Option<int64_t *>, PO::Option<uint8_t *>,
                   PO::Option<uint16_t *>, PO::Option<uint32_t *>,
                   PO::Option<uint64_t *>, PO::Option<float *>,
                   PO::Option<double *>, PO::Option<WasmEdge_String *>>>>
      Options;
  std::vector<PluginModule::ModuleDescriptor> ModuleDescriptions;
  /// Guards `DescriptionLookup`.
  static std::mutex LookupMutex;
  static std::unordered_map<const PluginModule::ModuleDescriptor *,
                            const WasmEdge_ModuleDescriptor *>
      DescriptionLookup;
};
std::mutex CAPIPluginRegister::LookupMutex;
std::unordered_map<const PluginModule::ModuleDescriptor *,
                   const WasmEdge_ModuleDescriptor *>
    CAPIPluginRegister::DescriptionLookup;

std::vector<std::unique_ptr<CAPIPluginRegister>> CAPIPluginRegisters;

/// Identity of a file: the device and the inode, or the serial number of the
/// volume and the file index on Windows.
struct FileId {
  uint64_t Device;
  uint64_t Index;
  bool operator==(const FileId &R) const noexcept {
    return Device == R.Device && Index == R.Index;
  }
};
struct FileIdHash {
  size_t operator()(const FileId &Id) const noexcept {
    return std::hash<uint64_t>()(Id.Index * UINT64_C(0x9e3779b97f4a7c15) ^
                                 Id.Device);
  }
};

#if WASMEDGE_OS_WINDOWS
std::optional<FileId> getFileId(const std::filesystem::path &Path) noexcept {
#if NTDDI_VERSION >= NTDDI_WIN8
  const auto File = winapi::CreateFile2(
      Path.c_str(), winapi::FILE_READ_ATTRIBUTES_,
      winapi::FILE_SHARE_VALID_FLAGS_, winapi::OPEN_EXISTING_, nullptr);
#else
  const auto File =
      winapi::CreateFileW(Path.c_str(), winapi::FILE_READ_ATTRIBUTES_,
                          winapi::FILE_SHARE_VALID_FLAGS_, nullptr,
                          winapi::OPEN_EXISTING_, 0, nullptr);
#endif
  if (File == winapi::INVALID_HANDLE_VALUE_) {
    return std::nullopt;
  }
  winapi::BY_HANDLE_FILE_INFORMATION_ Info;
  const bool HasInfo = winapi::GetFileInformationByHandle(File, &Info) != 0;
  winapi::CloseHandle(File);
  if (!HasInfo) {
    return std::nullopt;
  }
  return FileId{Info.dwVolumeSerialNumber,
                (static_cast<uint64_t>(Info.nFileIndexHigh) << 32) |
                    Info.nFileIndexLow};
}
#else
FileId makeFileId(const struct stat &Info) noexcept {
  return {static_cast<uint64_t>(Info.st_dev),
          static_cast<uint64_t>(Info.st_ino)};
}
#endif

#if WASMEDGE_OS_LINUX
/// Identity of the file that is mapped at `Address`, from procfs. Its device
/// can differ from the one of `stat`, for example on btrfs and overlayfs.
std::optional<FileId> getMappedId(const void *Address) noexcept {
  std::ifstream Maps("/proc/self/maps");
  const uint64_t Target = reinterpret_cast<uintptr_t>(Address);
  for (std::string Line; std::getline(Maps, Line);) {
    uint64_t Begin, End, Major, Minor, Inode;
    if (std::sscanf(Line.c_str(),
                    "%" SCNx64 "-%" SCNx64 " %*s %*s %" SCNx64 ":%" SCNx64
                    " %" SCNu64,
                    &Begin, &End, &Major, &Minor, &Inode) == 5 &&
        Begin <= Target && Target < End) {
      if (Inode == 0) {
        return std::nullopt;
      }
      return FileId{(Major << 32) | Minor, Inode};
    }
  }
  return std::nullopt;
}
#endif

/// The file at a path before its load. While the object exists, no other file
/// gets its identity on Linux.
class PluginFile {
public:
  explicit PluginFile(const std::filesystem::path &Path) noexcept {
#if WASMEDGE_OS_WINDOWS
    Id = getFileId(Path);
#elif WASMEDGE_OS_LINUX
    const int File = ::open(Path.c_str(), O_RDONLY | O_CLOEXEC);
    if (File < 0) {
      return;
    }
    struct stat Info;
    if (::fstat(File, &Info) == 0) {
      void *const Address = ::mmap(nullptr, 1, PROT_READ, MAP_PRIVATE, File, 0);
      if (Address != MAP_FAILED) {
        Page = Address;
        Id = makeFileId(Info);
        MappedId = getMappedId(Page);
      }
    }
    ::close(File);
#else
    struct stat Info;
    if (::stat(Path.c_str(), &Info) == 0) {
      Id = makeFileId(Info);
    }
#endif
  }
  ~PluginFile() noexcept {
#if WASMEDGE_OS_LINUX
    if (Page != nullptr) {
      ::munmap(Page, 1);
    }
#endif
  }
  PluginFile(const PluginFile &) = delete;
  PluginFile &operator=(const PluginFile &) = delete;

  /// Null if the file cannot be read.
  const std::optional<FileId> &getId() const noexcept { return Id; }

  /// Whether the library that has `Address` was loaded from this file. Linux
  /// compares the mapped files. Without procfs, and on other hosts, the file at
  /// the path of the library counts.
  bool isImage(const void *Address) const noexcept {
#if WASMEDGE_OS_WINDOWS
    std::filesystem::path Path;
    return GetAddressModuleFileName(Address, Path) && getFileId(Path) == Id;
#else
#if WASMEDGE_OS_LINUX
    if (MappedId) {
      return getMappedId(Address) == MappedId;
    }
#endif
    Dl_info Image;
    struct stat Info;
    return ::dladdr(Address, &Image) != 0 && Image.dli_fname != nullptr &&
           ::stat(Image.dli_fname, &Info) == 0 && makeFileId(Info) == Id;
#endif
  }

private:
  std::optional<FileId> Id;
#if WASMEDGE_OS_LINUX
  void *Page = nullptr;
  std::optional<FileId> MappedId;
#endif
};

/// Result of a load or of a registration.
struct LoadResult {
  enum class Kind : uint8_t {
    Accepted,
    /// A later load of the same file gives the same result.
    Persistent,
    /// A later load can succeed.
    Transient,
  };
  Kind Result = Kind::Accepted;
  /// Why the plugin is refused.
  std::string Reason;
  spdlog::level::level_enum Level = spdlog::level::err;

  /// Log the reason for the plugin at `Path`. Returns whether it is accepted.
  bool report(std::string_view Path) const noexcept {
    if (Result != Kind::Accepted) {
      spdlog::log(Level, "Plugin {} is refused: {}"sv, Path, Reason);
    }
    return Result == Kind::Accepted;
  }
};

template <typename... ArgsT>
LoadResult refuse(fmt::format_string<ArgsT...> Format, ArgsT &&...Args) {
  return {LoadResult::Kind::Persistent,
          fmt::format(Format, std::forward<ArgsT>(Args)...)};
}
LoadResult refuseForNow(std::string_view Reason) {
  return {LoadResult::Kind::Transient, std::string(Reason)};
}

/// A load of a file that runs now, or whose result a waiting thread still
/// reads.
struct ActiveLoad {
  FileId File;
  std::thread::id Owner;
  std::optional<LoadResult> Result;
};

/// What the loader knows about the files. `Plugin::Mutex` guards it.
struct LoadTable {
  /// Paths of the accepted files.
  std::unordered_set<std::string> AcceptedPaths;
  /// Final results.
  std::unordered_map<FileId, LoadResult, FileIdHash> Results;
  std::vector<std::shared_ptr<ActiveLoad>> Active;
  /// Wakes the threads that wait for the result of an active load.
  std::condition_variable_any Done;
};
LoadTable &getLoadTable() noexcept {
  // Never destroyed, because a thread can wait in it while the process exits.
  static LoadTable &Table = *new LoadTable;
  return Table;
}

/// The C and the C++ descriptor have the version at the same offset, and it
/// does not change. The other fields count only after this check.
std::optional<LoadResult> checkVersion(uint32_t Version) {
  if (Version != Plugin::CurrentAPIVersion) {
    return refuse("it has the plugin API version {}, and the host needs the "
                  "version {}. Build the plugin again."sv,
                  Version, uint32_t{Plugin::CurrentAPIVersion});
  }
  return std::nullopt;
}

/// Run the checks of a descriptor in their order. Holds no lock.
LoadResult checkDescriptor(const Plugin::PluginDescriptor &Desc) {
  using Runtime::AttachResult;
  if (auto Refusal = checkVersion(Desc.APIVersion)) {
    return *std::move(Refusal);
  }
  if (Plugin::find(Desc.Name) != nullptr) {
    auto Refusal = refuse("the name {} is already loaded."sv, Desc.Name);
    Refusal.Level = spdlog::level::debug;
    return Refusal;
  }

  const auto HasHeap = [] {
    return Runtime::RefHeap::tryGetGlobal().has_value();
  };
  constexpr auto NoHeap = "the host cannot create its reference heap."sv;
  if (Desc.RuntimeProbe == nullptr) {
    return refuse("it has no runtime probe. A plugin in C sets it with "
                  "WasmEdge_Plugin_RuntimeFields."sv);
  }
  const auto *Host = Runtime::getBoundState();
  if (Desc.RuntimeProbe() != Host) {
    if (Desc.RuntimeAttach == nullptr) {
      return refuse("it uses another copy of the runtime and has no attach "
                    "function."sv);
    }
    if (!HasHeap()) {
      return refuseForNow(NoHeap);
    }
    switch (static_cast<AttachResult>(Desc.RuntimeAttach(Host))) {
    case AttachResult::Success:
      break;
    case AttachResult::Transient:
      return refuseForNow("the attach of its copy of the runtime failed."sv);
    default:
      return refuse("its copy of the runtime cannot attach to the host. The "
                    "copy was used before, or its ABI or its allocator "
                    "differs."sv);
    }
    if (Desc.RuntimeProbe() != Host) {
      return refuse("it still uses another copy of the runtime after the "
                    "attach."sv);
    }
  }
  if (Desc.Fingerprint != getABIFingerprint()) {
    return refuse("its C++ ABI fingerprint is {:016x}, and that of the host is "
                  "{:016x}. Build both with the same compiler, C++ library, "
                  "and options."sv,
                  Desc.Fingerprint, uint64_t{getABIFingerprint()});
  }
  if (Desc.Allocation == nullptr ||
      Desc.Allocation() != Runtime::getSharedState().Domain) {
    return refuse("its allocation domain differs from that of the host. Link "
                  "both to the same shared C and C++ runtime."sv);
  }
  if (!HasHeap()) {
    return refuseForNow(NoHeap);
  }
  return {};
}

} // namespace

std::shared_mutex WasmEdge::Plugin::Plugin::Mutex;
std::deque<Plugin> WasmEdge::Plugin::Plugin::PluginRegistry;
std::unordered_map<std::string_view, std::size_t, Hash::Hash>
    WasmEdge::Plugin::Plugin::PluginNameLookup;

struct Plugin::Registrar {
  /// Check a descriptor and register its plugin. `Source` is the adapter that
  /// owns the descriptor, or null.
  static LoadResult
  registerChecked(const PluginDescriptor &Desc,
                  const std::filesystem::path &Path,
                  std::unique_ptr<CAPIPluginRegister> Source) noexcept {
    auto Result = checkDescriptor(Desc);
    if (Result.Result == LoadResult::Kind::Accepted) {
      Plugin New(&Desc);
      New.Path = Path;
      const std::unique_lock Lock(Mutex);
      if (!insert(std::move(New))) {
        Result = {LoadResult::Kind::Persistent,
                  "another thread loaded its name."};
      } else if (Source) {
        CAPIPluginRegisters.push_back(std::move(Source));
      }
    }
    return Result;
  }

  /// Add a plugin, unless its name is taken. The caller holds `Mutex`.
  static bool insert(Plugin &&New) noexcept {
    if (!PluginNameLookup.emplace(New.name(), PluginRegistry.size()).second) {
      return false;
    }
    PluginRegistry.push_back(std::move(New));
    return true;
  }

  static bool loadDirectory(const std::filesystem::path &Path) noexcept {
    // An entry that cannot be read does not end the scan. Links to directories
    // are not followed, so the scan ends.
    bool IsLoaded = false;
    std::error_code Error;
    for (std::filesystem::directory_iterator It(Path, Error), End;
         !Error && It != End; It.increment(Error)) {
      std::error_code EntryError;
      const auto &Entry = It->path();
      if (std::filesystem::is_directory(It->symlink_status(EntryError))) {
        IsLoaded |= loadDirectory(Entry);
      } else if (u8string(Entry.extension()) == WASMEDGE_LIB_EXTENSION &&
                 It->is_regular_file(EntryError)) {
        IsLoaded |= loadFile(Entry);
      }
    }
    return IsLoaded;
  }

  /// Load the plugin of a file, or get the result of an earlier load.
  static bool loadFile(const std::filesystem::path &Path) noexcept {
    const std::string Name = u8string(Path);
    auto &Table = getLoadTable();
    {
      const std::shared_lock Lock(Mutex);
      if (Table.AcceptedPaths.count(Name) != 0) {
        return true;
      }
    }
    const PluginFile File(Path);
    if (!File.getId()) {
      return refuseForNow("the file cannot be read."sv).report(Name);
    }
    const auto Result = loadOnce(Path, File);
    if (Result.Result == LoadResult::Kind::Accepted) {
      const std::unique_lock Lock(Mutex);
      Table.AcceptedPaths.insert(Name);
    }
    return Result.report(Name);
  }

  static LoadResult loadOnce(const std::filesystem::path &Path,
                             const PluginFile &File) noexcept {
    auto &Table = getLoadTable();
    const FileId Id = *File.getId();
    const auto Self = std::this_thread::get_id();
    const auto Load = std::make_shared<ActiveLoad>();
    Load->File = Id;
    Load->Owner = Self;
    std::shared_ptr<ActiveLoad> Other;
    bool IsOwner = false;
    {
      const std::unique_lock Lock(Mutex);
      if (const auto It = Table.Results.find(Id); It != Table.Results.end()) {
        return It->second;
      }
      for (const auto &Entry : Table.Active) {
        IsOwner = IsOwner || Entry->Owner == Self;
        if (Entry->File == Id) {
          Other = Entry;
        }
      }
      if (!Other) {
        Table.Active.push_back(Load);
      }
    }
    if (Other) {
      return waitFor(*Other, IsOwner);
    }

    LoadResult Result;
    {
      std::optional<GC::NativeScope> Native;
      GC::enterNative(Native);
      Result = open(Path, File);
    }
    const std::unique_lock Lock(Mutex);
    if (Result.Result != LoadResult::Kind::Transient) {
      Table.Results.emplace(Id, Result);
    }
    Table.Active.erase(
        std::find(Table.Active.begin(), Table.Active.end(), Load));
    Load->Result = Result;
    Table.Done.notify_all();
    return Result;
  }

  /// Get the result of the load `Other`. `IsOwner` tells whether the calling
  /// thread runs a load.
  static LoadResult waitFor(const ActiveLoad &Other, bool IsOwner) noexcept {
    if (Other.Owner == std::this_thread::get_id()) {
      return refuseForNow("a load of the file calls the loader for the same "
                          "file."sv);
    }
    if (IsOwner || GC::Controller::getLockDepth() != 0 ||
        GC::Controller::isFinalizing()) {
      return refuseForNow("another thread loads the file, and this thread "
                          "cannot wait for it."sv);
    }
    std::optional<GC::NativeScope> Native;
    GC::enterNative(Native);
    std::unique_lock Lock(Mutex);
    getLoadTable().Done.wait(Lock,
                             [&Other] { return Other.Result.has_value(); });
    return *Other.Result;
  }

  /// Open the library and register its plugin. Holds no lock.
  static LoadResult open(const std::filesystem::path &Path,
                         const PluginFile &File) noexcept {
    const auto Lib = std::make_shared<Loader::SharedLibrary>();
    if (!Lib->load(Path)) {
      return refuseForNow("the library cannot be opened."sv);
    }
    // The library can have threads, also if it is refused. So it stays.
    struct Detacher {
      Loader::SharedLibrary &Lib;
      ~Detacher() noexcept { Lib.detach(); }
    } const Detach{*Lib};

    const auto GetCXX = Lib->get<const PluginDescriptor *()>("GetDescriptor");
    const auto GetC = Lib->get<decltype(WasmEdge_Plugin_GetDescriptor)>(
        "WasmEdge_Plugin_GetDescriptor");
    const void *Address = Lib->getImageAddress();
    if (Address == nullptr && GetCXX) {
      Address = reinterpret_cast<const void *>(GetCXX.get());
    }
    if (Address == nullptr && GetC) {
      Address = reinterpret_cast<const void *>(GetC.get());
    }
    if (Address != nullptr && !File.isImage(Address)) {
      return refuseForNow("the loaded library is not the file at the path. The "
                          "file was replaced."sv);
    }

    auto Result = refuse("it has no plugin descriptor."sv);
    Result.Level = spdlog::level::debug;
    if (GetCXX) {
      if (const auto *Desc = GetCXX()) {
        Result = registerChecked(*Desc, Path, nullptr);
      }
    }
    if (GetC && Result.Result == LoadResult::Kind::Persistent) {
      if (const auto *Desc = GetC()) {
        if (GetCXX) {
          Result.report(u8string(Path));
        }
        Result = registerC(*Desc, Path);
      }
    }
    return Result;
  }

  static LoadResult registerC(const WasmEdge_PluginDescriptor &Desc,
                              const std::filesystem::path &Path) noexcept {
    if (auto Refusal = checkVersion(Desc.APIVersion)) {
      return *std::move(Refusal);
    }
    auto Adapter = std::make_unique<CAPIPluginRegister>(&Desc);
    const auto &Adapted = *Adapter->descriptor();
    return registerChecked(Adapted, Path, std::move(Adapter));
  }
};

void Plugin::loadFromDefaultPaths() noexcept {
  registerBuiltInPlugins();
  for (const auto &Path : Plugin::Plugin::getDefaultPluginPaths()) {
    Plugin::Plugin::load(Path);
  }
}

std::vector<std::filesystem::path> Plugin::getDefaultPluginPaths() noexcept {
  using namespace std::literals::string_view_literals;
  std::vector<std::filesystem::path> Result;
  std::error_code Error;

  // Extra directories from environ variable. Empty entries are skipped.
  if (const auto ExtraEnv = ::getenv("WASMEDGE_PLUGIN_PATH")) {
#if WASMEDGE_OS_WINDOWS
    const char Separator = ';';
#else
    const char Separator = ':';
#endif
    std::string_view ExtraEnvStr = ExtraEnv;
    while (!ExtraEnvStr.empty()) {
      const auto Sep = ExtraEnvStr.find(Separator);
      if (const auto Entry = ExtraEnvStr.substr(0, Sep); !Entry.empty()) {
        Result.push_back(u8path(Entry));
      }
      if (Sep == std::string_view::npos) {
        break;
      }
      ExtraEnvStr.remove_prefix(Sep + 1);
    }
  }

  // Plugin directory for the WasmEdge installation.
#if WASMEDGE_OS_LINUX || WASMEDGE_OS_MACOS
  Dl_info DLInfo;
  int Status =
      dladdr(reinterpret_cast<void *>(Plugin::getDefaultPluginPaths), &DLInfo);
  if (Status != 0) {
    if (DLInfo.dli_fname == nullptr) {
      spdlog::error(
          "Address matched to a shared object but not to any symbol "sv
          "within the object. dli_fname is null."sv);
      return Result;
    }
    auto LibPath = u8path(DLInfo.dli_fname).parent_path().lexically_normal();
    const auto UsrStr = "/usr"sv;
    const auto LibStr = "/lib"sv;
    const auto &PathStr = LibPath.native();
    // If the installation path is under "/usr/lib" or "/usr/lib64", the traced
    // library path will be "/lib" or "/lib64".
    if (PathStr.compare(0, UsrStr.size(), UsrStr) != 0 &&
        PathStr.compare(0, LibStr.size(), LibStr) != 0) {
      // The installation path of the WasmEdge library is not under "/usr", such
      // as "$HOME/.wasmedge". Plug-in path will be in "LIB_PATH/../plugin".
      Result.push_back(LibPath / u8path(".."sv) / u8path("plugin"sv));
    }
    // The installed plug-ins are in "LIB_PATH/wasmedge".
    Result.push_back(LibPath / u8path(kPluginInstallDir));
  } else {
    spdlog::error(ErrCode::Value::NonNullRequired);
    spdlog::error("Address could not be matched to any shared object. "sv
                  "Detailed error information is not available."sv);
    return Result;
  }
#elif WASMEDGE_OS_WINDOWS
  // Global plugin directory.
  if (std::filesystem::path Path; GetAddressModuleFileName(
          reinterpret_cast<void *>(Plugin::getDefaultPluginPaths), Path)) {
    Result.push_back(Path.parent_path());
    // The installed plug-ins are in "..\lib\wasmedge" of the module directory.
    Result.push_back(
        (Path.parent_path() / u8path(kPluginInstallDir)).lexically_normal());
  } else {
    spdlog::error("Failed to get the path of the current module."sv);
  }

  // Local home plugin directory.
  std::filesystem::path Home;
  if (const auto HomeEnv = ::getenv("USERPROFILE")) {
    Home = u8path(HomeEnv);
  } else {
#if NTDDI_VERSION >= NTDDI_VISTA
    wchar_t *Path = nullptr;
    if (winapi::HRESULT_ Res = winapi::SHGetKnownFolderPath(
            winapi::FOLDERID_Profile, 0, nullptr, &Path);
        winapi::SUCCEEDED_(Res)) {
      Home = std::filesystem::path(Path);
      winapi::CoTaskMemFree(Path);
    }
#else
    wchar_t Path[winapi::MAX_PATH_];
    if (winapi::HRESULT_ Res = winapi::SHGetFolderPathW(
            nullptr, winapi::CSIDL_PROFILE_, nullptr, 0, Path);
        winapi::SUCCEEDED_(Res)) {
      Home = std::filesystem::path(Path);
    }
#endif
  }
  Result.push_back(Home / u8path(".wasmedge"sv) / u8path("plugin"sv));
#endif

  return Result;
}

WASMEDGE_EXPORT bool Plugin::load(const std::filesystem::path &Path) noexcept {
  std::error_code Error;
  const auto Status = std::filesystem::status(Path, Error);
  if (std::filesystem::is_directory(Status)) {
    return Registrar::loadDirectory(Path);
  }
  return std::filesystem::is_regular_file(Status) &&
         u8string(Path.extension()) == WASMEDGE_LIB_EXTENSION &&
         Registrar::loadFile(Path);
}

bool Plugin::registerPlugin(const PluginDescriptor *Desc) noexcept {
  std::optional<GC::NativeScope> Native;
  GC::enterNative(Native);
  const auto Result = Registrar::registerChecked(*Desc, {}, nullptr);
  return Result.report("from a descriptor"sv);
}

void Plugin::addPluginOptions(PO::ArgumentParser &Parser) noexcept {
  for (const auto *Plugin : getPlugins()) {
    Plugin->registerOptions(Parser);
  }
}

WASMEDGE_EXPORT const Plugin *Plugin::find(std::string_view Name) noexcept {
  std::shared_lock Lock(Mutex);
  if (auto Iter = PluginNameLookup.find(Name); Iter != PluginNameLookup.end()) {
    // Safe to return after releasing the lock: std::deque never relocates
    // existing elements when later plugins are appended.
    return std::addressof(PluginRegistry[Iter->second]);
  }
  return nullptr;
}

const std::deque<Plugin> &Plugin::plugins() noexcept { return PluginRegistry; }

std::size_t Plugin::getPluginCount() noexcept {
  std::shared_lock Lock(Mutex);
  return PluginRegistry.size();
}

const Plugin *Plugin::getPlugin(std::size_t Index) noexcept {
  std::shared_lock Lock(Mutex);
  return Index < PluginRegistry.size() ? &PluginRegistry[Index] : nullptr;
}

std::vector<const Plugin *> Plugin::getPlugins() {
  std::shared_lock Lock(Mutex);
  std::vector<const Plugin *> List;
  List.reserve(PluginRegistry.size());
  for (const auto &Plugin : PluginRegistry) {
    List.push_back(&Plugin);
  }
  return List;
}

void Plugin::registerBuiltInPlugins() noexcept {
  const std::unique_lock Lock(Mutex);
  // BUILTIN-PLUGIN: Register wasi-logging here. May be refactored in 0.15.0.
  Registrar::insert(Plugin(&Host::WasiLoggingModule::PluginDescriptor));
}

Plugin::Plugin(const PluginDescriptor *D) noexcept : Desc(D) {
  for (const auto &ModuleDesc : Span<const PluginModule::ModuleDescriptor>(
           D->ModuleDescriptions, D->ModuleCount)) {
    const auto Index = ModuleRegistry.size();
    ModuleRegistry.push_back(PluginModule(&ModuleDesc));
    ModuleNameLookup.emplace(ModuleDesc.Name, Index);
  }
  for (const auto &ComponentDesc :
       Span<const PluginComponent::ComponentDescriptor>(
           D->ComponentDescriptions, D->ComponentCount)) {
    const auto Index = ComponentRegistry.size();
    ComponentRegistry.push_back(PluginComponent(&ComponentDesc));
    ComponentNameLookup.emplace(ComponentDesc.Name, Index);
  }
}

WASMEDGE_EXPORT const PluginModule *
Plugin::findModule(std::string_view Name) const noexcept {
  if (auto Iter = ModuleNameLookup.find(Name); Iter != ModuleNameLookup.end()) {
    return std::addressof(ModuleRegistry[Iter->second]);
  }
  return nullptr;
}

WASMEDGE_EXPORT const PluginComponent *
Plugin::findComponent(std::string_view Name) const noexcept {
  if (auto Iter = ComponentNameLookup.find(Name);
      Iter != ComponentNameLookup.end()) {
    return std::addressof(ComponentRegistry[Iter->second]);
  }
  return nullptr;
}
} // namespace Plugin
} // namespace WasmEdge
