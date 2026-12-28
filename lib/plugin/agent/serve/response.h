// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "core/run.h"
#include "serve/runrequest.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace Agent {

class JsonWriter;

struct ResponseMeta {
  /// resp_ and 32 hex digits.
  std::string Id;
  /// Seconds since 1970.
  int64_t CreatedAt = 0;
  std::string Model;
  std::vector<std::pair<std::string, std::string>> Metadata;
  std::optional<SchemaFormat> Format;
};

std::string newResponseId();

/// Builds the response object, and gives each stream event to Emit as one SSE
/// frame. Emit can be empty.
class ResponseBuilder {
public:
  using Emit = std::function<void(std::string Frame)>;

  ResponseBuilder(ResponseMeta Meta, Emit Out);

  /// Before all other calls.
  void accepted();
  void event(const RunEvent &Event);

  // One of these ends the response; later calls do nothing.
  void outcome(const RunOutcome &Outcome);
  void failed(std::string_view Code, std::string_view Message);
  void error(const RunError &Error);
  void cancelled();

  bool ended() const noexcept { return Ended; }
  std::string object() const;

private:
  /// The offsets count characters.
  struct UrlCitation {
    std::string Url, Title;
    size_t Start = 0, End = 0;
  };
  struct Content {
    std::string Text, Refusal;
    std::vector<UrlCitation> Citations;
    /// The characters that addText added.
    size_t Chars = 0;

    bool empty() const noexcept { return Text.empty() && Refusal.empty(); }
    void addText(std::string_view Part, const std::vector<Citation> &Sources);
  };
  struct Message {
    std::string Id;
    std::string_view Status;
    /// Empty when it is not known.
    std::string_view Phase;
    /// Whether the text is a part of the message, also when it is empty.
    bool HasText = false;
    Content Body;
  };

  static Content contentOf(const AssistantMessage &Step);
  static Content contentOf(const std::vector<ReplyPart> &Reply);
  static void writeText(JsonWriter &W, const Content &Body);
  static void writeRefusal(JsonWriter &W, std::string_view Text);
  static void writeMessage(JsonWriter &W, const Message &Item);
  void writeObject(JsonWriter &W) const;

  template <typename T> void send(std::string_view Type, const T &Fields);
  /// Sends an event about one part of the last message.
  template <typename T>
  void sendPart(std::string_view Type, size_t Index, const T &Fields);
  void sendDelta(std::string_view Text);
  void sendResponse(std::string_view Type);
  void openMessage();
  void openText();
  /// Ends the open message, or sends a whole one. Body replaces the deltas.
  void finishMessage(Content Body, std::string_view Status,
                     std::string_view Phase);
  void step(const AssistantMessage &Step);
  void end(std::string_view NewStatus, std::string_view Code,
           std::string_view Message);

  ResponseMeta Meta;
  Emit Out;
  uint64_t Sequence = 0;
  std::vector<Message> Output;
  /// The last message still takes deltas.
  bool Open = false;
  bool Ended = false;
  std::string_view Status;
  std::string_view IncompleteReason;
  std::string ErrorCode, ErrorMessage;
  Usage Tokens;
};

} // namespace Agent
} // namespace WasmEdge
