#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors
#
# Usage: make-fixtures.sh <out-dir> [cmake argument...]
#
# Builds wasmedgec from old commits, compiles one module with each of them, and
# writes the artifacts and their manifest.json to <out-dir>. The arguments after
# the directory go to each configure.
#
# Four of the commits are on the branch origin/feat/ref-heap, which is rewritten
# from time to time. The script finds each of them by its subject at each run,
# so the repository needs a fetch of that branch.
#
# The old sources and the build trees are in <out-dir>.build. A later run uses
# them again and replaces the artifacts. They are safe to delete after a run.
# The manifest is empty until the end of a run, so a failed run leaves no valid
# one. Needs Bash 4, git, CMake, Ninja, LLVM, and the GNU
# core utilities.

set -euo pipefail

if [[ $# -lt 1 ]]; then
  echo "usage: $0 <out-dir> [cmake argument...]" >&2
  exit 2
fi
mkdir -p "$1" "$1.build"
OUT=$(cd "$1" && pwd)
WORK=$(cd "$1.build" && pwd)
shift
REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")" && git rev-parse --show-toplevel)
TARGET="$(uname -m)-$(uname -s | tr '[:upper:]' '[:lower:]')"

BRANCH=origin/feat/ref-heap

# The name of each variant, then the subject of its commit on $BRANCH or its
# full commit hash.
VARIANTS=(
  "baseline|perf(runtime): keep heap lookups off the cache lines of the heap locks"
  "wide-reference|ci: test the reference heap in chunk mode and on armv7"
  "old-proxy|perf(common): shrink a reference to one 32-bit word"
  "narrow-reference|fix(executor): check the object type on struct and array access"
  # The tag 0.19.0-alpha.2.
  "pointer-reference|07d475955d504f07c5da9549c08684588dfe5e73"
)

# Print the hash of the one commit of $BRANCH whose subject is $1.
resolve() {
  local Found
  if ! git -C "$REPO" rev-parse --verify --quiet "$BRANCH^{commit}" > /dev/null; then
    echo "$BRANCH is missing: run git fetch origin feat/ref-heap" >&2
    return 1
  fi
  Found=$(git -C "$REPO" log --format='%H %s' --fixed-strings --grep="$1" \
    "$BRANCH" | Subject="$1" awk 'substr($0, 42) == ENVIRON["Subject"] {
      print substr($0, 1, 40)
    }')
  if [[ -z "$Found" || $(wc -l <<< "$Found") -ne 1 ]]; then
    echo "$BRANCH needs exactly one commit with the subject: $1" >&2
    return 1
  fi
  echo "$Found"
}

# The module `LegacyWasm` of test/llvm/legacyloops.h, which has its text.
MODULE_HEX="
  0061736d010000000110045f01780060017f006000017f600000030605010202
  020304050170010101050401030101072905066d656d6f72790200046c6f6f70
  000006616e737765720001056669656c64000204747261700004090701004100
  0b01030a3c051f01017f0340200141016a210120002001fe1702002000fe1002
  04450d000b0b070041001102000b0900fb0100fb0300000b0400412a0b030000
  0b
"

# Print the heap mode in the version word of a universal Wasm file. The word is
# in LEB128 after the name of the custom section. Its low bits are version 4.
heap_mode() {
  local Offset Word
  Offset=$(LC_ALL=C grep -abo $'\x08wasmedge' "$1" | sed -n '1s/:.*//p')
  Word=$(od -An -tx1 -j$((Offset + 9)) -N5 "$1")
  case "$Word" in
    " 04 "*) echo none ;;
    " 84 80 80 80 04") echo flat ;;
    " 84 80 80 80 08") echo chunk ;;
    *)
      echo "$1: unknown version word:$Word" >&2
      return 1
      ;;
  esac
}

: > "$OUT/manifest.json"
printf '%b' "$(tr -d ' \n' <<< "$MODULE_HEX" | sed 's/../\\x&/g')" \
  > "$WORK/module.wasm"

# Find all commits before the first build, so that a missing one fails early.
for I in "${!VARIANTS[@]}"; do
  IFS='|' read -r Name Commit <<< "${VARIANTS[$I]}"
  if [[ ! "$Commit" =~ ^[0-9a-f]{40}$ ]]; then
    Commit=$(resolve "$Commit")
  fi
  echo "$Name: $Commit"
  VARIANTS[I]="$Name|$Commit"
done

ENTRIES=()
declare -A IR_OWNER=()
for Variant in "${VARIANTS[@]}"; do
  IFS='|' read -r Name Commit <<< "$Variant"
  Src="$WORK/$Name/src"
  Build="$WORK/$Name/build"
  # The marker of a complete source tree is its commit. Another commit also
  # needs a new build tree, because the files have the time of their commit.
  Marker="$WORK/$Name/extracted"
  if [[ ! -e "$Marker" || "$(< "$Marker")" != "$Commit" ]]; then
    rm -rf "${WORK:?}/$Name"
    mkdir -p "$Src"
    git -C "$REPO" archive "$Commit" | tar -x -C "$Src"
    echo "$Commit" > "$Marker"
  fi
  # No warnings, because a newer compiler can have new ones for old sources.
  cmake -S "$Src" -B "$Build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DWASMEDGE_BUILD_TESTS=OFF -DWASMEDGE_BUILD_PLUGINS=OFF \
    -DWASMEDGE_BUILD_WAT=OFF -DWASMEDGE_FORCE_DISABLE_LTO=ON \
    -DCMAKE_C_FLAGS=-w -DCMAKE_CXX_FLAGS=-w "$@"
  cmake --build "$Build" --target wasmedgec

  # The compiler dumps its IR into the working directory.
  for File in "$Name.aot.wasm" "$Name.so"; do
    (cd "$WORK/$Name" && LD_LIBRARY_PATH="$Build/lib/api" \
      "$Build/tools/wasmedge/wasmedgec" --dump \
      --enable-threads --interruptible --generic-binary \
      "$WORK/module.wasm" "$OUT/$File")
  done
  # Compare the IR and not the artifacts. The old proxy signatures show only in
  # the IR, because x86-64 has the same machine code for both.
  Ir=$(sha256sum < "$WORK/$Name/wasm-opt.ll")
  if [[ -n "${IR_OWNER[$Ir]:-}" ]]; then
    echo "$Name and ${IR_OWNER[$Ir]} give the same LLVM IR, so the module" \
      "does not show the difference of their ABI" >&2
    exit 1
  fi
  IR_OWNER[$Ir]=$Name
  Mode=$(heap_mode "$OUT/$Name.aot.wasm")
  for Entry in "wasm $Name.aot.wasm" "native $Name.so"; do
    read -r Format File <<< "$Entry"
    Hash=$(sha256sum "$OUT/$File" | cut -d' ' -f1)
    ENTRIES+=("  {
    \"producer\": \"$Commit\",
    \"target\": \"$TARGET\",
    \"heap_mode\": \"$Mode\",
    \"format\": \"$Format\",
    \"sha256\": \"$Hash\",
    \"path\": \"$File\"
  }")
  done
done

{
  echo "["
  for I in "${!ENTRIES[@]}"; do
    [[ $I -eq 0 ]] || echo ","
    echo -n "${ENTRIES[$I]}"
  done
  echo
  echo "]"
} > "$OUT/manifest.json"
