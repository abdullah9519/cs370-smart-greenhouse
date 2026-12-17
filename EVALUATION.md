# Evaluation

All results here come from SIMULATED (or REPLAY) data unless a section says
otherwise.

## Limitations

- **Climate faults change only the temperature.** A simulated climate spike
  or drift changes `temp_c` but leaves `rh_pct` at its clean reading
  (`include/sim.h`), so during such a fault the T/RH pair can be mismatched
  in a way a real sensor would not produce. The VPD used by the heat-stress
  and drying checks (`src/analysis/diagnose.c`) can therefore be wrong while
  the fault lasts. See also `docs/ANALYSIS.md` §11.
- **The soak ran 6.7 h, not 48 h.** The one speed-1 soak was planned for
  15 h and ended after 6.658 h when the host rebooted
  (`soak/run-2026-12-14/soak_report.md`, `host_reboot.txt`). Nothing here
  measures 48 h behavior, such as a leak slower than the 6.7 h could show,
  or retention deleting segments: the store wrote 5 641 352 bytes in
  6.658 h, which extrapolates to about 40.7 MB in 48 h, under the
  64 × 1 MiB cap (DESIGN.md §7, Storage). The soak used 6 segments, so
  retention never ran in it; only A6 Exp 3 and `tests/test_store.c`
  exercise it.
- **The hub kill and the heat recovery were only exercised in the
  accelerated `make soakcheck` miniature** (SIMULATED, speed 120, about
  5 min; `soak/soakcheck-929ba16/run/soak_report.md`), and in A6 Exp 2 for the
  hub kill. At speed 1 they were planned after the reboot.
- **A store batch can wait up to 1 s past its T = 1000 ms deadline.** The
  hub checks the store's timer only when it wakes, and its `poll()` timeout
  comes from its own 1 s tick (`src/hub/hub.c`), not from the store's batch
  deadline. In A6 the real-system p99 was 2004.325 ms and 66 records waited
  more than T + 100 ms, all in the first batch after a hub restart
  (`eval/a6/README.md`, Exp 1). Fix: cap the poll timeout at the store's
  next deadline. Not done.
- **kill -9 is not power loss.** A6 Exp 3 and `tests/test_store_crash.c`
  kill the writer, but the page cache survives, so 0 bytes were ever
  discarded (`eval/a6/exp3_summary.csv`). Torn tails are covered only by the
  every-offset truncation tests in `tests/test_store.c`. No test cuts power.
- **Shared host, load-average caveats.** A6 and the soak ran on `ant`, a
  shared lab machine; other users' load is in every timing. `/proc/loadavg`
  is a lagging 1-minute average, so a reading at the start of a phase does
  not show the load during it (`eval/a6/README.md`, Environment). The
  file-system column reads `ext2/ext3` because `stat -f` cannot tell ext4
  apart; `eval/a6/fs_tmp.txt` shows ext4 on NVMe. Results on an SD card or
  NFS would differ.
- **The soak checker treats any stop it did not schedule as not orderly.**
  The soak's supervisor did shut down in order on the reboot's SIGTERM
  (`logs/supervisor.log:822`, every child `code=0`), but `check_soak.py`
  requires its own `stop` step in `injections.log`, so `shutdown` reads
  FAIL.
- **CLI heartbeat limit** (CONTRACT, CLI entry, open note 1): `greenhousectl`
  judges heartbeat staleness with its own `GH_SUP_HEARTBEAT_SEC`, not the
  supervisor's logged `heartbeat_sec`, so it is too lax when they differ
  (125 s instead of 25 s under `make soakcheck`).

## Detection accuracy (B5, SIMULATED)

**All data in this section is SIMULATED**: synthesized by `gh_simgen`, analysed
by the real pipeline through `gh_analyze` replay, and scored against the
simulator's own ground truth. None of it is a real measurement.

