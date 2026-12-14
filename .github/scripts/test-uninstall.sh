#!/bin/bash
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/../.."

TEST_ROOT=$(mktemp -d)
trap 'rm -rf -- "$TEST_ROOT"' EXIT

mkdir -p "$TEST_ROOT/home"

setup_fixture() {
    PREFIX="$TEST_ROOT/$1"

    mkdir -p "$PREFIX/bin"
    touch "$PREFIX/bin/wasmedge"

    printf '# Please do not edit\n#%s\n' \
        "$PREFIX/bin/wasmedge" > "$PREFIX/env"

    printf 'export DUMMY_VAR=1\nsource "%s/env"\n' \
        "$PREFIX" > "$TEST_ROOT/home/.bashrc"

    cp "$TEST_ROOT/home/.bashrc" "$TEST_ROOT/original"
}

run_uninstaller() {
    HOME="$TEST_ROOT/home" \
    __HOME__="$TEST_ROOT/home" \
    SHELL=/bin/bash \
    bash utils/uninstall.sh -p "$PREFIX" "$@"
}

# Test cancellation
setup_fixture cancelled
printf 'n\n' | run_uninstaller

test -f "$PREFIX/bin/wasmedge"
test -f "$PREFIX/env"
cmp "$TEST_ROOT/original" "$TEST_ROOT/home/.bashrc"

echo "[PASS] Cancelled uninstallation"

# Test normal uninstallation
setup_fixture confirmed
printf 'y\n' | run_uninstaller

test ! -e "$PREFIX/bin/wasmedge"
test ! -e "$PREFIX/env"
test "$(cat "$TEST_ROOT/home/.bashrc")" = "export DUMMY_VAR=1"

echo "[PASS] Normal uninstallation"

# Test quick uninstallation
setup_fixture quick
run_uninstaller -q

test ! -e "$PREFIX/bin/wasmedge"
test ! -e "$PREFIX/env"
test "$(cat "$TEST_ROOT/home/.bashrc")" = "export DUMMY_VAR=1"

echo "[PASS] Quick uninstallation"

# Test optional directory cancellation
setup_fixture .wasmedge
printf 'y\nn\nn\n' | run_uninstaller

test ! -e "$PREFIX/bin/wasmedge"
test ! -e "$PREFIX/env"
test -d "$PREFIX/bin"
test "$(cat "$TEST_ROOT/home/.bashrc")" = "export DUMMY_VAR=1"

echo "[PASS] Optional directory cancellation"

echo "All uninstall tests passed"
