#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors
#
# Set up the armhf packages of the ARMv7 workflow on an Ubuntu 24.04 amd64
# container.
#
# Usage: setup-armhf.sh build|runtime
#   build    Install the cross toolchain and the armhf libraries that the
#            cross build links against.
#   runtime  Install QEMU and the armhf libraries that the cross-built tests
#            load, and link them into the QEMU sysroot.
#
# The armhf packages cannot be installed with apt-get:
# 1. noble-security ships newer Multi-Arch:same versions for amd64, such as
#    libgcc-s1 or libtinfo6, that conflict with the older armhf versions on
#    noble-ports.
# 2. The postinst of python3-minimal:armhf runs an armhf binary.
# The script downloads these packages and extracts them into / without
# running their maintainer scripts. The cross toolchain packages provide the
# armhf C and C++ runtime libraries.

set -euo pipefail

if [ "$#" -ne 1 ]; then
  echo "Usage: $0 build|runtime" >&2
  exit 1
fi
MODE="$1"

add_armhf_sources() {
  dpkg --add-architecture armhf
  if [ -f /etc/apt/sources.list.d/ubuntu.sources ] &&
    ! grep -q '^Architectures: amd64' /etc/apt/sources.list.d/ubuntu.sources; then
    sed -i '/^Types:/a Architectures: amd64' /etc/apt/sources.list.d/ubuntu.sources
  fi
  printf 'Types: deb\nURIs: http://ports.ubuntu.com/ubuntu-ports\nSuites: noble noble-updates\nComponents: main universe\nArchitectures: armhf\nSigned-By: /usr/share/keyrings/ubuntu-archive-keyring.gpg\n' \
    > /etc/apt/sources.list.d/armhf-ports.sources
  apt-get update
}

# Download the packages and extract them into / without maintainer scripts.
extract_packages() (
  dir=$(mktemp -d)
  trap 'rm -rf "${dir}"' EXIT
  cd "${dir}"
  apt-get download "$@"
  for deb in ./*.deb; do
    dpkg-deb -x "${deb}" /
  done
)

case "${MODE}" in
build)
  add_armhf_sources
  apt-get install -y --no-install-recommends \
    cmake g++ dpkg-dev make \
    gcc-arm-linux-gnueabihf g++-arm-linux-gnueabihf
  # The linker needs libbsd0 and libmd0 to resolve libedit.so.2, and libicu74
  # and liblzma5 to resolve libxml2.so.2, when it links against libLLVM.
  extract_packages \
    zlib1g-dev:armhf zlib1g:armhf libzstd-dev:armhf libzstd1:armhf \
    libffi-dev:armhf libffi8:armhf libxml2-dev:armhf libxml2:armhf \
    libicu74:armhf liblzma5:armhf \
    libedit-dev:armhf libedit2:armhf libbsd0:armhf libmd0:armhf \
    libncurses-dev:armhf libncurses6:armhf libncursesw6:armhf \
    libtinfo6:armhf \
    llvm-20-dev:armhf llvm-20:armhf llvm-20-runtime:armhf \
    llvm-20-linker-tools:armhf libllvm20:armhf libclang-cpp20:armhf \
    liblld-20-dev:armhf liblld-20:armhf lld-20:armhf
  ;;
runtime)
  add_armhf_sources
  apt-get install -y --no-install-recommends \
    qemu-user-static tar wabt \
    libc6-armhf-cross libstdc++6-armhf-cross \
    libgcc-s1-armhf-cross libatomic1-armhf-cross
  # The LLVM and LLD runtime libraries and their dependency closure. They
  # land in /usr/lib/arm-linux-gnueabihf, where LD_LIBRARY_PATH and the
  # sysroot links below find them without postinst or ldconfig.
  extract_packages \
    libllvm20:armhf liblld-20:armhf \
    libedit2:armhf libbsd0:armhf libmd0:armhf libtinfo6:armhf \
    libffi8:armhf libxml2:armhf libicu74:armhf liblzma5:armhf \
    libzstd1:armhf zlib1g:armhf
  # With -L /usr/arm-linux-gnueabihf, QEMU prepends the sysroot to absolute
  # guest paths. The kernel resolves these links, so they can point outside
  # the sysroot.
  mkdir -p /usr/arm-linux-gnueabihf/usr/lib /usr/arm-linux-gnueabihf/lib
  ln -sfn /usr/lib/arm-linux-gnueabihf \
    /usr/arm-linux-gnueabihf/usr/lib/arm-linux-gnueabihf
  ln -sfn /lib/arm-linux-gnueabihf \
    /usr/arm-linux-gnueabihf/lib/arm-linux-gnueabihf
  ;;
*)
  echo "Unknown mode: ${MODE}" >&2
  exit 1
  ;;
esac
