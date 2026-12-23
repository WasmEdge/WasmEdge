// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "core/responses.h"
#include "core/json.h"
#include "core/jsonread.h"
#include "core/openaishared.h"

#include <algorithm>
#include <array>
#include <fmt/format.h>
#include <iterator>
#include <list>
#include <map>
#include <set>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace Agent {

namespace {

using RequestUnex = cxx20::unexpected<RequestError>;
using GenerationUnex = cxx20::unexpected<GenerationError>;

constexpr std::string_view ProviderName = "openai";
constexpr std::string_view ApiName = "responses";

std::string endpointName(const Url &Endpoint) {
  return fmt::format("{}://{}:{}", Endpoint.Tls ? "https" : "http",
                     Endpoint.Host, Endpoint.Port);
}

// A repeated key lets the server read another value than the one checked here.
bool hasUniqueKeys(simdjson::dom::object Object) {
  std::set<std::string_view> Keys;
  for (auto Field : Object) {
    if (!Keys.insert(Field.key).second) {
      return false;
    }
  }
  return true;
}

class RequestBuilder {
public:
  RequestBuilder(const ModelHandle &Model, const ChatRequest &Request,
                 std::vector<Adaptation> &Adapt)
      : Model(Model), Request(Request), Adapt(Adapt) {}

  cxx20::expected<std::string, RequestError>
  build(std::optional<uint32_t> MaxTokens) {
    W.beginObject().key("model").string(Model.Binding.Model);
    const size_t First = instructions();
    W.key("input").beginArray();
    for (size_t I = First; I < Request.Messages.size(); ++I) {
      const auto Index = static_cast<uint32_t>(I);
      std::visit([&](const auto &M) { message(Index, M); },
                 Request.Messages[I]);
    }
    W.endArray();
    W.key("stream").boolean(true);
    W.key("store").boolean(false);
    if (Model.Description.Reasoning.value_or(false)) {
      W.key("include")
          .beginArray()
          .string("reasoning.encrypted_content")
          .endArray();
    }
    options(MaxTokens);
    W.endObject();
    std::string Body = W.take();
    if (Failure) {
      return RequestUnex(std::move(*Failure));
    }
    return Body;
  }

private:
  void drop(PartKind Part, PartRef Location, bool Unavoidable = false,
            std::string Detail = {}) {
    Adapt.push_back(partAdaptation(Adaptation::Kind::PartDropped, Part,
                                   Location, Unavoidable, std::move(Detail)));
  }

  void ignore(RequestOption Option) {
    Adapt.push_back(optionAdaptation(Adaptation::Kind::OptionIgnored, Option));
  }

  static void textPart(JsonWriter &Out, std::string_view Type,
                       std::string_view Key, std::string_view Text) {
    Out.beginObject().key("type").string(Type).key(Key).string(Text);
    Out.endObject();
  }

  // An input_image or input_file part, from bytes or an allowed URL.
  bool mediaPart(JsonWriter &Out, const Attachment &A) {
    const bool Image = isImage(A.MediaType);
    if (!Image && A.MediaType != "application/pdf") {
      return false;
    }
    const bool Bytes = A.Kind == Attachment::SourceKind::Bytes;
    if (!Bytes && !(A.Kind == Attachment::SourceKind::Url &&
                    urlAllowed(Request, A.Ref))) {
      return false;
    }
    Out.beginObject().key("type").string(Image ? "input_image" : "input_file");
    if (Image) {
      Out.key("image_url").string(Bytes ? dataUrl(A) : A.Ref);
      Out.key("detail").string("auto");
    } else if (Bytes) {
      Out.key("filename").string(A.DisplayName.value_or("file.pdf"));
      Out.key("file_data").string(dataUrl(A));
    } else {
      Out.key("file_url").string(A.Ref);
    }
    Out.endObject();
    return true;
  }

  // Some servers refuse system items in the input, so the system messages at
  // the start go into their own field. Returns the index after them.
  size_t instructions() {
    std::string Text;
    size_t I = 0;
    for (; I < Request.Messages.size(); ++I) {
      const auto *M = std::get_if<SystemMessage>(&Request.Messages[I]);
      if (!M) {
        break;
      }
      if (!M->Text.empty()) {
        Text += Text.empty() ? "" : "\n\n";
        Text += M->Text;
      }
    }
    // The input must not be empty.
    if (I == Request.Messages.size()) {
      return 0;
    }
    if (!Text.empty()) {
      W.key("instructions").string(Text);
    }
    return I;
  }

  void message(uint32_t, const SystemMessage &M) {
    if (M.Text.empty()) {
      return;
    }
    W.beginObject().key("type").string("message").key("role").string("system");
    W.key("content").beginArray();
    textPart(W, "input_text", "text", M.Text);
    W.endArray().endObject();
  }

  void message(uint32_t Index, const UserMessage &M) {
    JsonWriter Parts;
    Parts.beginArray();
    size_t Sent = 0;
    for (size_t J = 0; J < M.Content.size(); ++J) {
      if (const auto *Text = std::get_if<TextContent>(&M.Content[J])) {
        textPart(Parts, "input_text", "text", Text->Text);
        ++Sent;
      } else if (mediaPart(Parts, std::get<Attachment>(M.Content[J]))) {
        ++Sent;
      } else {
        drop(PartKind::Attachment,
             PartRef{Index, static_cast<uint32_t>(J), std::nullopt});
      }
    }
    if (M.Name) {
      drop(PartKind::Text, PartRef{Index, 0, std::nullopt}, false, "user name");
    }
    Parts.endArray();
    std::string Content = Parts.take();
    if (Sent == 0) {
      return;
    }
    W.beginObject().key("type").string("message").key("role").string("user");
    W.key("content").raw(Content).endObject();
  }

  // The block of a valid frame that holds an item of Type.
  std::optional<JsonDoc> openBlock(const AssistantPart &Part,
                                   std::string_view Type) const {
    if (!Part.Opaque) {
      return std::nullopt;
    }
    auto Block = openResponsesFrame(Model, *Part.Opaque);
    if (!Block) {
      return std::nullopt;
    }
    auto Doc = JsonDoc::parse(*Block);
    if (!Doc || getString(Doc->root(), "type") != Type) {
      return std::nullopt;
    }
    return std::move(*Doc);
  }

