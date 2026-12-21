// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "host/instances.h"

#include "core/inference.h"
#include "core/run.h"
#include "core/session.h"
#include "core/tooltypes.h"
#include "executor/component/executor.h"
#include "runtime/component/callingframe.h"
#include "runtime/component/hostfunc.h"
#include "runtime/component/wit.h"
#include "system/wake.h"
#include "wit/types.h"

#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace Agent {

namespace {

using Runtime::Component::Borrow;
using Runtime::Component::CallingFrame;
using Runtime::Component::Future;
using Runtime::Component::Own;
using Runtime::Component::Stream;
using Runtime::Component::TypeMinter;
using Runtime::Component::Wit;
using Runtime::Component::WitUnit;
using Runtime::Instance::ComponentInstance;
using CopyResult = Runtime::Instance::Component::StreamInstance::CopyResult;

using ModelOwn = Own<ModelHandle>;
using ModelBorrow = Borrow<ModelHandle>;
using Reply =
    std::tuple<Stream<Chunk>, Future<Expected<Completion, GenerationError>>>;
using StartedRun =
    std::tuple<Stream<RunEvent>, Future<Expected<RunOutcome, RunError>>>;

template <typename T> ComponentValType ty(const TypeMinter &Mint) noexcept {
  return Wit<T>::type(Mint);
}

/// Export the named types of an instance by their WIT names.
class TypeExports {
public:
  explicit TypeExports(ComponentInstance &Inst) noexcept
      : Inst(Inst), Mint(Inst.getTypeMinter()) {}
  const TypeMinter &mint() const noexcept { return Mint; }
  void add(std::string_view Name, ComponentValType Ty) noexcept {
    Inst.exportType(Name, Ty.getTypeIndex());
  }
  void prim(std::string_view Name, PrimValType Prim) noexcept {
    add(Name, Mint.primDefType(Prim));
  }
  template <typename T> void of(std::string_view Name) noexcept {
    add(Name, ty<T>(Mint));
  }

private:
  ComponentInstance &Inst;
  TypeMinter Mint;
};

/// The `use`d types of inference-types that run-types names.
template <typename L> void exportRunUses(TypeExports &T) noexcept {
  T.prim("json", PrimValType::String);
  T.of<Attachment>("attachment");
  T.of<OpaqueBlock>("opaque-block");
  T.of<AssistantMessage>("assistant-message");
  T.of<UserMessage>("user-message");
  T.of<ToolResult>("tool-result");
  T.of<Usage>("usage");
  T.of<RequestError>("request-error");
  T.of<GenerationError>("generation-error");
  T.of<EffortOf<L>>("effort");
  T.of<Citation>("citation");
}

template <typename D>
class AgentFunction : public Runtime::Component::HostFunction<D> {
public:
  explicit AgentFunction(AgentHost &Host) noexcept
      : Runtime::Component::HostFunction<D>(true), Host(Host) {}

protected:
  AgentHost &Host;
};

// inference-types

/// `[method]model.describe`
class ModelDescribe : public AgentFunction<ModelDescribe> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using AgentFunction::AgentFunction;
  Expect<ModelDescription> body(CallingFrame &, ModelBorrow Self) {
    const ModelHandle *Handle = Host.modelHandles().get(Self.Rep);
    if (Handle == nullptr) {
      return Unexpect(ErrCode::Value::ComponentUnknownHandle);
    }
    if (auto Desc = Host.models().describe(Handle->Binding.Alias)) {
      return std::move(*Desc);
    }
    return Handle->Description;
  }
};

