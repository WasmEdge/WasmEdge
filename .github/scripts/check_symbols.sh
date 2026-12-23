#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

set -euo pipefail

VERBOSE=false
for arg in "$@"; do
    case $arg in
        --verbose|-v)
            VERBOSE=true
            ;;
        --help|-h)
            echo "Usage: $0 [--verbose|-v] [--help|-h]"
            echo "  --verbose, -v    Enable verbose debug output"
            echo "  --help, -h       Show this help message"
            exit 0
            ;;
        *)
            echo "Unknown option: $arg"
            echo "Use --help for usage information"
            exit 1
            ;;
    esac
done

RED=$'\e[0;31m'
GREEN=$'\e[0;32m'
YELLOW=$'\e[0;33m'
CYAN=$'\e[0;36m'
NC=$'\e[0m'

info() {
    printf '%s%s%s: %s\n\n' "$GREEN" "Info" "$NC" "$1"
}

warn() {
    printf '%s%s%s: %s\n\n' "$YELLOW" "Warn" "$NC" "$1"
}

error() {
    printf '%s%s%s: %s\n\n' "$RED" "Error" "$NC" "$1" 1>&2
}

debug() {
    if [ "$VERBOSE" = true ]; then
        printf '%s%s%s: %s\n' "$CYAN" "Debug" "$NC" "$1" 1>&2
    fi
}

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="${PROJECT_ROOT:-"${SCRIPT_DIR%/.github/scripts}"}"
WHITELIST_FILE="$SCRIPT_DIR/whitelist.symbols"
VERSION_SCRIPT="$PROJECT_ROOT/lib/api/libwasmedge.lds"

if [ -n "${LIB_PATH:-}" ]; then
    debug "Using user-specified LIB_PATH: $LIB_PATH"
else
    if [[ "$OSTYPE" == "linux-gnu"* ]]; then
        LIB_PATH="$PROJECT_ROOT/build/lib/api/libwasmedge.so"
    elif [[ "$OSTYPE" == "darwin"* ]]; then
        LIB_PATH="$PROJECT_ROOT/build/lib/api/libwasmedge.dylib"
    elif [[ "$OSTYPE" == "msys" ]] || [[ "$OSTYPE" == "cygwin" ]]; then
        LIB_PATH="$PROJECT_ROOT/build/lib/api/wasmedge.dll"
    else
        error "Unsupported OS: $OSTYPE"
        exit 1
    fi
fi

info "Checking symbol exposure for libwasmedge..."
debug "Project root: $PROJECT_ROOT"
debug "Library path: $LIB_PATH"
debug "Whitelist file: $WHITELIST_FILE"
debug "Version script: $VERSION_SCRIPT"

if [ ! -f "$LIB_PATH" ]; then
    if [[ "$OSTYPE" == "linux-gnu"* ]] || [[ "$OSTYPE" == "darwin"* ]]; then
        STATIC_LIB="$PROJECT_ROOT/build/lib/api/libwasmedge.a"
    else
        STATIC_LIB="$PROJECT_ROOT/build/lib/api/wasmedge.lib"
    fi

    if [ -f "$STATIC_LIB" ]; then
        info "Skipping symbol exposure check for static-only build."
        exit 0
    fi

    error "Library not found at $LIB_PATH"
    echo "Make sure you have built WasmEdge first with: cmake --build build" 1>&2
    exit 1
fi

if [ ! -f "$WHITELIST_FILE" ]; then
    error "Whitelist file not found at $WHITELIST_FILE"
    exit 1
fi

TEMP_DIR=$(mktemp -d)
trap 'rm -rf "$TEMP_DIR"' EXIT

info "Extracting symbols from library..."

