// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "tools/registry.h"

#include "common/spdlog.h"
#include "core/text.h"
#include "executor/component/executor.h"
#include "system/poll.h"
#include "tools/store.h"
#include "wit/types.h"
#include "wit/witjson.h"

#include <algorithm>
#include <array>
#include <list>
#include <map>
#include <set>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>

using namespace std::literals;

namespace WasmEdge {
namespace Agent {

namespace {

CallResult notDispatched(DispatchError::Kind Case, std::string Text) {
  CallError Error;
  Error.NotDispatched = {Case, std::move(Text)};
  return cxx20::unexpected(std::move(Error));
}

CallResult outcomeUnknown(OutcomeError::Kind Case, std::string Text) {
  CallError Error;
  Error.Dispatched = true;
  Error.Unknown = {Case, std::move(Text)};
  return cxx20::unexpected(std::move(Error));
}

/// The length of the longest prefix of Text that is at most Max bytes and
/// ends at a UTF-8 character boundary.
size_t utf8Prefix(std::string_view Text, size_t Max) noexcept {
  if (Max >= Text.size()) {
    return Text.size();
  }
  while (Max > 0 && (static_cast<unsigned char>(Text[Max]) & 0xc0) == 0x80) {
    --Max;
  }
  return Max;
}

/// Cuts Response so that the text, the attachment bytes and structured fit in
/// Cap, and appends a text part with the original size. A text part that
/// repeats structured counts once. When structured and the attachments alone
/// pass Cap, they are dropped and only the cut text stays.
void truncate(ToolResponse &Response, size_t Cap) {
  const auto Repeats = [&Response](const TextContent &Content) {
    return Response.Structured && Content.Text == *Response.Structured;
  };
  const size_t Structured =
      Response.Structured ? Response.Structured->size() : 0;
  size_t Attached = 0;
  size_t Text = 0;
  for (const auto &Part : Response.Output) {
    if (const auto *Content = std::get_if<TextContent>(&Part)) {
      Text += Repeats(*Content) ? 0 : Content->Text.size();
    } else {
      Attached += std::get<Attachment>(Part).Bytes.size();
    }
  }
  const size_t Total = Structured + Attached + Text;
  if (Total <= Cap) {
    return;
  }
  const bool Keep = Structured + Attached <= Cap;
  size_t Budget = Keep ? Cap - Structured - Attached : Cap;
  std::vector<ToolOutput> Output;
  for (auto &Part : Response.Output) {
    if (auto *Content = std::get_if<TextContent>(&Part)) {
      if (!Keep || !Repeats(*Content)) {
        const size_t Size = utf8Prefix(Content->Text, Budget);
        Budget -= Size;
        if (Size == 0) {
          continue;
        }
        Content->Text.resize(Size);
      }
    } else if (!Keep) {
      continue;
    }
    Output.push_back(std::move(Part));
  }
  if (!Keep) {
    Response.Structured.reset();
  }
  Output.emplace_back(TextContent{
      fmt::format("the tool returned {} bytes, cut to {}"sv, Total, Cap)});
  Response.Output = std::move(Output);
}

bool readOnlyHolds(const ToolSpec &Spec) noexcept {
  if (!Spec.AllowHosts.empty()) {
    return false;
  }
  for (const auto &Grant : Spec.Dirs) {
    if (!Grant.ReadOnly) {
      return false;
    }
  }
  return true;
}

bool reservedName(std::string_view Name) noexcept {
  return Name == "find_tools"sv || Name == "load_tools"sv;
}

std::atomic<size_t> Detached{0};

/// Stops the tool store that loadTool instantiates once StopHandle is
/// readable or the store started Limit ago.
class StartWatcher {
public:
  enum class Why : uint8_t { None, Stopped, TimedOut };

  StartWatcher(uint64_t StopHandle, std::chrono::milliseconds Limit,
               WakeSource Quit)
      : StopHandle(StopHandle), Limit(Limit), Quit(std::move(Quit)) {
    Thread = std::thread([this]() { loop(); });
  }
  StartWatcher(const StartWatcher &) = delete;
  StartWatcher &operator=(const StartWatcher &) = delete;
  ~StartWatcher() noexcept {
    {
      std::unique_lock Lock(Mutex);
      Done = true;
    }
    Quit.signal();
    Thread.join();
  }

