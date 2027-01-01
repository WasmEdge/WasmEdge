#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors
#
# ARMv7 test suite runner.
# Run from a directory that contains build/ (WasmEdge ARMv7 build tree).
# Used by CI under QEMU and can be run on native ARMv7 hardware for verification.
#
# Usage:
#   ./run-armv7-tests.sh [ARTIFACTS_DIR]
#
#   ARTIFACTS_DIR  Directory containing build/ (default: current directory).
#
# Environment:
#   USE_QEMU  Set to 0 to run natively (e.g. on ARMv7 hardware). Default: auto
#             (use QEMU when host arch is not armv7l).
#   SYSROOT   Sysroot for QEMU (default: /usr/arm-linux-gnueabihf).
#   TIMEOUT   Per-test timeout in seconds (default: 3600).

set -euo pipefail

ARTIFACTS_DIR="${1:-.}"
TIMEOUT="${TIMEOUT:-3600}"
SYSROOT="${SYSROOT:-/usr/arm-linux-gnueabihf}"

# Use QEMU when not on native ARMv7 (e.g. CI on x86_64)
if [ "${USE_QEMU:-auto}" = "auto" ]; then
  if [ "$(uname -m)" = "armv7l" ]; then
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
# ARMv7 Test Suite
# =============================================================
# ARMv7 is a 32-bit host, so the reference heap runs in chunk mode. The
# spec test suite runs in the interpreter to cover the chunk mode decode on
# a 32-bit target.
#
# wasmedgeLLVMTests runs the compiled cases that do not depend on the linear
# memory spec suites, several of which fail on ARMv7, also without the
# reference heap. These include the fault tests, the wire types of the
# intrinsics, and the compiled reference stores and catches. They call
# kCoherentRefStore in AOT code (LLVMRegressionTest.ReferenceInstruction) and
# JIT code (LLVMReferenceTest.Table64StoreKeepsWideOffset), and kCatchPop in
# AOT code (LLVMReferenceTest.AOTRethrowKeepsIdentity) and JIT code (the other
# catch tests of LLVMReferenceTest).
#
# Under QEMU, the address space limit of
# RefHeapTest.GlobalUnderAddressLimit does not stop the heap of the emulated
# process, so that test runs only natively, as the other tests with such a
# limit do. Three tests of GCShadowTest compile a module 12 times and need
# about 40 minutes each under QEMU. Some tests of CoredumpTest read the system
# call of a thread from procfs, which has the number of the host there.
# FaultTest.FreshThreadStackOverflow measures the address space of the process,
# in which QEMU grows too. All these tests also run only natively.
#
# WASMEDGE_TEST_EMULATOR lets a test start its child process through QEMU,
# because the host cannot start an ARM program itself.
#
# Tests that are unreliable under QEMU user-mode emulation stay disabled:
# wasmedgeVMTests, wasmedgeHostWasiTests.
# =============================================================
TESTS="
  wasmedgeCommonTests
  wasmedgePOTests
  wasmedgeLoaderTests
  wasmedgeValidatorTests
  wasmedgeRuntimeTests
  wasmedgeGCTests
  wasmedgeAPITests
  wasmedgeAPIWasmCTests
  wasmedgeAOTTests
  wasmedgeSpecInterpreterTests
  wasmedgeExecutorTests
  wasmedgeLLVMTests
"

