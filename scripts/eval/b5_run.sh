#!/bin/sh
# b5_run.sh - B5 detection-accuracy evaluation driver. Owner: Abdullah.
# Everything it produces is derived from SIMULATED data.
#
# Usage (normally through scripts/eval/b5_docker.sh, inside gcc:14):
#   sh scripts/eval/b5_run.sh
# Needs: gcc, make, python3 with matplotlib (plots only).
#
# Steps:
#   1. build gh_simgen + gh_analyze (b5_build.sh)       -> build/eval/tools
#   2. for every (scenario, seed, speed): gh_simgen dataset, gh_analyze
#      decisions, naive baseline decisions               -> build/eval/{ds,dec,base}
#   3. score against the truth files                     -> eval/b5/*.csv, eval/b5/raw/
#   4. plots and SUMMARY.md, generated from those CSVs   -> eval/b5/plots, eval/b5/SUMMARY.md
# gh_analyze and the baseline read only measurements.csv (+ meta.txt keys);
# only the scorer opens the truth files.
set -eu
export PYTHONDONTWRITEBYTECODE=1 # no __pycache__ in the tree
REPO=$(cd "$(dirname "$0")/../.." && pwd)
cd "$REPO"
EV=scripts/eval
WORK=build/eval
OUT=eval/b5

# The grid (B5_SEEDS / B5_SPEEDS override it for quick trials only).
# Seeds 101-110 are held out: seeds 1-15 were used while tuning (ANALYSIS.md §9).
SCENARIOS="normal lowlight overwater drought heat combined dropout missing stuck spike drift recovery"
# Held-out faults on the normal scenario: smaller/other-direction faults than the
# ones the thresholds were designed around (ANALYSIS.md §11), and faults that push
# a reading TOWARD a plant alarm (soil down, temperature up).
HELDOUT="ho_drift_slow ho_drift_down ho_light_stuck_night ho_loss60 ho_spike_soil_down ho_spike_climate_up ho_drift_climate_up"
SEEDS=${B5_SEEDS:-"101 102 103 104 105 106 107 108 109 110"}
SPEEDS=${B5_SPEEDS:-"10 60 200"}
HOURS=72
EVERY_S=60

rm -rf "$WORK/ds" "$WORK/dec" "$WORK/base" "$OUT"
mkdir -p "$WORK/ds" "$WORK/dec" "$WORK/base" "$OUT/raw" "$OUT/plots"

sh "$EV/b5_build.sh" "$WORK/tools"
SIMGEN="$WORK/tools/bin/gh_simgen"
ANALYZE="$WORK/tools/bin/gh_analyze"

MANIFEST="$WORK/manifest.tsv"
printf 'run_id\tlabel\tscenario\tseed\tspeed\tevents\tgen_rc\tana_rc\tbase_rc\n' >"$MANIFEST"

one_run() { # label scenario events_file_or_dash seed speed
    id="$1_s$4_x$5"
    ds="$WORK/ds/$id"
    ev=""
    [ "$3" = - ] || ev="--events $3"
    # shellcheck disable=SC2086
    "$SIMGEN" --scenario "$2" --seed "$4" --hours "$HOURS" --speed "$5" $ev --out "$ds" \
        >"$WORK/ds/$id.log" 2>&1 && g=0 || g=$?
    a=- b=-
    if [ "$g" = 0 ]; then
        "$ANALYZE" --dataset "$ds" --out "$WORK/dec/$id.csv" --every-s "$EVERY_S" \
            >"$WORK/dec/$id.log" 2>&1 && a=0 || a=$?
        python3 "$EV/b5_baseline.py" "$ds" "$WORK/base/$id.csv" && b=0 || b=$?
    fi
    printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$id" "$1" "$2" "$4" "$5" "$3" "$g" "$a" "$b" >>"$MANIFEST"
}

n=0
for speed in $SPEEDS; do
    for seed in $SEEDS; do
        for sc in $SCENARIOS; do
            one_run "$sc" "$sc" - "$seed" "$speed"
            n=$((n + 1))
        done
        for ho in $HELDOUT; do
            one_run "$ho" normal "$EV/b5_events/$ho.txt" "$seed" "$speed"
            n=$((n + 1))
        done
    done
    echo "b5_run: speed $speed done ($n runs so far)"
done

{
    echo "# SIMULATED B5 evaluation configuration (all data synthesized by gh_simgen; NOT real measurements)"
    echo "scenarios=$SCENARIOS"
    echo "heldout=$HELDOUT"
    echo "heldout_base=normal"
    echo "seeds=$SEEDS"
    echo "speeds=$SPEEDS"
    echo "hours=$HOURS"
    echo "every_s=$EVERY_S"
    echo "runs=$n"
    echo "build_path=$(cat "$WORK/tools/build_path")"
    echo "git_rev=${GIT_REV:-unknown}"
    echo "git_dirty=${GIT_DIRTY:-unknown}"
    echo "platform=$(uname -sm)"
    echo "gcc=$(gcc -dumpfullversion)"
    echo "python=$(python3 -c 'import platform; print(platform.python_version())')"
    echo "matplotlib=$(python3 -c 'import matplotlib; print(matplotlib.__version__)' 2>/dev/null || echo none)"
} >"$OUT/config.txt"

python3 "$EV/b5_selftest.py"
python3 "$EV/b5_score.py" "$WORK" "$OUT"
[ "${B5_SCORE_ONLY:-0}" = 1 ] && exit 0
python3 "$EV/b5_plot.py" "$OUT"
python3 "$EV/b5_summary.py" "$OUT"
echo "b5_run: done; results in $OUT"
