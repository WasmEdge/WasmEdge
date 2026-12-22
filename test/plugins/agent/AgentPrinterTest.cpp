// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "core/inference.h"
#include "core/run.h"
#include "core/text.h"
#include "driver/printer.h"

#include <gtest/gtest.h>
#include <simdjson.h>
#include <unistd.h>

#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace {

using namespace WasmEdge::Agent;
using namespace std::literals;

struct CloseFile {
  void operator()(std::FILE *File) const { std::fclose(File); }
};
using File = std::unique_ptr<std::FILE, CloseFile>;

std::string contents(std::FILE *Stream) {
  std::string Result;
  std::rewind(Stream);
  for (int C = std::fgetc(Stream); C != EOF; C = std::fgetc(Stream)) {
    Result += static_cast<char>(C);
  }
  std::fseek(Stream, 0, SEEK_END);
  return Result;
}

// Out and Err are two files, or one file when OneFile is true; out() then
// reads both.
struct Capture {
  explicit Capture(PrintOptions Options = {}, bool OneFile = false)
      : Out(std::tmpfile()),
        Err(OneFile ? fdopen(dup(fileno(Out.get())), "w") : std::tmpfile()),
        Printer(Options, Out.get(), Err.get()) {}
  std::string out() { return contents(Out.get()); }
  std::string err() { return contents(Err.get()); }

  File Out, Err;
  EventPrinter Printer;
};

RunEvent textEvent(RunEvent::Kind Case, std::string Text) {
  RunEvent Event;
  Event.Case = Case;
  Event.Text = std::move(Text);
  return Event;
}

RunEvent delta(std::string Text) {
  return textEvent(RunEvent::Kind::TextDelta, std::move(Text));
}

RunEvent stepEvent(Step Value) {
  RunEvent Event;
  Event.Case = RunEvent::Kind::StepDone;
  Event.StepValue = std::move(Value);
  return Event;
}

RunOutcome finished(Finish::Kind Case, std::string Other = {}) {
  RunOutcome Outcome;
  Outcome.End = {Case, std::move(Other)};
  return Outcome;
}

TEST(AgentPrinterTest, Sanitize) {
  // Test sanitize.
  //   1. Control bytes of escape sequences are removed.
  //   2. Newline and tab stay.
  //   3. Invalid UTF-8 becomes U+FFFD.
  //   4. DEL and the C1 controls are removed; other characters stay.

  // 1. Escape sequences.
  EXPECT_EQ(sanitize("a\x1b[31mb\x1b]0;t\x07"
                     "c"sv),
            "a[31mb]0;tc");
  EXPECT_EQ(sanitize("a\0b\rc"sv), "abc");
  // 2. Newline and tab.
  EXPECT_EQ(sanitize("a\n\tb"sv), "a\n\tb");
  // 3. Invalid bytes, and a character split at the end.
  EXPECT_EQ(sanitize("a\xff"
                     "b"sv),
            "a\xef\xbf\xbd"
            "b");
  EXPECT_EQ(sanitize("a\xe4\xb8"sv), "a\xef\xbf\xbd");
  EXPECT_EQ(sanitize("\xe0\x80"sv), "\xef\xbf\xbd\xef\xbf\xbd");
  // 4. DEL, CSI as U+009B, and a non-ASCII character.
  EXPECT_EQ(sanitize("a\x7f\xc2\x9b\xc2\xa0\xe4\xb8\xad"sv),
            "a\xc2\xa0\xe4\xb8\xad");
}