test_filter() {
  case "$1" in
    wasmedgeRuntimeTests)
      if [ "$USE_QEMU" -eq 1 ]; then
        echo "-RefHeapTest.GlobalUnderAddressLimit:RefHeapTest.StartupFailureIsRetried:ModuleInstanceTest.ModuleWithoutHeapPart"
      else
        echo "*"
      fi
      ;;
    wasmedgeGCTests)
      if [ "$USE_QEMU" -eq 1 ]; then
        echo "-GCControllerTest.WorkerStartUnderLimitRollsBack:GCControllerTest.PartialWorkerStartRollsBack:GCShadowTest.PollKeepsReferences:GCShadowTest.RuntimeCallKeepsReferences:GCShadowTest.HostCallKeepsReferences"
      else
        echo "*"
      fi
      ;;
    wasmedgeExecutorTests)
      if [ "$USE_QEMU" -eq 1 ]; then
        echo "-CoredumpTest.RestoreUnderAddressLimit:CoredumpTest.SnapshotWriteStallsNobody:CoredumpTest.DumpWriteStallsNobody:CoredumpTest.DumpSurvivesModuleRelease:CoredumpTest.DumpKeepsNoRoot"
      else
        echo "*"
      fi
      ;;
    wasmedgeAPITests)
      if [ "$USE_QEMU" -eq 1 ]; then
        echo "-APIUnitTest.HeapFailureGivesNull"
      else
        echo "*"
      fi
      ;;
    wasmedgeLLVMTests)
      local llvm="LLVMReferenceTest.*:AOTVersionTest.*:LLVMInterruptTest.*:LLVMRegressionTest.CrossModule*:LLVMRegressionTest.TmpValues*:LLVMRegressionTest.ReferenceInstruction:LLVMRegressionTest.MemoryInstruction:LLVMRegressionTest.SIMDInstruction:LLVMRegressionTest.AtomicInstruction:LLVMRegressionTest.SharedLibraryRequiresAOTMode:LLVMRegressionTest.EmittedIntrinsicWireTypes:LLVMRegressionTest.ReferenceSlotsUseAtomics:FaultTest.*"
      if [ "$USE_QEMU" -eq 1 ]; then
        echo "${llvm}-FaultTest.EmbedderAltStackAtMinimum:FaultTest.EmbedderHandlerChains:FaultTest.FaultAfterNestedReturn:FaultTest.FaultWithoutTarget:FaultTest.FreshThreadStackOverflow:FaultTest.HandlerAllocatesNothing:FaultTest.HostFaultForwards:FaultTest.HostRecursionEndsProcess:FaultTest.InstallFailureIsRetried:FaultTest.InterpreterSurvivesInstallFailure:FaultTest.LostInstallRaceIsLogged:FaultTest.SentSignalsAreForwarded"
      else
        echo "${llvm}"
      fi
      ;;
    *) echo "*" ;;
  esac
}

# Run a test binary from its directory with GTEST_FILTER set to $3.
run_bin() {
  local test_dir="$1" test_name="$2" filter="$3" rel_lib
  shift 3
  rel_lib=$(realpath --relative-to="${test_dir}" build/lib/api)
  if [ "$USE_QEMU" -eq 1 ]; then
    ( cd "${test_dir}" && timeout "$TIMEOUT" qemu-arm-static \
      -L "${SYSROOT}" \
      -E LD_LIBRARY_PATH="${rel_lib}:/usr/lib/arm-linux-gnueabihf" \
      -E QEMU_LD_PREFIX="${SYSROOT}" \
      -E WASMEDGE_TEST_EMULATOR="$(command -v qemu-arm-static)" \
      -E GTEST_FILTER="${filter}" \
      "./${test_name}" "$@" )
  else
    ( cd "${test_dir}" && timeout "$TIMEOUT" env LD_LIBRARY_PATH="${rel_lib}" \
      GTEST_FILTER="${filter}" "./${test_name}" "$@" )
  fi
}

# Fail if a pattern of the filter matches no test of the binary, so that a
# renamed test cannot drop out of the run.
check_filter() {
  local test_dir="$1" test_name="$2" filter="$3" pattern listing
  local -a patterns
  [ "${filter}" = "*" ] && return 0
  IFS=':' read -r -a patterns <<< "${filter#-}"
  for pattern in "${patterns[@]}"; do
    listing=$(run_bin "${test_dir}" "${test_name}" "${pattern}" \
      --gtest_list_tests) || return 1
    if ! grep -q '^  ' <<< "${listing}"; then
      echo "UNMATCHED: ${test_name} filter ${pattern}"
      return 1
    fi
  done
}

run_test() {
  local test_name="$1"
  local test_bin test_dir filter
  local -a test_bins

  mapfile -t test_bins < <(find build/test -type f -executable -name "${test_name}")
  if [ "${#test_bins[@]}" -eq 0 ]; then
    echo "MISSING: ${test_name} (binary not found)"
    return 1
  fi
  if [ "${#test_bins[@]}" -gt 1 ]; then
    echo "AMBIGUOUS: ${test_name} (${test_bins[*]})"
    return 1
  fi
  test_bin="${test_bins[0]}"

  echo "=== Running: ${test_name} ==="
  test_dir=$(dirname "${test_bin}")
  filter=$(test_filter "${test_name}")
  check_filter "${test_dir}" "${test_name}" "${filter}" || return 1
  run_bin "${test_dir}" "${test_name}" "${filter}"
}

failed=0
for test_name in ${TESTS}; do
  if run_test "$test_name"; then
    echo "PASSED: ${test_name}"
  else
    echo "FAILED: ${test_name}"
    failed=$((failed + 1))
  fi
done

echo "=== Test Suite Complete ==="
if [ "$failed" -gt 0 ]; then
  echo "${failed} test(s) failed"
  exit 1
fi
echo "All tests passed"