  // The phase of a valid message frame. Nothing else of its block is used.
  std::optional<std::string> phase(const AssistantPart &Part) const {
    const auto Doc = openBlock(Part, "message");
    if (!Doc) {
      return std::nullopt;
    }
    const auto Phase = getString(Doc->root(), "phase");
    if (Phase != "commentary" && Phase != "final_answer") {
      return std::nullopt;
    }
    return std::string(*Phase);
  }

  void assistantText(std::string_view Type, std::string_view Key,
                     std::string_view Text,
                     const std::optional<std::string> &Phase = std::nullopt) {
    if (Text.empty()) {
      return;
    }
    W.beginObject().key("type").string("message").key("role");
    W.string("assistant").key("content").beginArray();
    textPart(W, Type, Key, Text);
    W.endArray();
    if (Phase) {
      W.key("phase").string(*Phase);
    }
    W.endObject();
  }

  // Sends the reasoning item of a valid frame, unchanged.
  bool reasoningItem(const AssistantPart &Part) {
    const auto Doc = openBlock(Part, "reasoning");
    if (!Doc || !getString(Doc->root(), "encrypted_content")) {
      return false;
    }
    W.raw(minify(Doc->root()));
    return true;
  }

  void toolCall(const ToolCall &Call) {
    const bool IsText = Call.Arguments.IsText;
    TextCalls[Call.Id] = IsText;
    W.beginObject()
        .key("type")
        .string(IsText ? "custom_tool_call" : "function_call")
        .key("call_id")
        .string(Call.Id)
        .key("name")
        .string(Call.Name);
    if (IsText) {
      W.key("input").string(Call.Arguments.Value);
    } else {
      W.key("arguments").string(toolArguments(Call.Arguments));
    }
    W.endObject();
  }

  void message(uint32_t Index, const AssistantMessage &M) {
    for (size_t J = 0; J < M.Content.size(); ++J) {
      const auto &Part = M.Content[J];
      const PartRef Ref{Index, static_cast<uint32_t>(J), std::nullopt};
      const auto &C = Part.Content;
      if (const auto *T = std::get_if<TextContent>(&C)) {
        assistantText("output_text", "text", T->Text, phase(Part));
      } else if (const auto *R = std::get_if<Refusal>(&C)) {
        assistantText("refusal", "refusal", R->Text);
      } else if (const auto *Call = std::get_if<ToolCall>(&C)) {
        toolCall(*Call);
      } else if (std::holds_alternative<Reasoning>(C)) {
        if (!reasoningItem(Part)) {
          drop(PartKind::Reasoning, Ref, true);
        }
      } else if (std::holds_alternative<OpaqueBlock>(C)) {
        if (!reasoningItem(Part)) {
          drop(PartKind::Opaque, Ref, true);
        }
      } else {
        drop(PartKind::Attachment, Ref);
      }
    }
  }

  void toolOutput(uint32_t Index, uint32_t ResultIndex,
                  const ToolResult &Result) {
    JsonWriter Parts;
    Parts.beginArray();
    if (Result.IsError) {
      textPart(Parts, "input_text", "text", "Error: ");
    }
    bool HasMedia = false;
    for (size_t K = 0; K < Result.Output.size(); ++K) {
      if (const auto *T = std::get_if<TextContent>(&Result.Output[K])) {
        textPart(Parts, "input_text", "text", T->Text);
      } else if (mediaPart(Parts, std::get<Attachment>(Result.Output[K]))) {
        HasMedia = true;
      } else {
        drop(PartKind::Attachment,
             PartRef{Index, ResultIndex, static_cast<uint32_t>(K)});
      }
    }
    Parts.endArray();
    std::string List = Parts.take();
    if (HasMedia) {
      W.key("output").raw(List);
    } else {
      W.key("output").string(toolResultText(Result));
    }
  }

  void message(uint32_t Index, const ToolMessage &M) {
    for (size_t J = 0; J < M.Results.size(); ++J) {
      const ToolResult &Result = M.Results[J];
      const auto Call = TextCalls.find(Result.CallId);
      const bool IsText = Call != TextCalls.end() && Call->second;
      W.beginObject()
          .key("type")
          .string(IsText ? "custom_tool_call_output" : "function_call_output")
          .key("call_id")
          .string(Result.CallId);
      toolOutput(Index, static_cast<uint32_t>(J), Result);
      W.endObject();
    }
  }

  static bool isCustom(const ToolDef &Tool) noexcept {
    return Tool.Input != ToolDef::InputKind::JsonSchema;
  }

  void tools(const ChatOptions &O) {
    if (O.Tools.empty()) {
      return;
    }
    W.key("tools").beginArray();
    for (const auto &Tool : O.Tools) {
      W.beginObject()
          .key("type")
          .string(isCustom(Tool) ? "custom" : "function")
          .key("name")
          .string(Tool.Name);
      if (!Tool.Description.empty()) {
        W.key("description").string(Tool.Description);
      }
      if (!isCustom(Tool)) {
        W.key("parameters")
            .raw(checkedSchema(Tool.Schema,
                               "the schema of tool " + Tool.Name +
                                   " is not a JSON object",
                               Failure));
        W.key("strict").boolean(false);
      } else if (Tool.Input == ToolDef::InputKind::Grammar) {
        W.key("format")
            .beginObject()
            .key("type")
            .string("grammar")
            .key("syntax")
            .string(Tool.Rules.Kind == Grammar::Syntax::Lark ? "lark" : "regex")
            .key("definition")
            .string(Tool.Rules.Definition)
            .endObject();
      } else {
        W.key("format").beginObject().key("type").string("text").endObject();
      }
      W.endObject();
    }
    W.endArray();
    if (O.Choice) {
      toolChoice(O);
    }
    if (O.ParallelToolCalls) {
      W.key("parallel_tool_calls").boolean(*O.ParallelToolCalls);
    }
  }

