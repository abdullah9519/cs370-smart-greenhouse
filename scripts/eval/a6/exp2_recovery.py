#!/usr/bin/env python3
"""A6 Exp 2: supervisor recovery after kill -9 (Mechanism E), real system.

R parallel gh_supervisor runs (our own children), each in its own /tmp run
dir, speed 1. Each run does C cycles of CYCLE_S seconds: SIGKILL the hub at
t0, SIGKILL the CLIMATE worker at t0 + HALF_S. A restarted child is up 60 s
before its next kill, so its backoff has reset: every trial measures the
first-restart path (1 s backoff), not escalation or FAILED-BACKOFF.

The victim pid is the newest "spawned <name> pid=" line in supervisor.log,
and it is signalled only after /proc/<pid>/stat shows our supervisor as its
parent. After the cycles the supervisors get SIGTERM (orderly shutdown),
then each store is scanned with store_bench.

Writes eval/a6/exp2_trials.csv, exp2_store_real.csv (all stored records of
the runs: the real-system latency reference for Exp 1) and copies each run's
supervisor.log and hub.log as exp2_run<k>_*.log.
Usage: exp2_recovery.py [runs] [cycles]
"""
import csv
import os
import re
import shutil
import signal
import subprocess
import sys
import time
from datetime import datetime, timezone

import a6common as c

CYCLE_S, HALF_S, FIRST_S, STAGGER_S = 63.0, 31.0, 10.0, 10.0
SPAWN_RX = re.compile(r"^(\S+) INFO\s+supervisor\[\d+\] \[\w+\] spawned (\S+) pid=(\d+)")
END_RX = re.compile(r"^(\S+) \w+\s+supervisor\[\d+\] \[\w+\] (\S+) pid=(\d+) "
                    r"(?:killed by signal|exited code)")
NAMES = {"hub": "gh_hub", "CLIMATE": "gh_sensor"}


def log_ts_ns(s):
    d = datetime.strptime(s, "%Y-%m-%dT%H:%M:%S.%fZ").replace(tzinfo=timezone.utc)
    return int(d.timestamp()) * 1_000_000_000 + d.microsecond * 1000


def parse_sup_log(path):
    spawns, ends = [], []
    with open(path, errors="replace") as f:
        for ln in f:
            m = SPAWN_RX.match(ln)
            if m:
                spawns.append((log_ts_ns(m[1]), m[2], int(m[3])))
                continue
            m = END_RX.match(ln)
            if m:
                ends.append((log_ts_ns(m[1]), m[2], int(m[3])))
    return spawns, ends


def ppid_comm(pid):
    try:
        with open(f"/proc/{pid}/stat") as f:
            s = f.read()
    except OSError:
        return None, None
    comm = s[s.index("(") + 1:s.rindex(")")]
    return int(s[s.rindex(")") + 2:].split()[1]), comm


def kill_child(run, name):
    spawns, _ = parse_sup_log(run["sup_log"])
    pids = [p for (_, n, p) in spawns if n == name]
    if not pids:
        return None, "no spawned line"
    pid = pids[-1]
    ppid, comm = ppid_comm(pid)
    if ppid != run["proc"].pid or comm != NAMES[name]:
        return None, f"pid {pid} not our {name} (ppid={ppid} comm={comm})"
    t = time.time_ns()
    os.kill(pid, signal.SIGKILL)
    return (t, pid), None


