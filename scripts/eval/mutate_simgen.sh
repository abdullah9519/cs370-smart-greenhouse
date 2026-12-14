#!/bin/sh
# mutate_simgen.sh - mutation check for gh_simgen (B1.3). Owner: Abdullah.
#
# Do the tests notice when the generator is wrong? Each mutation below
# changes ONE thing in src/sim/simgen.c (a bug someone could plausibly
# write). The script rebuilds and runs test_simgen for each one:
#   KILLED   = the tests failed: they catch this bug (good)
#   SURVIVED = the tests still pass: they do NOT catch it (a test gap)
#
# It works on a copy of the repository in a temp directory; the working tree
# is never modified. Run it where `make test` works (Linux Docker for the
# Linux-only test). Exit status 0 only if every mutation is KILLED.
#
# Usage: sh scripts/eval/mutate_simgen.sh [repo-dir]
set -u
REPO=${1:-$(cd "$(dirname "$0")/../.." && pwd)}
WORK=$(mktemp -d "${TMPDIR:-/tmp}/gh_mutate.XXXXXX") || exit 1
trap 'rm -rf "$WORK"' EXIT INT TERM

(cd "$REPO" && tar cf - --exclude=./build --exclude=./.git .) | (cd "$WORK" && tar xf -) || exit 1
cd "$WORK" || exit 1
BUILD="build/tests/test_simgen build/bin/gh_simgen"
if ! make -s $BUILD >/dev/null 2>&1; then
    echo "baseline build failed"
    exit 1
fi
if ! ./build/tests/test_simgen >/dev/null 2>&1; then
    echo "baseline test_simgen fails: fix the tests before mutating"
    exit 1
fi

F=src/sim/simgen.c
cp "$F" "$F.orig"
killed=0
survived=0
broken=0

# mutate NAME OLD NEW: replace the one line fragment OLD by NEW (literal
# text, passed through the environment so no escapes are interpreted).
mutate() {
    n=$(grep -c -F -- "$2" "$F.orig")
    if [ "$n" != 1 ]; then
        echo "NOT APPLIED ($n matches)  $1"
        broken=$((broken + 1))
        return
    fi
    O="$2" N="$3" awk '{ o = ENVIRON["O"]; i = index($0, o);
        if (i) $0 = substr($0, 1, i - 1) ENVIRON["N"] substr($0, i + length(o)); print }' \
        "$F.orig" >"$F"
    if ! make -s $BUILD >/dev/null 2>&1; then
        echo "INVALID (does not build) $1"
        broken=$((broken + 1))
    elif ./build/tests/test_simgen >/dev/null 2>&1; then
        echo "SURVIVED                 $1"
        survived=$((survived + 1))
    else
        echo "KILLED                   $1"
        killed=$((killed + 1))
    fi
}

mutate "M1 fault label window closed [start, end]" \
    '            sim_event_active(&ev[i], t_s))' \
    '            (t_s >= ev[i].start_s && t_s <= ev[i].end_s))'
mutate "M2 a row is written for a missing sample" \
    '        if (rc == 1) {' \
    '        if (rc >= 0) {'
mutate "M3 seq advances on a missing sample" \
    '            st->missing[s]++;' \
    '            st->missing[s]++; seq[s]++;'
mutate "M4 measurements.csv loses its SIMULATED label" \
    '"# SIMULATED measurements from gh_simgen' \
    '"# measurements from gh_simgen'
mutate "M5 truth soil taken from the soil measurement" \
    'fmt_d(env.soil_pct, v[0], sizeof v[0]);' \
    'fmt_d(rc == 1 && s == 0 ? m.soil_pct : env.soil_pct, v[0], sizeof v[0]);'
mutate "M6 slot time off by one slot" \
    'uint64_t ti = next_k[i] * step[i];' \
    'uint64_t ti = (next_k[i] + 1) * step[i];'
mutate "M7 a write error is ignored (success returned)" \
    '    if (!ok) {' \
    '    if (0 && !ok) {'
mutate "M8 failed dataset not cleaned up" \
    '        remove_tmp(tmp);' \
    '        if (0) remove_tmp(tmp);'
mutate "M9 meta.txt loses complete=1" \
    'rc |= out_printf(o, "complete=1\n");' \
    'rc |= 0;'
mutate "M10 t_sample_ns ignores the epoch" \
    'm.t_sample_ns = c->epoch_real_ns + t * 1000000ull / c->speed;' \
    'm.t_sample_ns = t * 1000000ull / c->speed;'
mutate "M11 reader accepts a non-SIMULATED backend" \
    'if (strcmp(f[5], gh_backend_name(GH_BACKEND_SIM)) != 0) {' \
    'if (0) {'
mutate "M12 equal times: sensor tie order reversed" \
    'if (ti < c->duration_ms && (s < 0 || ti < t)) {' \
    'if (ti < c->duration_ms && (s < 0 || ti <= t)) {'
mutate "M13 offline --events accepts rejected lines" \
    'if (ev.st.invalid || ev.st.rejected) {' \
    'if (ev.st.invalid) {'
mutate "M14 existing output directory is not refused" \
    'if (lstat(c->out_dir, &sb) == 0) {' \
    'if (lstat(c->out_dir, &sb) == 0 && 0) {'

cp "$F.orig" "$F"
echo "mutations: $killed killed, $survived survived, $broken not applied or not building"
[ "$survived" -eq 0 ] && [ "$broken" -eq 0 ]
