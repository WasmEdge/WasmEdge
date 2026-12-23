#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

set -euo pipefail

if [[ $# -lt 3 ]]; then
  echo "Usage: $0 <wasmedgec> <input.wasm> <output-dir> [compiler-options...]" >&2
  exit 1
fi

canonicalize() {
  local path=$1
  local directory
  local filename
  directory=$(dirname "$path")
  filename=$(basename "$path")
  printf '%s/%s\n' "$(cd "$directory" && pwd -P)" "$filename"
}

# Make a path from "command -v" absolute, because a relative PATH entry no
# longer works after the script changes to the staging directory.
absolute_command() {
  if [[ $1 == */* && $1 != /* ]]; then
    canonicalize "$1"
  else
    printf '%s\n' "$1"
  fi
}

if [[ $1 == */* ]]; then
  if [[ ! -x $1 ]]; then
    echo "Error: wasmedgec is not executable: $1" >&2
    exit 1
  fi
  wasmedgec=$(canonicalize "$1")
elif ! wasmedgec=$(command -v -- "$1"); then
  echo "Error: wasmedgec command not found: $1" >&2
  exit 1
else
  wasmedgec=$(absolute_command "$wasmedgec")
fi

if [[ ! -f $2 || ! -r $2 ]]; then
  echo "Error: input is not a readable file: $2" >&2
  exit 1
fi
input=$(canonicalize "$2")
output_dir=$3
shift 3
compiler_options=("$@")

require_tool() {
  local path
  if ! path=$(command -v "$1"); then
    echo "Error: $1 command not found" >&2
    return 1
  fi
  absolute_command "$path"
}

llvm_readobj=$(require_tool llvm-readobj)
llvm_objdump=$(require_tool llvm-objdump)
perl=$(require_tool perl)

# Check the name before creating the parent, so a rejected path changes
# nothing. Resolve the parent, so "alias" and "alias/" name the same entry.
output_name=$(basename -- "$output_dir")
if [[ $output_name == . || $output_name == .. || $output_name == / ]]; then
  echo "Error: output path must end in a directory name: $output_dir" >&2
  exit 1
fi
parent=$(dirname -- "$output_dir")
mkdir -p -- "$parent"
parent=$(cd "$parent" && pwd -P)
output_dir=$parent/$output_name

if [[ -L $output_dir ]]; then
  echo "Error: output path is a symbolic link: $output_dir" >&2
  exit 1
fi
if [[ -e $output_dir && ! -d $output_dir ]]; then
  echo "Error: output path is not a directory: $output_dir" >&2
  exit 1
fi
if [[ -d $output_dir ]]; then
  shopt -s nullglob dotglob
  output_entries=("$output_dir"/*)
  shopt -u nullglob dotglob
  if (( ${#output_entries[@]} != 0 )); then
    echo "Error: output directory is not empty: $output_dir" >&2
    exit 1
  fi
fi

# Build the results in a private sibling directory and publish them with one
# rename. A failed run leaves the output path as it was, so it can be repeated.
staging=$(mktemp -d "$parent/.collect-aot-relocations.XXXXXX")
trap 'rm -rf -- "$staging"' EXIT
chmod 0700 "$staging"
default_mode=$(printf '%o' $((0777 & ~$(umask))))
cd "$staging"

"$wasmedgec" --dump ${compiler_options[@]+"${compiler_options[@]}"} "$input" output.aot.wasm
"$llvm_readobj" --file-headers --sections --symbols --relocations wasm.o > object.txt
"$llvm_objdump" -dr wasm.o > disassembly.txt
# Keep the mode of an existing empty directory. rename(2) replaces only an
# empty directory and never moves into one.
# shellcheck disable=SC2016 # The Perl program uses its own variables.
"$perl" -e '
  my ($from, $to, $mode) = @ARGV;
  my @old = lstat $to;
  $mode = @old ? $old[2] & 07777 : oct $mode;
  chmod($mode, $from) or die "chmod: $!\n";
  rename($from, $to) or do {
    my $error = $!;
    chmod(0700, $from);
    die "Error: cannot publish $to: $error\n";
  };
' "$staging" "$output_dir" "$default_mode"
