"""Shared helpers for the A6 evaluation drivers (owner: Awwad).

Every process these helpers start is a Popen we own; only those pids are ever
signalled. Temporary data lives under /tmp/gh-a6-*.
"""
import csv
import os
import shutil
import socket
import subprocess
import sys
import time

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
OUT = os.path.join(REPO, "eval", "a6")
BIN = os.path.join(REPO, "build", "bin")
HARNESS_SRC = os.path.join(REPO, "scripts", "eval", "a6", "store_bench.c")


def tmpdir(tag):
    d = f"/tmp/gh-a6-{tag}-{os.getpid()}"
    if os.path.exists(d):
        shutil.rmtree(d)
    os.makedirs(d)
    return d


def build_harness(dst_dir):
    """Compile store_bench.c with the project's flags against build/libgh.a."""
    subprocess.run(["make", "-C", REPO, "-s", "build/libgh.a"], check=True)
    exe = os.path.join(dst_dir, "store_bench")
    cmd = ["gcc", "-std=c17", "-Wall", "-Wextra", "-Werror", "-O2", "-g",
           "-I" + os.path.join(REPO, "include"), "-D_DEFAULT_SOURCE", HARNESS_SRC,
           os.path.join(REPO, "build", "libgh.a"), "-lm", "-o", exe]
    subprocess.run(cmd, check=True)
    return exe


def kv(line):
    """'tag k=v k=v' -> dict (values int when they parse)."""
    out = {}
    for tok in line.split()[1:]:
        if "=" in tok:
            k, v = tok.split("=", 1)
            try:
                out[k] = int(v)
            except ValueError:
                out[k] = v
    return out


def loadavg():
    with open("/proc/loadavg") as f:
        return f.read().split()[:3]


def git_hash():
    h = subprocess.run(["git", "-C", REPO, "rev-parse", "--short", "HEAD"],
                       capture_output=True, text=True, check=True).stdout.strip()
    dirty = subprocess.run(["git", "-C", REPO, "status", "--porcelain", "--untracked-files=no"],
                           capture_output=True, text=True, check=True).stdout.strip()
    return h + ("-dirty" if dirty else "")


def fs_type(path):
    # df, not `stat -f`: stat prints the shared ext2/3/4 magic as "ext2/ext3"
    r = subprocess.run(["df", "--output=fstype", path], capture_output=True, text=True)
    lines = r.stdout.split()
    return lines[-1] if len(lines) >= 2 else "unknown"


def record_env(experiment, phase, path):
    """Append one environment row to eval/a6/env.csv (phase = start|end)."""
    os.makedirs(OUT, exist_ok=True)
    new = not os.path.exists(os.path.join(OUT, "env.csv"))
    la = loadavg()
    row = {"experiment": experiment, "phase": phase,
           "wall_iso": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
           "host": socket.gethostname(), "git": git_hash(), "kernel": os.uname().release,
           "nproc": os.cpu_count(), "tmp_path": path, "fs_type": fs_type(path),
           "load1": la[0], "load5": la[1], "load15": la[2]}
    with open(os.path.join(OUT, "env.csv"), "a", newline="") as f:
        w = csv.DictWriter(f, fieldnames=list(row))
        if new:
            w.writeheader()
        w.writerow(row)
    print(f"[{experiment}] env {phase}: load {la}", file=sys.stderr)


class Burners:
    """K busy-loop processes (our own children) for the loaded condition."""

    def __init__(self, k):
        self.procs = [subprocess.Popen([sys.executable, "-c", "while True: pass"])
                      for _ in range(k)]

    def stop(self):
        for p in self.procs:
            if p.poll() is None:
                p.kill()
        for p in self.procs:
            p.wait()
