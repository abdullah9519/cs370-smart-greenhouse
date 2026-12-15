#!/usr/bin/env bash
# run_soak.sh RUN_DIR HOURS - start an unattended soak run. Owner: Awwad.
#
# Builds nothing: uses build/bin from a clean, committed tree, so the
# supervisor's startup line carries a real git hash. Starts gh_supervisor
# (--new-run) and scripts/soak/inject.py, both under setsid + nohup so they
# survive logout. inject.py runs the fault schedule and ends the run with a
# SIGTERM to the supervisor at HOURS (the supervisor never stops by itself).
#
# Env:
#   SOAK_COMPRESS=N    speed N and every schedule wall time divided by N
#                      (default 1 = the real run; make soakcheck uses 120)
#   SOAK_HB_SEC=S      supervisor heartbeat interval (default 60)
#   SOAK_ALLOW_DIRTY=1 development only: run on a dirty tree. The run is
#                      marked dirty=yes and check_soak.py always fails it.
#
# All data in the run is SIMULATED (backend SIM); the logs say so.
set -euo pipefail

die() { echo "run_soak: ERROR: $*" >&2; exit 2; }
warn() { echo "run_soak: WARN: $*" >&2; }

[ $# -eq 2 ] || die "usage: run_soak.sh RUN_DIR HOURS"
RUN_DIR=$1
HOURS=$2
[[ $HOURS =~ ^[1-9][0-9]{0,4}$ ]] || die "HOURS must be an integer 1..99999 (got '$HOURS')"
COMPRESS=${SOAK_COMPRESS:-1}
[[ $COMPRESS =~ ^[1-9][0-9]{0,3}$ ]] && [ "$COMPRESS" -le 3600 ] ||
    die "SOAK_COMPRESS must be an integer 1..3600 (got '$COMPRESS')"
HB_SEC=${SOAK_HB_SEC:-60}
[[ $HB_SEC =~ ^[1-9][0-9]{0,3}$ ]] && [ "$HB_SEC" -le 3600 ] ||
    die "SOAK_HB_SEC must be an integer 1..3600 (got '$HB_SEC')"

REPO=$(cd "$(dirname "$0")/../.." && pwd)
BIN=$REPO/build/bin
cd "$REPO"

# ---- the tree and the binaries must be what the hash says
HEAD=$(git rev-parse --short=12 HEAD) || die "not a git tree"
DIRTY=no
if [ -n "$(git status --porcelain)" ]; then
    if [ "${SOAK_ALLOW_DIRTY:-0}" = 1 ]; then
        DIRTY=yes
        warn "tree is dirty (SOAK_ALLOW_DIRTY=1): this run can never pass check_soak.py"
    else
        git status --porcelain >&2
        die "working tree is not clean; commit first (the startup line must carry a real hash)"
    fi
fi
for b in gh_supervisor gh_hub gh_sensor; do
    [ -x "$BIN/$b" ] || die "$BIN/$b missing: run make first"
done
STAMP=$(cat "$REPO/build/git_hash.stamp" 2>/dev/null) || die "build/git_hash.stamp missing: run make"
case $DIRTY:$STAMP in
    no:"$HEAD") ;;
    yes:"$HEAD"|yes:"$HEAD-dirty") ;;
    *) die "build/bin was built from '$STAMP', HEAD is '$HEAD': run make" ;;
esac

# ---- run dir: new or empty, absolute
mkdir -p "$RUN_DIR" || die "cannot create $RUN_DIR"
RUN_DIR=$(cd "$RUN_DIR" && pwd)
[ -z "$(ls -A "$RUN_DIR")" ] || die "$RUN_DIR is not empty (one run per directory)"
FS_TYPE=$(stat -f -c %T "$RUN_DIR") || die "stat -f $RUN_DIR failed"
case $FS_TYPE in
    nfs*) warn "$RUN_DIR is on $FS_TYPE: flock and fsync behave differently on NFS;" \
               "use a local disk, e.g. /tmp/\$USER-gh-soak-\$(date +%F)/run" ;;
esac
LOADAVG=$(cat /proc/loadavg)
START_NS=$(date +%s%N)
META=$RUN_DIR/soak_meta.txt
{
    echo "# soak_meta v1 (written by scripts/soak/run_soak.sh; data in this run is SIMULATED)"
    echo "backend=SIMULATED"
    echo "git_hash=$HEAD"
    echo "dirty=$DIRTY"
    echo "host=$(hostname)"
    echo "uname=$(uname -srm)"
    echo "user=$(id -un)"
    echo "start_iso=$(date -u -d "@${START_NS:0:-9}" +%Y-%m-%dT%H:%M:%SZ)"
    echo "start_ns=$START_NS"
    echo "hours=$HOURS"
    echo "compress=$COMPRESS"
    echo "speed=$COMPRESS"
    echo "hb_sec=$HB_SEC"
    echo "schedule=v1"
    echo "fs_type=$FS_TYPE"
    echo "loadavg_start=$LOADAVG"
    echo "python=$(python3 --version 2>&1)"
    echo "run_dir=$RUN_DIR"
    echo "bin_dir=$BIN"
} >"$META"

# ---- supervisor. In a script without job control a background job is not a
# process group leader, so setsid does not fork and $! is the supervisor.
GH_RUN_DIR=$RUN_DIR GH_SUP_HEARTBEAT_SEC=$HB_SEC \
    setsid nohup "$BIN/gh_supervisor" --new-run --speed "$COMPRESS" --hours "$HOURS" \
    </dev/null >"$RUN_DIR/supervisor.stdout" 2>&1 &
SUP_PID=$!
ok=0
for _ in $(seq 1 150); do
    if ! kill -0 "$SUP_PID" 2>/dev/null; then
        tail -n 20 "$RUN_DIR/supervisor.stdout" >&2 || true
        die "gh_supervisor exited during startup (see $RUN_DIR/logs/supervisor.log)"
    fi
    if tr '\0' ' ' <"/proc/$SUP_PID/cmdline" 2>/dev/null | grep -q '/gh_supervisor ' &&
       grep -q "startup: gh_supervisor .* pid=$SUP_PID " "$RUN_DIR/logs/supervisor.log" 2>/dev/null; then
        ok=1
        break
    fi
    sleep 0.1
done
[ $ok = 1 ] || die "no supervisor startup line for pid $SUP_PID within 15 s"
echo "supervisor_pid=$SUP_PID" >>"$META"

# ---- fault schedule
setsid nohup python3 "$REPO/scripts/soak/inject.py" "$RUN_DIR" \
    </dev/null >"$RUN_DIR/inject.stdout" 2>&1 &
INJ_PID=$!
echo "inject_pid=$INJ_PID" >>"$META"
sleep 1
kill -0 "$INJ_PID" 2>/dev/null || {
    tail -n 20 "$RUN_DIR/inject.stdout" >&2 || true
    warn "inject.py exited at once; stopping the supervisor"
    kill -TERM "$SUP_PID" || true
    exit 1
}

WALL_S=$((HOURS * 3600 / COMPRESS))
echo "run_soak: SIMULATED soak started: run_dir=$RUN_DIR git=$HEAD fs=$FS_TYPE"
echo "run_soak: supervisor pid $SUP_PID, inject.py pid $INJ_PID; ends after ${WALL_S} s wall" \
     "(speed $COMPRESS, $HOURS simulated h)"
echo "run_soak: a reboot ends the run; logout does not (setsid + nohup)"
echo "run_soak: check with: python3 $REPO/scripts/soak/check_soak.py $RUN_DIR"