  void watch(ToolStore *Store) noexcept {
    {
      std::unique_lock Lock(Mutex);
      Live = Store;
      if (Store != nullptr) {
        Fired = Why::None;
        Due = std::chrono::steady_clock::now() + Limit;
        if (Stopped) {
          Store->stop();
          Fired = Why::Stopped;
        }
      }
    }
    Quit.signal();
  }
  /// Why the latest store was stopped.
  Why fired() const noexcept {
    std::unique_lock Lock(Mutex);
    return Fired;
  }
  bool stopped() const noexcept {
    std::unique_lock Lock(Mutex);
    return Stopped;
  }

private:
  void loop() noexcept {
    std::unique_lock Lock(Mutex);
    while (!Done) {
      std::vector<PollEntry> Entries{PollEntry{Quit.getHandle(), false, false}};
      if (!Stopped && StopHandle != UINT64_MAX) {
        Entries.push_back(PollEntry{StopHandle, false, false});
      }
      std::optional<std::chrono::steady_clock::time_point> Until;
      if (Live != nullptr && Fired == Why::None) {
        Until = Due;
      }
      Lock.unlock();
      Poll::wait(Entries, Until);
      Quit.drain();
      Lock.lock();
      if (Entries.size() > 1 && Entries[1].Ready) {
        Stopped = true;
      }
      if (Live == nullptr || Fired != Why::None) {
        continue;
      }
      if (Stopped) {
        Live->stop();
        Fired = Why::Stopped;
      } else if (std::chrono::steady_clock::now() >= Due) {
        Live->stop();
        Fired = Why::TimedOut;
      }
    }
  }

  const uint64_t StopHandle;
  const std::chrono::milliseconds Limit;
  WakeSource Quit;
  mutable std::mutex Mutex;
  ToolStore *Live = nullptr;
  std::chrono::steady_clock::time_point Due;
  Why Fired = Why::None;
  bool Stopped = false;
  bool Done = false;
  std::thread Thread;
};

} // namespace

uint64_t PendingBase::readyHandle() const noexcept {
  return Wake ? Wake->getHandle() : UINT64_MAX;
}

void PendingBase::cancel() noexcept { stop(Reason::Cancelled); }

void PendingBase::markReady() noexcept {
  Ready.store(true, std::memory_order_release);
  if (Wake) {
    Wake->signal();
  }
  ReadyCv.notify_all();
}

void PendingBase::afterReady() noexcept {
  if (OnReady) {
    OnReady(*this);
  }
}

void PendingBase::stop(Reason Why) noexcept {
  bool Set = false;
  {
    std::unique_lock Lock(Mutex);
    Stopping = true;
    if (Live != nullptr) {
      Live->stop();
    }
    if (!Ready.load(std::memory_order_relaxed)) {
      fail(Why, Started);
      Set = true;
    }
  }
  if (Set) {
    afterReady();
  }
  for (const auto &Weak : Children) {
    if (auto Child = Weak.lock()) {
      Child->stop(Why);
    }
  }
}

bool PendingBase::attach(ToolStore &Store) noexcept {
  std::unique_lock Lock(Mutex);
  if (Stopping) {
    return false;
  }
  Live = &Store;
  return true;
}

bool PendingBase::begin() noexcept {
  std::unique_lock Lock(Mutex);
  if (Stopping) {
    return false;
  }
  Started = true;
  return true;
}

void PendingBase::detach() noexcept {
  std::unique_lock Lock(Mutex);
  Live = nullptr;
}

bool PendingBase::stopping() const noexcept {
  std::unique_lock Lock(Mutex);
  return Stopping;
}

void PendingBase::wait() const noexcept {
  std::unique_lock Lock(Mutex);
  ReadyCv.wait(Lock,
               [this]() { return Ready.load(std::memory_order_relaxed); });
}

template <typename T> T Pending<T>::take() {
  std::unique_lock Lock(Mutex);
  assuming(Result);
  return std::move(*Result);
}

template <typename T> void Pending<T>::fail(Reason Why, bool Started) noexcept {
  Result.emplace(Fail(Why, Started));
  markReady();
}

template <typename T> bool Pending<T>::set(T &&Value) noexcept {
  {
    std::unique_lock Lock(Mutex);
    if (done()) {
      return false;
    }
    Result.emplace(std::move(Value));
    markReady();
  }
  afterReady();
  return true;
}

template class Pending<CallResult>;
template class Pending<ListResult>;

/// Everything that a worker uses. Workers share its ownership, so a worker
/// that the destructor detached still finds it.
struct ToolRegistry::State : std::enable_shared_from_this<State> {
  using Clock = std::chrono::steady_clock;
  struct Worker {
    std::thread Thread;
    std::shared_ptr<bool> Exited;
    std::weak_ptr<PendingBase> Job;
  };