**Method.** 570 runs of 72 simulated hours each: 12 built-in scenarios plus
7 held-out fault files (`scripts/eval/b5_events/`), on held-out seeds 101–110
(tuning used 1–15), at speeds 10, 60 and 200. Each diagnosis is scored
against truth episodes with a gray zone (SOIL_DRYING: true soil ≤ 30 %
positive, 30–35 % gray). The baseline is one threshold per raw reading with
no dwell or hysteresis: soil ≤ 30 %, air ≥ 35 °C, status FAULT
(`scripts/eval/b5_baseline.py`). The headline numbers are at speed 60, all
scenarios (`eval/b5/metrics.csv`); delays are in simulated hours, and a
negative delay means the alert came before the true onset.

**SOIL_DRYING**

| method | precision | recall | false alarms/day | median delay h |
|---|---|---|---|---|
| system ALERT | 0.4545 | 1.0000 | 0.0421 | −2.458 |
| system WATCH or worse | 0.0962 | 1.0000 | 0.3298 | −16.033 |
| baseline (soil ≤ 30 %) | 0.4725 | 1.0000 | 0.3193 | −0.917 |

**HEAT_STRESS**

| method | precision | recall | false alarms/day | median delay h |
|---|---|---|---|---|
| system ALERT | 1.0000 | 1.0000 | 0.0000 | 0.250 |
| system WATCH or worse | 0.5556 | 1.0000 | 0.0281 | 0.142 |
| baseline (air ≥ 35 °C) | 0.3846 | 1.0000 | 0.5333 | 1.192 |

**SENSOR_SUSPECT**

| method | precision | recall | false alarms/day | median delay h |
|---|---|---|---|---|
| system ALERT | 1.0000 | 0.4467 | 0.0000 | 0.933 |
| system WATCH or worse | 0.9776 | 0.8000 | 0.0246 | 0.933 |
| baseline (status FAULT) | 1.0000 | 0.1333 | 0.0000 | 0.000 |

The baselines also flap: 8.15 SOIL and 9.50 HEAT alerts per detected
episode, against 1.00 for the system. SENSOR_SUSPECT spikes and sample loss
are designed to reach WATCH, not ALERT, which is why its ALERT recall is
lower than its WATCH recall.

**Sensor faults that look like plant problems.** Inside the fault windows
of two held-out faults (`eval/b5/fault_plant_summary.csv`, speed 60, summed
over 10 seeds): soil spiking down gave the baseline **141** false SOIL alerts
and the system **0**, and temperature spiking up gave the baseline **304**
false HEAT alerts and the system **0**. The system rejects a reading that
jumps away from the rolling median (Hampel test, `docs/ANALYSIS.md` §4)
before the plant diagnoses use it; the baseline alerts on every reading.

**Why SOIL_DRYING precision is only 0.4545.** Of its 24 false ALERTs at
speed 60, 14 start with the true soil at 35.5 % or less
(`eval/b5/soil_fp_margin.csv`), just above the 30–35 % gray zone. The
simulated owner waters at about 35 %, so the soil spends a long time just
above the line we score against. These alerts come early on a real drying
trend, not from noise. At speeds 10 and 200, precision is 0.6667 and 0.6250.

**Weaknesses** (speed 60, `metrics.csv` per scenario):
- **Downward soil drift (held out)** gives 10 false SOIL alerts (baseline 41),
  and SENSOR_SUSPECT does not find it: recall 0.0000. A slow, steady fall
  looks like real drying.
- **Climate drift up (held out)** gives 3 false SOIL alerts: the high VPD it
  causes is read as high water demand.
- **Slow soil drift and light stuck at night (held out):** SENSOR_SUSPECT
  recall 0.0000 for both.
- **Built-in drift is found late:** recall 0.9000, median delay 21.100 h.
- **Speed matters:** SENSOR_SUSPECT ALERT recall is 0.5267 at speed 10,
  0.4467 at 60 and 0.3400 at 200.
