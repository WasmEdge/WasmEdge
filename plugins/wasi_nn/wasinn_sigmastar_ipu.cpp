// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors
// SigmaStar IPU backend for WasmEdge WASI-NN (Phase 1 minimal implementation).
#include "wasinn_sigmastar_ipu.h"
#include "wasinn_sigmastar_ipu_utils.h"
#include "wasinnenv.h"

#include "spdlog/spdlog.h"

#ifdef WASMEDGE_PLUGIN_WASI_NN_BACKEND_SIGMASTAR_IPU

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <system_error>
#include <vector>

#include <fcntl.h>    // openat, O_NOFOLLOW, O_DIRECTORY, O_CLOEXEC
#include <sys/stat.h> // mkdirat, S_IRWXU
#include <unistd.h>   // mkdtemp, write, close

using namespace WasmEdge::Host::WASINN::SigmaStarIPUDetail;

namespace {

using namespace WasmEdge;
using namespace WasmEdge::Host;  // makes WASINN:: visible without pulling in bare Graph/Context

constexpr const char *TAG = "[WASI-NN] SigmaStarIPU backend: ";

// RAII owner for a file descriptor used during extraction.
class ScopedFd {
public:
  explicit ScopedFd(int Fd = -1) noexcept : Fd_(Fd) {}
  ~ScopedFd() noexcept { reset(); }
  ScopedFd(const ScopedFd &) = delete;
  ScopedFd &operator=(const ScopedFd &) = delete;
  ScopedFd(ScopedFd &&Other) noexcept : Fd_(Other.Fd_) { Other.Fd_ = -1; }
  ScopedFd &operator=(ScopedFd &&Other) noexcept {
    if (this != &Other) {
      reset();
      Fd_ = Other.Fd_;
      Other.Fd_ = -1;
    }
    return *this;
  }
  int get() const noexcept { return Fd_; }
  bool valid() const noexcept { return Fd_ >= 0; }
  int release() noexcept {
    int F = Fd_;
    Fd_ = -1;
    return F;
  }
  void reset(int Fd = -1) noexcept {
    if (Fd_ >= 0)
      ::close(Fd_);
    Fd_ = Fd;
  }

private:
  int Fd_;
};

// Open every parent directory component of Rel starting from a pinned root
// descriptor. Each component is opened with O_NOFOLLOW|O_DIRECTORY so no
// symlink is ever followed, and missing directories are created atomically
// with owner-only permissions. A guest holding a writable /tmp preopen cannot
// swap a checked pathname for an absolute symlink between validation and the
// write, because no path outside the pinned descriptor tree is ever resolved
// (review: descriptor-relative, no-follow creation to prevent symlink races).
// Newly created directories are charged to the shared entry budget. Returns
// an owning descriptor for the parent directory, or an invalid descriptor on
// any symlink, traversal, budget overflow or filesystem error.
ScopedFd openParentDirAt(int RootFd, const std::filesystem::path &Rel,
                         ExtractionBudget &Budget) noexcept {
  const auto Parent = Rel.parent_path();
  if (Parent.is_absolute())
    return ScopedFd();
  // Duplicate the pinned root so the caller keeps ownership of RootFd.
  int Cur = ::openat(RootFd, ".", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (Cur < 0)
    return ScopedFd();
  ScopedFd Current(Cur);
  for (const auto &Part : Parent) {
    const std::string Name = Part.string();
    // A leading "." is emitted by ordinary archives such as
    // `tar -cf model.tar -C model .`; it is harmless. Parent traversal and
    // root components are unsafe and must never be created.
    if (Name.empty() || Name == ".")
      continue;
    if (Name == ".." || Name == "/")
      return ScopedFd();
    int Next = ::openat(Current.get(), Name.c_str(),
                        O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (Next < 0) {
      if (errno != ENOENT)
        return ScopedFd();
      if (!Budget.addEntry())
        return ScopedFd();
      if (::mkdirat(Current.get(), Name.c_str(), S_IRWXU) != 0)
        return ScopedFd();
      Next = ::openat(Current.get(), Name.c_str(),
                      O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    }
    if (Next < 0)
      return ScopedFd();
    Current.reset(Next);
  }
  return Current; // ownership transferred to caller
}

// Create one regular file relative to a pinned parent descriptor. The final
// component is also opened with O_NOFOLLOW, so a planted symlink at the leaf
// cannot redirect the write outside the extraction tree. Budget is charged
// before touching the filesystem for both the entry and its bytes.
bool writeFileAt(int ParentFd, const std::string &Leaf, const uint8_t *Data,
                 size_t Size, ExtractionBudget &Budget) noexcept {
  if (Leaf.empty() || Leaf == "." || Leaf == ".." ||
      Leaf.find('/') != std::string::npos || Leaf.find('\\') != std::string::npos)
    return false;
  if (!Budget.addEntry() || !Budget.addBytes(Size))
    return false;
  int Fd = ::openat(ParentFd, Leaf.c_str(),
                    O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC,
                    S_IRUSR | S_IWUSR);
  if (Fd < 0)
    return false;
  ScopedFd Out(Fd);
  size_t Written = 0;
  while (Written < Size) {
    const ssize_t N = ::write(Out.get(), Data + Written, Size - Written);
    if (N < 0) {
      if (errno == EINTR)
        continue;
      return false;
    }
    if (N == 0)
      return false;
    Written += static_cast<size_t>(N);
  }
  return true;
}

// Create a fresh, owner-only directory atomically. mkdtemp() applies mode
// 0700 at creation time, so there is no window in which a permissive umask
// would let another local user open a model file between mkdir and chmod.
std::filesystem::path createPrivateTempDir(
    const std::filesystem::path &Base) noexcept {
  // The XXXXXX suffix from mkdtemp() already guarantees uniqueness. Do not
  // embed a heap address in the name: another guest sharing /tmp (or any
  // local user listing it) could recover a host pointer despite mode 0700
  // (review: omit the pointer from the prefix).
  constexpr const char *Prefix = "wasinn_sigs_ipu_";
  std::string Tmpl = (Base / (std::string(Prefix) + "XXXXXX")).string();
  std::vector<char> Buf(Tmpl.begin(), Tmpl.end());
  Buf.push_back('\0');
  if (::mkdtemp(Buf.data()) == nullptr)
    return {};
  return std::filesystem::path(Buf.data());
}

// On Linux the SDK can be given a descriptor-bound pathname: /proc/self/fd/N
// resolves through the pinned descriptor even if the original pathname was
// renamed and replaced by a symlink. The backend targets the Linux MI_IPU
// board; keep a plain path fallback for non-Linux compilation.
std::string fdPath(int Fd) noexcept {
#ifdef __linux__
  return "/proc/self/fd/" + std::to_string(Fd);
#else
  return {};
#endif
}

bool extractTar(WasmEdge::Span<const uint8_t> Tar,
                const std::filesystem::path &Dest) noexcept {
  constexpr size_t Block = 512;
  size_t Off = 0;
  const size_t Total = Tar.size();
  ExtractionBudget Budget;
  // Pin the extraction root with a descriptor. Every later open is relative
  // to this descriptor with O_NOFOLLOW, so a guest holding a writable /tmp
  // preopen cannot redirect a checked pathname to an absolute symlink between
  // validation and write (TOCTOU).
  ScopedFd Root(::open(Dest.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  if (!Root.valid()) {
    spdlog::error("{}cannot open extraction root '{}'", TAG, Dest.string());
    return false;
  }
  while (Off + Block <= Total) {
    TarEntry Entry;
    if (!parseTarEntry(Tar, Off, Entry)) {
      spdlog::error("{}malformed tar header at offset {}", TAG, Off);
      return false;
    }
    if (Entry.End)
      return true;
    const std::string &Name = Entry.Name;
    const size_t FileSize = Entry.Size;
    const char TypeFlag = Entry.Type;
    Off += Block; // advance past header

    if (Off + FileSize > Total) {
      spdlog::error("{}tar entry '{}' size {} exceeds archive", TAG, Name, FileSize);
      return false;
    }
    // Only extract regular files ('0' or NUL) with safe relative paths.
    const bool IsFile = (TypeFlag == '0' || TypeFlag == '\0');
    if (IsFile && safeRelativePath(Name)) {
      const std::filesystem::path Rel(Name);
      // Charge directories against the same shared budget as files, before
      // creating them, and refuse symlinks at every level.
      ScopedFd Parent = openParentDirAt(Root.get(), Rel, Budget);
      if (!Parent.valid()) {
        spdlog::error("{}unsafe or over-budget tar path '{}'", TAG, Name);
        return false;
      }
      if (!writeFileAt(Parent.get(), Rel.filename().string(),
                       Tar.data() + Off, FileSize, Budget)) {
        spdlog::error("{}extraction budget exceeded or write failed for '{}'",
                      TAG, Name);
        return false;
      }
    }
    // Advance past data, rounded up to 512-byte boundary.
    size_t Padded = (FileSize + Block - 1) / Block * Block;
    Off += Padded;
  }
  return false; // no end-of-archive marker
}

} // namespace

namespace WasmEdge::Host::WASINN::SigmaStarIPU {

// Prefer the descriptor-bound path for all SDK reads. The original pathname
// is retained only for logging and cleanup.
std::string modelAccessPath(const Graph &SG) noexcept {
  return SG.ModelFdPath.empty() ? SG.ModelPath.string() : SG.ModelFdPath;
}

Expect<ErrNo> load(WASINN::WasiNNEnvironment &Env, WASINN::Graph &G,
                   WasmEdge::Span<const WasmEdge::Span<uint8_t>> Builders,
                   WASINN::Device) noexcept {
  if (Builders.empty()) {
    spdlog::error("{}no graph builders", TAG);
    return ErrNo::InvalidArgument;
  }

  std::error_code EC;
  auto &SG = G.get<Graph>();
  if (SG.StagingFd >= 0) {
    ::close(SG.StagingFd);
    SG.StagingFd = -1;
  }
  SG.ModelFdPath.clear();
  std::filesystem::path ModelPath;
  // Identity of the owned staging directory, captured at creation and checked
  // again before any path-based access (symlink-swap defence).
  uint64_t StagingDev = 0;
  uint64_t StagingIno = 0;

  // Phase 3 unload/reload: release resources from a previous load before
  // replacing them. The framework may call load again on the same graph
  // (e.g. after a set_input metadata reload). Without this, the old Model's
  // MI_IPU handles and any owned temp dir would leak.
  if (SG.Model) {
    spdlog::info("{}reload: releasing previous model", TAG);
    SG.Model.reset();  // destructor frees MI_IPU channels
  }
  if (!SG.ModelDir.empty()) {
    std::filesystem::remove_all(SG.ModelDir, EC);
    if (EC) {
      spdlog::warn("{}reload: failed to remove old temp dir {}: {}", TAG,
                   SG.ModelDir.string(), EC.message());
      EC.clear();
    }
    SG.ModelDir.clear();
  }

  // ---- Mode A: path mode (Phase 1 for large models) -------------------------
  // Builders[0] = "file://<absolute model dir>" (direct), or
  //               "preload:<absolute model dir>" (via --nn-preload).
  // Both markers name a HOST path and must never be honoured for a guest
  // builder: only a builder registered by --nn-preload is authorised.
  // Builders[1], when present, is the optional load_by_name_with_config
  // metadata JSON (see WasiNNEnvironment::mdBuild).
  std::string B0(Builders[0].begin(), Builders[0].end());
  const std::string Prefix = "file://";
  const std::string PreloadPrefix = "preload:";
  const bool IsPathMode = B0.rfind(Prefix, 0) == 0 ||
                          B0.rfind(PreloadPrefix, 0) == 0;
  if (IsPathMode && !Env.isPreloaded(Builders[0])) {
    spdlog::error("{}host path builder is not authorised by --nn-preload", TAG);
    return ErrNo::InvalidArgument;
  }
  if (B0.rfind(Prefix, 0) == 0) {
    ModelPath = B0.substr(Prefix.size());
    std::error_code PathEC;
    if (!std::filesystem::exists(ModelPath / "config.json", PathEC) || PathEC) {
      spdlog::error("{}path-mode model invalid: {}", TAG, ModelPath.string());
      return ErrNo::ModelNotFound;
    }
    const auto Settings = Builders.size() > 1
                              ? parseGenerationSettings(Builders[1])
                              : GenerationSettings{};
    SG.MaxNewTokens = Settings.MaxNewTokens;
    SG.UseChatTemplate = Settings.UseChatTemplate;
    SG.ModelDir.clear();
  } else if (B0.rfind(PreloadPrefix, 0) == 0) {
    // --nn-preload default:SIGMASTAR_IPU:CPU:<model path> passes the path as
    // "preload:<path>" (see wasinnenv.cpp). Treat it like file:// mode.
    ModelPath = B0.substr(PreloadPrefix.size());
    std::error_code PathEC;
    if (!std::filesystem::exists(ModelPath / "config.json", PathEC) || PathEC) {
      spdlog::error("{}path-mode model invalid: {}", TAG, ModelPath.string());
      return ErrNo::ModelNotFound;
    }
    // max_new_tokens is not present in the model config files; a caller that
    // uses load_by_name_with_config supplies it in the metadata builder.
    const auto Settings = Builders.size() > 1
                              ? parseGenerationSettings(Builders[1])
                              : GenerationSettings{};
    SG.MaxNewTokens = Settings.MaxNewTokens;
    SG.UseChatTemplate = Settings.UseChatTemplate;
    SG.ModelDir.clear(); // borrowed path: do not delete on destruction
  } else {
    // ---- Mode B: metadata + tar package -------------------------------------
    if (Builders.size() != 2) {
      spdlog::error("{}tar mode needs 2 builders (metadata, tar), got {}",
                    TAG, Builders.size());
      return ErrNo::InvalidArgument;
    }
    const auto Settings = parseGenerationSettings(Builders[0]);
    SG.MaxNewTokens = Settings.MaxNewTokens;
    SG.UseChatTemplate = Settings.UseChatTemplate;
    auto Base = std::filesystem::temp_directory_path(EC);
    if (EC) {
      spdlog::error("{}temp_directory_path failed: {}", TAG, EC.message());
      return ErrNo::RuntimeError;
    }
    ModelPath = createPrivateTempDir(Base);
    if (ModelPath.empty()) {
      spdlog::error("{}cannot create a private temp dir under {}", TAG,
                    Base.string());
      return ErrNo::RuntimeError;
    }
    SG.ModelDir = ModelPath; // owned temp dir: removed on destruction/failure
    // Capture the directory identity now, while the freshly created path is
    // still the one we made. Every later path-based access re-verifies it.
    {
      ScopedFd Fresh(::open(ModelPath.c_str(),
                            O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
      struct stat St {};
      if (!Fresh.valid() || ::fstat(Fresh.get(), &St) != 0) {
        spdlog::error("{}cannot stat private temp dir {}", TAG,
                      ModelPath.string());
        std::filesystem::remove_all(SG.ModelDir, EC);
        SG.ModelDir.clear();
        return ErrNo::RuntimeError;
      }
      StagingDev = static_cast<uint64_t>(St.st_dev);
      StagingIno = static_cast<uint64_t>(St.st_ino);
    }
    if (!extractTar(Builders[1], ModelPath)) {
      spdlog::error("{}tar extraction failed", TAG);
      std::filesystem::remove_all(SG.ModelDir, EC);
      SG.ModelDir.clear();
      return ErrNo::InvalidArgument;
    }
  }

  // Pin the resolved directory with a descriptor and perform every SDK read
  // through /proc/self/fd/N. A guest that can write the staging parent may
  // rename the pathname, but descriptor-bound reads cannot be redirected to a
  // different directory or a planted symlink.
  ScopedFd Pinned(::open(ModelPath.c_str(),
                         O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  if (!Pinned.valid() || fdPath(Pinned.get()).empty()) {
    spdlog::error("{}cannot pin model directory '{}'", TAG, ModelPath.string());
    G.setInvalid();
    if (!SG.ModelDir.empty()) {
      std::filesystem::remove_all(SG.ModelDir, EC);
      SG.ModelDir.clear();
    }
    return ErrNo::RuntimeError;
  }
  struct stat St {};
  if (::fstat(Pinned.get(), &St) != 0) {
    spdlog::error("{}cannot stat pinned model directory '{}'", TAG,
                  ModelPath.string());
    G.setInvalid();
    if (!SG.ModelDir.empty()) {
      std::filesystem::remove_all(SG.ModelDir, EC);
      SG.ModelDir.clear();
    }
    return ErrNo::RuntimeError;
  }
  if (StagingDev != 0 &&
      (static_cast<uint64_t>(St.st_dev) != StagingDev ||
       static_cast<uint64_t>(St.st_ino) != StagingIno)) {
    spdlog::error("{}staging dir changed during load; refusing path '{}'", TAG,
                  ModelPath.string());
    G.setInvalid();
    if (!SG.ModelDir.empty()) {
      std::filesystem::remove_all(SG.ModelDir, EC);
      SG.ModelDir.clear();
    }
    return ErrNo::RuntimeError;
  }
  const std::string AccessPath = fdPath(Pinned.get());

  if (!hasRequiredModelFiles(std::filesystem::path(AccessPath))) {
    spdlog::error("{}model package incomplete: {}", TAG, ModelPath.string());
    if (!SG.ModelDir.empty()) {
      std::filesystem::remove_all(SG.ModelDir, EC);
      SG.ModelDir.clear();
    }
    return ErrNo::ModelNotFound;
  }

  // The concrete architecture (e.g. Qwen2ForCausalLM) is registered by the
  // builder's licensed SDK, which is linked in out-of-tree via
  // WASINN_SIGMASTAR_SDK. No vendor architecture source is shipped here.
  // Phase 3 perf: time model loading separately from inference.
  auto LoadStart = std::chrono::steady_clock::now();
  // Phase 3 error handling: from_pretrained() throws (e.g. MI_IPU_CreateCHN
  // failure when MMA heap is exhausted). load() is noexcept, so an uncaught
  // exception would call std::terminate and abort the whole WasmEdge process.
  // Translate it to a WASI-NN error and leave the graph unready.
  try {
    SG.Model = sgsmz::Model::from_pretrained(AccessPath);
  } catch (const std::exception &E) {
    spdlog::error("{}from_pretrained threw for {}: {}", TAG,
                  ModelPath.string(), E.what());
    SG.Model.reset();
    G.setInvalid();
    if (!SG.ModelDir.empty()) {
      std::filesystem::remove_all(SG.ModelDir, EC);
      SG.ModelDir.clear();
    }
    return ErrNo::RuntimeError;
  }
  if (!SG.Model) {
    spdlog::error("{}from_pretrained failed: {}", TAG, ModelPath.string());
    G.setInvalid();
    if (!SG.ModelDir.empty()) {
      std::filesystem::remove_all(SG.ModelDir, EC);
      SG.ModelDir.clear();
    }
    return ErrNo::RuntimeError;
  }
  auto LoadMs = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - LoadStart)
                    .count();
  SG.Model->set_max_new_tokens(SG.MaxNewTokens);
  SG.StagingFd = Pinned.release(); // keep descriptor-bound reads alive
  SG.ModelFdPath = AccessPath;
  SG.ModelPath = ModelPath;   // retained for logging and cleanup only
  SG.Tokenizer.reset();       // drop tokenizer from a previous load
  G.setReady();
  spdlog::info("{}model loaded: {} (max_new_tokens={}, load={:.1f}ms)", TAG,
               ModelPath.string(), SG.MaxNewTokens, LoadMs);
  return ErrNo::Success;
}

Expect<ErrNo> initExecCtx(WASINN::WasiNNEnvironment &, WASINN::Graph &G,
                            WASINN::Context &C) noexcept {
  if (!G.isReady()) {
    spdlog::error("{}graph not ready", TAG);
    return ErrNo::InvalidArgument;
  }
  auto &SC = C.get<Context>();
  auto &SG = G.get<Graph>();
  SC.InputIds.clear();
  SC.OutputIds.clear();
  SC.HasInput = false;
  SC.HasOutput = false;
  SC.InputIsText = false;
  SC.UseChatTemplate = SG.UseChatTemplate;
  SC.MaxNewTokens = SG.MaxNewTokens;
  SC.PendingTextPrompt.clear();
  SC.HasPendingTextPrompt = false;
  // Phase 3: reset single-token streaming state on context re-init, otherwise
  // a reused context can emit stale tokens from a prior stream.
  SC.ComputeSingleStarted = false;
  SC.NextTokenIndex = 0;
  SC.StreamTextBytesEmitted = 0;
  SC.StreamTextFragmentValid = false;
  return ErrNo::Success;
}

Expect<ErrNo> setInput(WASINN::WasiNNEnvironment &, WASINN::Graph &G,
                       WASINN::Context &C, uint32_t Index,
                       const WASINN::TensorData &Tensor) noexcept {
  auto &SC = C.get<Context>();

  // Metadata tensor follows the GGML/BitNet convention: set_input(1) carries
  // generation settings as a JSON U8 tensor. This also provides the only
  // configuration path for use_chat_template, so clients can submit an
  // already-formatted conversation without a second chat wrapper.
  if (Index == 1) {
    if (Tensor.RType != TensorType::U8 || Tensor.Tensor.empty()) {
      spdlog::error("{}set_input: metadata must be a non-empty U8 tensor", TAG);
      return ErrNo::InvalidArgument;
    }
    const auto Settings = parseGenerationSettings(
        WasmEdge::Span<const uint8_t>(Tensor.Tensor.begin(), Tensor.Tensor.end()));
    // Generation settings are per context. Writing them to the shared model
    // would leak one context's values into another context's compute and
    // metadata (review: store limits per context).
    SC.MaxNewTokens = Settings.MaxNewTokens;
    SC.UseChatTemplate = Settings.UseChatTemplate;
    spdlog::info("{}set_input: metadata max_new_tokens={} use_chat_template={}",
                 TAG, SC.MaxNewTokens, SC.UseChatTemplate);
    return ErrNo::Success;
  }

  if (Index != 0) {
    spdlog::error("{}only index 0 (prompt) and 1 (metadata) supported, got {}",
                  TAG, Index);
    return ErrNo::InvalidArgument;
  }

  // ---- Path B: U8 tensor = UTF-8 prompt text; tokenize on the host ---------
  if (Tensor.RType == TensorType::U8) {
    if (Tensor.Tensor.empty()) {
      spdlog::error("{}set_input: empty text tensor", TAG);
      return ErrNo::InvalidArgument;
    }
    auto &SG = G.get<Graph>();
    if (!SG.Model || SG.ModelPath.empty()) {
      spdlog::error("{}set_input: model not loaded", TAG);
      return ErrNo::RuntimeError;
    }
    // A new U8 input invalidates any previous response and streaming state.
    // Keep the raw prompt and defer tokenization until generation, so the
    // effective chat-template setting is the same whether metadata arrived
    // before or after this call (review: retain raw prompt).
    SC.OutputIds.clear();
    SC.HasOutput = false;
    SC.ComputeSingleStarted = false;
    SC.NextTokenIndex = 0;
    SC.StreamTextBytesEmitted = 0;
    SC.StreamTextFragmentValid = false;
    SC.InputIds.clear();
    SC.PendingTextPrompt.assign(
        reinterpret_cast<const char *>(Tensor.Tensor.data()), Tensor.Tensor.size());
    SC.HasPendingTextPrompt = true;
    SC.InputIsText = true;
    SC.HasInput = true;
    spdlog::info("{}set_input: retained {} bytes text; tokenization deferred",
                 TAG, Tensor.Tensor.size());
    return ErrNo::Success;
  }

  // ---- Existing path: I32 tensor = pre-tokenized ids ----------------------
  if (Tensor.RType != TensorType::I32) {
    spdlog::error("{}tensor must be I32 token ids or U8 text, got {}", TAG,
                  static_cast<int>(Tensor.RType));
    return ErrNo::InvalidArgument;
  }
  if (Tensor.Dimension.size() != 1) {
    spdlog::error("{}expect 1-D token id tensor", TAG);
    return ErrNo::InvalidArgument;
  }
  if (Tensor.Tensor.size() % sizeof(int32_t) != 0) {
    spdlog::error("{}tensor byte size not multiple of 4", TAG);
    return ErrNo::InvalidArgument;
  }
  const size_t Count = Tensor.Tensor.size() / sizeof(int32_t);
  // The declared 1-D shape must agree with the actual byte length; otherwise
  // a shape of [1] with eight bytes would silently generate from two ids
  // (review: validate tensor shape against input data length). Check before
  // clearing the previous input so a rejected tensor leaves state intact.
  if (Tensor.Dimension[0] != Count) {
    spdlog::error("{}tensor shape [{}] does not match {} token ids", TAG,
                  Tensor.Dimension[0], Count);
    return ErrNo::InvalidArgument;
  }
  SC.InputIds.clear();
  // A new I32 prompt must not leave the previous response's token count in
  // output metadata (review: clear stale OutputIds on token-id input).
  SC.OutputIds.clear();
  SC.PendingTextPrompt.clear();
  SC.HasPendingTextPrompt = false;
  // The dispatcher supplies a span at a guest-controlled address, which need
  // not be aligned for int32_t. Copy element by element through memcpy to
  // avoid undefined behaviour on unaligned tensors.
  const uint8_t *Bytes = Tensor.Tensor.data();
  SC.InputIds.reserve(Count);
  for (size_t I = 0; I < Count; ++I) {
    int32_t Value = 0;
    std::memcpy(&Value, Bytes + I * sizeof(int32_t), sizeof(Value));
    SC.InputIds.push_back(Value);
  }
  SC.InputIsText = false;
  SC.HasInput = !SC.InputIds.empty();
  SC.HasOutput = false;
  // Phase 3: also reset streaming state on new input, so a context switching
  // from single-token mode to normal mode starts clean.
  SC.ComputeSingleStarted = false;
  SC.NextTokenIndex = 0;
  SC.StreamTextBytesEmitted = 0;
  SC.StreamTextFragmentValid = false;
  if (!SC.HasInput) {
    spdlog::error("{}set_input: empty token tensor", TAG);
    return ErrNo::InvalidArgument;
  }
  return ErrNo::Success;
}

// Tokenize a retained U8 prompt immediately before generation, so metadata
// supplied before or after set_input(0) uses the same effective settings.
ErrNo ensureTextTokenized(Graph &SG, Context &SC) noexcept {
  if (!SC.HasPendingTextPrompt)
    return ErrNo::Success;
  if (!SG.Model || SG.ModelPath.empty()) {
    spdlog::error("{}tokenize: model not loaded", TAG);
    SC.InputIds.clear();
    SC.HasInput = false;
    SC.HasPendingTextPrompt = false;
    SC.PendingTextPrompt.clear();
    return ErrNo::RuntimeError;
  }
  try {
    if (!SG.Tokenizer) {
      SG.Tokenizer =
          std::make_unique<sgsmz::AutoTokenizer>(modelAccessPath(SG));
    }
    std::vector<std::pair<std::string, std::string>> Messages;
    Messages.emplace_back("user", SC.PendingTextPrompt);
    std::string Formatted = SC.PendingTextPrompt;
    if (SC.UseChatTemplate) {
      Formatted = SG.Tokenizer->apply_chat_template(Messages, true);
    }
    auto Encoded = SG.Tokenizer->encode(Formatted);
    auto It = Encoded.find("input_ids");
    if (It == Encoded.end() || It->second.empty()) {
      spdlog::error("{}tokenize: tokenizer returned no input_ids", TAG);
      SC.InputIds.clear();
      SC.HasInput = false;
      SC.HasPendingTextPrompt = false;
      SC.PendingTextPrompt.clear();
      return ErrNo::RuntimeError;
    }
    SC.InputIds = It->second;
    SC.HasPendingTextPrompt = false;
    SC.PendingTextPrompt.clear();
    SC.HasInput = true;
    return ErrNo::Success;
  } catch (const std::exception &E) {
    spdlog::error("{}tokenize threw: {}", TAG, E.what());
    SC.InputIds.clear();
    SC.HasInput = false;
    SC.HasPendingTextPrompt = false;
    SC.PendingTextPrompt.clear();
    return ErrNo::RuntimeError;
  }
}

Expect<ErrNo> compute(WASINN::WasiNNEnvironment &, WASINN::Graph &G,
                          WASINN::Context &C) noexcept {
  auto &SC = C.get<Context>();
  if (!SC.HasInput) {
    spdlog::error("{}no input set", TAG);
    return ErrNo::InvalidArgument;
  }
  auto &SG = G.get<Graph>();
  if (!SG.Model) {
    spdlog::error("{}model not loaded", TAG);
    return ErrNo::RuntimeError;
  }
  if (ErrNo TErr = ensureTextTokenized(SG, SC); TErr != ErrNo::Success)
    return TErr;
  try {
    // Apply this context's limit immediately before generation; the shared
    // model's value is only a load-time default (review: per-context limits).
    SG.Model->set_max_new_tokens(SC.MaxNewTokens);
    // Phase 3 perf: use the streamer to capture TTFT and total decode time.
    TokenCollector Collector;
    Collector.start();
    SG.Model->generate(SC.InputIds, &Collector);
    SC.OutputIds = Collector.generated();
    SC.HasOutput = true;
    // A normal compute() replaces OutputIds. Reset any state left by a prior
    // streaming session so a later compute_single() cannot resume at a stale
    // cursor or immediately signal EndOfSequence against the new output.
    SC.ComputeSingleStarted = false;
    SC.NextTokenIndex = 0;
    SC.StreamTextBytesEmitted = 0;
    SC.StreamTextFragmentValid = false;
    const size_t Count = SC.OutputIds.size();
    const double Ttft = Collector.ttftMs();
    const double Total = Collector.totalMs();
    const double DecodeMs = Total - Ttft;
    const double Tps = DecodeMs > 0.0 && Count > 1
                           ? (static_cast<double>(Count - 1) / DecodeMs) * 1000.0
                           : 0.0;
    // Timing summary only. Generated token ids encode response content and
    // must not be written to normal (info-level) logs.
    spdlog::debug("{}perf: tokens={} ttft={:.1f}ms total={:.1f}ms decode={:.2f} tok/s",
                  TAG, Count, Ttft, Total, Tps);
  } catch (const std::exception &E) {
    // Phase 3 error handling: invalidate output state on failure so a later
    // getOutput cannot return stale tokens from a previous successful run.
    SC.OutputIds.clear();
    SC.HasOutput = false;
    SC.ComputeSingleStarted = false;
    SC.NextTokenIndex = 0;
    SC.StreamTextBytesEmitted = 0;
    SC.StreamTextFragmentValid = false;
    spdlog::error("{}generate() threw: {}", TAG, E.what());
    return ErrNo::RuntimeError;
  }
  return ErrNo::Success;
}

Expect<ErrNo> getOutput(WASINN::WasiNNEnvironment &, WASINN::Graph &G,
                        WASINN::Context &C, uint32_t Index,
                        WasmEdge::Span<uint8_t> OutBuffer,
                        uint32_t &BytesWritten) noexcept {
  auto &SC = C.get<Context>();
  if (!SC.HasOutput) {
    spdlog::error("{}no output available", TAG);
    return ErrNo::InvalidArgument;
  }

  // In staged single-token mode OutputIds already holds the whole response;
  // only tokens already reached by compute_single may be exposed here.
  // Otherwise a getOutput immediately after the first compute_single would
  // reveal tokens that later compute_single calls have not produced yet,
  // breaking the accumulated-output behaviour of streaming clients
  // (review: expose only the generated streaming prefix).
  const size_t Visible = visibleTokenCount(SC.ComputeSingleStarted,
                                           SC.NextTokenIndex,
                                           SC.OutputIds.size());

  // Index 1 is reserved for generation/output metadata, matching GGML/BitNet.
  if (Index == 1) {
    const std::string Meta = buildOutputMetadata(
        SC.InputIds.size(), Visible, SC.MaxNewTokens, SC.UseChatTemplate);
    if (!outputBufferFits(OutBuffer.size(), Meta.size(), BytesWritten))
      return ErrNo::TooLarge;
    std::memcpy(OutBuffer.data(), Meta.data(), Meta.size());
    return ErrNo::Success;
  }

  // Text output stays at index 0 for U8 prompts; index 2 exposes decoded text
  // for token-id contexts as well, without stealing the metadata slot.
  if (Index != 0 && Index != 2) {
    spdlog::error("{}get_output: only index 0 (ids/text), 1 (metadata) or 2 "
                  "(text) supported, got {}", TAG, Index);
    return ErrNo::InvalidArgument;
  }
  const bool WantText = (Index == 2) || (Index == 0 && SC.InputIsText);
  if (WantText) {
    auto &SG = G.get<Graph>();
    try {
      if (!SG.Tokenizer) {
        SG.Tokenizer =
            std::make_unique<sgsmz::AutoTokenizer>(modelAccessPath(SG));
      }
      const std::vector<int> Prefix(SC.OutputIds.begin(),
                                    SC.OutputIds.begin() + Visible);
      const std::string Text = SG.Tokenizer->decode(Prefix);
      // Report the required size even on TooLarge so a size probe can tell
      // the guest how much memory to allocate. Leave the buffer and token
      // cursor untouched on failure.
      if (!outputBufferFits(OutBuffer.size(), Text.size(), BytesWritten)) {
        spdlog::error("{}text output buffer too small: {} < {}", TAG,
                      OutBuffer.size(), Text.size());
        return ErrNo::TooLarge;
      }
      std::memcpy(OutBuffer.data(), Text.data(), Text.size());
      spdlog::info("{}get_output: decoded {} tokens -> {} bytes", TAG,
                   Prefix.size(), Text.size());
      return ErrNo::Success;
    } catch (const std::exception &E) {
      spdlog::error("{}get_output: decode threw: {}", TAG, E.what());
      return ErrNo::RuntimeError;
    }
  }

  const size_t Need = Visible * sizeof(int32_t);
  if (!outputBufferFits(OutBuffer.size(), Need, BytesWritten)) {
    spdlog::error("{}output buffer too small: {} < {}", TAG, OutBuffer.size(), Need);
    return ErrNo::TooLarge;
  }
  std::memcpy(OutBuffer.data(), SC.OutputIds.data(), Need);
  return ErrNo::Success;
}

// ---- Phase 2: ABI-compatible single-token streaming ------------------------
// sgs Model::generate() has no public single-step API (run_prefill_step /
// run_decode_step are protected), so on the first compute_single we run the
// full generation with a TokenCollector and stage the tokens. Each subsequent
// compute_single advances the staged-token cursor by one, matching GGML/BitNet
// where compute_single produces the next token; get_output_single reads the
// current token without consuming it and is therefore repeatable.
Expect<ErrNo> computeSingle(WASINN::WasiNNEnvironment &, WASINN::Graph &G,
                            WASINN::Context &C) noexcept {
  auto &SC = C.get<Context>();
  if (!SC.HasInput) {
    spdlog::error("{}compute_single: no input set", TAG);
    return ErrNo::InvalidArgument;
  }
  auto &SG = G.get<Graph>();
  if (ErrNo TErr = ensureTextTokenized(SG, SC); TErr != ErrNo::Success)
    return TErr;
  if (!SG.Model) {
    spdlog::error("{}compute_single: model not loaded", TAG);
    return ErrNo::RuntimeError;
  }
  if (!SC.ComputeSingleStarted) {
    TokenCollector Collector;
    try {
      SG.Model->set_max_new_tokens(SC.MaxNewTokens);
      // Non-streaming compute path already verified; here we pass the
      // collector so tokens are staged for get_output_single.
      SG.Model->generate(SC.InputIds, &Collector);
    } catch (const std::exception &E) {
      SC.OutputIds.clear();
      SC.HasOutput = false;
      SC.ComputeSingleStarted = false;
      SC.NextTokenIndex = 0;
      SC.StreamTextBytesEmitted = 0;
      SC.StreamTextFragmentValid = false;
      spdlog::error("{}compute_single: generate() threw: {}", TAG, E.what());
      return ErrNo::RuntimeError;
    }
    SC.OutputIds = Collector.generated();
    SC.NextTokenIndex = 0;
    SC.StreamTextBytesEmitted = 0;
    SC.StreamTextFragmentValid = false;
    SC.ComputeSingleStarted = true;
    SC.HasOutput = true;
    spdlog::info("{}compute_single: staged {} tokens", TAG, SC.OutputIds.size());
  } else {
    // compute_single produces the next token: advance the staged cursor.
    // The getter now reads without consuming, so each compute_single call
    // exposes exactly one new token and repeated reads return the same token.
    ++SC.NextTokenIndex;
  }
  // Once the staged tokens are exhausted, signal the end of the stream
  // instead of returning Success forever with zero-byte results. This also
  // covers a generation that produced no tokens at all.
  if (SC.NextTokenIndex >= SC.OutputIds.size()) {
    return ErrNo::EndOfSequence;
  }
  return ErrNo::Success;
}

Expect<ErrNo> getOutputSingle(WASINN::WasiNNEnvironment &, WASINN::Graph &G,
                              WASINN::Context &C, uint32_t Index,
                              WasmEdge::Span<uint8_t> OutBuffer,
                              uint32_t &BytesWritten) noexcept {
  if (Index != 0 && Index != 1 && Index != 2) {
    spdlog::error("{}get_output_single: only index 0 (token/text), 1 "
                  "(metadata) or 2 (text) supported, got {}", TAG, Index);
    return ErrNo::InvalidArgument;
  }
  auto &SC = C.get<Context>();
  if (Index == 1) {
    const size_t Visible = visibleTokenCount(
        SC.ComputeSingleStarted, SC.NextTokenIndex, SC.OutputIds.size());
    const std::string Meta = buildOutputMetadata(
        SC.InputIds.size(), Visible, SC.MaxNewTokens, SC.UseChatTemplate);
    if (!outputBufferFits(OutBuffer.size(), Meta.size(), BytesWritten))
      return ErrNo::TooLarge;
    std::memcpy(OutBuffer.data(), Meta.data(), Meta.size());
    return ErrNo::Success;
  }
  if (!SC.ComputeSingleStarted) {
    spdlog::error("{}get_output_single: compute_single not called", TAG);
    return ErrNo::InvalidArgument;
  }
  if (SC.NextTokenIndex >= SC.OutputIds.size()) {
    BytesWritten = 0; // no more tokens; guest can call fini_single
    return ErrNo::Success;
  }

  // Token-id mode (I32 input): return one raw id, unless the caller asked for
  // decoded text explicitly at index 2.
  if (!SC.InputIsText && Index != 2) {
    constexpr size_t Need = sizeof(int32_t);
    BytesWritten = static_cast<uint32_t>(Need);
    if (OutBuffer.size() < Need) {
      return ErrNo::TooLarge;
    }
    int32_t Token = static_cast<int32_t>(SC.OutputIds[SC.NextTokenIndex]);
    std::memcpy(OutBuffer.data(), &Token, Need);
    return ErrNo::Success;
  }

  // Text mode (U8 input): emit the bytes contributed by the current token.
  // The boundary is derived from the decoded prefix of the preceding tokens
  // and of the current token -- never from getter call history -- so two
  // consecutive compute_single calls without an intervening getter still
  // return only the current token's text, while repeated reads stay identical
  // (review: derive text boundaries independently of getter history).
  // The per-token fragment cache is keyed by NextTokenIndex for efficiency;
  // it does not influence the boundary.
  const size_t Cur = SC.NextTokenIndex;
  auto &SG = G.get<Graph>();
  if (SC.StreamTextFragmentValid && SC.StreamTextFragmentIndex == Cur) {
    const std::string &Text = SC.StreamTextFragment;
    BytesWritten = static_cast<uint32_t>(Text.size());
    if (OutBuffer.size() < Text.size())
      return ErrNo::TooLarge;
    std::memcpy(OutBuffer.data(), Text.data(), Text.size());
    return ErrNo::Success;
  }
  try {
    if (!SG.Tokenizer) {
      SG.Tokenizer =
          std::make_unique<sgsmz::AutoTokenizer>(modelAccessPath(SG));
    }
    std::vector<int> Prefix(SC.OutputIds.begin(),
                            SC.OutputIds.begin() + Cur + 1);
    const std::string Full = SG.Tokenizer->decode(Prefix);
    std::string Prev;
    if (Cur > 0) {
      Prefix.pop_back();
      Prev = SG.Tokenizer->decode(Prefix);
    }
    const StreamFragment Fragment = streamTextFragment(Prev, Full);
    const size_t From = Fragment.Offset;
    const std::string Text = Fragment.Text;
    SC.StreamTextBytesEmitted = From;
    SC.StreamTextFragment = Text;
    SC.StreamTextFragmentIndex = Cur;
    SC.StreamTextFragmentValid = true;
    BytesWritten = static_cast<uint32_t>(Text.size());
    if (OutBuffer.size() < Text.size())
      return ErrNo::TooLarge;
    std::memcpy(OutBuffer.data(), Text.data(), Text.size());
    return ErrNo::Success;
  } catch (const std::exception &E) {
    spdlog::error("{}get_output_single: decode threw: {}", TAG, E.what());
    return ErrNo::RuntimeError;
  }
}

Expect<ErrNo> finiSingle(WASINN::WasiNNEnvironment &, WASINN::Graph &,
                         WASINN::Context &C) noexcept {
  auto &SC = C.get<Context>();
  SC.ComputeSingleStarted = false;
  SC.NextTokenIndex = 0;
  SC.StreamTextBytesEmitted = 0;
  SC.StreamTextFragmentValid = false;
  SC.OutputIds.clear();
  SC.HasOutput = false;
  return ErrNo::Success;
}

} // namespace WasmEdge::Host::WASINN::SigmaStarIPU

#else // WASMEDGE_PLUGIN_WASI_NN_BACKEND_SIGMASTAR_IPU

// Disabled-backend stubs. The FOR_EACH_BACKEND dispatch references all eight
// entry points unconditionally, so symbols must exist even when this backend
// is not built. See wasinn_bitnet.cpp for the same pattern.
namespace WasmEdge::Host::WASINN::SigmaStarIPU {
namespace {
Expect<ErrNo> reportBackendNotSupported() noexcept {
  // WASMEDGE_PLUGIN_WASI_NN_BACKEND_SIGMASTAR_IPU is a per-backend compile
  // definition set by CMake, not a user-facing CMake option. Passing it on
  // the command line leaves the backend disabled. Report the actual selector
  // and the external SDK requirement so users can resolve the error
  // (review: document the actual backend CMake options).
  spdlog::error(
      "[WASI-NN] SigmaStarIPU backend is not built. Rebuild with "
      "-DWASMEDGE_PLUGIN_WASI_NN_BACKEND=SIGMASTAR_IPU and point "
      "-DWASINN_SIGMASTAR_SDK=<path> at a licensed SigmaStar SDK.");
  return ErrNo::InvalidArgument;
}
} // namespace

Expect<ErrNo> load(WASINN::WasiNNEnvironment &, WASINN::Graph &,
                   Span<const Span<uint8_t>>, WASINN::Device) noexcept {
  return reportBackendNotSupported();
}
Expect<ErrNo> initExecCtx(WASINN::WasiNNEnvironment &, WASINN::Graph &,
                          WASINN::Context &) noexcept {
  return reportBackendNotSupported();
}
Expect<ErrNo> setInput(WASINN::WasiNNEnvironment &, WASINN::Graph &,
                       WASINN::Context &, uint32_t, const TensorData &) noexcept {
  return reportBackendNotSupported();
}
Expect<ErrNo> getOutput(WASINN::WasiNNEnvironment &, WASINN::Graph &,
                        WASINN::Context &, uint32_t, Span<uint8_t>,
                        uint32_t &) noexcept {
  return reportBackendNotSupported();
}
Expect<ErrNo> compute(WASINN::WasiNNEnvironment &, WASINN::Graph &,
                      WASINN::Context &) noexcept {
  return reportBackendNotSupported();
}
Expect<ErrNo> computeSingle(WASINN::WasiNNEnvironment &, WASINN::Graph &,
                            WASINN::Context &) noexcept {
  return reportBackendNotSupported();
}
Expect<ErrNo> getOutputSingle(WASINN::WasiNNEnvironment &, WASINN::Graph &,
                              WASINN::Context &, uint32_t, Span<uint8_t>,
                              uint32_t &) noexcept {
  return reportBackendNotSupported();
}
Expect<ErrNo> finiSingle(WASINN::WasiNNEnvironment &, WASINN::Graph &,
                         WASINN::Context &) noexcept {
  return reportBackendNotSupported();
}

} // namespace WasmEdge::Host::WASINN::SigmaStarIPU

#endif // WASMEDGE_PLUGIN_WASI_NN_BACKEND_SIGMASTAR_IPU
