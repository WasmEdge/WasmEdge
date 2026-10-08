// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

__attribute__((noinline)) int offset(int X) { return X + 1; }

__attribute__((noinline)) int scale(int X) {
  const int Fixed = 42;
  const short Negative = -2;
  return offset(X * Fixed) + Negative;
}

__attribute__((export_name("run"))) int run(int X) { return scale(X); }

__attribute__((noinline)) void observe(int X) { __asm__ volatile("" ::"r"(X)); }

__attribute__((export_name("steps"))) void steps(void) {
  int Step = 1;
  observe(Step); // STEP_ONE
  Step = 2;
  observe(Step); // STEP_TWO
  Step = 3;
  observe(Step); // STEP_THREE
}