  void toolChoice(const ChatOptions &O) {
    W.key("tool_choice");
    switch (O.Choice->Case) {
    case ToolChoice::Kind::Auto:
      W.string("auto");
      break;
    case ToolChoice::Kind::None:
      W.string("none");
      break;
    case ToolChoice::Kind::Required:
      W.string("required");
      break;
    case ToolChoice::Kind::Specific: {
      bool Custom = false;
      for (const auto &Tool : O.Tools) {
        if (Tool.Name == O.Choice->Name) {
          Custom = isCustom(Tool);
        }
      }
      W.beginObject()
          .key("type")
          .string(Custom ? "custom" : "function")
          .key("name")
          .string(O.Choice->Name)
          .endObject();
      break;
    }
    }
  }

  void responseFormat(const ResponseFormat2 &Format) {
    if (Format.Case == ResponseFormat2::Kind::Text) {
      return;
    }
    W.key("text").beginObject().key("format").beginObject().key("type");
    if (Format.Case == ResponseFormat2::Kind::JsonObject) {
      W.string("json_object");
    } else {
      W.string("json_schema")
          .key("name")
          .string("response")
          .key("schema")
          .raw(checkedSchema(
              Format.Schema,
              "the schema of the response format is not a JSON object",
              Failure))
          .key("strict")
          .boolean(true);
    }
    W.endObject().endObject();
  }

  void sampling(std::string_view Key, const std::optional<float> &Value,
                RequestOption Option) {
    if (!Value) {
      return;
    }
    if (Model.Traits.Sampling) {
      W.key(Key).raw(floatJson(*Value));
    } else {
      ignore(Option);
    }
  }

  void options(std::optional<uint32_t> MaxTokens) {
    const ChatOptions &O = Request.Options;
    if (MaxTokens) {
      W.key("max_output_tokens").number(uint64_t{*MaxTokens});
    }
    sampling("temperature", O.Temperature, RequestOption::Temperature);
    sampling("top_p", O.TopP, RequestOption::TopP);
    responseFormat(O.Format);
    tools(O);
    if (O.Effort) {
      if (auto Effort =
              mapEffort(*O.Effort, Model.Traits.ResponsesEfforts, Adapt)) {
        W.key("reasoning")
            .beginObject()
            .key("effort")
            .string(*Effort)
            .endObject();
      }
    }
    if (O.Meta.CacheKey) {
      W.key("prompt_cache_key")
          .string(cacheKeyHash(Request.CacheScope, *O.Meta.CacheKey));
    }
    const std::array<std::pair<bool, RequestOption>, 10> NoField{{
        {O.Seed.has_value(), RequestOption::Seed},
        {!O.Stop.empty(), RequestOption::Stop},
        {O.FrequencyPenalty.has_value(), RequestOption::FrequencyPenalty},
        {O.PresencePenalty.has_value(), RequestOption::PresencePenalty},
        {!O.LogitBias.empty(), RequestOption::LogitBias},
        {O.TopK.has_value(), RequestOption::TopK},
        {O.MinP.has_value(), RequestOption::MinP},
        {O.RepeatPenalty.has_value(), RequestOption::RepeatPenalty},
        {O.PenaltyLastN.has_value(), RequestOption::PenaltyLastN},
        {O.Thinking.has_value(), RequestOption::Thinking},
    }};
    for (const auto &[Set, Option] : NoField) {
      if (Set) {
        ignore(Option);
      }
    }
  }

  const ModelHandle &Model;
  const ChatRequest &Request;
  std::vector<Adaptation> &Adapt;
  // True for each call id whose latest call had raw text.
  std::map<std::string, bool> TextCalls;
  JsonWriter W;
  std::optional<RequestError> Failure;
};

enum class ItemKind : uint8_t { Message, Reasoning, Function, Custom, Other };

ItemKind itemKind(std::string_view Type) noexcept {
  if (Type == "message") {
    return ItemKind::Message;
  }
  if (Type == "reasoning") {
    return ItemKind::Reasoning;
  }
  if (Type == "function_call") {
    return ItemKind::Function;
  }
  if (Type == "custom_tool_call") {
    return ItemKind::Custom;
  }
  return ItemKind::Other;
}

struct ReplyText {
  std::string Text;
  std::vector<RawCitation> Citations;
};

// The place of a text in its item. A refusal has its own key.
using TextKey = std::pair<uint32_t, bool>;

struct ReplyItem {
  uint64_t Index = 0;
  ItemKind Kind = ItemKind::Other;
  std::string Id;
  // The final form arrived.
  bool Closed = false;
  // The final form is not marked as incomplete.
  bool Finished = false;
  // The final form is marked as completed.
  bool Completed = false;
  // An item of the terminal event names this one.
  bool Matched = false;
  // Text or arguments went to the agent.
  bool Sent = false;
  // Bytes and parts that the reply limits already include.
  size_t Bytes = 0;
  size_t Parts = 0;
  // Content parts of a message, or summary texts of a reasoning item.
  std::map<TextKey, ReplyText> Texts;
  std::string Phase;
  std::string Frame;
  std::optional<PendingToolCall> Call;
  uint32_t CallIndex = 0;
};

class ResponsesDecoder final : public StreamDecoder {
public:
  ResponsesDecoder(std::shared_ptr<const ModelHandle> Handle,
                   const PreparedRequest &P)
      : Handle(std::move(Handle)), Key(this->Handle->Key),
        Adaptations(P.Adaptations) {}

