#!/bin/sh
# mutate_analysis.sh - mutation check for the analysis (B3). Owner: Abdullah.
#
# Do the tests notice when the analysis is wrong? Each mutation below
# changes ONE thing in src/analysis (a bug someone could plausibly write).
# The script rebuilds and runs the analysis tests for each one:
#   KILLED   = the tests failed: they catch this bug (good)
#   SURVIVED = the tests still pass: they do NOT catch it (a test gap)
#
# It works on a copy of the repository in a temp directory; the working tree
# is never modified. Run it where `make test` works (Linux Docker is the
# reference). Exit status 0 only if every mutation is KILLED.
#
# Usage: sh scripts/eval/mutate_analysis.sh [repo-dir]
set -u
REPO=${1:-$(cd "$(dirname "$0")/../.." && pwd)}
WORK=$(mktemp -d "${TMPDIR:-/tmp}/gh_mutate.XXXXXX") || exit 1
trap 'rm -rf "$WORK"' EXIT INT TERM

(cd "$REPO" && tar cf - --exclude=./build --exclude=./.git .) | (cd "$WORK" && tar xf -) || exit 1
cd "$WORK" || exit 1
TESTS="test_astats test_vpd test_analysis_stub test_analysis_inputs test_analysis_diag test_analysis_scenarios"
BUILD="build/bin/gh_analyze"
for t in $TESTS; do BUILD="$BUILD build/tests/$t"; done

run_tests() {
    for t in $TESTS; do
        ./build/tests/$t >/dev/null 2>&1 || return 1
    done
    return 0
}

if ! make -s $BUILD >/dev/null 2>&1; then
    echo "baseline build failed"
    exit 1
fi
if ! run_tests; then
    echo "baseline analysis tests fail: fix the tests before mutating"
    exit 1
fi

killed=0
survived=0
broken=0

# mutate FILE NAME OLD NEW: replace the one line fragment OLD by NEW in FILE
# (literal text, passed through the environment so no escapes are
# interpreted), rebuild, run the tests, restore FILE.
mutate() {
    F=$1
    n=$(grep -c -F -- "$3" "$F")
    if [ "$n" != 1 ]; then
        echo "NOT APPLIED ($n matches)  $2"
        broken=$((broken + 1))
        return
    fi
    cp "$F" "$F.orig"
    O="$3" N="$4" awk '{ o = ENVIRON["O"]; i = index($0, o);
        if (i) $0 = substr($0, 1, i - 1) ENVIRON["N"] substr($0, i + length(o)); print }' \
        "$F.orig" >"$F"
    if ! make -s $BUILD >/dev/null 2>&1; then
        echo "INVALID (does not build) $2"
        broken=$((broken + 1))
    elif run_tests; then
        echo "SURVIVED                 $2"
        survived=$((survived + 1))
    else
        echo "KILLED                   $2"
        killed=$((killed + 1))
    fi
    cp "$F.orig" "$F"
    rm -f "$F.orig"
}

D=src/analysis/diagnose.c
I=src/analysis/inputs.c
A=src/analysis/analysis.c
R=src/analysis/replay.c

mutate $D "M1 heat: no hysteresis (ALERT exits at the entry thresholds)" \
    '? (L >= TH_HEAT_ALERT_EXIT_LEAF_C && V >= TH_HEAT_ALERT_EXIT_VPD) ||' \
    '? (L >= TH_HEAT_ALERT_LEAF_C && V >= TH_HEAT_ALERT_VPD) ||'
mutate $D "M2 heat: no dwell (enter at once)" \
    'k_heat = {TH_HEAT_ENTER_S,' \
    'k_heat = {0,'
mutate $I "M3 stale: > instead of >= at the boundary" \
    'g_an.now_ns - ref >= limit)' \
    'g_an.now_ns - ref > limit)'
mutate $D "M4 heat: light ignored in leaf temperature" \
    'g_an.leaf_c = g_an.air_c + sun;' \
    'g_an.leaf_c = g_an.air_c;'
mutate $D "M5 heat: hot OR dry instead of hot AND dry" \
    ': (L >= TH_HEAT_ALERT_LEAF_C && V >= TH_HEAT_ALERT_VPD) || L >= TH_HEAT_EXTREME_C;' \
    ': (L >= TH_HEAT_ALERT_LEAF_C || V >= TH_HEAT_ALERT_VPD) || L >= TH_HEAT_EXTREME_C;'
mutate $D "M6 soil: demand ignores dry air (VPD)" \
    'bool demand_high = (g_an.climate_ok && g_an.leaf_vpd >= TH_DEMAND_VPD) ||' \
    'bool demand_high = (0) ||'
mutate $I "M7 spikes: Hampel floor 0 for soil" \
    'return TH_HAMPEL_SOIL;' \
    'return 0.0;'
