// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "common/span.h"
#include "core/http.h"
#include "core/inference.h"
#include "core/models.h"
#include "experimental/expected.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace WasmEdge {
namespace Agent {

inline constexpr size_t MaxRequestBodyBytes = 32 * 1024 * 1024;
inline constexpr size_t MaxReplyBytes = 64 * 1024 * 1024;
inline constexpr size_t MaxReplyParts = 4096;
inline constexpr size_t MaxReplyToolCalls = 128;

struct PreparedRequest {
  HttpRequest Http;
  std::vector<Adaptation> Adaptations;
  // Tool names offered through the freeform adaptation.
  std::set<std::string> FreeformTools;
};

class StreamDecoder {
public:
  virtual ~StreamDecoder() noexcept = default;
  // One SSE event. Appends the chunks it yields. A provider error event gives
  // a GenerationError.
  virtual cxx20::expected<void, GenerationError>
  onEvent(const SseEvent &Event, std::vector<Chunk> &Out) = 0;
  // True once the terminal event arrived: `[DONE]` or `message_stop`.
  virtual bool done() const noexcept = 0;
  // The body ended. Clean is false after a cut-off. Builds the completion.
  virtual cxx20::expected<Completion, GenerationError> finish(bool Clean) = 0;
};

class ProviderCodec {
public:
  virtual ~ProviderCodec() noexcept = default;
  virtual cxx20::expected<PreparedRequest, RequestError>
  prepare(const ChatRequest &Request) const = 0;
  virtual std::unique_ptr<StreamDecoder>
  decoder(const PreparedRequest &Prepared) const = 0;
  // A non-2xx response with its body, at most 1 MiB.
  virtual RequestError classify(const ResponseHead &Head,
                                std::string_view Body) const = 0;
};

std::unique_ptr<ProviderCodec>
makeCodec(std::shared_ptr<const ModelHandle> Model);

// Helpers shared by both codecs.
std::string base64(Span<const uint8_t> Bytes);
// Integer seconds only, capped at 60.
std::optional<uint32_t> retryAfterSeconds(const ResponseHead &Head);
std::string makeOpaque(std::string_view Provider, std::string_view Model,
                       std::string_view BlockJson);
// The minified block, or std::nullopt for a frame of another provider or a
// forged frame.
std::optional<std::string> openOpaque(std::string_view Provider,
                                      std::string_view Opaque);
// "call_<Index>_<16 random hex digits>"
std::string newCallId(uint32_t Index);
std::string safeText(std::string_view Text,
                     const std::optional<std::string> &Key, size_t Max = 1000);
bool isTraceParent(std::string_view Value) noexcept;
// The provider name of the effort, or std::nullopt.
std::optional<std::string> mapEffort(std::string_view Wit,
                                     const std::vector<std::string> &Efforts,
                                     std::vector<Adaptation> &Out);

// The checks that run before any mapping. Gives the max-tokens value to send
// after the clamp.
cxx20::expected<std::optional<uint32_t>, RequestError>
checkRequest(const ChatRequest &Request, const ModelHandle &Model,
             std::vector<Adaptation> &Out);
// The refuse policy and the body size limit, after the mapping.
cxx20::expected<void, RequestError>
checkPrepared(const ChatRequest &Request, const PreparedRequest &Prepared);
// image/png, image/jpeg, image/gif or image/webp.
bool isImage(std::string_view MediaType) noexcept;
// An http or https URL that the request allows.
bool urlAllowed(const ChatRequest &Request, std::string_view Url);
// The shortest text of a float, for JsonWriter::raw.
std::string floatJson(float Value);
// The JSON schema offered for a grammar or text tool.
std::string freeformSchema(const ToolDef &Tool);
// The minified schema object, or "{}" with an invalid-options failure kept in
// Failure when it holds none yet.
std::string checkedSchema(std::string_view Json, std::string Error,
                          std::optional<RequestError> &Failure);
// The freeform schema of Tool, reported once as an ignored freeform tool.
std::string freeformTool(const ToolDef &Tool, std::set<std::string> &Freeform,
                         std::vector<Adaptation> &Out);
// The error of a 429, 402, 413 or 5xx status, with Message as its text.
std::optional<RequestError> statusError(const ResponseHead &Head,
                                        std::string_view Message);
// The body ended before the reply finished.
GenerationError replyCutOff();
RequestError requestError(RequestError::Kind Case, std::string Text);
GenerationError generationError(GenerationError::Kind Case, std::string Text);
Adaptation optionAdaptation(Adaptation::Kind Case, RequestOption Option,
                            std::string Detail = {});
Adaptation partAdaptation(Adaptation::Kind Case, PartKind Part,
                          std::optional<PartRef> Location,
                          bool Unavoidable = false, std::string Detail = {});

// A tool call collected from a reply.
struct PendingToolCall {
  std::string Id;
  std::string Name;
  std::string Arguments;
};
// A new tool call with the given id, or a new one when it is empty.
PendingToolCall openToolCall(std::optional<std::string_view> Id,
                             std::string_view Name, uint32_t Ordinal,
                             const std::optional<std::string> &Key);
// Applies the cut-off and JSON rules, unwraps freeform arguments, and adds a
// part-dropped(tool-use) for each dropped call.
std::vector<ToolCall> finishToolCalls(std::vector<PendingToolCall> Calls,
                                      const FinishReason &Finish,
                                      const std::set<std::string> &Freeform,
                                      std::vector<Adaptation> &Out);

// Counts the reply against the host limits.
class ReplyLimits {
public:
  bool addBytes(size_t Bytes) noexcept;
  bool addPart() noexcept;
  bool addToolCall() noexcept;
  // A citation counts as a part, with the bytes of its texts.
  bool addCitation(size_t Bytes) noexcept;

private:
  size_t Bytes = 0;
  size_t Parts = 0;
  size_t ToolCalls = 0;
};
GenerationError replyTooLarge();

} // namespace Agent
} // namespace WasmEdge