TEST(AgentPrinterTest, Text) {
  // Test the text mode of EventPrinter.
  //   1. Text deltas go to Out, and the finish line to Err.
  //   2. Hidden reasoning deltas are counted.
  //   3. A reply without non-empty deltas goes to Out.
  //   4. A finish other than done is explained.
  //   5. Tool calls and results are one cut line each.
  //   6. Escapes are removed from Out only on a terminal.
  //   7. Plan, compacted and counts print one line each.
  //   8. Run and start errors print one line each.
  //   9. In one file, a status line waits until the text line ends.
  //   10. In two files, a status line goes to Err at once.

  // 1. Deltas and the outcome.
  {
    Capture C;
    C.Printer.event(delta("He"));
    C.Printer.event(delta("llo"));
    EXPECT_EQ(C.out(), "Hello");
    C.Printer.outcome(finished(Finish::Kind::Done));
    EXPECT_EQ(C.out(), "Hello\n");
    EXPECT_EQ(C.err(), "finish: done\n");
  }
  // 2. Reasoning without and with ShowReasoning.
  {
    Capture C;
    C.Printer.event(textEvent(RunEvent::Kind::ReasoningDelta, "hmm"));
    EXPECT_EQ(C.out(), "");
    EXPECT_EQ(C.err(), "");
    C.Printer.outcome(finished(Finish::Kind::Done));
    EXPECT_EQ(C.err(), "finish: done (1 reasoning delta not shown)\n");

    Capture Shown({false, false, true});
    Shown.Printer.event(textEvent(RunEvent::Kind::ReasoningDelta, "h\x1bmm"));
    Shown.Printer.outcome(finished(Finish::Kind::Done));
    EXPECT_EQ(Shown.err(), "hmm\nfinish: done\n");
  }
  // 3. The reply of the outcome, once per run.
  {
    Capture C;
    auto Outcome = finished(Finish::Kind::Done);
    Outcome.Reply.emplace_back(TextContent{"one "});
    Outcome.Reply.emplace_back(CitedReplyText{"two", {}});
    Outcome.Reply.emplace_back(OpaqueBlock{"k", "{}"});
    C.Printer.outcome(Outcome);
    EXPECT_EQ(C.out(), "one two\n");
    C.Printer.event(delta("x"));
    C.Printer.outcome(Outcome);
    EXPECT_EQ(C.out(), "one two\nx\n");
    C.Printer.event(delta(""));
    C.Printer.outcome(Outcome);
    EXPECT_EQ(C.out(), "one two\nx\none two\n");
  }
  // 4. Explanations.
  {
    Capture C;
    C.Printer.outcome(finished(Finish::Kind::InputRequired));
    C.Printer.outcome(finished(Finish::Kind::Other, "a\nb"));
    EXPECT_EQ(C.err(),
              "finish: input-required: the agent needs more input\n"
              "finish: other: the agent stopped for another reason: a b\n");
  }
  // 5. Tool steps.
  {
    Capture C;
    AssistantMessage Message;
    Message.Content.push_back({TextContent{"not printed"}, {}, {}});
    Message.Content.push_back(
        {ToolCall{"1", "read", {false, std::string(300, 'a')}}, {}, {}});
    C.Printer.event(delta("Let me look."));
    C.Printer.event(stepEvent({std::move(Message), {}}));
    ToolMessage Results;
    Results.Results.push_back(
        {"1", {ToolOutput{TextContent{"ok\nfinish: done"}}}, false});
    std::string Wide;
    for (int I = 0; I < 300; ++I) {
      Wide += "\xe4\xb8\xad";
    }
    Results.Results.push_back({"2", {ToolOutput{TextContent{Wide}}}, false});
    C.Printer.event(stepEvent({std::move(Results), {}}));
    C.Printer.event(stepEvent({UserMessage{}, {}}));
    C.Printer.endRun();
    std::string Cut;
    for (int I = 0; I < 197; ++I) {
      Cut += "\xe4\xb8\xad";
    }
    EXPECT_EQ(C.out(), "Let me look.\n");
    EXPECT_EQ(C.err(), "tool call read " + std::string(195, 'a') +
                           "\ntool 1: ok finish: done\ntool 2: " + Cut + "\n");
  }
  // 6. Escapes on a terminal and in a pipe.
  {
    Capture Terminal({true, false, false});
    Terminal.Printer.event(delta("a\x1b[1mb"));
    EXPECT_EQ(Terminal.out(), "a[1mb");
    Capture Pipe;
    Pipe.Printer.event(delta("a\x1b[1mb"));
    EXPECT_EQ(Pipe.out(), "a\x1b[1mb");
  }
  // 7. The other events.
  {
    Capture C;
    RunEvent Plan;
    Plan.Case = RunEvent::Kind::Plan;
    Plan.Entries = {{"a", PlanStatus::Completed},
                    {"b", PlanStatus::InProgress}};
    C.Printer.event(Plan);
    RunEvent Compacted;
    Compacted.Case = RunEvent::Kind::Compacted;
    Compacted.Compaction.Through = {1, 5};
    Compacted.Compaction.Kept = 3;
    C.Printer.event(Compacted);
    RunEvent Counts;
    Counts.Case = RunEvent::Kind::Counts;
    Counts.CountsValue.Steps = 2;
    Counts.CountsValue.ToolCalls = 1;
    Counts.CountsValue.Tokens.PromptTokens = 10;
    C.Printer.event(Counts);
    C.Printer.event(stepEvent({StepError{"no tools"}, {}}));
    C.Printer.event(textEvent(RunEvent::Kind::Other, "skipped"));
    EXPECT_EQ(C.out(), "");
    EXPECT_EQ(C.err(), "plan: 1/2 completed, in progress: b\n"
                       "compacted: entries 1-5, 3 messages kept\n"
                       "counts: 2 steps, 1 tool calls, 10 prompt tokens, "
                       "? completion tokens\n"
                       "step error: no tools\n");
  }
  // 8. Errors.
  {
    Capture C;
    RunError Refused;
    Refused.Case = RunError::Kind::ModelRefused;
    Refused.Refused.Case = RequestError::Kind::RateLimited;
    Refused.Refused.Rate.Detail = "slow\x1b down";
    C.Printer.error(Refused);
    C.Printer.startError({StartError::Kind::Busy, ""});
    C.Printer.startError({StartError::Kind::InvalidInput, "empty"});
    EXPECT_EQ(C.out(), "");
    EXPECT_EQ(C.err(), "error: model-refused: rate-limited: slow down\n"
                       "start error: busy\n"
                       "start error: invalid-input: empty\n");
  }
  // 9. Counts between deltas, in one file and on a terminal.
  {
    RunEvent Counts;
    Counts.Case = RunEvent::Kind::Counts;
    const std::string Line = "counts: 0 steps, 0 tool calls, ? prompt tokens, "
                             "? completion tokens\n";
    Capture Pipe({}, true);
    Pipe.Printer.event(delta("Ab"));
    Pipe.Printer.event(Counts);
    EXPECT_EQ(Pipe.out(), "Ab");
    Pipe.Printer.event(delta("cd\nE"));
    EXPECT_EQ(Pipe.out(), "Abcd\n" + Line + "E");
    Pipe.Printer.event(Counts);
    Pipe.Printer.event(delta("F"));
    Pipe.Printer.outcome(finished(Finish::Kind::Done));
    EXPECT_EQ(Pipe.out(), "Abcd\n" + Line + "EF\n" + Line + "finish: done\n");
    Capture Terminal({true, false, false});
    Terminal.Printer.event(delta("Ab"));
    Terminal.Printer.event(Counts);
    Terminal.Printer.event(delta("cd"));
    EXPECT_EQ(Terminal.out(), "Ab\ncd");
  }

  // 10. Counts between deltas, in two files.
  {
    RunEvent Counts;
    Counts.Case = RunEvent::Kind::Counts;
    const std::string Line = "counts: 0 steps, 0 tool calls, ? prompt tokens, "
                             "? completion tokens\n";
    Capture Files;
    Files.Printer.event(delta("Ab"));
    Files.Printer.event(Counts);
    EXPECT_EQ(Files.err(), Line);
    Files.Printer.event(delta("cd"));
    Files.Printer.outcome(finished(Finish::Kind::Done));
    EXPECT_EQ(Files.out(), "Abcd\n");
    EXPECT_EQ(Files.err(), Line + "finish: done\n");
  }
}

