#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors
#
# Builds the component shells of the test fixtures into agentfixtures.inc. A
# shell has an empty core module where fixtures.cpp puts the module that it
# parses from the WAT literal. Run this script when the WIT or the imports of
# a module change.
#
# Tools: wasm-tools 1.258.0.
# WIT: the cosmonic:agent package (wit/cosmonic-agent) of the Agent SDK at
#   710cf61  cosmonic:agent@0.4.7, the 0.4 line   -> AgentShell04
#   5d605e7  cosmonic:agent@0.5.0, the 0.5 line   -> AgentShell05, and
#            with focus: string in compact          -> WrongCompact
#   6ef1e50  main on 2026-12-17, 0.5.0 with other shapes -> TooNewAgent
# Each package directory holds the WIT files of that commit and a deps/
# directory with wasi:clocks@0.3.0 (components/minimal-agent/wit/deps).
# providerwat.h is embedded with 710cf61 -> ProviderShell04 and 5d605e7 ->
# ProviderShell05. toolswat.h is embedded with tools.wit -> ToolsShell, and the
# docs package of tools.wit is ToolsDocs.
#
# Run it from the directory that holds pkg-710cf61, pkg-5d605e7 and
# pkg-6ef1e50.
set -euo pipefail

Want=1.258.0
Have=$(wasm-tools --version 2>/dev/null | awk '{print $2}' || true)
if [ "$Have" != "$Want" ]; then
  echo "build.sh: needs wasm-tools $Want, found ${Have:-none}" >&2
  exit 1
fi

Here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
Work=$(mktemp -d "$PWD/fixtures.XXXXXX")
trap 'rm -rf "$Work"' EXIT

# wat <file>: the WAT literal of a header.
wat() {
  sed -n '/R"wat($/,/^)wat"/p' "$Here/$1" | sed -e 1d -e '$d'
}

# shell <file>: empties the first core module and drops the custom sections.
shell() {
  wasm-tools strip --all "$1.wasm" -o "$1.strip.wasm"
  wasm-tools print "$1.strip.wasm" | awk '
    !Done && /^  \(core module/ { print "  (core module)"; Done = Skip = 1 }
    !Skip { print }
    /^  \)$/ { Skip = 0 }' >"$1.shell.wat"
  wasm-tools parse "$1.shell.wat" -o "$1.shell.wasm"
}

# agent <pkg> <version> <effort-variant> <opt> <case> <text> <text-len>
agent() {
  wat agentwat.h | sed -e "s/@VERSION@/$2/g" -e "s/@EFFORT_VARIANT@/$3/g" \
    -e "s/@EFFORT_OPT@/$4/g" -e "s/@EFFORT_CASE@/$5/g" \
    -e "s/@EFFORT_TEXT@/$6/g" -e "s/@EFFORT_TEXT_LEN@/$7/g" \
    >"$Work/$1.wat"
  wasm-tools parse "$Work/$1.wat" -o "$Work/$1.core.wasm"
  wasm-tools component embed --features agent-run "$1" \
    --world compactable-agent "$Work/$1.core.wasm" -o "$Work/$1.embed.wasm"
  wasm-tools component new "$Work/$1.embed.wasm" -o "$Work/$1.wasm"
  wasm-tools validate --features all "$Work/$1.wasm"
  shell "$Work/$1"
}

# option<effort> is at 96 in the parameters of run. On 0.4 effort is an
# enum: its case is at 97. On 0.5 it is a variant: its case is at 100 and
# the string of other at 104.
agent pkg-710cf61 0.4.7 0 96 97 0 0
agent pkg-5d605e7 0.5.0 1 96 100 104 108

wasm-tools component embed --dummy --features agent-run pkg-6ef1e50 \
  --world compactable-agent -o "$Work/toonew.embed.wasm"
wasm-tools component new "$Work/toonew.embed.wasm" -o "$Work/toonew.wasm"
wasm-tools validate --features all "$Work/toonew.wasm"
wasm-tools strip --all "$Work/toonew.wasm" -o "$Work/toonew.strip.wasm"

cp -R pkg-5d605e7 "$Work/wrong"
sed -e 's/focus: option<string>,/focus: string,/' pkg-5d605e7/compact.wit \
  >"$Work/wrong/compact.wit"
cat >>"$Work/wrong/world.wit" <<'EOF'

@unstable(feature = agent-run)
world wrong-compact {
    export run;
    export compact;
}
EOF
wasm-tools component embed --dummy --features agent-run "$Work/wrong" \
  --world wrong-compact -o "$Work/wrong.embed.wasm"
wasm-tools component new "$Work/wrong.embed.wasm" -o "$Work/wrong.wasm"
wasm-tools validate --features all "$Work/wrong.wasm"
wasm-tools strip --all "$Work/wrong.wasm" -o "$Work/wrong.strip.wasm"

# provider <pkg> <version>
provider() {
  wat providerwat.h | sed -e "s/@VERSION@/$2/g" >"$Work/provider-$2.wat"
  wasm-tools parse "$Work/provider-$2.wat" -o "$Work/provider-$2.core.wasm"
  wasm-tools component embed "$1" --world tool-provider \
    "$Work/provider-$2.core.wasm" -o "$Work/provider-$2.embed.wasm"
  wasm-tools component new "$Work/provider-$2.embed.wasm" \
    -o "$Work/provider-$2.wasm"
  wasm-tools validate --features all "$Work/provider-$2.wasm"
  shell "$Work/provider-$2"
}

provider pkg-710cf61 0.4.7
provider pkg-5d605e7 0.5.0

wat toolswat.h >"$Work/tools.wat"
wasm-tools parse "$Work/tools.wat" -o "$Work/tools.core.wasm"
wasm-tools component embed "$Here/tools.wit" --world tools \
  "$Work/tools.core.wasm" -o "$Work/tools.embed.wasm"
wasm-tools component new "$Work/tools.embed.wasm" -o "$Work/tools.wasm"
wasm-tools validate --features all "$Work/tools.wasm"
shell "$Work/tools"
wasm-tools component wit "$Here/tools.wit" --wasm -o "$Work/toolsdocs.wasm"

# array <name> <file>
array() {
  local Size
  Size=$(wc -c <"$2")
  echo "const std::array<WasmEdge::Byte, $Size> $1{"
  od -An -v -tx1 "$2" | tr -s ' \n' ' ' | sed -e 's/^ //' -e 's/ $//' |
    tr ' ' '\n' | sed 's/^/0x/' | paste -sd, - | sed 's/,/, /g' |
    fold -s -w 76 | sed -e 's/ $//' -e 's/^/    /'
  echo "};"
}

{
  echo "// Generated by build.sh; do not edit."
  echo
  array AgentShell04 "$Work/pkg-710cf61.shell.wasm"
  echo
  array AgentShell05 "$Work/pkg-5d605e7.shell.wasm"
  echo
  array TooNewAgent "$Work/toonew.strip.wasm"
  echo
  array WrongCompact "$Work/wrong.strip.wasm"
  echo
  array ProviderShell04 "$Work/provider-0.4.7.shell.wasm"
  echo
  array ProviderShell05 "$Work/provider-0.5.0.shell.wasm"
  echo
  array ToolsShell "$Work/tools.shell.wasm"
  echo
  array ToolsDocs "$Work/toolsdocs.wasm"
} >"$Here/agentfixtures.inc"
