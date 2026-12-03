#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

set -euo pipefail

build=${1:?usage: package_wasi_crypto.sh <build directory> <output plugin> <OpenSSL prefix> [--test]}
output=${2:?missing output plugin}
prefix=${3:?missing OpenSSL prefix}
stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT

fail() {
  echo "wasi_crypto: $*" >&2
  exit 1
}

object=plugins/wasi_crypto/CMakeFiles/wasmedgePluginWasiCrypto.dir/ctx.cpp.o
header=$(ninja -C "$build" -t deps "$object" | awk '/\/openssl\/opensslv[.]h$/ {sub(/^[[:space:]]+/, ""); print}')
[[ "$header" -ef "$prefix/include/openssl/opensslv.h" ]] || fail "unexpected OpenSSL header: $header"
if ! grep -Eq '^#[[:space:]]*define[[:space:]]+OPENSSL_VERSION_MAJOR[[:space:]]+3$' "$header" ||
   ! grep -Eq '^#[[:space:]]*define[[:space:]]+OPENSSL_VERSION_MINOR[[:space:]]+5$' "$header"; then
  fail "expected OpenSSL 3.5 headers in $prefix"
fi

cmake --install "$build/plugins/wasi_crypto" --prefix "$stage/install"
cp "$stage/install"/*/wasmedge/"${output##*/}" "$output"
case $(uname -s) in
  Linux)
    core=libwasmedge.so.0
    dynamic=$(readelf -dW "$output")
    echo "$dynamic"
    deps=$(awk '/\(NEEDED\)/ && /lib(ssl|crypto)[.]/ {print $NF}' <<< "$dynamic")
    [[ "$deps" == '[libcrypto.so.3]' ]] || fail "unexpected OpenSSL dependencies: $deps"
    rpath=$(awk '/\((RUNPATH|RPATH)\)/ {print $NF}' <<< "$dynamic")
    [[ "$rpath" == "[\$ORIGIN]" ]] || fail "unexpected runtime search path: $rpath"
    versions=$(readelf -VW "$output" | awk '/Name: OPENSSL_/ {print $3}' | sort -u)
    unexpected=$(grep -Ev '^OPENSSL_3[.][0-5][.][0-9]+$' <<< "$versions" || true)
    [[ -n "$versions" && -z "$unexpected" ]] || fail "unexpected OpenSSL symbol versions: $versions"
    ;;
  Darwin)
    core=libwasmedge.0.dylib
    dependencies() {
      otool -L "$output" | awk 'NR > 1 && $1 ~ /\/lib(crypto|ssl)[.]/ {print $1}'
    }
    crypto=$(dependencies)
    [[ "$crypto" == */libcrypto.3.dylib && "$crypto" != *$'\n'* ]] ||
      fail "unexpected OpenSSL dependencies: $crypto"
    paths=(/opt/homebrew/opt/openssl@3/lib /usr/local/opt/openssl@3/lib)
    if [[ $(uname -m) == x86_64 ]]; then
      paths=("${paths[1]}" "${paths[0]}")
    fi
    install_name_tool -change "$crypto" @rpath/libcrypto.3.dylib \
      -add_rpath "${paths[0]}" -add_rpath "${paths[1]}" "$output"
    codesign --force --sign - "$output"
    codesign --verify "$output"
    [[ $(dependencies) == @rpath/libcrypto.3.dylib ]] || fail "invalid libcrypto install name"
    rpaths=$(otool -l "$output" | awk '$1 == "cmd" {rp = ($2 == "LC_RPATH")} rp && $1 == "path" {print $2}')
    [[ "$rpaths" == "$(printf '%s\n' "${paths[@]}")" ]] || fail "unexpected LC_RPATH: $rpaths"
    otool -L "$output"
    ;;
  *) fail "unsupported release platform: $(uname -s)" ;;
esac

LD_LIBRARY_PATH="$prefix/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" python3 - "$build/lib/api/$core" "$output" <<'PYLOAD'
import ctypes
import os
import sys

ctypes.CDLL(os.path.abspath(sys.argv[1]), mode=os.RTLD_GLOBAL)
ctypes.CDLL(os.path.abspath(sys.argv[2]), mode=os.RTLD_NOW)
PYLOAD

test_bin=test/plugins/wasi_crypto/wasiCryptoTests
if [[ ${4:-} == --test ]]; then
  runtime="$stage/runtime"
  mkdir -p "$runtime"/{plugins/wasi_crypto,lib/api,test/plugins/wasi_crypto}
  cp "$build/$test_bin" "$runtime/$test_bin"
  cp "$build/lib/api/$core" "$runtime/lib/api/"
  cp "$output" "$runtime/plugins/wasi_crypto/"
  if [[ $(uname -s) == Linux ]]; then
    tar -czf "$build/wasi-crypto-runtime.tar.gz" -C "$runtime" .
    export LD_LIBRARY_PATH="$runtime/plugins/wasi_crypto:$runtime/lib/api:$prefix/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
  else
    export DYLD_LIBRARY_PATH="$runtime/plugins/wasi_crypto:$runtime/lib/api"
  fi
  cd "$runtime/test/plugins/wasi_crypto"
  ./wasiCryptoTests --gtest_output="xml:$stage/tests.xml"
  grep -q '<testcase name="KxMlKemRoundTrip"' "$stage/tests.xml" || fail "ML-KEM tests were not built"
  if grep -q '<skipped' "$stage/tests.xml"; then
    fail "tests were skipped with the OpenSSL 3.5 build runtime"
  fi
fi
