#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors
#
# ARMv7 hard-float test runner for the native AOT linker.
# Run from a directory that contains build/ (WasmEdge ARMv7 build tree).
# Used by CI under QEMU and can be run on native ARMv7 hardware.
#
# Usage:
#   ./run-armv7-quick-tests.sh [ARTIFACTS_DIR]
#
# Environment:
#   USE_QEMU  Set to 0 to run natively. Default: auto (use QEMU when the host
#             is not 32-bit ARM).
#   TIMEOUT   Per-test timeout in seconds (default: 600).

set -euo pipefail

ARTIFACTS_DIR="${1:-.}"
TIMEOUT="${TIMEOUT:-600}"

if [ "${USE_QEMU:-auto}" = "auto" ]; then
  case "$(uname -m)" in
    armv7*) USE_QEMU=0 ;;
    *) USE_QEMU=1 ;;
  esac
fi

cd "$ARTIFACTS_DIR"

TEST_BIN=build/test/llvm/wasmedgeLLVMTests
if [ ! -x "$TEST_BIN" ] || [ ! -d build/lib ]; then
  echo "Error: $TEST_BIN or build/lib not found in $ARTIFACTS_DIR" >&2
  exit 1
fi

run_llvm_tests() {
  local test_dir rel_lib
  test_dir=$(dirname "$TEST_BIN")
  rel_lib=$(realpath --relative-to="$test_dir" build/lib)
  if [ "$USE_QEMU" -eq 1 ]; then
    ( cd "$test_dir" && timeout "$TIMEOUT" qemu-arm-static \
      -L /usr/arm-linux-gnueabihf \
      -E LD_LIBRARY_PATH="/usr/lib/arm-linux-gnueabihf:${rel_lib}" \
      ./wasmedgeLLVMTests "$@" )
  else
    ( cd "$test_dir" && timeout "$TIMEOUT" env LD_LIBRARY_PATH="${rel_lib}" \
      ./wasmedgeLLVMTests "$@" )
  fi
}

failed=0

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
  run_llvm_tests --gtest_color=no --gtest_filter="$filter" | tee "$output" || result=FAILED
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

# The execution test compiles, links, loads, and runs a module that calls
# the embedded ARM helpers.
run_group "ARM helper execution test" \
  'RuntimeLibcallsTest.ARMExecution' RuntimeLibcallsTest.ARMExecution
run_group "native linker AOT tests" \
  'CodeGenTest.NativeLinkerNativeOutput:CodeGenTest.NativeLinkerWasmOutput:CodeGenTest.InlinedMinMax:CodeGenTest.GenericBinaryRounding:CodeGenTest.GenericBinaryReferences:CodeGenTest.ManyZeroResults' \
  CodeGenTest.NativeLinkerNativeOutput CodeGenTest.NativeLinkerWasmOutput \
  CodeGenTest.InlinedMinMax CodeGenTest.GenericBinaryRounding \
  CodeGenTest.GenericBinaryReferences CodeGenTest.ManyZeroResults
run_group "reference type test" \
  'LLVMRegressionTest.ReferenceInstruction' \
  LLVMRegressionTest.ReferenceInstruction
run_group "ARM float ABI test" 'LinkerTest.ARMFloatABI' LinkerTest.ARMFloatABI
run_group "cross-target driver test" \
  'LinkerTest.LinksCrossTargetObjects' LinkerTest.LinksCrossTargetObjects
run_group "ARM linker subset" \
  'RuntimeLibcallsTest.ARM*:LinkerRelocationTest.ARM*:LinkerTest.HostArchitecture-RuntimeLibcallsTest.ARMExecution' \
  RuntimeLibcallsTest.ARMHelperSignature \
  RuntimeLibcallsTest.ARMHelperSymbols RuntimeLibcallsTest.ARMProfile \
  RuntimeLibcallsTest.ARMRounding RuntimeLibcallsTest.ARMUndefinedName \
  LinkerRelocationTest.ARMBranch LinkerTest.HostArchitecture

if [ "$failed" -gt 0 ]; then
  echo "${failed} test group(s) failed"
  exit 1
fi
echo "All ARMv7 tests passed"