TEST(AgentPrinterTest, Json) {
  // Test the JSON lines.
  //   1. A text delta.
  //   2. Unreported usage is null.
  //   3. Finish cases with and without a payload.
  //   4. Invalid UTF-8 keeps the line valid.
  //   5. A run error.
  //   6. Field names are in snake case, and cases keep their names.
  //   7. The printer writes JSON lines to Out only.
  //   8. A dropped outcome prints one error line.
  //   9. compacted, unrepresentable and generation-error keep their fields.

  // 1. A text delta.
  EXPECT_EQ(eventJson(delta("a")), R"({"type":"text-delta","data":"a"})");
  // 2. Counts without usage.
  {
    RunEvent Counts;
    Counts.Case = RunEvent::Kind::Counts;
    EXPECT_EQ(eventJson(Counts),
              R"({"type":"counts","data":{"steps":0,"tool_calls":0,"usage":{)"
              R"("prompt_tokens":null,"cached_prompt_tokens":null,)"
              R"("cache_write_tokens":null,"completion_tokens":null,)"
              R"("reasoning_tokens":null}}})");
  }
  // 3. Finish.
  {
    const std::string Other = outcomeJson(finished(Finish::Kind::Other, "x"));
    EXPECT_NE(Other.find(R"("finish":{"other":"x"})"), std::string::npos);
    const std::string Done = outcomeJson(finished(Finish::Kind::Done));
    EXPECT_EQ(Done,
              R"({"type":"outcome","data":{"reply":[],"structured":null,)"
              R"("counts":{"steps":0,"tool_calls":0,"usage":{)"
              R"("prompt_tokens":null,"cached_prompt_tokens":null,)"
              R"("cache_write_tokens":null,"completion_tokens":null,)"
              R"("reasoning_tokens":null}},"finish":"done","model":null}})");
  }
  // 4. Invalid UTF-8.
  {
    const std::string Line = eventJson(delta("a\xff"));
    simdjson::dom::parser Parser;
    simdjson::dom::element Root;
    EXPECT_EQ(Parser.parse(Line).get(Root), simdjson::SUCCESS);
    EXPECT_NE(Line.find("a\xef\xbf\xbd"), std::string::npos);
  }
  // 5. A run error.
  {
    RunError Error;
    Error.Case = RunError::Kind::ModelRefused;
    Error.Refused.Case = RequestError::Kind::RateLimited;
    Error.Refused.Rate = {7, "slow"};
    EXPECT_EQ(outcomeJson(cxx20::unexpected(Error)),
              R"({"type":"error","data":{"model-refused":{"rate-limited":{)"
              R"("retry_after_seconds":7,"detail":"slow"}}}})");
  }
  // 6. A tool call step, a tool step, and a reply with a model.
  {
    AssistantMessage Message;
    Message.Content.push_back({ToolCall{"1", "read", {false, "{}"}}, {}, {}});
    Message.Content.push_back(
        {Reasoning{{"s"}}, "o", {{"u", {}, "c", std::make_pair(1u, 2u)}}});
    EXPECT_EQ(eventJson(stepEvent({std::move(Message), 4})),
              R"({"type":"step","data":{"content":{"assistant":{"content":[)"
              R"({"content":{"tool-use":{"id":"1","name":"read",)"
              R"("arguments":{"json":"{}"}}},"opaque":null,"citations":[]},)"
              R"({"content":{"reasoning":{"summary":["s"]}},"opaque":"o",)"
              R"("citations":[{"url":"u","title":null,"cited_text":"c",)"
              R"("span":[1,2]}]}]}},"seq":4}})");
    Attachment File;
    File.MediaType = "image/png";
    File.Bytes = {0, 255};
    ToolMessage Results;
    Results.Results.push_back({"1", {ToolOutput{std::move(File)}}, true});
    EXPECT_EQ(eventJson(stepEvent({std::move(Results), {}})),
              R"({"type":"step","data":{"content":{"tool":[{"call_id":"1",)"
              R"("output":[{"attachment":{"media_type":"image/png",)"
              R"("source":{"bytes":[0,255]},"display_name":null}}],)"
              R"("is_error":true}]},"seq":null}})");
    auto Outcome = finished(Finish::Kind::MaxSteps);
    Outcome.Reply.emplace_back(TextContent{"t"});
    Outcome.Structured = R"({"a":1})";
    Outcome.Model = ServedModel{"a", "m"};
    const std::string Line = outcomeJson(Outcome);
    EXPECT_NE(Line.find(R"("reply":[{"text":"t"}],)"
                        R"("structured":"{\"a\":1}")"),
              std::string::npos);
    EXPECT_NE(Line.find(R"("finish":"max-steps",)"
                        R"("model":{"alias":"a","model":"m"}}})"),
              std::string::npos);
  }
  // 7. JSON mode of the printer.
  {
    Capture C({true, true, false});
    C.Printer.event(textEvent(RunEvent::Kind::ReasoningDelta, "r\xc2\x9b"));
    C.Printer.outcome(finished(Finish::Kind::Done));
    RunError Cancelled;
    Cancelled.Case = RunError::Kind::Cancelled;
    C.Printer.error(Cancelled);
    C.Printer.startError({StartError::Kind::Unavailable, "u"});
    const std::string Out = C.out();
    EXPECT_EQ(Out.find(R"({"type":"reasoning-delta","data":"r"})"
                       "\n"
                       R"({"type":"outcome",)"),
              0U);
    EXPECT_NE(Out.find("\n"
                       R"({"type":"error","data":"cancelled"})"
                       "\n"
                       R"({"type":"start-error","data":{"unavailable":"u"}})"
                       "\n"),
              std::string::npos);
    EXPECT_EQ(C.err(), "");
  }
  // 8. A dropped outcome, in JSON and in text.
  {
    Capture C({false, true, false});
    C.Printer.droppedOutcome();
    EXPECT_EQ(C.out(),
              R"({"type":"error","data":"the agent dropped the outcome"})"
              "\n");
    EXPECT_EQ(C.err(), "");
    Capture Text;
    Text.Printer.event(delta("a"));
    Text.Printer.droppedOutcome();
    EXPECT_EQ(Text.out(), "a\n");
    EXPECT_EQ(Text.err(), "");
  }
  // 9. compacted, unrepresentable and generation-error.
  {
    RunEvent Compacted;
    Compacted.Case = RunEvent::Kind::Compacted;
    Compacted.Compaction.Through = {1, 5};
    Compacted.Compaction.Trigger = CompactionTrigger::Overflow;
    Compacted.Compaction.Kept = 3;
    Compacted.Compaction.TokensBefore = 100;
    Compacted.Compaction.Seq = 7;
    EXPECT_EQ(eventJson(Compacted),
              R"({"type":"compacted","data":{"through":{"start":1,"end":5},)"
              R"("trigger":"overflow","kept":3,"tokens_before":100,)"
              R"("tokens_after":null,"seq":7}})");

    RunError Refused;
    Refused.Case = RunError::Kind::ModelRefused;
    Refused.Refused.Case = RequestError::Kind::Unrepresentable;
    Adaptation Ignored;
    Ignored.Case = Adaptation::Kind::OptionIgnored;
    Ignored.Option = RequestOption::FreeformTools;
    Ignored.Detail = "d";
    Adaptation Dropped;
    Dropped.Case = Adaptation::Kind::PartDropped;
    Dropped.Part = PartKind::ToolUse;
    Dropped.Location = PartRef{1, 2, std::nullopt};
    Refused.Refused.Adaptations = {Ignored, Dropped};
    EXPECT_EQ(outcomeJson(cxx20::unexpected(Refused)),
              R"({"type":"error","data":{"model-refused":{"unrepresentable":[)"
              R"({"location":null,"kind":{"option-ignored":"freeform-tools"},)"
              R"("detail":"d"},{"location":{"message_index":1,)"
              R"("part_index":2,"output_index":null},)"
              R"("kind":{"part-dropped":"tool-use"},"detail":""}]}}})");

    RunError Failed;
    Failed.Case = RunError::Kind::ModelFailed;
    Failed.Failure.Case = GenerationError::Kind::ContextLengthExceeded;
    Failed.Failure.Overflow = {9000, std::nullopt, "long"};
    EXPECT_EQ(outcomeJson(cxx20::unexpected(Failed)),
              R"({"type":"error","data":{"model-failed":{)"
              R"("context-length-exceeded":{"prompt_tokens":9000,)"
              R"("context_length":null,"detail":"long"}}}})");
    Failed.Failure.Case = GenerationError::Kind::TimedOut;
    EXPECT_EQ(outcomeJson(cxx20::unexpected(Failed)),
              R"({"type":"error","data":{"model-failed":"timed-out"}})");
  }
}

} // namespace