  explicit State(std::vector<LoadedTool> Loaded) : Tools(std::move(Loaded)) {
    for (size_t I = 0; I < Tools.size(); ++I) {
      if (Tools[I].Case != LoadedTool::Kind::Typed) {
        Providers.push_back(I);
      }
    }
  }

  template <typename T>
  static std::shared_ptr<Pending<T>> make(typename Pending<T>::Fallback Fail);
  std::chrono::milliseconds deadline() const noexcept {
    return std::chrono::milliseconds(
        DeadlineMs.load(std::memory_order_relaxed));
  }
  void arm(const std::shared_ptr<PendingBase> &Job);
  void timerLoop();
  void spawn(std::shared_ptr<PendingBase> Job, std::function<void()> Body);
  void shutdown();
  size_t overdueWorkers() noexcept;
  std::shared_ptr<Pending<ListResult>> startList();
  std::shared_ptr<Pending<CallResult>> startCall(ToolCall Call);
  ListResult listUnion(std::vector<ListResult> Lists);
  /// Creates the store of Tool, attaches it to Job, then instantiates it.
  /// Null when the job ended; then the result is set.
  template <typename T, typename OnError>
  std::unique_ptr<ToolStore> openFor(Pending<T> &Job, const LoadedTool &Tool,
                                     OnError &&Error);
  void runList(Pending<ListResult> &Job, size_t Index);
  void runTyped(Pending<CallResult> &Job, const LoadedTool &Tool,
                const TypedFunction &Func,
                std::vector<ComponentValVariant> Params);
  void runProvider(Pending<CallResult> &Job, ToolCall Call);
  void settleStore(PendingBase &Job, ToolStore &Store);

  const std::vector<LoadedTool> Tools;
  std::vector<size_t> Providers;
  std::atomic<int64_t> DeadlineMs =
      std::chrono::duration_cast<std::chrono::milliseconds>(Deadline).count();

  std::mutex RouteMutex;
  /// Tool name to provider index, from the latest list.
  std::map<std::string, size_t> Routes;
  bool Listed = false;

  std::mutex WorkerMutex;
  std::condition_variable WorkerCv;
  std::list<Worker> Workers;
  bool ShuttingDown = false;