  cxx20::expected<void, GenerationError>
  onEvent(const SseEvent &Event, std::vector<Chunk> &Out) override {
    if (Done || Event.Data == "[DONE]") {
      return {};
    }
    auto Doc = JsonDoc::parse(Event.Data);
    if (!Doc || !Doc->root().is_object()) {
      return GenerationUnex(generationError(
          GenerationError::Kind::Other, "the provider sent an invalid event"));
    }
    const auto Root = Doc->root();
    const std::string_view Type = getString(Root, "type").value_or("");
    const auto Response = getObject(Root, "response");
    if (Response && !HasModel) {
      if (auto Name = getString(*Response, "model")) {
        Model = safeText(*Name, Key);
        HasModel = true;
      }
    }
    if (Type == "error" || Type == "response.failed" ||
        (Type.empty() && getObject(Root, "error"))) {
      const simdjson::dom::element Holder =
          Type != "error" && Response ? simdjson::dom::element(*Response)
                                      : Root;
      const auto Error = getObject(Holder, "error");
      return GenerationUnex(
          openAIEventError(Error ? simdjson::dom::element(*Error) : Root, Key));
    }
    bool Fits = true;
    if (Type == "response.output_text.delta") {
      Fits = textDelta(Root, ItemKind::Message,
                       TextKey{textIndex(Root, "content_index"), false}, Out);
    } else if (Type == "response.refusal.delta") {
      Fits = textDelta(Root, ItemKind::Message,
                       TextKey{textIndex(Root, "content_index"), true}, Out);
    } else if (Type == "response.reasoning_summary_text.delta") {
      Fits = textDelta(Root, ItemKind::Reasoning,
                       TextKey{textIndex(Root, "summary_index"), false}, Out);
    } else if (Type == "response.function_call_arguments.delta") {
      Fits = argumentsDelta(Root, ItemKind::Function, Out);
    } else if (Type == "response.custom_tool_call_input.delta") {
      Fits = argumentsDelta(Root, ItemKind::Custom, Out);
    } else if (Type == "response.output_text.annotation.added") {
      Fits = annotation(Root);
    } else if (Type == "response.output_item.added") {
      Fits = itemAdded(Root, Out);
    } else if (Type == "response.output_item.done") {
      Fits = itemDone(Root, Out);
    } else if (Type == "response.completed" || Type == "response.incomplete") {
      if (Response) {
        Fits = terminal(*Response, Out);
      }
      if (Type == "response.incomplete") {
        Finish = incompleteReason(Response);
      }
      Done = Fits;
    }
    if (!Fits) {
      return GenerationUnex(replyTooLarge());
    }
    return {};
  }

  bool done() const noexcept override { return Done; }

  cxx20::expected<Completion, GenerationError> finish(bool Clean) override {
    if (!Clean || !Done) {
      return GenerationUnex(replyCutOff());
    }
    Completion C;
    C.Model = Model;
    C.Tokens = Tokens;
    C.Finish = Finish;
    C.Adaptations = std::move(Adaptations);
    if (C.Finish.Case == FinishReason::Kind::MaxTokens) {
      const auto Last =
          std::find_if(Items.rbegin(), Items.rend(), [](const ReplyItem &Item) {
            return Item.Kind == ItemKind::Custom;
          });
      if (Last != Items.rend() && !Last->Completed) {
        Last->Finished = false;
      }
    }
    bool HasCall = false;
    for (auto &Item : Items) {
      if (Item.Kind == ItemKind::Message) {
        messageParts(Item, C);
      } else if (Item.Kind == ItemKind::Reasoning) {
        reasoningPart(Item, C);
      } else if (Item.Call) {
        HasCall = callPart(Item, C) || HasCall;
      }
    }
    if (HasCall && C.Finish.Case == FinishReason::Kind::Stop) {
      C.Finish.Case = FinishReason::Kind::ToolCalls;
    }
    return C;
  }

private:
  static uint32_t textIndex(simdjson::dom::element Root,
                            std::string_view Field) {
    return getU32(Root, Field).value_or(0);
  }

  // The functions below that return false, or no item, met a reply limit.

  // Raises the counts of Item to the given totals.
  bool charge(ReplyItem &Item, size_t Bytes, size_t Parts) {
    for (; Item.Parts < Parts; ++Item.Parts) {
      if (!Limits.addPart()) {
        return false;
      }
    }
    if (Item.Bytes < Bytes) {
      if (!Limits.addBytes(Bytes - Item.Bytes)) {
        return false;
      }
      Item.Bytes = Bytes;
    }
    return true;
  }

  ReplyItem *byId(std::string_view Id) {
    if (!Id.empty()) {
      for (auto &Item : Items) {
        if (Item.Id == Id) {
          return &Item;
        }
      }
    }
    return nullptr;
  }

  // The item with Id at Index, or else the last item there.
  ReplyItem *byIndex(uint32_t Index, std::string_view Id) {
    ReplyItem *Last = nullptr;
    for (auto &Item : Items) {
      if (Item.Index == Index) {
        Last = &Item;
        if (!Id.empty() && Item.Id == Id) {
          break;
        }
      }
    }
    return Last;
  }

  // The item that a delta belongs to, or nullptr for a new one.
  ReplyItem *findOpen(simdjson::dom::element Root, std::string_view Id) {
    if (const auto Index = getU32(Root, "output_index")) {
      return byIndex(*Index, Id);
    }
    if (auto *Item = byId(Id)) {
      return Item;
    }
    return Newest && (Id.empty() || Newest->Id.empty()) ? Newest : nullptr;
  }

  // The item at Index that Id can belong to, or nullptr for a new one.
  ReplyItem *findAt(uint32_t Index, std::string_view Id) {
    ReplyItem *Item = byIndex(Index, Id);
    const bool Other =
        Item && !Id.empty() && !Item->Id.empty() && Item->Id != Id;
    return Other ? nullptr : Item;
  }

  // Creates an item before Place.
  ReplyItem *create(std::list<ReplyItem>::iterator Place, uint64_t Index,
                    std::string_view Id, ItemKind Kind) {
    if (Items.size() >= MaxReplyParts || !Limits.addBytes(Id.size())) {
      return nullptr;
    }
    ReplyItem &Item = *Items.emplace(Place);
    Item.Index = Index;
    Item.Kind = Kind;
    Item.Id = Id;
    Newest = &Item;
    return &Item;
  }

  // Creates an item after the others of its index, or at the end.
  ReplyItem *create(std::optional<uint32_t> Index, std::string_view Id,
                    ItemKind Kind) {
    if (!Index) {
      return create(Items.end(), Items.empty() ? 0 : Items.back().Index + 1, Id,
                    Kind);
    }
    auto Place = Items.end();
    while (Place != Items.begin() && std::prev(Place)->Index > *Index) {
      --Place;
    }
    return create(Place, *Index, Id, Kind);
  }

