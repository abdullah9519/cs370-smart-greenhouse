# CS370 Smart Greenhouse

CS370 Term Project

## Project Idea

This project is a Raspberry Pi smart greenhouse monitoring system. The device
will use multiple sensors to monitor plant conditions such as soil moisture,
temperature, humidity, and light.

The system will combine sensor readings to help identify when the plant
environment may need attention.

## Team

- Abdullah Alshahrani
- Awwad Alsubhi

Andrew Roberts was originally on the team but became unresponsive and holds
all of the hardware. The system now runs on plain Linux with a **simulated**
sensor backend behind a hardware abstraction layer; all synthesized data is
labeled SIMULATED in logs, storage, status output, and reports.

## Quick start (clean Linux machine)

**Everything this runs is SIMULATED.** There is no hardware: the sensor
workers synthesize their readings, and every log line, stored record,
status file and CLI output says `SIMULATED`. Nothing needs the network at
run time.

Every command below was run on the CS lab host `ant` (AlmaLinux 9, kernel
5.14, 28 cores) on 2026-12-16, in a fresh clone of commit `cd1db65`; the
times are from that run. The clone was made from a local copy of the
repository, not from GitHub.

**1. Prerequisites**

| Tool | Needed for | Tested with |
|---|---|---|
| gcc with C17 (`-std=c17`) | `make` | gcc 11.5.0 |
| GNU make | everything | make 4.3 |
| git | cloning; `run_soak.sh` refuses a tree that is not a clean checkout | – |
| python3 3.9+ (standard library only) | `make soakcheck`, `scripts/soak/`, `scripts/eval/` | Python 3.9.25 |
| valgrind (optional) | `make memcheck` | valgrind 3.26.0 |
| clang, or gcc with libasan/libubsan (optional) | `make asan` (the Makefile uses gcc if its sanitizer runtime links, else clang) | clang 21.1.8 |
| matplotlib (optional) | the `rss.png` / `records.png` plots of a soak report; the checks run without it | matplotlib 3.9.4 |

**2. Clone and build**

```
git clone https://github.com/abdullah9519/cs370-smart-greenhouse.git
cd cs370-smart-greenhouse
make            # about 15 s; everything goes to build/
make test       # about 5 min (273 s); ends with "== all 26 test binaries passed"
make asan       # optional: the tests again under ASan/UBSan, in build/asan/
make memcheck   # optional: every test binary under valgrind
```

**3. Run the system** (terminal 1). The supervisor creates the run dir but
not its parent, so make the parent first. `--speed 60` runs simulated time
60× faster than the wall clock; `--hours 1` is the planned wall-clock
length.

```
mkdir -p /tmp/$USER-gh
GH_RUN_DIR=/tmp/$USER-gh/run build/bin/gh_supervisor --new-run --speed 60 --hours 1
```

The supervisor starts the hub and the three sensor workers (SOIL, CLIMATE,
LIGHT) and prints its log lines to the terminal. `--new-run` refuses a run
dir that already holds a run (exit 2); to start again, use a new
`GH_RUN_DIR` or delete the old one.

**4. Look at it and inject a fault** (terminal 2, same directory):

```
export GH_RUN_DIR=/tmp/$USER-gh/run
build/bin/gh_greenhousectl status                  # hub, sensors, store, the three diagnoses
build/bin/gh_greenhousectl inject unplug SOIL 60   # SIMULATED unplug for 60 wall-clock s, starts in ~11 s
build/bin/gh_greenhousectl alerts                  # diagnosis changes: SENSOR_SUSPECT OK -> ALERT
build/bin/gh_greenhousectl heartbeat               # supervisor heartbeat (the first comes after 60 s)
build/bin/gh_greenhousectl history SOIL 10         # stored SOIL readings, last 10 min
```

`build/greenhousectl` is the same binary. What we saw: `alerts` logged
`SENSOR_SUSPECT OK -> ALERT` about 12 s after the inject, when the window
began, and `status` showed SOIL `FAULT`. When the 60 s window ended,
`alerts` logged `ALERT -> RECOVERING`, SOIL was back to `OK`, and
`SENSOR_SUSPECT` counted good samples (7/10 when we checked). The verbs, exit
codes and the "system not running" rules are in "Operator CLI" below.