- **Everything is simulated**, and the thresholds were fitted to the same
  simulator (`docs/ANALYSIS.md`, "Fitted to our simulator"; DESIGN.md §8).
  These numbers say how well the logic
  matches our model of the plant and its faults, not how it would do on real
  sensors.

Full tables (per group, per scenario, per speed) and plots:
`eval/b5/SUMMARY.md`. Reproduce with `sh scripts/eval/b5_docker.sh`.

## Mechanism D: custom storage (Awwad, SIMULATED)

All numbers in this section come from `eval/a6/README.md` and the CSVs next
to it, or from `soak/run-2026-12-14/soak_report.md`. Every record is a
synthesized SIMULATED `gh_msg`.

### Latency against batch size (A6 Exp 1)

`store_bench` wrote 4000 records per configuration at 200 records/s with the
real store API and T = 1000 ms, first idle, then with 28 busy-loop processes
(K = nproc). Latency is `t_commit_ns − t_sample_ns`, NORMAL commits only.
Values in ms, from `eval/a6/exp1_summary.csv`:

| condition | N | p50 | p95 | p99 | max | fsyncs/s |
|---|---:|---:|---:|---:|---:|---:|
| idle | 1 | 0.965 | 1.074 | 1.180 | 3.924 | 200.00 |
| idle | 10 | 24.217 | 47.115 | 47.392 | 49.215 | 20.00 |
| idle | 32 | 81.167 | 154.674 | 159.778 | 162.540 | 6.25 |
| idle | 100 | 252.084 | 477.084 | 497.083 | 502.230 | 2.00 |
| loaded | 1 | 0.914 | 0.981 | 3.984 | 20.255 | 200.00 |
| loaded | 10 | 23.683 | 46.746 | 47.018 | 48.683 | 20.00 |
| loaded | 32 | 81.723 | 154.417 | 159.433 | 162.246 | 6.25 |
| loaded | 100 | 252.459 | 477.459 | 496.192 | 502.801 | 2.00 |
| real system (Exp 2 runs, 4172 records) | 32 | 1001.941 | 1029.963 | 2004.325 | 2007.532 | – |

![latency ECDF](eval/a6/exp1_latency_ecdf.png)

![fsync rate vs p99](eval/a6/exp1_tradeoff.png)

**Trade-off.** Going from N = 1 to N = 100 cuts fsyncs by 100× (200 → 2 per
s) and raises the idle p99 from 1.180 ms to 497.083 ms. While a batch fills
before T, the wait is set by N and the record rate R: max ≈ (N − 1)/R plus
one fsync (N = 100: 99/200 s = 495 ms, measured 502.230 ms). N = 1 shows the
cost of one fsync on this disk: 0.965 ms at p50. Load moved no median by
more than 0.6 ms; it moved the N = 1 tail (p99 1.180 → 3.984 ms, max
3.924 → 20.255 ms), because with one fsync per record every scheduling delay
of the writer becomes latency.

**Real system.** The running system produces about 2.16 records/s (three
workers at 1 + 1 + 0.2 records/s), so a 32-record batch never fills and the
T = 1000 ms timer flushes it: the real-system p50 is 1001.941 ms, set by T,
not by N. The soak agrees: 52 722 records in 14 501 COMMITs is 3.6 records
per batch (`soak_report.md`, Store). The real-system p99 of 2004.325 ms is
the first batch after each hub restart: 66 records waited more than T +
100 ms, all appended within 2 s after a hub kill. The cause is the hub's
1 s tick, not the store (see Limitations).

### Crash consistency

**A6 Exp 3** (`eval/a6/exp3_summary.csv`): 100 trials on one store dir.
Each started a writer (N = 32, 2000 records/s, 64 KiB segments, at most 8
segments, so rotation and retention ran all the time), sent it SIGKILL
after U(0.05, 1.0) s, then reopened and scanned the store.