  // The text at Place of the open item of Kind. Text is nullptr if the event
  // does not fit its item.
  bool openText(simdjson::dom::element Root, ItemKind Kind, TextKey Place,
                ReplyItem *&Item, ReplyText *&Text) {
    const auto Id = getString(Root, "item_id").value_or("");
    Text = nullptr;
    Item = findOpen(Root, Id);
    if (!Item) {
      Item = create(getU32(Root, "output_index"), Id, Kind);
      if (!Item) {
        return false;
      }
    }
    if (Item->Closed || Item->Kind != Kind) {
      return true;
    }
    if (Item->Texts.count(Place) == 0 &&
        !charge(*Item, Item->Bytes, Item->Parts + 1)) {
      return false;
    }
    Text = &Item->Texts[Place];
    return true;
  }

  bool textDelta(simdjson::dom::element Root, ItemKind Kind, TextKey Place,
                 std::vector<Chunk> &Out) {
    const auto Piece = getString(Root, "delta").value_or("");
    if (Piece.empty()) {
      return true;
    }
    ReplyItem *Item = nullptr;
    ReplyText *Text = nullptr;
    if (!openText(Root, Kind, Place, Item, Text)) {
      return false;
    }
    if (!Text) {
      return true;
    }
    if (!charge(*Item, Item->Bytes + Piece.size(), Item->Parts)) {
      return false;
    }
    Text->Text += Piece;
    if (Place.second) {
      return true;
    }
    Item->Sent = true;
    if (Kind == ItemKind::Reasoning) {
      Out.push_back(Chunk{ReasoningText{std::string(Piece)}, {}, {}, {}});
    } else {
      Out.push_back(Chunk{TextContent{std::string(Piece)}, {}, {}, {}});
    }
    return true;
  }

  // Deltas of a call without a name are left to its final form.
  bool argumentsDelta(simdjson::dom::element Root, ItemKind Kind,
                      std::vector<Chunk> &Out) {
    const auto Piece = getString(Root, "delta").value_or("");
    ReplyItem *Item = findOpen(Root, getString(Root, "item_id").value_or(""));
    if (Piece.empty() || !Item || Item->Closed || Item->Kind != Kind) {
      return true;
    }
    if (!charge(*Item, Item->Bytes + Piece.size(), Item->Parts)) {
      return false;
    }
    Item->Call->Arguments += Piece;
    Item->Sent = true;
    ToolCallDelta Delta;
    Delta.Index = Item->CallIndex;
    Delta.ArgumentsDelta = std::string(Piece);
    Out.push_back(Chunk{std::move(Delta), {}, {}, {}});
    return true;
  }

  static size_t citationBytes(const RawCitation &Cite) {
    return Cite.Url.value_or("").size() + Cite.Title.value_or("").size();
  }

  static bool isUrlCitation(simdjson::dom::element Note) {
    return getString(Note, "type") == std::string_view("url_citation");
  }

  bool annotation(simdjson::dom::element Root) {
    const auto Note = getObject(Root, "annotation");
    if (!Note || !isUrlCitation(*Note)) {
      return true;
    }
    ReplyItem *Item = nullptr;
    ReplyText *Text = nullptr;
    if (!openText(Root, ItemKind::Message,
                  TextKey{textIndex(Root, "content_index"), false}, Item,
                  Text)) {
      return false;
    }
    if (!Text) {
      return true;
    }
    RawCitation Cite = readUrlCitation(*Note, Key);
    if (!charge(*Item, Item->Bytes + citationBytes(Cite), Item->Parts + 1)) {
      return false;
    }
    Text->Citations.push_back(std::move(Cite));
    return true;
  }

  // Reads the opening form of a new item. Delta gets the id and the name of a
  // call. Item is nullptr if a limit refused it.
  bool openItem(ReplyItem *Item, simdjson::dom::element Elem,
                ToolCallDelta &Delta) {
    if (!Item) {
      return false;
    }
    Item->Phase = safeText(getString(Elem, "phase").value_or(""), Key);
    if (isCall(Item->Kind)) {
      if (!Limits.addToolCall()) {
        return false;
      }
      Item->CallIndex = CallCount++;
      Item->Call = openToolCall(getString(Elem, "call_id"),
                                getString(Elem, "name").value_or(""),
                                Item->CallIndex, Key);
      Delta.Index = Item->CallIndex;
      Delta.Id = Item->Call->Id;
      Delta.Name = Item->Call->Name;
    }
    return true;
  }

  static bool isCall(ItemKind Kind) noexcept {
    return Kind == ItemKind::Function || Kind == ItemKind::Custom;
  }

  static ItemKind kindOf(simdjson::dom::element Elem) {
    return itemKind(getString(Elem, "type").value_or(""));
  }

  bool itemAdded(simdjson::dom::element Root, std::vector<Chunk> &Out) {
    const auto Elem = getObject(Root, "item");
    if (!Elem) {
      return true;
    }
    const auto Index = getU32(Root, "output_index");
    const auto Id = getString(*Elem, "id").value_or("");
    if (Index ? findAt(*Index, Id) : byId(Id)) {
      return true;
    }
    ToolCallDelta Delta;
    if (!openItem(create(Index, Id, kindOf(*Elem)), *Elem, Delta)) {
      return false;
    }
    if (Delta.Id) {
      Out.push_back(Chunk{std::move(Delta), {}, {}, {}});
    }
    return true;
  }

  bool itemDone(simdjson::dom::element Root, std::vector<Chunk> &Out) {
    const auto Elem = getObject(Root, "item");
    if (!Elem) {
      return true;
    }
    const auto Index = getU32(Root, "output_index");
    const auto Id = getString(*Elem, "id").value_or("");
    ReplyItem *Item = Index ? findAt(*Index, Id) : byId(Id);
    if (!Item) {
      ReplyItem *Held = Index ? byIndex(*Index, Id)
                        : Newest && (Id.empty() || Newest->Id.empty())
                            ? Newest
                            : nullptr;
      if (Held && !Held->Closed && Held->Kind == kindOf(*Elem)) {
        // Later events name the item by its final id.
        if (!Id.empty()) {
          if (!Limits.addBytes(Id.size())) {
            return false;
          }
          Held->Id = Id;
        }
        Item = Held;
      }
    }
    ToolCallDelta Delta;
    if (!Item) {
      Item = create(Index, Id, kindOf(*Elem));
      if (!openItem(Item, *Elem, Delta)) {
        return false;
      }
    }
    return close(*Item, *Elem, std::move(Delta), Out);
  }

