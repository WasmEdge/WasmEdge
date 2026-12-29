#!/bin/bash
# Helper functions for installer tests

# Verify installed version matches expected version
verify_version() {
  local expected=$1
  local installed=$(~/.wasmedge/bin/wasmedge --version | grep -Eo '[0-9]+\.[0-9]+\.[0-9]+' | head -1)
  echo "Installed version: $installed"

  if [ "$installed" = "$expected" ]; then
    echo "✓ Version matches: $installed"
  else
    echo "✗ Version mismatch: expected $expected, got $installed"
    exit 1
  fi
}

# Verify plugin file exists
verify_plugin() {
  local plugin_file=$1
  if ls ~/.wasmedge/plugin/ | grep -q "$plugin_file"; then
    echo "✓ Plugin found: $plugin_file"
  else
    echo "✗ Plugin not found: $plugin_file"
    exit 1
  fi
}

verify_shell_config() {
  local project="$1"
  local want_change="$2"
  local config=""

  for f in .profile .bashrc .bash_profile .zshrc .zsh_profile .zshenv; do
    if ! [ -f "$HOME/$f" ]; then
      continue
    elif grep -Fq "$project/env" "$HOME/$f"; then
      config="$f"
      break
    fi
  done

  if [ "$want_change" = "1" ]; then
    if [ -z "$config" ]; then
      echo "✗ Want change but got none"
      exit 1
    fi
    echo "✓ shell configured"
  else
    if [ -n "$config" ]; then
      echo "✗ Want no change but got $config"
      exit 1
    fi
    echo "✓ --no-modify-shell-profile works"
  fi
}

verify_spaced_install_prefix() {
  local python_cmd="$1"
  local test_dir prefix old_file install_output
  test_dir=$(mktemp -d) || return 1
  prefix="$test_dir/WasmEdge with spaces"
  old_file="$prefix/old-install-marker"
  mkdir -p "$prefix" && touch "$old_file" || return 1
  printf '# Please keep the installed file list\n#%s\n' "$old_file" > "$prefix/env" || return 1

  if ! install_output=$("$python_cmd" utils/install.py --no-modify-shell-profile -p "$prefix" 2>&1); then
    printf '%s\n' "$install_output"
    return 1
  fi
  printf '%s\n' "$install_output"
  printf '%s\n' "$install_output" | grep -F 'WasmEdge Successfully installed' > /dev/null || return 1
  printf '%s\n' "$install_output" | grep -Fx "source '$prefix/env'" > /dev/null || return 1
  if [ -e "$old_file" ]; then
    echo "Previous installation was not removed: $old_file"
    return 1
  fi
  verify_shell_config "$prefix" 0
  bash utils/uninstall.sh -q -V -p "$prefix"
}