template <typename L> class InferenceTypesInstance : public ComponentInstance {
public:
  InferenceTypesInstance(AgentHost &Host)
      : ComponentInstance(interfaceName<L>("inference-types")) {
    TypeExports T(*this);
    const auto &Mint = T.mint();
    T.prim("json", PrimValType::String);
    T.prim("media-type", PrimValType::String);
    ModelType = addHostResourceType<ModelHandle>(
        [&Host](uint64_t Rep) { Host.modelHandles().remove(Rep); });
    exportType("model", ModelType);
    T.add("supported-operations",
          Runtime::Component::AgentNamedTypes::supportedOperations(Mint));
    T.add("response-formats",
          Runtime::Component::AgentNamedTypes::responseFormats(Mint));
    T.of<ModelDescription>("model-description");
    T.of<Attachment>("attachment");
    T.add("attachment-source",
          Runtime::Component::AgentNamedTypes::attachmentSource(Mint));
    T.of<ToolCall>("tool-call");
    T.of<ToolArguments>("tool-arguments");
    T.of<ToolOutput>("tool-output");
    T.of<ToolResult>("tool-result");
    T.of<OpaqueBlock>("opaque-block");
    T.of<Reasoning>("reasoning");
    T.of<AssistantContent>("assistant-content");
    T.of<AssistantPart>("assistant-part");
    T.of<Citation>("citation");
    T.of<UserPart>("user-part");
    T.of<AssistantMessage>("assistant-message");
    T.of<UserMessage>("user-message");
    T.of<Message>("message");
    T.of<ChatOptionsOf<L>>("chat-options");
    T.of<RequestMeta>("request-meta");
    T.of<ThinkingMode>("thinking-mode");
    T.of<EffortOf<L>>("effort");
    T.of<ResponseFormat2>("response-format");
    T.add("logit-bias", Runtime::Component::AgentNamedTypes::logitBias(Mint));
    T.of<FinishReason>("finish-reason");
    T.of<Usage>("usage");
    T.of<Completion>("completion");
    T.of<ToolCallDelta>("tool-call-delta");
    T.add("chunk-delta", Runtime::Component::AgentNamedTypes::chunkDelta(Mint));
    T.of<Chunk>("chunk");
    T.of<PartRef>("part-ref");
    T.of<PartKind>("part-kind");
    T.of<RequestOption>("request-option");
    T.add("adaptation-kind",
          Runtime::Component::AgentNamedTypes::adaptationKind(Mint));
    T.of<Adaptation>("adaptation");
    T.add("unrepresentable-policy",
          Runtime::Component::AgentNamedTypes::unrepresentablePolicy(Mint));
    T.of<ContextOverflow>("context-overflow");
    T.of<Quota>("quota");
    T.of<RateLimit>("rate-limit");
    T.of<RequestError>("request-error");
    T.of<SizeLimit>("size-limit");
    T.of<GenerationError>("generation-error");
    T.of<ToolDef>("tool-def");
    T.add("tool-input", Runtime::Component::AgentNamedTypes::toolInput(Mint));
    T.of<Grammar>("grammar");
    T.of<Grammar::Syntax>("grammar-syntax");
    T.of<ToolChoice>("tool-choice");
    addHostFunc("[method]model.describe",
                std::make_unique<ModelDescribe>(Host));
  }

  const Runtime::Instance::Component::ResourceTypeInstance *
  modelType() const noexcept {
    return *getTypeResource(ModelType);
  }

private:
  uint32_t ModelType = 0;
};

// tool-types

template <typename L> class ToolTypesInstance : public ComponentInstance {
public:
  ToolTypesInstance() : ComponentInstance(interfaceName<L>("tool-types")) {
    TypeExports T(*this);
    T.prim("json", PrimValType::String);
    T.of<ToolOutput>("tool-output");
    T.add("tool-input",
          Runtime::Component::AgentNamedTypes::toolInput(T.mint()));
    T.of<ToolAnnotations>("tool-annotations");
    T.of<SemverVersion>("semver-version");
    T.of<ToolVersion>("tool-version");
    T.of<OfferedTool>("tool-def");
    T.of<ToolResponse>("tool-response");
    T.of<DispatchError>("dispatch-error");
    T.of<OutcomeError>("outcome-error");
    T.of<CallError>("call-error");
    T.of<ListError>("list-error");
  }
};

// models

/// `open`
class ModelsOpen : public AgentFunction<ModelsOpen> {
public:
  static constexpr const char *ParamNames[] = {"alias"};
  using AgentFunction::AgentFunction;
  Expect<Expected<ModelOwn, OpenError>> body(CallingFrame &,
                                             std::string Alias) {
    auto Handle = Host.models().open(Alias);
    if (!Handle) {
      return Expected<ModelOwn, OpenError>(
          Unexpected<OpenError>(std::move(Handle.error())));
    }
    return Expected<ModelOwn, OpenError>(
        ModelOwn{Host.modelHandles().add(std::move(*Handle))});
  }
};

/// `describe`
class ModelsDescribe : public AgentFunction<ModelsDescribe> {
public:
  static constexpr const char *ParamNames[] = {"alias"};
  using AgentFunction::AgentFunction;
  Expect<Expected<ModelDescription, OpenError>> body(CallingFrame &,
                                                     std::string Alias) {
    auto Desc = Host.models().describe(Alias);
    if (!Desc) {
      return Expected<ModelDescription, OpenError>(
          Unexpected<OpenError>(std::move(Desc.error())));
    }
    return Expected<ModelDescription, OpenError>(std::move(*Desc));
  }
};