mutate $I "M8 spikes: a level shift counted as a spike" \
    's->spike_pending = s->prev_accepted;' \
    's->spike_pending = true;'
mutate $I "M9 stuck: no exemption (night light / saturated soil)" \
    'if (stuck_exempt(s->id, v) || !same) {' \
    'if ((stuck_exempt(s->id, v) && 0) || !same) {'
mutate $I "M10 recovery: no holdoff (OK after the first good sample)" \
    'if (s->good_n >= TH_RECOVER_SAMPLES && t - s->good_t0 >= TH_RECOVER_S) {' \
    'if (1) {'
mutate $I "M11 health OK clears DOWN (process up taken as data)" \
    'if (st != GH_STATUS_FAULT || s->down)' \
    'if (st == GH_STATUS_OK) { s->down = false; s->issues &= ~GH_ISSUE_DOWN; update_state(s); return; } if (s->down)'
mutate $A "M12 backend: labeled REAL" \
    'g_an.backend = m->backend;' \
    'g_an.backend = GH_BACKEND_REAL;'
mutate $D "M13 heat: degraded flag never set" \
    'bool degraded = !g_an.light_ok || q < 1.0;' \
    'bool degraded = false;'
mutate $R "M14 replay: behaves differently when a truth file exists (leakage)" \
    'uint64_t lineno = 0, next_tick = 0;' \
    'uint64_t lineno = 0, next_tick = 0; { char tp[AREPLAY_PATH_MAX + 32]; snprintf(tp, sizeof tp, "%s/truth_env.csv", c->dataset); if (access(tp, F_OK) == 0) o->next_emit_ms = 1; }'
mutate $I "M15 climate drift: step not told apart from ramp" \
    'older >= TH_DRIFT_HALF_FRAC * slope && newer >= TH_DRIFT_HALF_FRAC * slope;' \
    '1;'
mutate $A "M16 time base ignores the speed" \
    'return (double)d * (double)g_an.cfg.speed / 1e9;' \
    'return (double)d / 1e9;'
mutate $I "M17 loss counted across a stale gap" \
    'if (gap < stale_ns(s) && !(s->issues & GAP_ISSUES)) {' \
    'if (1) {'
mutate $I "M18 soil events on raw readings (not the median)" \
    'soil_events(s, med, t);' \
    'soil_events(s, v[0], t);'
mutate $I "M19 watering at coarse spacing: no pre-jump reference (review C1)" \
    'if (s->have_shift_ref) {' \
    'if (0) {'
mutate $I "M20 spikes: a trend counted as a spike (no came-back rule)" \
    'fabs(v[c] - s->spike_med[c]) > TH_SPIKE_RETURN_FRAC * fabs(s->spike_dev[c]))' \
    'fabs(v[c] - s->spike_med[c]) > 1e300)'
mutate $I "M21 no startup grace (late sensor called STALE)" \
    'if (grace > limit)' \
    'if (0)'
mutate $I "M22 level change needs 5 readings (no 2-reading confirmation)" \
    'if (spike && s->have_last_rej) {' \
    'if (0) {'
mutate $D "M23 dwell not stretched to 2 readings at high speed" \
    'double m = TH_DWELL_READINGS * spacing_s;' \
    'double m = 0.0 * spacing_s;'
mutate $I "M24 drift: no significance test on the slope" \
    'f.slope >= TH_DRIFT_SIG * f.se;' \
    '1;'
mutate $D "M25 heat held across a gap keeps its dwell timers" \
    'as_fsm_hold(&g->fsm); /* heat: no dwell across the gap */' \
    '/* removed */'
mutate $I "M27 soil drift window not widened at high speed" \
    'double win = fmax(TH_DRIFT_SOIL_WIN_S, TH_DRIFT_WIN_READINGS * sp);' \
    'double win = TH_DRIFT_SOIL_WIN_S;'
mutate $I "M28 drying rate used however uncertain (no standard-error gate)" \
    'f.se * 3600.0 <= TH_SOIL_SLOPE_MAX_SE_H;' \
    '1;'
mutate $I "M29 spikes: 30 min window only (none counted at speed 200)" \
    'double win = fmax(TH_SPIKE_WINDOW_S, TH_SPIKE_WIN_READINGS * sp);' \
    'double win = fmax(TH_SPIKE_WINDOW_S, 0.0 * sp);'
mutate $D "M26 soil escalates on the old level while a jump is in doubt" \
    'if (so->in_doubt) /* a jump' \
    'if (0) /* a jump'

echo "mutations: $killed killed, $survived survived, $broken not applied or not building"
[ "$survived" -eq 0 ] && [ "$broken" -eq 0 ]