**5. Stop it.** Press Ctrl-C in terminal 1 (or `kill -INT` / `kill -TERM`
the supervisor's pid). The children run in their own process groups, so
Ctrl-C reaches only the supervisor, which stops each child and logs
`orderly shutdown (SIGINT)` with every child at `last_exit=code=0` (we
tested it with `kill -INT` to the supervisor). After that, `status` exits 3
(not running) and `history` still reads the stopped run's store. Delete the
run with `rm -rf /tmp/$USER-gh`.

**6. Soak test.**

```
make soakcheck     # miniature: SIMULATED, speed 120, 10 simulated h in about 5 min (314 s)
```

It needs a clean, committed tree (as after a fresh clone and `make`). It
runs the full fault schedule (SOIL unplug, CLIMATE kill -9, heat, hub
kill -9, stop) in a temp dir under `/tmp`, then the checker, and should end
with 8 PASS lines and `check_soak: PASS`. It prints the path of its
`soak_report.md`. This is an accelerated run, not a soak.

A real run, at speed 1, in the background:

```
scripts/soak/run_soak.sh /tmp/$USER-gh-soak-$(date +%F)/run 15     # 15 h wall-clock
python3 scripts/soak/check_soak.py /tmp/$USER-gh-soak-$(date +%F)/run   # after it ends
```

`run_soak.sh` prints the supervisor and `inject.py` pids and returns at
once; the run survives logout but not a reboot. It ends itself after the
given hours. To stop it early, `kill -TERM` the `inject_pid` and then the
`supervisor_pid` recorded in the run dir's `soak_meta.txt`; the checker
then fails the injections that never ran. Use a local disk (`/tmp`), not
an NFS home directory.

**7. Where the evidence is.** Results and their limits are in
`EVALUATION.md`.

| Path | What |
|---|---|
| `<run dir>/logs/` | `supervisor.log`, `hub.log`, `sensor-*.log` of a run; `<run dir>/data/` is the store |
| `soak/run-2026-12-14/` | the speed-1 soak (6.7 h, ended by a host reboot): logs, store, `heartbeats.csv`, `soak_report.md`, plots |
| `soak/soakcheck-929ba16/run/` | a `make soakcheck` miniature (8/8 PASS) |
| `eval/a6/` | store latency, supervisor recovery and crash consistency (`README.md`, CSVs, plots) |
| `eval/b5/` | detection accuracy against ground truth (`SUMMARY.md`) |
| `docs/CONTRACT.md`, `docs/ANALYSIS.md`, `DESIGN.md` | interfaces, analysis rules, design and failure modes |

## SIMULATED datasets (gh_simgen)

`build/bin/gh_simgen` writes an offline dataset from the simulator. Every
file in it is **SIMULATED** (synthesized, not real measurements).

```
make
build/bin/gh_simgen --list                                   # scenarios
build/bin/gh_simgen --scenario recovery --seed 42 --hours 48 --out /tmp/rec_s42
build/bin/gh_simgen --scenario normal --seed 1 --hours 24 --events my_events.txt --out /tmp/n1
build/bin/gh_simgen --run-dir run --hours 48 --out /tmp/soak_truth   # truth for a live run
```

- `measurements.csv` is what the sensor workers would send (the analysis
  input). It holds no ground truth.
- The ground truth is in separate files: `truth_samples.csv` (one label per
  sampling slot), `truth_events.csv` (event windows) and `truth_env.csv`
  (the true environment).
- `meta.txt` records every setting, the row counts, the checksums and a
  `reproduce=` command.
- The same arguments on the same build give byte-identical files.
- `--speed` and the `--period-*` options use the same sampling grid as the
  live workers, so real-time and accelerated datasets agree at the same
  simulated instants.

The full format is in `include/simgen.h`.

## Analysis replay (gh_analyze)

`build/bin/gh_analyze` replays a SIMULATED dataset through the analysis
pipeline (the same code the hub calls) and writes its decisions as CSV:

```
build/bin/gh_simgen --scenario recovery --seed 1 --hours 48 --speed 10 --out /tmp/rec
build/bin/gh_analyze --dataset /tmp/rec --out /tmp/rec_decisions.csv
build/bin/gh_analyze --dataset /tmp/rec --every-s 600 --verbose     # to stdout, log every change
```

- It reads only `measurements.csv` and a few settings from `meta.txt`. It
  never reads the ground truth or the scenario name, so its decisions can be
  scored against the truth files fairly.
- The output starts with a `# SIMULATED` line. It has one row per N
  simulated seconds (default 60) and one at every state change: the three
  diagnoses (state, confidence, degraded), the three sensor states and the
  reasons.
- The same dataset gives byte-identical output.
- It passes the dataset's speed and sample periods to `analysis_init`, so
  accelerated datasets are analysed on the right time scale. Speeds 1 to 200
  are tested (`docs/ANALYSIS.md` §7 lists what changes with speed).

The three diagnoses (SOIL_DRYING, HEAT_STRESS, SENSOR_SUSPECT), their rules
and thresholds are explained in `docs/ANALYSIS.md`.

## Operator CLI (greenhousectl)

`build/greenhousectl` shows the state of a run and injects SIMULATED
faults. It works on the run directory `$GH_RUN_DIR` (default `./run`). It
only **reads** that directory. The one exception is `inject`, which appends
one line to `events.txt`. It writes no log file; its messages go to stderr.

Every output starts with a `DATA:` line that names where the data came
from, for example
`DATA: SIMULATED (synthesized by the simulator, not real measurements)`.
`REPLAY` and `REAL` are named the same way. Rows also carry their own label.

```
build/greenhousectl status
build/greenhousectl history SOIL 60
build/greenhousectl alerts            # last 24 h
build/greenhousectl alerts 2
build/greenhousectl inject unplug SOIL 60
build/greenhousectl inject spike CLIMATE 30 --mag 8 --prob 0.1
build/greenhousectl heartbeat
```

| Verb | What it shows | Reads |
|---|---|---|
| `status` | the hub (pid, uptime, age of the status file), each sensor's health, last status, age, backend and latest value, the store state, and the three diagnoses (state, confidence, degraded, reason) | `status` |
| `history <SENSOR> <minutes>` | every stored reading of one sensor in the last 1..525600 minutes (time, seq, status, value, backend), then the count, the FAULT count and min/mean/max per field. NaN values (FAULT records) are left out of the statistics. CLIMATE has two fields (`temp_c`, `rh_pct`). | `data/` (store read API) |
| `alerts [hours]` | every diagnosis state change in the last 1..8760 hours (default 24): time, diagnosis, from → to, confidence, degraded, reason, label; then the count and how many went into ALERT | `logs/hub.log` |
| `inject <unplug\|stuck\|spike> <SENSOR> <secs> [--mag X] [--prob P]` | adds one SIMULATED sensor fault that lasts `secs` **wall-clock** seconds (1..86400), and prints the line it wrote and the window | `status`, `sim.conf`; appends to `events.txt` |
| `heartbeat` | the supervisor's newest heartbeat: its time and age, the supervisor totals, one row per child (pid, alive, state, restarts, deaths, hung kills, last exit, `rss_kb`, `cpu_ticks`), and the hub status the supervisor read | `logs/supervisor.log` |

`SENSOR` is `SOIL`, `CLIMATE` or `LIGHT`, in exact upper case.

**inject.**
- The fault-control file is `events.txt` (`docs/CONTRACT.md` §3). The CLI
  writes it only through `evfile_append_checked`. That function takes the
  file's lock, checks the event exactly as every worker will, appends one
  line, and fsyncs.
- An event the workers would reject is refused, and **nothing** is written.
  Two examples: a fault that overlaps another fault on the same sensor, and
  a full event table (16 events). The exit code is 1.
- Times in `events.txt` are simulated seconds. The CLI converts them from
  `sim.conf`'s epoch and `speed`. The fault starts 1 s plus two sample
  periods of that sensor after now, so every worker has read the line
  before it begins. It lasts `secs × speed` simulated seconds.
- `spike` adds `--mag` to the sensor's reading with probability `--prob`
  per sample. Defaults: SOIL +40 %, CLIMATE +15 °C (temperature), LIGHT
  +50000 lux, prob 0.2. `unplug` and `stuck` take no options.
- It needs a running system, meaning a fresh status file. A `sim.conf` with
  a `boot_id` must be from this boot.

**When the system is not running.** `status` and `inject` need a status
file that the hub wrote within the last 5 s, and a hub pid that still
exists. `heartbeat` needs a heartbeat no older than
`2 × GH_SUP_HEARTBEAT_SEC + 5` s (default 60 s), and no `orderly shutdown`
after it. It still prints the last summary. `history` and `alerts` also
work after a run has stopped.

**Exit codes.** 0 ok · 1 error (unreadable or malformed file, inject
refused) · 2 bad arguments (usage is printed) · 3 system not running (run
dir, status file or log missing; status or heartbeat stale; hub pid gone;
`sim.conf` from another boot).

**Building it.** `make` builds `build/greenhousectl`; `make test`,
`make asan` and `make memcheck` run `tests/test_cli.c` with the other tests.

## Current Status

- M0–M2: repository, team rules (`CLAUDE.md`), problem memo, and the
  hardware abstraction with a SIMULATED backend (hardware left the team).
- M3 (B1–B2): SIMULATED sensor model and scenarios, the dataset generator
  with independent ground truth (`gh_simgen`), the storage layer
  (Mechanism D), and the sensor worker processes with IPC to the hub.
- B3: the analysis pipeline that replaces the stub (three diagnoses), and
  the `gh_analyze` replay tool.
- M3 (Awwad): the hub (`gh_hub`) and the supervisor (`gh_supervisor`),
  Mechanism E. The hub calls the B3 analysis through `struct
  gh_analysis_cfg` and the whole tree builds (see Quick start).
- M5 (Awwad): one speed-1 SIMULATED soak of 6.7 h (ended by a host reboot)
  and the `make soakcheck` miniature, results in `EVALUATION.md`.
- B4: the operator CLI `greenhousectl` (status, history, alerts, inject,
  heartbeat).
- B5: the detection-accuracy evaluation (`EVALUATION.md`).
- Soak: one speed-1 SIMULATED soak ran 6.7 h and ended because the host
  rebooted. The spec's 48-hour requirement is **not met**. See
  `EVALUATION.md`, "Soak test".
