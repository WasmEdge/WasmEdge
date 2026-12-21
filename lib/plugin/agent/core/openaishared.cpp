// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "core/openaishared.h"
#include "core/json.h"
#include "core/jsonread.h"

#include <algorithm>
#include <array>
#include <fmt/format.h>
#include <openssl/sha.h>
#include <utility>

namespace WasmEdge {
namespace Agent {

namespace {

bool endsWith(std::string_view Text, std::string_view Suffix) noexcept {
  return Text.size() >= Suffix.size() &&
         Text.substr(Text.size() - Suffix.size()) == Suffix;
}

bool isQuotaCode(std::string_view Code) noexcept {
  return Code == "insufficient_quota" || Code == "credit_balance_exhausted" ||
         endsWith(Code, "_spend_limit_exceeded") ||
         endsWith(Code, "_usage_limit_exceeded");
}

} // namespace

std::string dataUrl(const Attachment &A) {
  return "data:" + A.MediaType + ";base64," + base64(A.Bytes);
}

std::string cacheKeyHash(std::string_view Scope, std::string_view Key) {
  std::string Input;
  Input.reserve(Scope.size() + 1 + Key.size());
  Input += Scope;
  Input += '\n';
  Input += Key;
  std::array<unsigned char, SHA256_DIGEST_LENGTH> Digest{};
  SHA256(reinterpret_cast<const unsigned char *>(Input.data()), Input.size(),
         Digest.data());
  std::string Out;
  for (size_t I = 0; I < 16; ++I) {
    Out += fmt::format("{:02x}", Digest[I]);
  }
  return Out;
}

std::string toolArguments(const ToolArguments &Args) {
  if (Args.IsText) {
    JsonWriter W;
    W.beginObject().key("input").string(Args.Value).endObject();
    return W.take();
  }
  if (auto Doc = JsonDoc::parse(Args.Value)) {
    return minify(Doc->root());
  }
  return Args.Value;
}

std::string toolResultText(const ToolResult &Result) {
  std::string Content = Result.IsError ? "Error: " : "";
  bool First = true;
  for (const auto &Part : Result.Output) {
    if (const auto *T = std::get_if<TextContent>(&Part)) {
      if (!First) {
        Content += '\n';
      }
      Content += T->Text;
      First = false;
    }
  }
  return Content;
}

void fillOpenAIHttp(PreparedRequest &P, const Url &Target,
                    const ModelHandle &Model, const ChatRequest &Request) {
  P.Http.Method = "POST";
  P.Http.Target = Target;
  P.Http.Headers.emplace_back("Content-Type", "application/json");
  P.Http.Headers.emplace_back("Accept", "text/event-stream");
  if (Model.Key) {
    P.Http.Headers.emplace_back("Authorization", "Bearer " + *Model.Key);
  }
  if (const auto &Trace = Request.Options.Meta.TraceParent;
      Trace && isTraceParent(*Trace)) {
    P.Http.Headers.emplace_back("traceparent", *Trace);
  }
}

OpenAIError parseOpenAIError(std::string_view Body) {
  OpenAIError Out;
  auto Doc = JsonDoc::parse(Body);
  if (!Doc) {
    return Out;
  }
  if (auto Error = getObject(Doc->root(), "error")) {
    const simdjson::dom::element E = *Error;
    Out.Code = getString(E, "code").value_or("");
    if (Out.Code.empty()) {
      Out.Code = getString(E, "type").value_or("");
    }
    Out.Param = getString(E, "param").value_or("");
    if (auto Message = getString(E, "message")) {
      Out.Message = std::string(*Message);
    }
  }
  return Out;
}

bool isOptionField(std::string_view Param,
                   Span<const std::string_view> Fields) noexcept {
  const size_t End = Param.find_first_of(".[");
  if (End != std::string_view::npos) {
    Param = Param.substr(0, End);
  }
  return std::find(Fields.begin(), Fields.end(), Param) != Fields.end();
}

RequestError classifyOpenAI(const ResponseHead &Head, std::string_view Body,
                            const std::optional<std::string> &Key,
                            Span<const std::string_view> OptionFields) {
  const uint16_t Status = Head.Status;
  const std::string Http = fmt::format("HTTP {}", Status);
  const OpenAIError Error = parseOpenAIError(Body);
  const std::string &Code = Error.Code;
  const std::string &Param = Error.Param;
  const std::optional<std::string> &Message = Error.Message;
  auto text = [&]() { return safeText(Message ? *Message : Http, Key); };
  auto make = [&](RequestError::Kind Case) {
    return requestError(Case, text());
  };
  if (Code == "invalid_api_key" || Status == 401 || Status == 403) {
    return requestError(
        RequestError::Kind::NotAuthenticated,
        fmt::format("the provider rejected the credentials (HTTP {})", Status));
  }
  if (isQuotaCode(Code)) {
    auto Err = make(RequestError::Kind::QuotaExhausted);
    Err.Account.Detail = Err.Text;
    return Err;
  }
  if (Code == "rate_limit_exceeded" || Code == "slow_down") {
    auto Err = make(RequestError::Kind::RateLimited);
    Err.Rate.RetryAfterSeconds = retryAfterSeconds(Head);
    Err.Rate.Detail = Err.Text;
    return Err;
  }
  if (Code == "context_length_exceeded") {
    auto Err = make(RequestError::Kind::ContextLengthExceeded);
    Err.Overflow.Detail = Err.Text;
    return Err;
  }
  if (Status == 400 && !Param.empty() && isOptionField(Param, OptionFields)) {
    return make(RequestError::Kind::InvalidOptions);
  }
  if (auto Err = statusError(Head, text())) {
    return std::move(*Err);
  }
  if (Code == "server_error" || Code == "overloaded" ||
      Code == "server_is_overloaded") {
    return make(RequestError::Kind::TemporarilyUnavailable);
  }
  return requestError(RequestError::Kind::Other,
                      safeText(Message ? Http + ": " + *Message : Http, Key));
}

GenerationError openAIEventError(simdjson::dom::element Error,
                                 const std::optional<std::string> &Key) {
  std::string_view Code = getString(Error, "code").value_or("");
  if (Code.empty()) {
    Code = getString(Error, "type").value_or("");
  }
  auto Kind = GenerationError::Kind::Other;
  if (Code == "rate_limit_exceeded" || Code == "slow_down") {
    Kind = GenerationError::Kind::RateLimited;
  } else if (Code == "context_length_exceeded") {
    Kind = GenerationError::Kind::ContextLengthExceeded;
  } else if (Code == "server_error" || Code == "overloaded" ||
             Code == "overloaded_error" || Code == "api_error" ||
             Code == "service_unavailable" || Code == "server_is_overloaded") {
    Kind = GenerationError::Kind::TemporarilyUnavailable;
  }
  auto Message = getString(Error, "message");
  auto Err = generationError(
      Kind, safeText(Message.value_or("the provider reported an error"), Key));
  if (Kind == GenerationError::Kind::RateLimited) {
    Err.Rate.Detail = Err.Text;
  }
  return Err;
}

RawCitation readUrlCitation(simdjson::dom::element Body,
                            const std::optional<std::string> &Key) {
  RawCitation Cite;
  auto Start = getU32(Body, "start_index");
  auto End = getU32(Body, "end_index");
  if (Start && End) {
    Cite.Start = *Start;
    Cite.End = *End;
  } else {
    Cite.Start = 1;
    Cite.End = 0;
  }
  if (auto Url = getString(Body, "url")) {
    Cite.Url = safeText(*Url, Key);
  }
  if (auto Title = getString(Body, "title")) {
    Cite.Title = safeText(*Title, Key);
  }
  return Cite;
}

std::vector<Citation> resolveCitations(std::string_view Text,
                                       const std::vector<RawCitation> &Raw) {
  std::vector<uint32_t> Offsets;
  for (size_t I = 0; I < Text.size(); ++I) {
    if ((static_cast<unsigned char>(Text[I]) & 0xC0) != 0x80) {
      Offsets.push_back(static_cast<uint32_t>(I));
    }
  }
  Offsets.push_back(static_cast<uint32_t>(Text.size()));
  std::vector<Citation> Out;
  for (const auto &Entry : Raw) {
    Citation C;
    C.Url = Entry.Url;
    C.Title = Entry.Title;
    if (Entry.Start <= Entry.End && Entry.End < Offsets.size()) {
      C.Span = std::make_pair(Offsets[Entry.Start], Offsets[Entry.End]);
    }
    Out.push_back(std::move(C));
  }
  return Out;
}

} // namespace Agent
} // namespace WasmEdge
