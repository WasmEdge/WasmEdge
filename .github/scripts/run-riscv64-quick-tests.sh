#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors
#
# RISC-V Quick Test Suite runner.
# Run from a directory that contains build/ (WasmEdge RISC-V64 build tree).
# Used by CI under QEMU and can be run on native RISC-V hardware for verification.
#
# Usage:
#   ./run-riscv64-quick-tests.sh [ARTIFACTS_DIR]
#
#   ARTIFACTS_DIR  Directory containing build/ (default: current directory).
#
# Environment:
#   USE_QEMU  Set to 0 to run natively (e.g. on RISC-V hardware). Default: auto
#             (use QEMU when host arch is not riscv64).
#   TIMEOUT   Per-test timeout in seconds (default: 300).

set -euo pipefail

ARTIFACTS_DIR="${1:-.}"
TIMEOUT="${TIMEOUT:-300}"

# Use QEMU when not on native RISC-V (e.g. CI on x86_64)
if [ "${USE_QEMU:-auto}" = "auto" ]; then
  if [ "$(uname -m)" = "riscv64" ]; then
    USE_QEMU=0
  else
    USE_QEMU=1
  fi
fi

cd "$ARTIFACTS_DIR"

if [ ! -d build/test ] || [ ! -d build/lib ]; then
  echo "Error: build/test or build/lib not found in $ARTIFACTS_DIR" >&2
  exit 1
fi

# =============================================================
# RISC-V Quick Test Suite
# =============================================================
# A focused subset of tests for basic execution verification
# under QEMU user-mode emulation or on native RISC-V. Confirms
# that compilation is sound and fundamental WasmEdge components
# work correctly within a reasonable time.
#
# Tests are categorized into three groups:
#   1. QUICK  - Fast unit/integration tests (enabled)
#   2. HEAVY  - Spec-test-based suites, too slow for QEMU (disabled)
#   3. FLAKY  - Unreliable under QEMU user-mode emulation (disabled)
# =============================================================

# --- Group 1: Quick tests (enabled) ---
# Core utilities, Loader, Validator, Runtime, API, AOT (Blake3).
QUICK_TESTS="
  wasmedgeCommonTests
  wasmedgePOTests
  wasmedgeLoaderTests
  wasmedgeValidatorTests
  wasmedgeRuntimeTests
  wasmedgeAPITests
  wasmedgeAOTTests
"

# --- Group 2: Time-consuming (disabled) ---
# wasmedgeSpecInterpreterTests, wasmedgeSpecAOTTests, wasmedgeSpecJITTests,
# wasmedgeSpecAPIVMTests, wasmedgeSpecAPIStepsTests, wasmedgeSpecAPIAOTTests,
# wasmedgeExecutorTests, wasmedgeLLVMTests, wasmedgeAPIAOTTests,
# wasmedgeComponentTests

# --- Group 3: Expected-to-fail under QEMU (disabled) ---
# wasmedgeVMTests, wasmedgeHostWasiTests

# These tests limit the address space of a child process, which does not stop
# the heap under QEMU.
test_filter() {
  case "$1" in
    wasmedgeRuntimeTests) echo "-RefHeapTest.GlobalUnderAddressLimit:RefHeapTest.StartupFailureIsRetried:ModuleInstanceTest.ModuleWithoutHeapPart" ;;
    wasmedgeAPITests) echo "-APIUnitTest.HeapFailureGivesNull" ;;
    *) echo "*" ;;
  esac
}

run_test() {
  local test_name="$1"
  shift
  local test_bin test_dir rel_lib

  test_bin=$(find build/test -type f -executable -name "${test_name}" 2>/dev/null | head -1)
  if [ -z "${test_bin}" ]; then
    echo "SKIP: ${test_name} (binary not found)"
    return 0
  fi

  echo "=== Running: ${test_name} ==="
  test_dir=$(dirname "${test_bin}")
  rel_lib=$(realpath --relative-to="${test_dir}" build/lib)

  if [ "$USE_QEMU" -eq 1 ]; then
    ( cd "${test_dir}" && timeout "$TIMEOUT" qemu-riscv64-static \
      -L /usr/riscv64-linux-gnu \
      -E LD_LIBRARY_PATH="/usr/lib/riscv64-linux-gnu:${rel_lib}" \
      -E QEMU_LD_PREFIX=/usr/riscv64-linux-gnu \
      -E WASMEDGE_TEST_EMULATOR="$(command -v qemu-riscv64-static)" \
      -E GTEST_FILTER="$(test_filter "${test_name}")" \
      "./${test_name}" "$@" )
  else
    ( cd "${test_dir}" && timeout "$TIMEOUT" env LD_LIBRARY_PATH="${rel_lib}" "./${test_name}" "$@" )
  fi
}

failed=0
for test_name in ${QUICK_TESTS}; do
  if run_test "$test_name"; then
    echo "PASSED: ${test_name}"
  else
    echo "FAILED: ${test_name}"
    failed=$((failed + 1))
  fi
done

# Succeed if the log has a passed test named $2. A name that ends with a dot
# names a suite, and then any passed test in that suite matches.
has_passed() {
  awk -v want="$2" '
    index($0, "[       OK ] ") == 1 {
      if (substr(want, length(want)) == ".") {
        if (index($4, want) == 1) found = 1
      } else if ($4 == want) {
        found = 1
      }
    }
    END { exit !found }' "$1"
}

# Run the tests of a group. Each name after the filter is a test or a suite
# that must pass, and a skipped test fails the group.
run_group() {
  local name="$1" filter="$2" output required result=PASSED
  shift 2
  output=$(mktemp)
  run_test wasmedgeLLVMTests --gtest_color=no --gtest_filter="$filter" | tee "$output" || result=FAILED
  if grep -qF '[  SKIPPED ] ' "$output"; then
    echo "A test in ${name} was skipped"
    result=FAILED
  fi
  for required in "$@"; do
    if ! has_passed "$output" "$required"; then
      echo "No passed test matches ${required}"
      result=FAILED
    fi
  done
  if [ "$result" = FAILED ]; then
    failed=$((failed + 1))
  fi
  echo "${result}: ${name}"
  rm -f "$output"
}

if [ ! -x build/test/llvm/wasmedgeLLVMTests ]; then
  echo "FAILED: wasmedgeLLVMTests (required binary not found)"
  failed=$((failed + 1))
else
  run_group "native linker AOT tests" \
    'CodeGenTest.NativeLinkerNativeOutput:CodeGenTest.NativeLinkerWasmOutput:CodeGenTest.InlinedMinMax:CodeGenTest.GenericBinaryRounding' \
    CodeGenTest.NativeLinkerNativeOutput CodeGenTest.NativeLinkerWasmOutput \
    CodeGenTest.InlinedMinMax CodeGenTest.GenericBinaryRounding
  run_group "RISC-V linker subset" \
    'LinkerTest.HostArchitecture:LinkerRelocationTest.RISCV*:RuntimeLibcallsTest.*RISCV64*' \
    LinkerTest.HostArchitecture LinkerRelocationTest.RISCVDataAndCall \
    RuntimeLibcallsTest.ResolvesExplicitRISCV64MinMaxCalls
fi

echo "=== Quick Test Suite Complete ==="
if [ "$failed" -gt 0 ]; then
  echo "${failed} test(s) failed"
  exit 1
fi
echo "All quick tests passed"