  // The first streamed item of Kind that no other element matched and that
  // Accept takes.
  template <typename T> ReplyItem *match(ItemKind Kind, T &&Accept) {
    for (auto &Item : Items) {
      if (!Item.Matched && Item.Kind == Kind && Accept(Item)) {
        Item.Matched = true;
        return &Item;
      }
    }
    return nullptr;
  }

  static std::optional<std::string_view>
  finalArguments(ItemKind Kind, simdjson::dom::element Elem) {
    return getString(Elem, Kind == ItemKind::Custom ? "input" : "arguments");
  }

  // The form in which the arguments of two calls are compared.
  static std::string sameArguments(ItemKind Kind, std::string_view Text) {
    if (Kind == ItemKind::Custom) {
      return std::string(Text);
    }
    return Text.empty()
               ? "{}"
               : toolArguments(ToolArguments{false, std::string(Text)});
  }

  // The usage and the items that no event has finished.
  bool terminal(simdjson::dom::element Response, std::vector<Chunk> &Out) {
    if (auto Object = getObject(Response, "usage")) {
      usage(*Object);
    }
    const auto Output = getArray(Response, "output");
    if (!Output) {
      return true;
    }
    if (Output->size() > MaxReplyParts) {
      return false;
    }
    std::vector<std::pair<simdjson::dom::element, ReplyItem *>> Pairs;
    for (simdjson::dom::element Elem : *Output) {
      const auto Kind = kindOf(Elem);
      if (Kind == ItemKind::Other) {
        continue;
      }
      const auto Id = getString(Elem, "id").value_or("");
      const auto CallId =
          safeText(getString(Elem, "call_id").value_or(""), Key);
      Pairs.emplace_back(Elem, match(Kind, [&](const ReplyItem &Item) {
                           return (!Id.empty() && Item.Id == Id) ||
                                  (Item.Call && Item.Call->Id == CallId);
                         }));
    }
    // Each streamed call is read once, not once for each listed call.
    std::map<const ReplyItem *, std::string> Arguments;
    for (const auto &Item : Items) {
      if (Item.Call && Item.Closed && !Item.Matched) {
        Arguments[&Item] = sameArguments(Item.Kind, Item.Call->Arguments);
      }
    }
    for (auto &[Elem, Item] : Pairs) {
      const auto Kind = kindOf(Elem);
      if (Item) {
        continue;
      }
      if (!isCall(Kind)) {
        Item = match(Kind, [](const ReplyItem &) { return true; });
      } else {
        const auto Name = safeText(getString(Elem, "name").value_or(""), Key);
        const auto Final =
            sameArguments(Kind, finalArguments(Kind, Elem).value_or(""));
        Item = match(Kind, [&](const ReplyItem &I) {
          return I.Call->Name == Name &&
                 (!I.Closed || Arguments.at(&I) == Final);
        });
        // Else an open call without a name takes the name of the listed one.
        if (!Item) {
          Item = match(Kind, [](const ReplyItem &I) {
            return !I.Closed && I.Call->Name.empty();
          });
        }
      }
    }
    // A new item goes after the item of the element before it.
    auto Place = Items.begin();
    for (auto &[Elem, Item] : Pairs) {
      ToolCallDelta Delta;
      if (Item) {
        Place = std::find_if(
            Items.begin(), Items.end(),
            [Found = Item](const ReplyItem &I) { return &I == Found; });
        ++Place;
      } else {
        const uint64_t Index =
            Place == Items.begin() ? 0 : std::prev(Place)->Index;
        Item = create(Place, Index, getString(Elem, "id").value_or(""),
                      kindOf(Elem));
        if (!openItem(Item, Elem, Delta)) {
          return false;
        }
      }
      if (!close(*Item, Elem, std::move(Delta), Out)) {
        return false;
      }
    }
    return true;
  }

  // Applies the final form of an item. Delta is set for a new call.
  bool close(ReplyItem &Item, simdjson::dom::element Elem, ToolCallDelta Delta,
             std::vector<Chunk> &Out) {
    if (Item.Closed || Item.Kind != kindOf(Elem)) {
      return true;
    }
    Item.Closed = true;
    const auto Status = getString(Elem, "status").value_or("");
    Item.Finished = Status != "incomplete" && Status != "in_progress";
    Item.Completed = Status == "completed";
    switch (Item.Kind) {
    case ItemKind::Message:
      return closeMessage(Item, Elem, Out);
    case ItemKind::Reasoning:
      return closeReasoning(Item, Elem, Out);
    case ItemKind::Function:
    case ItemKind::Custom:
      return closeCall(Item, Elem, std::move(Delta), Out);
    default:
      return true;
    }
  }

  bool closeMessage(ReplyItem &Item, simdjson::dom::element Elem,
                    std::vector<Chunk> &Out) {
    if (auto Phase = getString(Elem, "phase")) {
      Item.Phase = safeText(*Phase, Key);
    }
    const auto Content = getArray(Elem, "content");
    if (!Content) {
      return true;
    }
    std::map<TextKey, ReplyText> Texts;
    std::string Joined;
    size_t Bytes = 0, Parts = 0;
    bool HasText = false;
    uint32_t Index = 0;
    for (simdjson::dom::element Part : *Content) {
      const auto Type = getString(Part, "type");
      const TextKey Place{Index++, Type == std::string_view("refusal")};
      if (!Place.second && Type != std::string_view("output_text")) {
        continue;
      }
      if (++Parts > MaxReplyParts) {
        return false;
      }
      ReplyText Text;
      Text.Text =
          getString(Part, Place.second ? "refusal" : "text").value_or("");
      if (const auto Notes = getArray(Part, "annotations")) {
        for (simdjson::dom::element Note : *Notes) {
          if (isUrlCitation(Note)) {
            if (++Parts > MaxReplyParts) {
              return false;
            }
            Text.Citations.push_back(readUrlCitation(Note, Key));
            Bytes += citationBytes(Text.Citations.back());
          }
        }
      }
      if (!Place.second) {
        Joined += Text.Text;
      }
      Bytes += Text.Text.size();
      HasText = HasText || !Text.Text.empty();
      Texts.emplace(Place, std::move(Text));
    }
    // A final form without text does not erase the streamed text.
    if (!HasText &&
        std::any_of(Item.Texts.begin(), Item.Texts.end(),
                    [](const auto &E) { return !E.second.Text.empty(); })) {
      return true;
    }
    if (!charge(Item, Bytes, Parts)) {
      return false;
    }
    Item.Texts = std::move(Texts);
    if (!Item.Sent && !Joined.empty()) {
      Item.Sent = true;
      Out.push_back(Chunk{TextContent{std::move(Joined)}, {}, {}, {}});
    }
    return true;
  }

