// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "core/run.h"
#include "experimental/expected.hpp"

#include <cstddef>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace WasmEdge {
namespace Agent {

struct PrintOptions {
  bool Terminal = false;
  bool Json = false;
  bool ShowReasoning = false;
};

class EventPrinter {
public:
  EventPrinter(PrintOptions Options, std::FILE *Out, std::FILE *Err)
      : Options(Options), Out(Out), Err(Err), Shared(sameFile(Out, Err)) {}

  void event(const RunEvent &Event);
  void outcome(const RunOutcome &Outcome);
  void error(const RunError &Error);
  void startError(const StartError &Error);
  /// Ends a run that has no outcome: ends the open lines and forgets the
  /// state of the run.
  void endRun();
  /// Ends a run whose agent dropped the outcome; in JSON mode, prints an
  /// error line that says so.
  void droppedOutcome();

private:
  static bool sameFile(std::FILE *A, std::FILE *B) noexcept;
  void jsonLine(std::string_view Line);
  void streamText(std::FILE *Stream, std::string_view Text, bool &MidLine);
  void statusLine(std::string_view Line);
  void flushHeld();
  void endLines();
  void step(const Step &Step);
  void finishRun();

  PrintOptions Options;
  std::FILE *Out;
  std::FILE *Err;
  /// Out and Err write to one file, so a status line waits for the text line.
  bool Shared;
  bool OutMidLine = false;
  bool ErrMidLine = false;
  bool SawText = false;
  size_t HiddenReasoning = 0;
  /// The status lines that wait for the text line on a pipe to end.
  std::vector<std::string> Held;
};

/// One JSON object per event: {"type":"<case>","data":<value>}.
std::string eventJson(const RunEvent &Event);

std::string outcomeJson(const cxx20::expected<RunOutcome, RunError> &Outcome);

/// The name of the case in the contract.
std::string_view finishName(Finish::Kind Case) noexcept;

/// The name of the error and its details, in one line without control
/// characters.
std::string runErrorText(const RunError &Error);

} // namespace Agent
} // namespace WasmEdge