template <typename L> class ModelsInstance : public ComponentInstance {
public:
  ModelsInstance(
      AgentHost &Host,
      const Runtime::Instance::Component::ResourceTypeInstance *ModelType)
      : ComponentInstance(interfaceName<L>("models")) {
    TypeExports T(*this);
    exportType("model", addSharedResourceType<ModelHandle>(ModelType));
    T.of<ModelDescription>("model-description");
    T.of<OpenError>("open-error");
    addHostFunc("open", std::make_unique<ModelsOpen>(Host));
    addHostFunc("describe", std::make_unique<ModelsDescribe>(Host));
  }
};

// chat

/// `chat`
template <typename L> class ChatCall : public AgentFunction<ChatCall<L>> {
public:
  static constexpr const char *ParamNames[] = {"model", "messages",
                                               "messages-done", "options"};
  using AgentFunction<ChatCall<L>>::AgentFunction;
  Expect<Expected<Reply, RequestError>>
  body(CallingFrame &Frame, ModelBorrow, Stream<Message> Messages,
       Future<Expected<WitUnit, std::string>> Done, ChatOptionsOf<L>) {
    Frame.getExecutor().dropStreamHandle(Frame, Messages.HandleIdx);
    Frame.getExecutor().dropStreamHandle(Frame, Done.HandleIdx);
    RequestError Err;
    Err.Case = RequestError::Kind::Other;
    Err.Text = "chat is not available";
    return Expected<Reply, RequestError>(
        Unexpected<RequestError>(std::move(Err)));
  }
};

template <typename L> class ChatInstance : public ComponentInstance {
public:
  ChatInstance(
      AgentHost &Host,
      const Runtime::Instance::Component::ResourceTypeInstance *ModelType)
      : ComponentInstance(interfaceName<L>("chat")) {
    TypeExports T(*this);
    exportType("model", addSharedResourceType<ModelHandle>(ModelType));
    T.of<Message>("message");
    T.of<ChatOptionsOf<L>>("chat-options");
    T.of<Chunk>("chunk");
    T.of<Completion>("completion");
    T.of<RequestError>("request-error");
    T.of<GenerationError>("generation-error");
    T.of<Reply>("reply");
    addHostFunc("chat", std::make_unique<ChatCall<L>>(Host));
  }
};

// tools

/// `list`
class ToolsList : public AgentFunction<ToolsList> {
public:
  using AgentFunction::AgentFunction;
  Expect<Expected<std::vector<OfferedTool>, ListError>> body(CallingFrame &) {
    return Expected<std::vector<OfferedTool>, ListError>(
        std::vector<OfferedTool>{});
  }
};

/// `call`
class ToolsCall : public AgentFunction<ToolsCall> {
public:
  static constexpr const char *ParamNames[] = {"request"};
  using AgentFunction::AgentFunction;
  Expect<Expected<ToolResponse, CallError>> body(CallingFrame &,
                                                 ToolCall Request) {
    CallError Err;
    Err.NotDispatched.Case = DispatchError::Kind::UnknownTool;
    Err.NotDispatched.Text = std::move(Request.Name);
    return Expected<ToolResponse, CallError>(
        Unexpected<CallError>(std::move(Err)));
  }
};

template <typename L> class ToolsInstance : public ComponentInstance {
public:
  ToolsInstance(AgentHost &Host)
      : ComponentInstance(interfaceName<L>("tools")) {
    TypeExports T(*this);
    T.of<ToolCall>("tool-call");
    T.of<OfferedTool>("tool-def");
    T.of<ToolResponse>("tool-response");
    T.of<CallError>("call-error");
    T.of<ListError>("list-error");
    addHostFunc("list", std::make_unique<ToolsList>(Host));
    addHostFunc("call", std::make_unique<ToolsCall>(Host));
  }
};

// session

template <typename T> using SessionReturn = Expected<T, SessionError>;

template <typename T>
Expect<SessionReturn<T>> fromStore(SessionResult<T> &&Res) {
  if (!Res) {
    return SessionReturn<T>(Unexpected<SessionError>(std::move(Res.error())));
  }
  return SessionReturn<T>(std::move(*Res));
}

/// `current`
class SessionCurrent : public AgentFunction<SessionCurrent> {
public:
  using AgentFunction::AgentFunction;
  Expect<SessionReturn<Snapshot>> body(CallingFrame &) {
    return SessionReturn<Snapshot>(Host.session().current());
  }
};

