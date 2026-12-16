#!/bin/sh
# b4_cli_check.sh - build and test greenhousectl (B4) on its own.
# Owner: Abdullah.
#
# Usage: sh scripts/eval/b4_cli_check.sh OUTDIR [GOAL...]
#   GOAL is any of: test asan memcheck (default: test).
#   Builds OUTDIR/greenhousectl and runs tests/test_cli.c through the
#   Makefile's own rules and flags.
#
# Why: the full `make` fails while src/hub/hub.c still calls analysis_init()
# without the B3 config (Awwad's fix in progress), and libgh.a contains every
# src/*/*.c. The CLI needs neither the hub nor the supervisor, so this
# overrides the Makefile's source lists to leave those two directories out.
# Nothing else changes: same compiler flags, same rules, same targets. Once
# hub.c compiles, the plain `make test asan memcheck` runs test_cli as well.
set -eu
REPO=$(cd "$(dirname "$0")/../.." && pwd)
OUT=${1:?usage: b4_cli_check.sh OUTDIR [test|asan|memcheck ...]}
shift
[ $# -gt 0 ] || set -- test
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
cd "$REPO"

LIB_SRC=$(ls src/*/*.c | grep -v '/main_' | grep -v -e '^src/hub/' -e '^src/supervisor/' | tr '\n' ' ')

echo "== b4_cli_check: library sources (hub and supervisor left out):"
echo "   $LIB_SRC"
# shellcheck disable=SC2086
make --no-print-directory BUILD="$OUT" LIB_SRC="$LIB_SRC" \
    BIN_SRC=src/cli/main_greenhousectl.c TEST_SRC=tests/test_cli.c \
    "$OUT/greenhousectl" "$@"