  bool closeReasoning(ReplyItem &Item, simdjson::dom::element Elem,
                      std::vector<Chunk> &Out) {
    std::string Joined;
    if (const auto Summary = getArray(Elem, "summary")) {
      std::map<TextKey, ReplyText> Texts;
      uint32_t Index = 0;
      for (simdjson::dom::element Part : *Summary) {
        const auto Text = getString(Part, "text");
        if (!Text) {
          continue;
        }
        if (Index == MaxReplyParts) {
          return false;
        }
        Joined += *Text;
        Texts[TextKey{Index++, false}].Text = *Text;
      }
      // A summary without text does not erase the streamed one.
      if (!Joined.empty()) {
        Item.Texts = std::move(Texts);
      }
    }
    if (Item.Finished &&
        !getString(Elem, "encrypted_content").value_or("").empty()) {
      const std::string Json = minify(Elem);
      if (!Key || Key->empty() || Json.find(*Key) == std::string::npos) {
        Item.Frame = makeResponsesFrame(*Handle, Json);
      }
    }
    size_t Bytes = Item.Frame.size();
    for (const auto &Entry : Item.Texts) {
      Bytes += Entry.second.Text.size();
    }
    if (!charge(Item, Bytes, std::max<size_t>(Item.Texts.size(), 1))) {
      return false;
    }
    if (!Item.Sent && !Joined.empty()) {
      Item.Sent = true;
      Out.push_back(Chunk{ReasoningText{std::move(Joined)}, {}, {}, {}});
    }
    return true;
  }

  // Delta holds the id and the name if the call is new.
  bool closeCall(ReplyItem &Item, simdjson::dom::element Elem,
                 ToolCallDelta Delta, std::vector<Chunk> &Out) {
    if (Item.Call->Name.empty()) {
      Item.Call->Name = safeText(getString(Elem, "name").value_or(""), Key);
      if (!Item.Call->Name.empty()) {
        Delta.Name = Item.Call->Name;
      }
    }
    if (const auto Final = finalArguments(Item.Kind, Elem)) {
      if (!charge(Item, Final->size(), Item.Parts)) {
        return false;
      }
      Item.Call->Arguments = std::string(*Final);
      if (!Item.Sent) {
        Delta.ArgumentsDelta = std::string(*Final);
      }
    }
    if (Delta.Id || Delta.Name || !Delta.ArgumentsDelta.empty()) {
      Item.Sent = true;
      Delta.Index = Item.CallIndex;
      Out.push_back(Chunk{std::move(Delta), {}, {}, {}});
    }
    return true;
  }

  void usage(simdjson::dom::element U) {
    Tokens.PromptTokens = getU32(U, "input_tokens");
    Tokens.CompletionTokens = getU32(U, "output_tokens");
    if (auto Details = getObject(U, "input_tokens_details")) {
      Tokens.CachedPromptTokens = getU32(*Details, "cached_tokens");
      Tokens.CacheWriteTokens = getU32(*Details, "cache_write_tokens");
    }
    if (auto Details = getObject(U, "output_tokens_details")) {
      Tokens.ReasoningTokens = getU32(*Details, "reasoning_tokens");
    }
  }

  FinishReason
  incompleteReason(const std::optional<simdjson::dom::object> &Response) const {
    std::string_view Reason;
    if (Response) {
      if (auto Details = getObject(*Response, "incomplete_details")) {
        Reason = getString(*Details, "reason").value_or("");
      }
    }
    if (Reason == "max_output_tokens") {
      return FinishReason{FinishReason::Kind::MaxTokens, ""};
    }
    if (Reason == "content_filter") {
      return FinishReason{FinishReason::Kind::ContentFilter, ""};
    }
    return FinishReason{FinishReason::Kind::Other,
                        Reason.empty() ? "incomplete" : safeText(Reason, Key)};
  }

  void messageParts(ReplyItem &Item, Completion &C) const {
    std::optional<std::string> Frame;
    if (!Item.Phase.empty()) {
      JsonWriter W;
      W.beginObject().key("type").string("message");
      W.key("phase").string(Item.Phase).endObject();
      Frame = makeResponsesFrame(*Handle, W.take());
    }
    for (auto &[Place, Text] : Item.Texts) {
      if (Text.Text.empty() && Text.Citations.empty()) {
        continue;
      }
      if (Place.second) {
        C.Message.Content.push_back(
            AssistantPart{Refusal{std::move(Text.Text)}, std::nullopt, {}});
        continue;
      }
      auto Citations = resolveCitations(Text.Text, Text.Citations);
      C.Message.Content.push_back(AssistantPart{
          TextContent{std::move(Text.Text)}, Frame, std::move(Citations)});
    }
  }

  static void reasoningPart(ReplyItem &Item, Completion &C) {
    Reasoning Thought;
    for (auto &Entry : Item.Texts) {
      if (!Entry.second.Text.empty()) {
        Thought.Summary.push_back(std::move(Entry.second.Text));
      }
    }
    if (Thought.Summary.empty() && Item.Frame.empty()) {
      return;
    }
    AssistantPart Part{std::move(Thought), std::nullopt, {}};
    if (!Item.Frame.empty()) {
      Part.Opaque = std::move(Item.Frame);
    }
    C.Message.Content.push_back(std::move(Part));
  }