def main():
    nruns = int(sys.argv[1]) if len(sys.argv) > 1 else 3
    cycles = int(sys.argv[2]) if len(sys.argv) > 2 else 10
    tmp = c.tmpdir("exp2")
    exe = c.build_harness(tmp)
    os.makedirs(c.OUT, exist_ok=True)
    c.record_env("exp2", "start", tmp)
    runs = []
    for k in range(nruns):
        rd = os.path.join(tmp, f"run{k}")
        os.makedirs(rd)
        env = dict(os.environ, GH_RUN_DIR=rd, GH_SUP_BIN_DIR=c.BIN, GH_SUP_HEARTBEAT_SEC="10")
        out = open(os.path.join(rd, "supervisor.stdout"), "w")
        p = subprocess.Popen([os.path.join(c.BIN, "gh_supervisor"), "--new-run", "--speed", "1",
                              "--seed", str(k), "--hours", "1"],
                             stdout=out, stderr=subprocess.STDOUT, env=env)
        runs.append({"k": k, "dir": rd, "proc": p, "out": out,
                     "sup_log": os.path.join(rd, "logs", "supervisor.log")})
    t_start = time.monotonic()
    events = []
    for r in runs:
        for j in range(cycles):
            base = FIRST_S + r["k"] * STAGGER_S + j * CYCLE_S
            events.append((base, r["k"], j, "hub"))
            events.append((base + HALF_S, r["k"], j, "CLIMATE"))
    events.sort()
    trials = []
    try:
        for at, k, j, name in events:
            d = t_start + at - time.monotonic()
            if d > 0:
                time.sleep(d)
            r = runs[k]
            if r["proc"].poll() is not None:
                sys.exit(f"supervisor of run {k} exited early: {r['proc'].returncode}")
            res, err = kill_child(r, name)
            if err:
                sys.exit(f"run {k} cycle {j}: {err}")
            trials.append({"run": k, "target": name, "trial": j, "t_kill_ns": res[0],
                           "killed_pid": res[1]})
            print(f"[exp2] run{k} cycle {j}: SIGKILL {name} pid {res[1]}", file=sys.stderr)
        time.sleep(HALF_S + 5)  # the last CLIMATE restart has time to store records
    finally:
        for r in runs:
            if r["proc"].poll() is None:
                r["proc"].send_signal(signal.SIGTERM)
        for r in runs:
            try:
                r["proc"].wait(timeout=30)
            except subprocess.TimeoutExpired:
                r["proc"].kill()  # our own supervisor only
                r["proc"].wait()
            r["out"].close()
    c.record_env("exp2", "end", tmp)

    # ---- post-processing: logs + store scans ----
    real_rows = []
    for r in runs:
        spawns, ends = parse_sup_log(r["sup_log"])
        scan_csv = os.path.join(r["dir"], "scan.csv")
        s = subprocess.run([exe, "scan", os.path.join(r["dir"], "data"), scan_csv],
                           capture_output=True, text=True,
                           env=dict(os.environ, A6_LOG=os.path.join(r["dir"], "scan.log")))
        if s.returncode != 0:
            sys.exit(f"scan of run {r['k']} failed: {s.stdout}")
        r["scan"] = c.kv(s.stdout.strip())
        with open(scan_csv) as f:
            recs = [dict(x) for x in csv.DictReader(f)]
        for x in recs:
            real_rows.append([r["k"], x["rec_no"], x["sensor"], x["backend"], x["seq"],
                              x["t_sample_ns"], x["t_append_ns"], x["t_commit_ns"],
                              x["commit_flags"]])
        for t in [t for t in trials if t["run"] == r["k"]]:
            tk = t["t_kill_ns"]
            end = next((e for e in ends if e[1] == t["target"] and e[2] == t["killed_pid"]), None)
            sp = next((x for x in spawns if x[1] == t["target"] and x[0] >= tk - 1_000_000
                       and x[2] != t["killed_pid"]), None)
            if t["target"] == "hub":
                cand = [x for x in recs if int(x["t_append_ns"]) > tk]
            else:
                cand = [x for x in recs if x["sensor"] == "CLIMATE" and int(x["t_append_ns"]) > tk]
            first = min(cand, key=lambda x: int(x["t_append_ns"])) if cand else None
            t.update({
                "t_end_logged_ns": end[0] if end else "",
                "t_spawned_ns": sp[0] if sp else "", "new_pid": sp[2] if sp else "",
                "kill_to_end_logged_ms": f"{(end[0] - tk) / 1e6:.3f}" if end else "",
                "kill_to_spawned_ms": f"{(sp[0] - tk) / 1e6:.3f}" if sp else "",
                "first_rec_sensor": first["sensor"] if first else "",
                "first_rec_seq": first["seq"] if first else "",
                "first_rec_commit_flags": first["commit_flags"] if first else "",
                "kill_to_first_append_ms":
                    f"{(int(first['t_append_ns']) - tk) / 1e6:.3f}" if first else "",
                "kill_to_first_commit_ms":
                    f"{(int(first['t_commit_ns']) - tk) / 1e6:.3f}"
                    if first and first["commit_flags"] == "0" else "",
            })
        for name in ("supervisor", "hub"):
            shutil.copy(os.path.join(r["dir"], "logs", f"{name}.log"),
                        os.path.join(c.OUT, f"exp2_run{r['k']}_{name}.log"))
    with open(os.path.join(c.OUT, "exp2_trials.csv"), "w", newline="") as f:
        cols = list(dict.fromkeys(k for t in trials for k in t))
        w = csv.DictWriter(f, fieldnames=cols)
        w.writeheader()
        w.writerows(trials)
    with open(os.path.join(c.OUT, "exp2_store_real.csv"), "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["run", "rec_no", "sensor", "backend", "seq", "t_sample_ns", "t_append_ns",
                    "t_commit_ns", "commit_flags"])
        w.writerows(real_rows)
    with open(os.path.join(c.OUT, "exp2_scans.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=["run", "supervisor_exit"] + list(runs[0]["scan"]))
        w.writeheader()
        for r in runs:
            w.writerow({"run": r["k"], "supervisor_exit": r["proc"].returncode, **r["scan"]})
    print(f"[exp2] done; temp dir {tmp}", file=sys.stderr)


if __name__ == "__main__":
    main()