| quantity | value |
|---|---:|
| trials / writers killed by SIGKILL / reopens OK | 100 / 100 / 100 |
| bytes discarded (all trials) | 0 |
| corrupt records, corrupt regions | 0, 0 |
| rec_no out of order, rec_no breaks | 0, 0 |
| last durable rec_no decreased | 0 |
| trials with a RECOVERY COMMIT | 100 (3138 records) |
| durable records in all | 113 640 |
| most segments on disk | 8 |

![durable records per trial](eval/a6/exp3_durable.png)

Every reopen wrote one RECOVERY COMMIT. This is by design (CONTRACT §5):
the COMMIT for a batch is written at the start of the next flush, so the
last fsynced batch before a kill never has one. 0 bytes discarded means no
kill left a torn tail; SIGKILL does not stop a `write()` to a regular file
halfway. Torn tails are tested in `tests/test_store.c`
(`test_torn_every_offset_*`).

**Soak store** (`soak_report.md`, Store, read back from
`soak/run-2026-12-14/data/` by the checker): 52 722 DATA records in 6
segments, `rec_no` 0..52721 contiguous, 14 501 COMMITs, 0 RECOVERY commits,
0 DATA after the last COMMIT, 0 bad bytes, 0 records not labeled SIM. The
hub's `store close` line reports `bytes=5641352`
(`logs/hub.log:83`).

## Mechanism E: supervision (Awwad, SIMULATED)

**A6 Exp 2** (`eval/a6/exp2_summary.csv`): three `gh_supervisor` runs at
speed 1, 10 cycles each: kill -9 the hub, then kill -9 the CLIMATE worker
31 s later. Every restarted child was up ≥ 60 s before its next kill, so all
30 trials per target measure the first restart with its 1 s backoff. Values
in ms (log timestamps have 1 ms resolution, so a negative value means the
same millisecond):

| target | interval | p50 | p95 | max |
|---|---|---:|---:|---:|
| hub | SIGKILL → end logged | -0.115 | 0.440 | 0.524 |
| hub | SIGKILL → `spawned` | 1001.571 | 1002.394 | 1002.405 |
| hub | SIGKILL → first new record appended | 1088.268 | 1098.587 | 1099.038 |
| CLIMATE | SIGKILL → end logged | 0.105 | 0.465 | 0.535 |
| CLIMATE | SIGKILL → `spawned` | 1001.639 | 1002.304 | 1002.724 |
| CLIMATE | SIGKILL → first new record appended | 1990.120 | 1993.208 | 1996.675 |

![recovery distribution](eval/a6/exp2_recovery.png)

- **Detection** is within 1 ms of the kill (SIGCHLD on the supervisor's
  signalfd). The 5 s hang timeout plays no part in a crash.
- **Restart** is the 1 s backoff plus 1–3 ms.
- **First new record**: hub about 1.1 s (spawn, store recovery, socket, then
  the workers reconnect and send their queued records); CLIMATE about 2 s,
  because a new worker waits for its next slot on the shared 1 s grid. The
  narrow CLIMATE spread is an artifact of the schedule (kills at a fixed
  phase of the grid); in general that wait is anywhere in [0, 1 s).
- After every CLIMATE kill the first record had `seq = 0` (30/30). All three
  runs ended with supervisor exit 0 and 0 corrupt records
  (`eval/a6/exp2_scans.csv`).

**Soak** (`soak_report.md`, kill_climate; times from the cited lines):

| time (UTC) | event | file |
|---|---|---|
| 08:42:30.770 | `kill -9` CLIMATE pid 3975878 | `injections.log` |
| 08:42:30.770 | `CLIMATE pid=3975878 killed by signal 9 (SIGKILL) after 10803017 ms (not requested)` | `logs/supervisor.log:368` |
| 08:42:30.770 | hub: `CLIMATE: last connection ended (EOF)`, analysis `CLIMATE OK -> DOWN` | `logs/hub.log:44-45` |
| 08:42:31.761 | `diag SENSOR_SUSPECT OK -> ALERT` | `logs/hub.log:46` |
| 08:42:31.771 | `spawned CLIMATE pid=3998817 (attempt 2)` | `logs/supervisor.log:370` |
| 08:42:32.748 | `pid 3998817 on a new connection, first seq 0`, `DOWN -> RECOVERING` | `logs/hub.log:48,50` |
| 08:44:33.753 | `sensor CLIMATE recovered after 2.0 min (process down)` | `logs/hub.log:53` |

