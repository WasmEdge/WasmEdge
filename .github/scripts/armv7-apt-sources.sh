#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors
#
# Limits the stock Ubuntu deb822 sources to amd64 and removes noble-security.
# Field names match in any letter case, as in apt.
# Ports publish security builds later than amd64, and Multi-Arch:same
# packages need one version, so both sides use noble-updates only.
# A stanza with no suite left gets Enabled: no.
#
# Usage:
#   ./armv7-apt-sources.sh [SOURCES_FILE]

set -euo pipefail

Sources=${1:-/etc/apt/sources.list.d/ubuntu.sources}
[ -f "$Sources" ] || exit 0

awk '
function flush(  I, J, Count, Tokens, Kept, Disabled) {
  if (N == 0)
    return
  Disabled = 0
  for (I = 1; I <= N; ++I) {
    if (tolower(Field[I]) !~ /^suites:/)
      continue
    Count = split(substr(Field[I], 8), Tokens, /[[:space:]]+/)
    Kept = ""
    for (J = 1; J <= Count; ++J)
      if (Tokens[J] != "" && Tokens[J] != "noble-security")
        Kept = Kept " " Tokens[J]
    if (Kept == "")
      Disabled = 1
    else
      Field[I] = "Suites:" Kept
  }
  for (I = 1; I <= N; ++I) {
    if (tolower(Field[I]) ~ /^architectures(-add|-remove)?:/)
      continue
    if (Disabled && tolower(Field[I]) ~ /^enabled:/)
      continue
    print Field[I]
    if (tolower(Field[I]) ~ /^types:/)
      print "Architectures: amd64"
  }
  if (Disabled)
    print "Enabled: no"
  N = 0
}
/^[[:space:]]*$/ { flush(); print; next }
/^#/ { Field[++N] = $0; next }
/^[[:space:]]/ && N > 0 { Field[N] = Field[N] " " $0; next }
{ sub(/[[:space:]]+$/, ""); Field[++N] = $0 }
END { flush() }
' "$Sources" > "$Sources.new"
mv "$Sources.new" "$Sources"
