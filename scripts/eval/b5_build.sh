#!/bin/sh
# b5_build.sh - build gh_simgen and gh_analyze for the B5 evaluation.
# Owner: Abdullah.
#
# Usage: sh scripts/eval/b5_build.sh OUTDIR
#   Puts gh_simgen and gh_analyze in OUTDIR/bin and writes OUTDIR/build_path
#   ("make" or "direct").
#
# First choice: the normal Makefile targets. If `make` fails (today it does:
# libgh.a contains every src/*/*.c, and src/hub/hub.c does not compile until
# the hub passes a config to analysis_init), compile the two binaries
# directly from ONLY the sources they need, with the Makefile's exact flags.
# The same C code runs either way; only the hub is left out.
set -eu
REPO=$(cd "$(dirname "$0")/../.." && pwd)
OUT=${1:?usage: b5_build.sh OUTDIR}
mkdir -p "$OUT/bin"
OUT=$(cd "$OUT" && pwd)
cd "$REPO"

# A private BUILD dir, so objects from another platform in build/ are never
# linked in.
MK="$OUT/mk"
if make -s BUILD="$MK" "$MK/bin/gh_simgen" "$MK/bin/gh_analyze" >"$OUT/make.log" 2>&1; then
    cp "$MK/bin/gh_simgen" "$MK/bin/gh_analyze" "$OUT/bin/"
    echo make >"$OUT/build_path"
    exit 0
fi

echo "b5_build: make failed (see $OUT/make.log); compiling the two tools directly" >&2
CFLAGS="-std=c17 -Wall -Wextra -Werror -O2 -g"
CPPFLAGS="-Iinclude -D_DEFAULT_SOURCE"
COMMON="src/common/crc32.c src/common/log.c src/common/msg.c"
SIM="src/analysis/vpd.c src/sim/sim_event.c src/sim/sim_model.c src/sim/sim_rng.c src/sim/sim_scenario.c src/sim/simgen.c"
SENS="src/sensors/evfile.c src/sensors/fileio.c src/sensors/simconf.c"
ANA="src/analysis/analysis.c src/analysis/astats.c src/analysis/diagnose.c src/analysis/inputs.c \
src/analysis/replay.c"
# shellcheck disable=SC2086
gcc $CPPFLAGS $CFLAGS -o "$OUT/bin/gh_simgen" src/sim/main_simgen.c $SIM $SENS $COMMON -lm
# shellcheck disable=SC2086
gcc $CPPFLAGS $CFLAGS -o "$OUT/bin/gh_analyze" src/analysis/main_analyze.c $ANA $SIM $SENS $COMMON -lm
echo direct >"$OUT/build_path"