# Symbols extracted here cover three exported namespaces and these functions:
#   - WasmEdge_* : WasmEdge C API (declared with WASMEDGE_CAPI_EXPORT).
#   - wasm_*     : wasm-c-api C functions (C-API spec).
#   - wasmedge_plugin_runtime_attach_v1 : the attach of a runtime copy to the
#                  state of another one (see include/runtime/sharedstate.h).
#   - wasmedge_refheap_attach : the attach hook of earlier releases, which
#                  always fails (see include/runtime/refheap.h).
#   - *::attachGlobal : the C++ attach calls that the two functions replace.
#                  They are not in the whitelist, so an export of one fails.
#   - wasm::*    : wasm-c-api C++ classes (C++-API spec); demangled and
#                  normalized so the whitelist is toolchain-agnostic:
#                  libc++ std::__1:: / libstdc++ std::__cxx11:: inline
#                  namespaces stripped; libstdc++'s "> >" between
#                  consecutive template brackets collapsed to ">>"
#                  (Xcode/libc++ produces the C++11+ no-space form).
# The awk pass also DROPs entries whose function lives in libstdc++
# internals (std::__): those leak as default-visibility instantiations
# whose template args touch wasm:: types, but the helpers themselves
# aren't part of our API.
NORMALIZE_AND_FILTER='
{
  while (gsub(/> >/, ">>") > 0) {}
  gsub(/std::__1::/, "std::")
  gsub(/std::__cxx11::/, "std::")
  if (/^(WasmEdge_|wasm_|wasm::|wasmedge_plugin_runtime_attach_v1$|wasmedge_refheap_attach$)|::attachGlobal\(/ && !/std::__/) print
}'

if [[ "$OSTYPE" == "msys" ]] || [[ "$OSTYPE" == "cygwin" ]]; then
    # wasm_* are dllexport'ed here too (see lib/api/wasm_c.cpp), so they are
    # filtered in alongside WasmEdge_*. The wasm::* C++ exports keep their MSVC
    # decoration in this branch and cannot be matched against the demangled
    # whitelist, so they only surface as "missing" warnings.
    # //EXPORTS instead of /EXPORTS due to shell escaping in CI
    if command -v dumpbin >/dev/null 2>&1; then
        dumpbin //EXPORTS "$LIB_PATH" 2>/dev/null | \
            awk '/^[[:space:]]*[0-9]+[[:space:]]+[0-9A-Fa-f]+[[:space:]]+[0-9A-Fa-f]+[[:space:]]+/ {print $4}' | \
            grep -E "^(WasmEdge|wasm_|wasmedge_plugin_runtime_attach_v1$|wasmedge_refheap_attach$)|attachGlobal@" | sort > "$TEMP_DIR/extracted.symbols"
    elif command -v objdump >/dev/null 2>&1; then
        info "dumpbin not found, using objdump as fallback..."
        objdump -p "$LIB_PATH" 2>/dev/null | \
            grep -E "^\s*\[[[:space:]]*[0-9]+\]" | \
            awk '{print $NF}' | \
            grep -E "^(WasmEdge|wasm_|wasmedge_plugin_runtime_attach_v1$|wasmedge_refheap_attach$)|attachGlobal@" | sort > "$TEMP_DIR/extracted.symbols"
    else
        error "Neither dumpbin nor objdump found. Make sure Visual Studio tools are in PATH or MinGW is installed"
        exit 1
    fi
elif [[ "$OSTYPE" == "darwin"* ]]; then
    if ! command -v nm >/dev/null 2>&1; then
        error "nm not found. Make sure Xcode Command Line Tools are installed"
        exit 1
    fi
    if ! command -v c++filt >/dev/null 2>&1; then
        error "c++filt not found. Make sure Xcode Command Line Tools are installed"
        exit 1
    fi

    debug "Extracting symbols from macOS dylib..."
    # nm emits Mach-O symbols with a leading underscore (C names) or double
    # underscore (mangled C++). c++filt eats the leading "__" while demangling
    # C++; the trailing sed strips the surviving single "_" on C symbols.
    nm -g "$LIB_PATH" 2>/dev/null | \
        awk '/^[0-9a-fA-F]+ [TBDWS] / {print $3}' | \
        c++filt | \
        sed -e 's/^_//' | \
        awk "$NORMALIZE_AND_FILTER" | \
        sort -u > "$TEMP_DIR/extracted.symbols"
else
    if ! command -v nm >/dev/null 2>&1; then
        error "nm not found. Install binutils package"
        exit 1
    fi
    if ! command -v c++filt >/dev/null 2>&1; then
        error "c++filt not found. Install binutils package"
        exit 1
    fi

    # Strip the version suffix (e.g. WasmEdge_Foo@@WASMEDGE_0.17 or
    # WasmEdge_Foo@WASMEDGE_0.16) so versioned symbols match the whitelist,
    # then de-duplicate the default and compat aliases of the same name.
    nm -D --defined-only "$LIB_PATH" 2>/dev/null | \
        awk '/^[0-9a-fA-F]+ [TBDW] / {sub(/@.*/, "", $3); print $3}' | \
        c++filt | \
        awk "$NORMALIZE_AND_FILTER" | \
        sort -u > "$TEMP_DIR/extracted.symbols"
fi

if [ ! -s "$TEMP_DIR/extracted.symbols" ]; then
    error "No WasmEdge symbols found in library. This might indicate:"
    echo "  1. Library was not built correctly" 1>&2
    echo "  2. Symbol extraction failed" 1>&2
    echo "  3. All symbols are hidden (check build configuration)" 1>&2
    exit 1
fi

sort "$WHITELIST_FILE" | tr -d '\r' > "$TEMP_DIR/whitelist_sorted.symbols"

grep -Fxv -f "$TEMP_DIR/whitelist_sorted.symbols" "$TEMP_DIR/extracted.symbols" \
    > "$TEMP_DIR/unexpected.symbols" 2>/dev/null || true

grep -Fxv -f "$TEMP_DIR/extracted.symbols" "$TEMP_DIR/whitelist_sorted.symbols" \
    > "$TEMP_DIR/missing.symbols" 2>/dev/null || true

EXTRACTED_COUNT=$(wc -l < "$TEMP_DIR/extracted.symbols" | tr -d ' ')
WHITELIST_COUNT=$(wc -l < "$TEMP_DIR/whitelist_sorted.symbols" | tr -d ' ')
UNEXPECTED_COUNT=$(wc -l < "$TEMP_DIR/unexpected.symbols" | tr -d ' ')
MISSING_COUNT=$(wc -l < "$TEMP_DIR/missing.symbols" | tr -d ' ')

debug "Extracted symbols: $EXTRACTED_COUNT"
debug "Whitelisted symbols: $WHITELIST_COUNT"
debug "Unexpected symbols: $UNEXPECTED_COUNT"
debug "Missing symbols: $MISSING_COUNT"

if [ "$UNEXPECTED_COUNT" -gt 0 ]; then
    echo "" 1>&2
    error "Found unexpected symbols exported by libwasmedge:"
    cat "$TEMP_DIR/unexpected.symbols" 1>&2
    echo "" 1>&2
    echo "These symbols should either be:" 1>&2
    echo "1. Added to the whitelist if they are intended public API" 1>&2
    echo "2. Made static or marked with hidden visibility if they are internal" 1>&2
    echo "" 1>&2
    exit 1
fi

if [ "$MISSING_COUNT" -gt 0 ]; then
    echo ""
    warn "Some whitelisted symbols were not found in the library:"
    cat "$TEMP_DIR/missing.symbols"
    echo ""
    echo "This might indicate:"
    echo "1. Symbols removed from the API (update whitelist)"
    echo "2. Conditional compilation excluding some symbols"
    echo "3. Platform-specific symbols not available on this build"
    echo ""
fi

info "Symbol exposure check passed - no unexpected symbols found!"

# Symbol versions exist only in the ELF shared library.
if [[ "$OSTYPE" != "linux-gnu"* ]]; then
    exit 0
fi

if [ ! -f "$VERSION_SCRIPT" ]; then
    error "Version script not found at $VERSION_SCRIPT"
    exit 1
fi

info "Checking symbol versions for libwasmedge..."

# Each function in a non-base node changed its signature and needs both the
# default `<name>@@<node>` and the compat alias `<name>@<base>`.
awk '
  /^WASMEDGE_[0-9.]+ *\{/ { Node = $1; if (Base == "") Base = Node; next }
  /^}/ { Node = ""; next }
  /global:/ { Global = 1; next }
  /local:/ { Global = 0; next }
  Node != Base && Global && /^[[:space:]]+WasmEdge_[A-Za-z0-9_]+;/ {
    gsub(/[[:space:];]/, "")
    print $0 "@@" Node
    print $0 "@" Base
  }' "$VERSION_SCRIPT" | LC_ALL=C sort -u > "$TEMP_DIR/versioned_expected.symbols"

nm -D --defined-only --with-symbol-versions "$LIB_PATH" 2>/dev/null | \
    awk '/^[0-9a-fA-F]+ [TBDW] / {print $3}' | \
    LC_ALL=C sort -u > "$TEMP_DIR/versioned_extracted.symbols"

LC_ALL=C comm -23 "$TEMP_DIR/versioned_expected.symbols" \
    "$TEMP_DIR/versioned_extracted.symbols" > "$TEMP_DIR/versioned_missing.symbols"

debug "Expected versioned symbols: $(wc -l < "$TEMP_DIR/versioned_expected.symbols" | tr -d ' ')"

if [ -s "$TEMP_DIR/versioned_missing.symbols" ]; then
    echo "" 1>&2
    error "Missing versioned symbols required by lib/api/libwasmedge.lds:"
    cat "$TEMP_DIR/versioned_missing.symbols" 1>&2
    echo "Older consumers fail to load; see SYMBOL_CHECKING.md." 1>&2
    exit 1
fi

info "Symbol version check passed!"

# Debuggers find the GDB JIT interface only if the library exports it.
info "Checking debugger exports for libwasmedge..."
nm --defined-only "$LIB_PATH" 2>/dev/null | awk '{print $NF}' | \
    LC_ALL=C sort -u > "$TEMP_DIR/defined.symbols" || true
nm -D --defined-only "$LIB_PATH" 2>/dev/null | \
    awk '{sub(/@.*/, "", $NF); print $NF}' | \
    LC_ALL=C sort -u > "$TEMP_DIR/dynamic.symbols"
JIT_DEBUG_FOUND=0
for Symbol in __jit_debug_descriptor __jit_debug_register_code; do
    if grep -Fxq "$Symbol" "$TEMP_DIR/dynamic.symbols"; then
        JIT_DEBUG_FOUND=$((JIT_DEBUG_FOUND + 1))
    elif grep -Fxq "$Symbol" "$TEMP_DIR/defined.symbols"; then
        error "libwasmedge defines $Symbol but does not export it"
        exit 1
    fi
done
if [ "$JIT_DEBUG_FOUND" -eq 1 ]; then
    error "libwasmedge exports only one of the GDB JIT interface symbols"
    exit 1
fi

info "Debugger export check passed!"
exit 0
