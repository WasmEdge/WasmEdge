#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

set -euo pipefail

prefix=${1:?usage: install-openssl-3.5.sh <absolute install prefix>}
if command -v dnf >/dev/null; then
  dnf install -y openssl3-devel
  mkdir -p "$prefix"
  ln -sfn /usr/include/openssl3 "$prefix/include"
  ln -sfn /usr/lib64/openssl3 "$prefix/lib"
else
  version=3.5.10
  sha256=809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03
  archive="openssl-$version.tar.gz"
  src=$(mktemp -d)
  trap 'rm -rf "$src"' EXIT
  cd "$src"
  curl -fsSL --retry 3 -o "$archive" \
    "https://github.com/openssl/openssl/releases/download/openssl-$version/$archive"
  echo "$sha256  $archive" | sha256sum --check
  tar -xzf "$archive"
  cd "openssl-$version"
  ./Configure shared no-tests --prefix="$prefix" --libdir=lib
  make -j"$(nproc)" build_sw
  make install_sw
  rm -f "$prefix/lib/libcrypto.a" "$prefix/lib/libssl.a"
fi