The process was back 1.001 s after the kill and its records reached the hub
after 1.978 s, matching A6. The analysis returned to OK 2.0 min later, after
its recovery hold-off (≥ 10 good samples and ≥ 2 min, DESIGN.md §7).

## Soak test (Awwad, SIMULATED)

### What ran

From `soak/run-2026-12-14/soak_meta.txt`: backend SIMULATED, speed 1,
planned 15 h, heartbeat every 60 s, built from the clean commit
`929ba16b3c7d` (`dirty=no`), run dir on the local disk of host `ant`. It
started 2026-12-15T05:42:27Z and ran 6.658 h. It ended at 12:21:55Z when
the host shut down for a reboot: `host_reboot.txt` shows `shutdown system
down … Tue Dec 15 05:22` local time (UTC−7, from the capture line's 09:14:33Z
= 02:14:33 local), which is 12:22Z. The supervisor received SIGTERM at
12:21:55.168Z and logged an orderly shutdown with every child exiting
`code=0` (`logs/supervisor.log:822`). The planned `kill_hub` (+9 h) and
`stop` (+15 h) never came.

### Checker result: 6 of 8

From `soak_report.md` (`scripts/soak/check_soak.py`):

| check | result | detail |
|---|---|---|
| startup | PASS | git=929ba16b3c7d backend=SIMULATED speed=1 heartbeat_sec=60 |
| labeling | PASS | 1057 log lines, 0 without `[SIMULATED]` |
| heartbeats | PASS | 399 heartbeats, max gap 60.0 s; all 4 children alive in each |
| injections | **FAIL** | unplug_soil PASS, kill_climate PASS, heat FAIL, kill_hub missing, stop missing |
| rss | PASS | 6 process segments, 0 flagged |
| event counts | PASS | deaths=1 restarts=1 |
| store | PASS | 52 722 DATA, rec_no 0..52721, 0 bad bytes |
| shutdown | **FAIL** | not orderly |

What each FAIL means:
- **injections.** `heat` FAILs because the checker found no return to OK
  after the heat. The heat window ran to 12:42:48.747Z
  (`expect_wall_end_ns` in `injections.log`); the reboot stopped the run
  20.9 min before it ended, so the recovery could not happen. `kill_hub`
  and `stop` are "missing" because their planned times (+9 h, +15 h) came
  after the reboot. None of the three is a detected failure of the
  system; none of the three is evidence it works either.
- **shutdown.** The checker requires its own scheduled `stop` before it
  calls a shutdown orderly. The reboot's SIGTERM produced an orderly
  shutdown by the supervisor's own log, but the checker does not accept a
  stop it did not schedule (see Limitations).

### Injections

From `soak_report.md`, Injections. "Detected after" is measured from the
moment `inject.py` wrote the event, not from the start of the fault window.

| step | result | detected after | degraded | time to recover |
|---|---|---|---|---|
| unplug_soil | PASS | 18.5 s | yes | 2.0 s |
| kill_climate | PASS | 0.0 s | yes | 2.0 s |
| heat | FAIL | 2310.5 s | yes | – |
| kill_hub | missing | – | – | – |
| stop | missing | – | – | – |

- **unplug_soil**: `inject.py` writes events with a future start, so the
  window began at 06:42:48.747Z, 16.5 s after the write. SOIL samples every
  5 s; its first FAULT record came at 06:42:50.747Z, 2.0 s into the window,
  and `SENSOR_SUSPECT` went to ALERT 16 ms later (`logs/hub.log:23-25`).
  Hub health was OK 2.0 s after the window ended; the analysis logged
  `SOIL recovered after 12.1 min (fault)` (`logs/hub.log:30`).
