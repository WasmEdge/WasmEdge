// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "core/http.h"
#include "core/models.h"
#include "core/provider.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <simdjson.h>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace WasmEdge {
namespace Agent {
namespace CodecTest {

inline constexpr std::string_view TestKey = "sk-test-123";

inline std::shared_ptr<const ModelHandle>
openModel(std::string Model = "gpt-4o",
          std::optional<std::string> Url = std::nullopt, bool WithKey = true,
          OpenAIApi Api = OpenAIApi::Auto) {
  ModelInfo Info;
  Info.Api = Api;
  Credentials Keys;
  if (WithKey) {
    Keys.OpenAI = std::string(TestKey);
  }
  ModelRegistry Reg(
      {ModelBinding{"m", Provider::OpenAI, std::move(Model), std::move(Url)}},
      {{"m", Info}}, Keys);
  auto Res = Reg.open("m");
  EXPECT_TRUE(Res);
  return Res ? *Res : nullptr;
}

inline ChatRequest chat(std::vector<Message> Messages) {
  ChatRequest Request;
  Request.Messages = std::move(Messages);
  return Request;
}

inline ChatRequest hello() {
  return chat({SystemMessage{"Be brief."},
               UserMessage{{TextContent{"Hi"}}, std::nullopt}});
}

inline const PreparedRequest *prepare(const ProviderCodec &Codec,
                                      const ChatRequest &Request,
                                      std::optional<PreparedRequest> &Keep) {
  auto Res = Codec.prepare(Request);
  EXPECT_TRUE(Res) << (Res ? "" : Res.error().Text);
  if (!Res) {
    return nullptr;
  }
  Keep = std::move(*Res);
  return &*Keep;
}

inline std::optional<std::string> header(const HttpRequest &Http,
                                         std::string_view Name) {
  for (const auto &[Key, Value] : Http.Headers) {
    if (Key == Name) {
      return Value;
    }
  }
  return std::nullopt;
}

inline bool hasOption(const std::vector<Adaptation> &List,
                      Adaptation::Kind Case, RequestOption Option) {
  return std::any_of(List.begin(), List.end(), [&](const Adaptation &A) {
    return A.Case == Case && A.Option == Option;
  });
}

inline const Adaptation *findPart(const std::vector<Adaptation> &List,
                                  Adaptation::Kind Case, PartKind Part) {
  for (const auto &A : List) {
    if (A.Case == Case && A.Part == Part) {
      return &A;
    }
  }
  return nullptr;
}

inline simdjson::dom::element field(simdjson::dom::element E,
                                    std::string_view Key) {
  simdjson::dom::element Out;
  EXPECT_FALSE(E[Key].get(Out)) << Key;
  return Out;
}

inline bool hasField(simdjson::dom::element E, std::string_view Key) {
  simdjson::dom::element Out;
  return !E[Key].get(Out);
}

inline simdjson::dom::element at(simdjson::dom::element E, size_t Index) {
  simdjson::dom::element Out;
  EXPECT_FALSE(E.at(Index).get(Out)) << Index;
  return Out;
}

inline std::string_view str(simdjson::dom::element E) {
  std::string_view Out;
  EXPECT_FALSE(E.get(Out));
  return Out;
}

inline size_t count(simdjson::dom::element E) {
  simdjson::dom::array Arr;
  EXPECT_FALSE(E.get(Arr));
  return Arr.size();
}

inline ResponseHead head(uint16_t Status, HeaderList Headers = {}) {
  ResponseHead Head;
  Head.Status = Status;
  Head.Headers = std::move(Headers);
  return Head;
}

struct Replay {
  std::vector<Chunk> Chunks;
  bool Done = false;
  std::optional<GenerationError> EventError;
  std::optional<cxx20::expected<Completion, GenerationError>> Outcome;
};

// Feed a recorded SSE stream to a decoder and finish it.
inline Replay replay(const ProviderCodec &Codec,
                     const PreparedRequest &Prepared, std::string_view Sse,
                     bool Clean = true) {
  Replay Out;
  auto Decoder = Codec.decoder(Prepared);
  SseParser Parser;
  std::vector<SseEvent> Events;
  EXPECT_TRUE(Parser.feed(Sse, Events));
  for (const auto &Event : Events) {
    auto Res = Decoder->onEvent(Event, Out.Chunks);
    if (!Res) {
      Out.EventError = Res.error();
      return Out;
    }
  }
  Out.Done = Decoder->done();
  Out.Outcome = Decoder->finish(Clean);
  return Out;
}

inline std::string frame(std::string_view Json) {
  return "data: " + std::string(Json) + "\n\n";
}

inline const ToolCall *toolCall(const Completion &C, size_t Nth) {
  size_t Seen = 0;
  for (const auto &Part : C.Message.Content) {
    if (const auto *Call = std::get_if<ToolCall>(&Part.Content)) {
      if (Seen++ == Nth) {
        return Call;
      }
    }
  }
  return nullptr;
}

inline size_t toolCallCount(const Completion &C) {
  return static_cast<size_t>(
      std::count_if(C.Message.Content.begin(), C.Message.Content.end(),
                    [](const AssistantPart &P) {
                      return std::holds_alternative<ToolCall>(P.Content);
                    }));
}

} // namespace CodecTest
} // namespace Agent
} // namespace WasmEdge