/// `commit`
class SessionCommit : public AgentFunction<SessionCommit> {
public:
  static constexpr const char *ParamNames[] = {"entries", "state", "options"};
  using AgentFunction::AgentFunction;
  Expect<SessionReturn<CommitResult>>
  body(CallingFrame &, std::vector<NewEntry> Entries,
       std::optional<std::vector<uint8_t>> State, CommitOptions Options) {
    return fromStore(Host.session().commit(std::move(Entries), std::move(State),
                                           std::move(Options)));
  }
};

/// `read`
class SessionRead : public AgentFunction<SessionRead> {
public:
  static constexpr const char *ParamNames[] = {"start", "max"};
  using AgentFunction::AgentFunction;
  Expect<SessionReturn<std::vector<SessionEntry>>>
  body(CallingFrame &, uint64_t Start, uint32_t Max) {
    return SessionReturn<std::vector<SessionEntry>>(
        Host.session().read(Start, Max));
  }
};

/// `clear`
class SessionClear : public AgentFunction<SessionClear> {
public:
  using AgentFunction::AgentFunction;
  Expect<SessionReturn<WitUnit>> body(CallingFrame &) {
    if (auto Res = Host.session().clear(); !Res) {
      return SessionReturn<WitUnit>(
          Unexpected<SessionError>(std::move(Res.error())));
    }
    return SessionReturn<WitUnit>(WitUnit{});
  }
};

/// The changes that a follow writer waits on.
struct FollowWatch {
  explicit FollowWatch(WakeSource W) noexcept : Wake(std::move(W)) {}
  WakeSource Wake;
  bool Cleared = false;
  SessionStore::Subscription Changes;
};

/// `follow`: a writer task sends the entries from Start on, then parks until
/// the store changes or the reader drops the stream. A clear or the end of
/// the run ends the stream; a cancel does not, so the entries that the agent
/// appends while it winds down still arrive.
class SessionFollow : public AgentFunction<SessionFollow> {
public:
  static constexpr const char *ParamNames[] = {"start"};
  SessionFollow(AgentHost &Owner, ComponentValType EntryType) noexcept
      : AgentFunction(Owner), EntryType(std::move(EntryType)) {}
  Expect<SessionReturn<Stream<SessionEntry>>> body(CallingFrame &Frame,
                                                   uint64_t Start) {
    auto Wake = WakeSource::create();
    if (!Wake) {
      SessionError Err;
      Err.Code = SessionError::Kind::Unavailable;
      Err.Message = "the session cannot be followed";
      return SessionReturn<Stream<SessionEntry>>(
          Unexpected<SessionError>(std::move(Err)));
    }
    auto Watch = std::make_shared<FollowWatch>(std::move(*Wake));
    FollowWatch *Raw = Watch.get();
    Watch->Changes = Host.session().subscribe([Raw](SessionChange Change) {
      Raw->Cleared = Raw->Cleared || Change == SessionChange::Cleared;
      Raw->Wake.signal();
    });
    const auto Ends =
        Frame.getExecutor().newHostStream(Frame, false, EntryType);
    Frame.spawn([&Host = Host, Watch, Writer = Ends.first,
                 Next = Start](CallingFrame &Spawned) mutable -> Expect<void> {
      auto &Exec = Spawned.getExecutor();
      while (!Watch->Cleared && !Host.runEnded()) {
        Watch->Wake.drain();
        auto Batch = Host.session().read(Next, SessionStore::MaxReadPage);
        if (Batch.empty()) {
          std::vector<PollEntry> Entries{
              PollEntry{Watch->Wake.getHandle(), false, false}};
          if (const uint64_t Cancel = Host.cancelHandle();
              Cancel != UINT64_MAX && !Host.callsCancelled()) {
            Entries.push_back(PollEntry{Cancel, false, false});
          }
          EXPECTED_TRY(Spawned.waitAny(
              [&Exec, &Spawned, &Watch, &Host, Writer]() {
                return Watch->Cleared || Host.runEnded() ||
                       Exec.isStreamPeerDropped(Spawned, Writer);
              },
              std::nullopt, std::move(Entries)));
          if (Exec.isStreamPeerDropped(Spawned, Writer)) {
            break;
          }
          continue;
        }
        bool Wanted = true;
        for (auto &Entry : Batch) {
          Next = Entry.Seq + 1;
          std::vector<ComponentValVariant> Vals;
          Vals.push_back(Wit<SessionEntry>::into(std::move(Entry)));
          auto Copied = Exec.writeStream(Spawned, Writer, std::move(Vals),
                                         [&Host]() { return Host.runEnded(); });
          if (!Copied) {
            Exec.dropStreamHandle(Spawned, Writer);
            return Unexpect(Copied.error());
          }
          if (*Copied != CopyResult::Completed) {
            Wanted = false;
            break;
          }
        }
        if (!Wanted) {
          break;
        }
      }
      Exec.dropStreamHandle(Spawned, Writer);
      return {};
    });
    return SessionReturn<Stream<SessionEntry>>(
        Stream<SessionEntry>{Ends.second});
  }

private:
  ComponentValType EntryType;
};