- **kill_climate**: see Mechanism E above.
- **heat** (+15 °C for 2 h): `HEAT_STRESS` went OK → WATCH at 11:21:02Z
  (leaf 32.9 °C, VPD 3.4 kPa) and WATCH → ALERT at 11:26:04Z (leaf 33.2 °C,
  VPD 3.5 kPa) (`logs/hub.log:71,73`). The 2310.5 s includes the 16.5 s
  future start and the time for the simulated air to reach the WATCH
  level.

### Resource footprint

RSS in kB, from `soak_report.md` (RSS table) and `heartbeats.csv`; one row
per process lifetime:

| process | pid | heartbeats | first | last | change |
|---|---|---:|---:|---:|---|
| hub | 3975876 | 399 | 2372 | 2372 | none |
| SOIL | 3975877 | 399 | 2436 | 2492 | +56 once, at uptime 3660 s |
| CLIMATE | 3975878 | 180 | 2412 | 2468 | +56 once, at uptime 3660 s |
| CLIMATE | 3998817 | 219 | 2520 | 2520 | none |
| LIGHT | 3975879 | 399 | 2404 | 2460 | +56 once, at uptime 3660 s |
| supervisor | 3975870 | 399 | 1992 | 1996 | +4 once, at uptime 120 s |

The three +56 kB steps fall in the first heartbeat after the `unplug_soil`
event was written (3601.5 s), when every worker read an event from
`events.txt`. After that, no process's RSS changed for the remaining 5.6 h
(`heartbeats.csv`).

![RSS per process](soak/run-2026-12-14/rss.png)

CPU, from the `*_cpu_ticks` columns of `heartbeats.csv` (utime + stime of
each child, `src/supervisor/sup_proc.c`), between the first and the last
heartbeat of each process. Seconds and percent use 100 ticks/s, the
`getconf CLK_TCK` output recorded in `soak/run-2026-12-14/clk_tck.txt`. It
was captured on the same host (`ant`) and kernel after the soak, not during
it. The supervisor's own CPU is not recorded.

| process | pid | ticks | over (s) | CPU s | % of one CPU |
|---|---|---:|---:|---:|---:|
| hub | 3975876 | 1735 | 23 880 | 17.35 | 0.073 |
| SOIL | 3975877 | 237 | 23 880 | 2.37 | 0.010 |
| CLIMATE | 3975878 | 186 | 10 740 | 1.86 | 0.017 |
| CLIMATE | 3998817 | 224 | 13 080 | 2.24 | 0.017 |
| LIGHT | 3975879 | 416 | 23 880 | 4.16 | 0.017 |

Records stored over the run: `soak/run-2026-12-14/records.png`.

### Accelerated miniature: `make soakcheck` (SIMULATED, speed 120)

**This is not a soak.** `make soakcheck` runs the same schedule with the
wall clock compressed: speed 120, 10 simulated hours in about 5 min,
heartbeat every 10 s. It ran on the clean commit `929ba16` before the real
soak and took 0.084 wall h (about 5 min). Its run dir is committed as
`soak/soakcheck-929ba16/run/` (copied unchanged from its temp dir); the
checker's report is `soak/soakcheck-929ba16/run/soak_report.md`, and the
console output is in `process/awwad/PROMPTLOG.md`, Episode 12.

| check | result | detail |
|---|---|---|
| startup | PASS | git=929ba16b3c7d backend=SIMULATED speed=120 heartbeat_sec=10 |
| labeling | PASS | 198 log lines, 0 without `[SIMULATED]` |
| heartbeats | PASS | 30 heartbeats every 10 s, max gap 10.0 s |
| injections | PASS | unplug_soil, kill_climate, heat, kill_hub all PASS |
| rss | PASS | 7 process segments, 0 flagged |
| event counts | PASS | 2 kills, deaths=2 restarts=2 |
| store | PASS | 662 DATA, rec_no 0..661, 1 RECOVERY commit, 0 bad bytes |
| shutdown | PASS | orderly |