  // False if the call was dropped.
  static bool callPart(ReplyItem &Item, Completion &C) {
    PendingToolCall &Call = *Item.Call;
    const bool IsText = Item.Kind == ItemKind::Custom;
    // No arguments and not finished is a cut-off, not a call without any.
    if (!Item.Finished && (IsText || Call.Arguments.empty())) {
      C.Adaptations.push_back(partAdaptation(Adaptation::Kind::PartDropped,
                                             PartKind::ToolUse, std::nullopt,
                                             false, Call.Name));
      return false;
    }
    if (IsText) {
      C.Message.Content.push_back(AssistantPart{
          ToolCall{std::move(Call.Id), std::move(Call.Name),
                   ToolArguments{true, std::move(Call.Arguments)}},
          std::nullopt,
          {}});
      return true;
    }
    auto Kept = finishToolCalls({std::move(Call)}, C.Finish, {}, C.Adaptations);
    for (auto &Done : Kept) {
      C.Message.Content.push_back(
          AssistantPart{std::move(Done), std::nullopt, {}});
    }
    return !Kept.empty();
  }

  std::shared_ptr<const ModelHandle> Handle;
  const std::optional<std::string> &Key;
  std::vector<Adaptation> Adaptations;
  bool Done = false;
  bool HasModel = false;
  std::string Model;
  // In the order of the reply, by output_index.
  std::list<ReplyItem> Items;
  ReplyItem *Newest = nullptr;
  uint32_t CallCount = 0;
  FinishReason Finish;
  Usage Tokens;
  ReplyLimits Limits;
};

constexpr std::array<std::string_view, 9> OptionFields{"max_output_tokens",
                                                       "temperature",
                                                       "top_p",
                                                       "text",
                                                       "tools",
                                                       "tool_choice",
                                                       "parallel_tool_calls",
                                                       "reasoning",
                                                       "prompt_cache_key"};

class ResponsesCodec final : public ProviderCodec {
public:
  explicit ResponsesCodec(std::shared_ptr<const ModelHandle> Model)
      : Model(std::move(Model)) {}

  cxx20::expected<PreparedRequest, RequestError>
  prepare(const ChatRequest &Request) const override {
    PreparedRequest P;
    auto MaxTokens = checkRequest(Request, *Model, P.Adaptations);
    if (!MaxTokens) {
      return RequestUnex(MaxTokens.error());
    }
    RequestBuilder Builder(*Model, Request, P.Adaptations);
    auto Body = Builder.build(*MaxTokens);
    if (!Body) {
      return RequestUnex(std::move(Body.error()));
    }
    P.Http.Body = std::move(*Body);
    fillOpenAIHttp(P, Model->ResponsesEndpoint, *Model, Request);
    if (auto Res = checkPrepared(Request, P); !Res) {
      return RequestUnex(Res.error());
    }
    return P;
  }

  std::unique_ptr<StreamDecoder>
  decoder(const PreparedRequest &Prepared) const override {
    return std::make_unique<ResponsesDecoder>(Model, Prepared);
  }

  RequestError classify(const ResponseHead &Head,
                        std::string_view Body) const override {
    return classifyOpenAI(Head, Body, Model->Key, OptionFields);
  }

private:
  std::shared_ptr<const ModelHandle> Model;
};

} // namespace

std::unique_ptr<ProviderCodec>
makeResponsesCodec(std::shared_ptr<const ModelHandle> Model) {
  return std::make_unique<ResponsesCodec>(std::move(Model));
}

std::string makeResponsesFrame(const ModelHandle &Model,
                               std::string_view BlockJson) {
  JsonWriter W;
  W.beginObject()
      .key("v")
      .number(int64_t{1})
      .key("provider")
      .string(ProviderName)
      .key("api")
      .string(ApiName)
      .key("endpoint")
      .string(endpointName(Model.ResponsesEndpoint))
      .key("model")
      .string(Model.Binding.Model)
      .key("block")
      .raw(BlockJson)
      .endObject();
  return W.take();
}

std::optional<std::string> openResponsesFrame(const ModelHandle &Model,
                                              std::string_view Frame) {
  auto Doc = JsonDoc::parse(Frame);
  if (!Doc || !Doc->root().is_object()) {
    return std::nullopt;
  }
  const auto Root = Doc->root();
  if (getU64(Root, "v") != uint64_t{1} ||
      getString(Root, "provider") != ProviderName ||
      getString(Root, "api") != ApiName ||
      getString(Root, "endpoint") != endpointName(Model.ResponsesEndpoint) ||
      getString(Root, "model") != Model.Binding.Model) {
    return std::nullopt;
  }
  auto Block = getObject(Root, "block");
  if (!Block || !hasUniqueKeys(*Block) ||
      !getString(simdjson::dom::element(*Block), "type")) {
    return std::nullopt;
  }
  return minify(simdjson::dom::element(*Block));
}

Fallback responsesFallback(bool CustomServer, uint16_t Status,
                           std::string_view Body) {
  static constexpr std::array<std::string_view, 4> AgentFields{
      "input", "instructions", "reasoning", "tools"};
  static constexpr std::array<std::string_view, 2> HostFields{"store",
                                                              "include"};
  const OpenAIError Error = parseOpenAIError(Body);
  if (Error.Code == "context_length_exceeded") {
    return Fallback::No;
  }
  switch (Status) {
  case 404:
  case 405:
  case 501:
    return Error.Code == "model_not_found" ? Fallback::No : Fallback::Remember;
  case 400:
  case 422:
    // Some servers do not name the refused field.
    if (CustomServer &&
        (Error.Param.empty() || isOptionField(Error.Param, AgentFields))) {
      return Fallback::Once;
    }
    if (CustomServer && isOptionField(Error.Param, HostFields)) {
      return Fallback::RememberIfWorks;
    }
    return Fallback::No;
  default:
    return Fallback::No;
  }
}

} // namespace Agent
} // namespace WasmEdge