template <typename L> class SessionInstance : public ComponentInstance {
public:
  SessionInstance(AgentHost &Host)
      : ComponentInstance(interfaceName<L>("session")) {
    TypeExports T(*this);
    T.prim("version", PrimValType::String);
    T.of<LimitScope>("limit-scope");
    T.add("too-large",
          Runtime::Component::AgentNamedTypes::sessionTooLarge(T.mint()));
    T.of<SessionError>("error");
    T.of<SessionEntry>("entry");
    T.of<NewEntry>("new-entry");
    T.of<JournalEnd>("journal-end");
    T.of<SessionState>("state");
    T.of<Snapshot>("snapshot");
    T.of<StateCondition>("state-condition");
    T.of<CommitOptions>("commit-options");
    T.of<Committed>("committed");
    T.of<CommitResult>("commit-result");
    addHostFunc("current", std::make_unique<SessionCurrent>(Host));
    addHostFunc("commit", std::make_unique<SessionCommit>(Host));
    addHostFunc("read", std::make_unique<SessionRead>(Host));
    addHostFunc("follow", std::make_unique<SessionFollow>(
                              Host, ty<SessionEntry>(T.mint())));
    addHostFunc("clear", std::make_unique<SessionClear>(Host));
  }
};

// run-types

template <typename L> class RunTypesInstance : public ComponentInstance {
public:
  RunTypesInstance() : ComponentInstance(interfaceName<L>("run-types")) {
    TypeExports T(*this);
    T.prim("duration", PrimValType::U64);
    exportRunUses<L>(T);
    T.of<RunOptionsOf<L>>("run-options");
    T.add("step-content",
          Runtime::Component::AgentNamedTypes::stepContent(T.mint()));
    T.of<Step>("step");
    T.of<RunCounts>("run-counts");
    T.of<SeqRange>("seq-range");
    T.of<CompactionTrigger>("compaction-trigger");
    T.of<CompactionInfo>("compaction-info");
    T.of<PlanStatus>("plan-status");
    T.of<PlanEntry>("plan-entry");
    T.of<RunEvent>("run-event");
    T.of<CitedReplyText>("cited-reply-text");
    T.of<ReplyPart>("reply-part");
    T.of<Finish>("finish");
    T.of<ServedModel>("served-model");
    T.of<RunOutcome>("run-outcome");
    T.of<StartError>("start-error");
    T.of<RunError>("run-error");
    T.of<StartedRun>("started-run");
  }
};

} // namespace

template <typename L>
std::vector<std::unique_ptr<ComponentInstance>>
newLineInstances(AgentHost &Host) {
  std::vector<std::unique_ptr<ComponentInstance>> Insts;
  auto Types = std::make_unique<InferenceTypesInstance<L>>(Host);
  const auto *ModelType = Types->modelType();
  ComponentInstance &Root = *Types;
  Insts.push_back(std::move(Types));
  Insts.push_back(std::make_unique<ToolTypesInstance<L>>());
  Insts.push_back(std::make_unique<ModelsInstance<L>>(Host, ModelType));
  Insts.push_back(std::make_unique<ChatInstance<L>>(Host, ModelType));
  Insts.push_back(std::make_unique<ToolsInstance<L>>(Host));
  Insts.push_back(std::make_unique<SessionInstance<L>>(Host));
  Insts.push_back(std::make_unique<RunTypesInstance<L>>());
  // One tree: one store runs the tasks of every interface of the line, and
  // the root, which owns the model resource type, outlives the rest.
  for (size_t I = 1; I < Insts.size(); ++I) {
    Insts[I]->addDependency(Root);
    Insts[I]->setParent(Root);
  }
  return Insts;
}

template std::vector<std::unique_ptr<ComponentInstance>>
newLineInstances<Line04>(AgentHost &Host);
template std::vector<std::unique_ptr<ComponentInstance>>
newLineInstances<Line05>(AgentHost &Host);

} // namespace Agent
} // namespace WasmEdge