Injections, from `soak/soakcheck-929ba16/run/soak_report.md`. Times are
wall seconds at speed 120, so 1 wall s is 120 simulated s; they are not
comparable with the speed-1 table above. As there, "detected after" counts
from the moment `inject.py` wrote the event, which by its future-start rule
was 15.5 s (unplug) and 16.0 s (heat) before the window started
(`expect_wall_start_ns` in that run's `injections.log`).

| step | result | detected after | degraded | time to recover |
|---|---|---|---|---|
| unplug_soil | PASS | 18.5 s | yes | 3.0 s |
| kill_climate | PASS | 0.0 s | yes | 2.0 s |
| heat | PASS | 35.0 s | yes | 10.0 s |
| kill_hub | PASS | 0.0 s | yes | 5.0 s |

It is the only full-system run in which the scheduled hub kill and the
return of `HEAT_STRESS` to OK after the heat were observed:
- **heat**: OK → WATCH at 05:30:35.130Z (leaf 33.3 °C, VPD 3.6 kPa), ALERT
  3 s later, and `HEAT_STRESS RECOVERING -> OK` at 05:31:26.130Z, 10.0 wall s
  (20 simulated min) after the planned heat end (`logs/hub.log:37,38,40` of
  that run).
- **kill_hub**: SIGKILL at 05:31:59.134Z, reaped at 05:31:59.136Z
  (`logs/supervisor.log:66`), new hub spawned at 05:32:00.138Z
  (`logs/supervisor.log:68`). It reopened the store and logged `store
  recovery: rec_no 591..595 had no COMMIT; wrote RECOVERY COMMIT`
  (`logs/hub.log:44`), which is the run's 1 RECOVERY commit; `rec_no` stayed
  contiguous. CLIMATE and LIGHT reconnected after a 0.1 s outage and SOIL
  at its next 5 s sample, all three with their seq continuing
  (`logs/hub.log:48,52,56`). The 5.0 s time to recover is SOIL's
  reconnect.

## Fault injection results (Awwad: store, hub, supervisor)

One row per failure mode in DESIGN.md §7 for the parts I own. "Soak" means
`soak/run-2026-12-14/`. Test names are in `tests/`. "Test assertions only"
means the evidence is the test's checks, with no committed log of the run.

| Failure mode (§7) | Injected | Where | Result | Evidence |
|---|---|---|---|---|
| Sensor process killed (kill -9) | SIGKILL to CLIMATE | Soak; A6 Exp 2 (30 trials); `test_supervisor.c` `test_kill9_each_child`; `test_hub.c` `test_kill9_sensor_process_down` | Reaped < 1 ms, respawned after 1.0 s, first record 2.0 s (soak), analysis OK after 2.0 min | `logs/supervisor.log:368-370`; `logs/hub.log:44-53`; `eval/a6/exp2_summary.csv` |
| Sensor process hung | SIGSTOP to a child | `test_supervisor.c` `test_sigstop_hung` | SIGTERM, then SIGKILL, then restart | Test assertions; not in the soak or A6 |
| Restart storm (> 5 deaths in 120 s) | LIGHT replaced by a program that exits 1 at once | `test_supervisor.c` `test_storm_limit`; `test_supervisor_unit.c` `test_storm*` | `LIGHT FAILED-BACKOFF: restart storm, 6 deaths` after 6 spawns; CLIMATE keeps its pid and its data | Test assertions only |
| Configuration error (exit 2) | Child exits 2 | `test_supervisor.c` `test_exit2_no_loop` | FAILED-CONFIG, no tight loop | Test assertions only |
| Simulated timeline exhausted (exit 3) | Child exits 3; refused `--speed`/`--hours` | `test_exit3_never`, `test_speed_margin_refused` | DONE, never restarted; start refused | Test assertions only |
| Supervisor dies | SIGKILL to the supervisor | `test_supervisor.c` `test_supervisor_crash`, `test_continue_keeps_files` | Children exit on their own; `--continue` resumes | Test assertions only |
| Second supervisor on the same run dir | Start a second one | `test_second_supervisor_refused` | Exits 1 (`flock`) | Test assertions only |
| Hub down or restarting | SIGKILL to the hub | A6 Exp 2 (30 trials); `make soakcheck` (1); `test_hub.c` `test_kill9_restart`; `test_uplink.c` `test_hub_restart_reconnects` (Abdullah's) | Respawn 1.002 s, first record 1.088 s (p50); workers stayed up and reconnected; stores scanned clean | `eval/a6/exp2_run0_supervisor.log:10-11`: `hub pid=144088 killed by signal 9 … restarting hub in 1000 ms`; `exp2_run0_hub.log:18`: `stale socket removed`; miniature: `soak/soakcheck-929ba16/run/logs/supervisor.log:66,68`, `logs/hub.log:44`. **Not in the soak** (planned after the reboot) |
| Hub restart loses analysis history | — | none | **Untested.** By design (no persisted analysis state); no test checks the reset | — |
| Bad packet | Wrong length/magic/version/CRC/fields from a raw client | `test_hub.c` `test_raw_client_bad_packets`; `test_hub_unit.c` `test_decode_errors_by_kind` | Dropped, counted by kind, connection kept | Test assertions. Soak: 0 decode errors (`logs/hub.log:85`) |
| Records lost in transport | seq gap on one connection | `test_hub.c` `test_overlapping_connections`; `test_hub_unit.c` `test_gap_and_regress` | Counted: 1 gap, 3 records lost | Test assertions. Soak: 0 gaps, 0 lost (`logs/hub.log:85`) |
| Sensor silent | SIGSTOP to a worker | `test_hub.c` `test_staleness_sigstop`; `test_hub_unit.c` `test_health_staleness` | DEGRADED, then recovered | Test assertions only |
| Second hub | Start a second hub | `test_hub.c` `test_second_hub_refused` | Exits 1, socket kept | Test assertions only |
| fd table full | Low `RLIMIT_NOFILE`, 24 clients | `test_hub.c` `test_fd_exhaustion_no_spin` | No busy loop (CPU share checked over 5 s) | Test assertions only. Soak: `fd_exhausted=0` |
| `write` or `fsync` fails | Fault hook returns EIO | `test_store.c` `test_failed_state_write_fault`, `test_failed_state_fsync_fault`; `test_hub.c` `test_store_failure`; `test_hub_unit.c` `test_store_degrade_and_reopen` | One `STORE DEGRADED`, one `STORE RECOVERED`, dropped records counted, scan clean | Test assertions only. Not injected in the soak or A6 |
| Crash mid-write | SIGKILL to the writer | A6 Exp 3 (100); `test_store_crash.c` `test_kill9_loop` (20); Exp 2 hub kills (30 × 3 runs) | 0 corrupt, 0 bytes discarded, contiguous rec_no, 1 RECOVERY COMMIT per kill | `eval/a6/exp3_summary.csv`; `exp3_store.log:3`: `store recovery: rec_no 288..319 had no COMMIT; wrote RECOVERY COMMIT` |
| Power cut mid-write | — | `test_store.c` `test_torn_every_offset_*` (truncation at every byte offset) | Torn tail truncated | **No real power cut tested** (see Limitations) |
| Disk fills over a long run | Small segments and a low segment cap | `test_store.c` `test_retention`, `test_retention_at_open`; A6 Exp 3 (8 segments max) | At most `max_segments` on disk | `eval/a6/exp3_summary.csv` (`max_segments_on_disk` 8). ENOSPC itself is **untested**; the soak used 6 of 64 segments |