  std::mutex TimerMutex;
  std::condition_variable TimerCv;
  std::multimap<Clock::time_point, std::weak_ptr<PendingBase>> Timers;
  bool TimerQuit = false;
  std::thread Timer;
};

template <typename T>
std::shared_ptr<Pending<T>>
ToolRegistry::State::make(typename Pending<T>::Fallback Fail) {
  std::optional<WakeSource> Wake;
  if (auto Made = WakeSource::create()) {
    Wake.emplace(std::move(*Made));
  } else {
    spdlog::warn("cannot create the wake source of a tool call: {}"sv,
                 Made.error());
  }
  return std::shared_ptr<Pending<T>>(
      new Pending<T>(std::move(Wake), std::move(Fail)));
}

void ToolRegistry::State::arm(const std::shared_ptr<PendingBase> &Job) {
  Job->Due = Clock::now() + deadline();
  {
    std::unique_lock Lock(TimerMutex);
    Timers.emplace(Job->Due, Job);
  }
  TimerCv.notify_all();
}

void ToolRegistry::State::timerLoop() {
  std::unique_lock Lock(TimerMutex);
  while (!TimerQuit) {
    if (Timers.empty()) {
      TimerCv.wait(Lock);
      continue;
    }
    const auto First = Timers.begin()->first;
    if (Clock::now() < First) {
      TimerCv.wait_until(Lock, First);
      continue;
    }
    std::vector<std::weak_ptr<PendingBase>> Expired;
    const auto End = Timers.upper_bound(Clock::now());
    for (auto It = Timers.begin(); It != End; ++It) {
      Expired.push_back(std::move(It->second));
    }
    Timers.erase(Timers.begin(), End);
    Lock.unlock();
    for (const auto &Weak : Expired) {
      if (auto Job = Weak.lock()) {
        Job->stop(PendingBase::Reason::TimedOut);
      }
    }
    Lock.lock();
  }
}

void ToolRegistry::State::spawn(std::shared_ptr<PendingBase> Job,
                                std::function<void()> Body) {
  std::unique_lock Lock(WorkerMutex);
  for (auto It = Workers.begin(); It != Workers.end();) {
    if (*It->Exited) {
      It->Thread.join();
      It = Workers.erase(It);
    } else {
      ++It;
    }
  }
  if (!ShuttingDown) {
    auto Exited = std::make_shared<bool>(false);
    try {
      std::thread Thread(
          [Self = shared_from_this(), Body = std::move(Body), Exited]() {
            Body();
            {
              std::unique_lock Done(Self->WorkerMutex);
              *Exited = true;
            }
            Self->WorkerCv.notify_all();
          });
      Workers.push_back({std::move(Thread), std::move(Exited), Job});
      return;
    } catch (const std::system_error &Error) {
      spdlog::warn("cannot start a tool worker: {}"sv, Error.what());
    }
  }
  Lock.unlock();
  Job->stop(PendingBase::Reason::Cancelled);
}

void ToolRegistry::State::shutdown() {
  std::list<Worker> Running;
  {
    std::unique_lock Lock(WorkerMutex);
    ShuttingDown = true;
    Running.swap(Workers);
  }
  for (auto &Entry : Running) {
    if (auto Job = Entry.Job.lock()) {
      Job->stop(PendingBase::Reason::Cancelled);
    }
  }
  {
    std::unique_lock Lock(WorkerMutex);
    WorkerCv.wait_until(Lock, Clock::now() + JoinGrace, [&Running]() {
      return std::all_of(Running.begin(), Running.end(),
                         [](const Worker &Entry) { return *Entry.Exited; });
    });
    for (auto &Entry : Running) {
      if (*Entry.Exited) {
        continue;
      }
      spdlog::warn("a tool worker is still in a host call after it was "
                   "stopped; it ends on its own"sv);
      Entry.Thread.detach();
      Detached.fetch_add(1, std::memory_order_relaxed);
    }
  }
  for (auto &Entry : Running) {
    if (Entry.Thread.joinable()) {
      Entry.Thread.join();
    }
  }
  {
    std::unique_lock Lock(TimerMutex);
    TimerQuit = true;
  }
  TimerCv.notify_all();
  if (Timer.joinable()) {
    Timer.join();
  }
}

size_t ToolRegistry::State::overdueWorkers() noexcept {
  const auto Now = Clock::now();
  std::unique_lock Lock(WorkerMutex);
  return static_cast<size_t>(
      std::count_if(Workers.begin(), Workers.end(), [Now](const Worker &Entry) {
        const auto Job = Entry.Job.lock();
        return !*Entry.Exited && Job && Job->Due <= Now;
      }));
}

void ToolRegistry::State::settleStore(PendingBase &Job, ToolStore &Store) {
  Executor::Component::EmbedderWait Wait;
  Wait.Deadline = Job.Due;
  if (auto Settled = Store.vm().settle(Wait); !Settled) {
    spdlog::debug("a tool store did not settle: {}"sv, Settled.error());
  }
}

template <typename T, typename OnError>
std::unique_ptr<ToolStore> ToolRegistry::State::openFor(Pending<T> &Job,
                                                        const LoadedTool &Tool,
                                                        OnError &&Error) {
  auto Store = ToolStore::create(Tool.Spec, Tool.Bytes);
  if (!Store) {
    Job.set(Error(std::move(Store.error())));
    return nullptr;
  }
  if (!Job.attach(**Store)) {
    return nullptr;
  }
  if (auto Res = (*Store)->instantiate(); !Res) {
    Job.set(Error(std::move(Res.error())));
    Job.detach();
    return nullptr;
  }
  if (!Job.begin()) {
    Job.detach();
    return nullptr;
  }
  return std::move(*Store);
}

ListResult ToolRegistry::State::listUnion(std::vector<ListResult> Lists) {
  std::vector<OfferedTool> Offered;
  std::set<std::string> Taken;
  for (const auto &Tool : Tools) {
    for (const auto &Func : Tool.Functions) {
      OfferedTool Entry;
      Entry.Def = Func.Def;
      Taken.insert(Entry.Def.Name);
      Offered.push_back(std::move(Entry));
    }
  }
  const bool AnyTyped = !Offered.empty();
  std::map<std::string, size_t> Fresh;
  std::optional<ListError> FirstError;
  bool AnyListed = false;
  for (size_t I = 0; I < Lists.size(); ++I) {
    const auto &Tool = Tools[Providers[I]];
    const std::string Path = sanitize(Tool.Spec.Path);
    auto &List = Lists[I];
    if (!List) {
      spdlog::warn("{} cannot list its tools: {}"sv, Path,
                   Tool.Spec.DiscardOutput ? "its error is not logged"s
                                           : sanitize(List.error().Text));
      if (!FirstError) {
        FirstError = std::move(List.error());
      }
      continue;
    }
    AnyListed = true;
    const bool KeepReadOnly = readOnlyHolds(Tool.Spec);
    for (auto &Entry : *List) {
      if (reservedName(Entry.Def.Name) ||
          !Taken.insert(Entry.Def.Name).second) {
        if (!Tool.Spec.DiscardOutput) {
          spdlog::debug("{}: {} is not offered: the name is taken"sv, Path,
                        sanitize(Entry.Def.Name));
        }
        continue;
      }
      if (!KeepReadOnly) {
        Entry.Annotations.ReadOnly.reset();
      }
      Fresh.emplace(Entry.Def.Name, Providers[I]);
      Offered.push_back(std::move(Entry));
    }
  }
  {
    std::unique_lock Lock(RouteMutex);
    Routes = std::move(Fresh);
    Listed = true;
  }
  if (!AnyTyped && !AnyListed && FirstError) {
    return cxx20::unexpected(std::move(*FirstError));
  }
  return Offered;
}

std::shared_ptr<Pending<ListResult>> ToolRegistry::State::startList() {
  auto Union = make<ListResult>([](PendingBase::Reason Why, bool) {
    ListError Error;
    Error.Case = ListError::Kind::Unavailable;
    Error.Text = Why == PendingBase::Reason::TimedOut
                     ? "the tools were not listed in time"s
                     : "the list was cancelled"s;
    return ListResult(cxx20::unexpected(std::move(Error)));
  });
  if (Providers.empty()) {
    Union->set(listUnion({}));
    return Union;
  }

  struct Gather {
    std::mutex Mutex;
    std::vector<ListResult> Lists;
    size_t Left = 0;
  };
  auto Gathered = std::make_shared<Gather>();
  Gathered->Lists.resize(Providers.size());
  Gathered->Left = Providers.size();
  std::vector<std::shared_ptr<Pending<ListResult>>> Parts;
  for (size_t I = 0; I < Providers.size(); ++I) {
    const std::string Path = sanitize(Tools[Providers[I]].Spec.Path);
    auto Part = make<ListResult>([Path](PendingBase::Reason Why, bool) {
      ListError Error;
      Error.Case = ListError::Kind::Unavailable;
      Error.Text =
          Why == PendingBase::Reason::TimedOut
              ? fmt::format("{} did not list its tools in time"sv, Path)
              : fmt::format("the list of {} was cancelled"sv, Path);
      return ListResult(cxx20::unexpected(std::move(Error)));
    });
    Part->OnReady = [Self = shared_from_this(), Gathered, Union,
                     I](PendingBase &Done) {
      std::vector<ListResult> Lists;
      {
        std::unique_lock Lock(Gathered->Mutex);
        Gathered->Lists[I] = static_cast<Pending<ListResult> &>(Done).take();
        if (--Gathered->Left != 0) {
          return;
        }
        Lists = std::move(Gathered->Lists);
      }
      if (!Union->done()) {
        Union->set(Self->listUnion(std::move(Lists)));
      }
    };
    Union->Children.push_back(Part);
    Parts.push_back(std::move(Part));
  }
  for (size_t I = 0; I < Parts.size(); ++I) {
    arm(Parts[I]);
    spawn(Parts[I], [Self = shared_from_this(), Part = Parts[I],
                     Index = Providers[I]]() { Self->runList(*Part, Index); });
  }
  return Union;
}

void ToolRegistry::State::runList(Pending<ListResult> &Job, size_t Index) {
  const auto &Tool = Tools[Index];
  const std::string Path = sanitize(Tool.Spec.Path);
  auto Store = openFor(Job, Tool, [](std::string Text) {
    return ListResult(cxx20::unexpected(
        ListError{ListError::Kind::Unavailable, std::move(Text)}));
  });
  if (!Store) {
    return;
  }
  auto Res = Store->vm().execute(Tool.ListExport);
  if (!Res) {
    Job.set(cxx20::unexpected(
        ListError{ListError::Kind::Unavailable,
                  fmt::format("{} trapped: {}"sv, Path, Res.error())}));
  } else if (Res->empty()) {
    Job.set(cxx20::unexpected(ListError{
        ListError::Kind::Other, fmt::format("{} gave no list"sv, Path)}));
  } else {
    Job.set(Runtime::Component::Wit<ListResult>::from(Res->front().first));
    settleStore(Job, *Store);
  }
  Job.detach();
}

std::shared_ptr<Pending<CallResult>>
ToolRegistry::State::startCall(ToolCall Call) {
  auto Job = make<CallResult>([](PendingBase::Reason Why, bool Started) {
    const bool TimedOut = Why == PendingBase::Reason::TimedOut;
    if (Started) {
      return outcomeUnknown(TimedOut ? OutcomeError::Kind::TimedOut
                                     : OutcomeError::Kind::Cancelled,
                            {});
    }
    return notDispatched(TimedOut ? DispatchError::Kind::TimedOut
                                  : DispatchError::Kind::Cancelled,
                         {});
  });

  for (const auto &Tool : Tools) {
    for (const auto &Func : Tool.Functions) {
      if (Func.Def.Name != Call.Name) {
        continue;
      }
      std::vector<ComponentValVariant> Params;
      if (Func.Freeform) {
        if (!Call.Arguments.IsText) {
          Job->set(notDispatched(
              DispatchError::Kind::InvalidArguments,
              fmt::format("{} takes text, not JSON"sv, Func.Def.Name)));
          return Job;
        }
        Params.push_back(Runtime::Component::Wit<std::string>::into(
            std::move(Call.Arguments.Value)));
      } else {
        if (Call.Arguments.IsText) {
          Job->set(
              notDispatched(DispatchError::Kind::InvalidArguments,
                            fmt::format("{} takes a JSON object, not text"sv,
                                        Func.Def.Name)));
          return Job;
        }
        auto Parsed = argumentsFromJson(Func.Shape, Call.Arguments.Value);
        if (!Parsed) {
          Job->set(notDispatched(DispatchError::Kind::InvalidArguments,
                                 std::move(Parsed.error())));
          return Job;
        }
        Params = std::move(*Parsed);
      }
      arm(Job);
      spawn(Job, [Self = shared_from_this(), Job, &Tool, &Func,
                  Params = std::move(Params)]() mutable {
        Self->runTyped(*Job, Tool, Func, std::move(Params));
      });
      return Job;
    }
  }

  if (Providers.empty()) {
    Job->set(notDispatched(
        DispatchError::Kind::UnknownTool,
        fmt::format("no tool is named {}"sv, sanitize(Call.Name))));
    return Job;
  }
  arm(Job);
  spawn(Job,
        [Self = shared_from_this(), Job, Call = std::move(Call)]() mutable {
          Self->runProvider(*Job, std::move(Call));
        });
  return Job;
}

void ToolRegistry::State::runTyped(Pending<CallResult> &Job,
                                   const LoadedTool &Tool,
                                   const TypedFunction &Func,
                                   std::vector<ComponentValVariant> Params) {
  auto Store = openFor(Job, Tool, [](std::string Text) {
    return notDispatched(DispatchError::Kind::Upstream, std::move(Text));
  });
  if (!Store) {
    return;
  }
  auto Res = Store->vm().execute(Func.Export, Params);
  if (!Res) {
    Job.set(outcomeUnknown(
        OutcomeError::Kind::Upstream,
        fmt::format("{} trapped: {}"sv, Func.Def.Name, Res.error())));
  } else {
    std::optional<ComponentValVariant> Result;
    if (!Res->empty()) {
      Result = std::move(Res->front().first);
    }
    auto Response = responseOf(Func.Shape, Result);
    truncate(Response, ResponseCap);
    Job.set(std::move(Response));
    settleStore(Job, *Store);
  }
  Job.detach();
}

void ToolRegistry::State::runProvider(Pending<CallResult> &Job, ToolCall Call) {
  const auto Route = [this, &Call]() -> std::optional<size_t> {
    std::unique_lock Lock(RouteMutex);
    if (const auto It = Routes.find(Call.Name); It != Routes.end()) {
      return It->second;
    }
    return std::nullopt;
  };
  auto Index = Route();
  if (!Index) {
    bool NeedList;
    {
      std::unique_lock Lock(RouteMutex);
      NeedList = !Listed;
    }
    if (NeedList) {
      startList()->wait();
      if (Job.stopping()) {
        return;
      }
      Index = Route();
    }
  }
  if (!Index) {
    Job.set(notDispatched(
        DispatchError::Kind::UnknownTool,
        fmt::format("no tool is named {}"sv, sanitize(Call.Name))));
    return;
  }

  const auto &Tool = Tools[*Index];
  auto Store = openFor(Job, Tool, [](std::string Text) {
    return notDispatched(DispatchError::Kind::Upstream, std::move(Text));
  });
  if (!Store) {
    return;
  }
  std::array<ComponentValVariant, 1> Params = {
      Runtime::Component::Wit<ToolCall>::into(std::move(Call))};
  auto Res = Store->vm().execute(Tool.CallExport, Params);
  const std::string Path = sanitize(Tool.Spec.Path);
  if (!Res) {
    Job.set(outcomeUnknown(OutcomeError::Kind::Upstream,
                           fmt::format("{} trapped: {}"sv, Path, Res.error())));
  } else if (Res->empty()) {
    Job.set(outcomeUnknown(OutcomeError::Kind::Other,
                           fmt::format("{} gave no result"sv, Path)));
  } else {
    auto Result = Runtime::Component::Wit<CallResult>::from(Res->front().first);
    if (Result) {
      truncate(*Result, ResponseCap);
    }
    Job.set(std::move(Result));
    settleStore(Job, *Store);
  }
  Job.detach();
}

ToolRegistry::ToolRegistry(std::shared_ptr<State> Shared) noexcept
    : Shared(std::move(Shared)) {}

cxx20::expected<std::unique_ptr<ToolRegistry>, std::string>
ToolRegistry::build(const std::vector<ToolSpec> &Specs, uint64_t StopHandle,
                    std::chrono::milliseconds StartLimit) {
  std::vector<LoadedTool> Tools;
  if (!Specs.empty()) {
    auto Quit = WakeSource::create();
    if (!Quit) {
      return cxx20::unexpected(fmt::format(
          "cannot watch the start of the tools: {}"sv, Quit.error()));
    }
    StartWatcher Watcher(StopHandle, StartLimit, std::move(*Quit));
    const StartWatch Watch = [&Watcher](ToolStore *Store) {
      Watcher.watch(Store);
    };
    for (const auto &Spec : Specs) {
      const std::string Path = sanitize(Spec.Path);
      auto Tool = loadTool(Spec, Watch);
      if (Watcher.fired() == StartWatcher::Why::TimedOut) {
        return cxx20::unexpected(fmt::format("{} did not start within {} ms"sv,
                                             Path, StartLimit.count()));
      }
      if (Watcher.stopped()) {
        return cxx20::unexpected(
            fmt::format("interrupted while {} started"sv, Path));
      }
      if (!Tool) {
        return cxx20::unexpected(std::move(Tool.error()));
      }
      Tools.push_back(std::move(*Tool));
    }
  }
  if (auto Named = nameTools(Tools); !Named) {
    return cxx20::unexpected(std::move(Named.error()));
  }
  return build(std::move(Tools));
}

std::unique_ptr<ToolRegistry>
ToolRegistry::build(std::vector<LoadedTool> Tools) {
  auto Shared = std::make_shared<State>(std::move(Tools));
  Shared->Timer = std::thread([Raw = Shared.get()]() { Raw->timerLoop(); });
  return std::unique_ptr<ToolRegistry>(new ToolRegistry(std::move(Shared)));
}

ToolRegistry::~ToolRegistry() { Shared->shutdown(); }

size_t ToolRegistry::detachedWorkers() noexcept {
  return Detached.load(std::memory_order_relaxed);
}

size_t ToolRegistry::overdueWorkers() const noexcept {
  return Shared->overdueWorkers();
}

void ToolRegistry::setDeadline(std::chrono::milliseconds Value) noexcept {
  Shared->DeadlineMs.store(Value.count(), std::memory_order_relaxed);
}

std::shared_ptr<Pending<ListResult>> ToolRegistry::startList() {
  return Shared->startList();
}

std::shared_ptr<Pending<CallResult>> ToolRegistry::startCall(ToolCall Call) {
  return Shared->startCall(std::move(Call));
}

} // namespace Agent
} // namespace WasmEdge
