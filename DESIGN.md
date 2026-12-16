# Design: CS370 Smart Greenhouse

Shared file (Abdullah Alshahrani, Awwad Alsubhi). This document describes
the system **as built**, at M4. Every statement points at the code or at a
document in this repository. Interfaces are specified in `docs/CONTRACT.md`;
the analysis rules and thresholds are specified in `docs/ANALYSIS.md`. When
this file and those two disagree, those two win.

Sections marked **Reviewed by Awwad (2026-12-16)** describe code that Awwad
owns (store, hub, supervisor, run directory, logging). Abdullah wrote them
from `docs/CONTRACT.md` and the source, and Awwad checked them against the
code on 2026-12-16.

> **All data in this system today is SIMULATED.** The hardware is not
> available (see §8). Every reading comes from the `SIM` backend and is
> labeled `SIMULATED` wherever it appears.

## 1. User and problem

From `PROBLEM.md`: the user is an indoor plant owner. Soil can dry out, and
temperature, humidity or light can change, while the owner is asleep or
away. A phone cannot measure the plant's soil and air. A device next to the
plant can watch all the time, without the Internet, and say when the plant
needs attention.

The team changed after the problem memo. Andrew Roberts left the team and
kept all the hardware. Awwad Alsubhi joined (`README.md`, `CLAUDE.md`).

## 2. Architecture

**Reviewed by Awwad (2026-12-16)** (supervisor, hub, store, run directory).

```
                        gh_supervisor  (one per run dir, holds supervisor.lock)
                        | fork+exec, no shell; restart policy (§7)
                        | heartbeat pipe per child: >= 1 byte/s, hung after 5 s
                        | log line every GH_SUP_HEARTBEAT_SEC (default 60 s):
                        | pid, state, restarts, rss_kb, cpu_ticks per child
        +---------------+---------------+---------------+
        v               v               v               v
  gh_sensor SOIL   gh_sensor CLIMATE  gh_sensor LIGHT   gh_hub (single thread)
  1 sample / 5 s   1 sample / 1 s     1 sample / 1 s      |
  (soil_pct)       (temp_c, rh_pct)   (lux)               |  decode + CRC + per-connection seq
        |               |               |                 |
        +-------- 64-byte gh_msg records -------->  hub.sock (AF_UNIX, SOCK_SEQPACKET)
                  ~2.2 records/s in total                 |
                  (non-blocking send, queue 256)          |
                                                          +--> gh_store_append ---> data/seg-*.log
                                                          |    fsync per batch: 32 records or 1000 ms
                                                          +--> analysis_feed (every record)
                                                          |    analysis_tick (~1 Hz)
                                                          +--> status (rewritten every 1 s, tmp + rename)
                                                          +--> logs/hub.log (stats every 10 min)

  Offline tools (not part of the running system):
    gh_simgen   writes a SIMULATED dataset with separate ground-truth files
    gh_analyze  replays a dataset through the same analysis code, writes CSV
```

The rates are the defaults in `sim.conf` (`period_ms_soil=5000`,
`period_ms_climate=1000`, `period_ms_light=1000`; CONTRACT §3) and the store
defaults (`batch_records` 32, `batch_ms` 1000; CONTRACT §5). With these
periods the three sensors send 0.2 + 1 + 1 = 2.2 records per wall second.
An accelerated run (`speed` > 1) keeps the same wall-clock periods. Each
sample then stands for `period × speed` of simulated time.

**Processes.** The supervisor starts the hub first, then the three sensor
workers (CONTRACT §3, "Supervisor process"). Each child gets its own
process group, a heartbeat pipe on fd 3, and `/dev/null` as stdin. Every
other fd is closed. Every process is single-threaded.

**Run directory** (`$GH_RUN_DIR`, default `./run`; CONTRACT §3):

```
run/
  hub.sock         IPC socket (hub listens, sensors connect)
  status           key=value, first line backend=SIMULATED, rewritten every 1 s
  sim.conf         run configuration, written once per run by the supervisor
  events.txt       append-only injected events (scenario faults added at run time)
  supervisor.lock  flock held by the one supervisor of this run dir
  data/            Mechanism D: seg-NNNNNNNNNN.log segments + LOCK
  logs/            supervisor.log, hub.log, sensor-{soil,climate,light}.log (O_APPEND)
```

**Operator tools.** The CLI is built (`src/cli`, `build/greenhousectl`:
`status`, `history`, `alerts`, `inject`, `heartbeat`; CONTRACT §3). The soak
tooling exists (`scripts/soak/run_soak.sh`, `inject.py`, `check_soak.py`;
`make soakcheck` runs a 5-minute miniature). See §8 and §12.

## 3. Two sensors that cooperate

The device uses three simulated sensors: soil moisture, climate (a BME280:
temperature and relative humidity) and light. They feed one analysis
pipeline (`src/analysis/`). Every diagnosis except the sensor check
combines at least two of them (`docs/ANALYSIS.md` §1–2):

| Diagnosis | Sensors combined | What the combination gives |
|---|---|---|
| `SOIL_DRYING` | soil + climate + light | Soil at 34 % is a WATCH on a cool, humid night and an ALERT on a hot, dry, bright afternoon ("high demand": leaf VPD ≥ 2.0 kPa or lux ≥ 10 000) |
| `HEAT_STRESS` | climate + light | Leaf temperature = air + up to 3 °C in sun; leaf VPD from T and RH. The ALERT needs heat **and** dry air together |
| `SENSOR_SUSPECT` | all three + process health | Stuck, spike, drift, loss, stale, fault; climate drift is found through the dew point, which needs T and RH together |

A single threshold cannot express these rules. The same soil or temperature
reading needs different answers depending on the other sensors. A sensor
that lies while staying in range is only visible over time. This is
measured in §9: a one-threshold baseline flaps and raises far more false
alarms.

## 4. Mechanisms

### D: custom storage layer (`src/store`, `include/store.h`)

**Reviewed by Awwad (2026-12-16).**

- **What.** An append-only, segmented record log of `gh_msg` records. It
  uses CRC-framed DATA and COMMIT records, batched `fsync`, segment
  rotation and retention, and crash recovery on open (CONTRACT §5).
- **Why the user needs it.** The diagnoses depend on history: drying trends
  over 2–3 h, drift over hours, and the evaluation's sample-to-storage
  latency. The device runs unattended, so it will meet power cuts and
  crashes with nobody watching. The history must survive them, without
  corrupt records and without unbounded disk use (the SD card on a Pi;
  spec §17).
- **How it is checked today.** `tests/test_store.c` and
  `tests/test_store_crash.c` (CONTRACT §5 "Tests"). They cover truncation at
  every offset, appended garbage, mid-segment corruption, injected write
  and fsync faults, and kill -9 of a writing child 20 times.

### E: multi-process architecture with a supervisor (`src/hub`, `src/supervisor`, `src/sensors`)

**Reviewed by Awwad (2026-12-16)** (hub, supervisor). The sensor workers are Abdullah's.

- **What.** One process per sensor (`gh_sensor`), a hub (`gh_hub`) that
  collects their records over a Unix-domain socket, and a supervisor
  (`gh_supervisor`) that starts all four. It watches them through heartbeat
  pipes and restarts any that die or hang (CONTRACT §3).
- **Why the user needs it.** The device has to keep running at 3 a.m.
  with nobody there. If one sensor's code crashes or hangs, it must not
  take down the others, the storage, or the analysis. The failure must be
  logged and the process restarted. Separate processes give that
  isolation. The supervisor turns "a process died" into a restart and a
  log line.
- **How it is checked today.** `tests/test_supervisor.c` (added in
  `910ed83`): kill -9 of each child, SIGSTOP (hung), exit 2 and exit 3,
  the restart-storm limit, no zombies and a stable fd count, `--continue`,
  orderly SIGTERM shutdown, a second supervisor refused, and a supervisor
  crash. `tests/test_hub.c` runs the hub with real workers, kill -9 and a
  store fault (`41092d3`).

## 5. Storage and data

**Reviewed by Awwad (2026-12-16).** Source: CONTRACT §5.

| Question | Answer |
|---|---|
| What is stored | Every valid `gh_msg` record (64 bytes, with its `backend` byte) inside a 96-byte DATA record (`rec_no`, `t_append_ns`). There is also a 40-byte COMMIT record per flushed batch (`first_rec..last_rec`, `t_commit_ns`) |
| Rate | 2.2 records/s at the default periods (§2), written in batches of 32 records or every 1000 ms, whichever comes first, each batch fsynced. At the default rates the 1 s time limit sets the batch size, not 32: in the soak, 52 722 DATA records came in 14 501 COMMITs, about 3.6 records per batch |
| Format | `[len u32][crc u32][payload]`, little-endian, CRC-32 over len + payload. Segments `seg-NNNNNNNNNN.log`, 1 MiB each (default) |
| Retention | At most 64 segments (default), oldest deleted first, so at most 64 MiB on disk. Measured in the soak: the store wrote 5 641 352 bytes in 6.66 h (`store close … bytes=5641352`, `logs/hub.log`), DATA and COMMIT records together. Scaled to 48 h that is about 41 MB, which fits the bound. CONTRACT §5 gives the larger 3-records/s estimate (≈ 50 MB) |
| Power dies mid-write | At most one unflushed batch (32 records / 1 s) is lost. A torn tail of the last segment is truncated to the last valid record. DATA that was fsynced but has no COMMIT gets a RECOVERY COMMIT. Only the last segment can be torn, because every segment is fsynced before the next one is created. No corrupt record is ever returned to a reader |
| Writers | One writer: the hub. It holds `flock` on `data/LOCK` and never forks. Readers take no lock |

**Known limitations** (CONTRACT §5, not fixed):

1. Recovery after a failed `fsync` can label records as durable when they
   never reached disk.
2. Corruption at the very end of an older segment can make `rec_no`s be
   reused. Readers detect the reuse and skip the duplicates.
3. kill -9 does not model a power cut (the page cache survives), so the
   power-loss paths are tested only by truncation and garbage tests.

The status file is not durable on purpose: it is rewritten every second
and needs no fsync (CONTRACT §3).

## 6. Intelligence (analysis)

Owner: Abdullah. Full design: `docs/ANALYSIS.md`.

- **Stage 1, input trust** (per sensor): range, Hampel spike filter, stuck,
  step, watering, drift (regression slope with a significance test), loss
  from time gaps, stale, reported fault, process down.
- **Stage 2, features:** time-aware EWMA levels, leaf temperature, leaf VPD,
  soil drying rate and the projected hours until the soil reaches 30 %, and
  dew point.
- **Stage 3, diagnoses:** a state machine per diagnosis (`OK`, `WATCH`,
  `ALERT`, `RECOVERING`) with enter, exit and clear dwells and hysteresis.
  Each report carries a confidence, a `degraded` flag and a one-line reason.
- **Degraded operation:** without light, heat stress has no sun offset and
  a lower confidence. Without soil data, `SOIL_DRYING` dead-reckons from
  the last drying rate for up to 12 h.
- The analysis runs entirely offline in the hub. It allocates nothing (one
  static struct) and does no I/O except logging. All decision thresholds
  are in `src/analysis/analysis_internal.h`.

## 7. Failure modes

Columns: what fails, how it is detected, what the system does, how it
recovers, and what the log shows. Behavior marked *(tested)* has a unit or
process test. The one SIMULATED soak (6.7 h, ended by a host reboot; §8)
showed only the sensor kill -9 row (`kill_climate`) and the sensor unplug
row (`unplug_soil`). The hub kill was planned but never ran. There is no
48 h soak (§8, §12). Rows for the store, hub and supervisor are **Reviewed
by Awwad (2026-12-16)**.

### Sensor workers and the supervisor (Reviewed by Awwad (2026-12-16))

| Failure | Detected by | System does | Recovers | Log shows |
|---|---|---|---|---|
| Sensor process killed (kill -9) or crashes | Supervisor: heartbeat EOF on its pipe, then `waitpid` (SIGCHLD via signalfd). Hub: the peer ends the sensor's last open connection (EOF or recv error), so it calls `analysis_sensor_health(s, FAULT)` (`ed8f144`, CONTRACT §3). It does not do this for unplug/FAULT records or for connections it closes itself | Other processes keep running. The analysis marks the sensor DOWN at once and `SENSOR_SUSPECT` goes to ALERT. If the sensor also stays silent past the stale limit, the hub marks it stale (DEGRADED) | Restart after a backoff of 1, 2, 4 … 60 s. The new process's seq restarts at 0. With its first record the analysis goes DOWN → RECOVERING, then OK after 10 good samples *(tested: `test_kill9_each_child`, `test_kill9_sensor_process_down`; seen in `eval/smoke-929ba16/`)* | supervisor: `heartbeat EOF`, `<name> pid=N killed by signal 9`, `restarting <name> in <ms>`, `spawned`. hub: `<S>: last connection ended (EOF): analysis marks the sensor process down …`, `sensor <S> OK -> DOWN: <S> process down`, `diag SENSOR_SUSPECT OK -> ALERT`, then `new worker process`, `DOWN -> RECOVERING`, `recovered after N min (process down)` |
| Sensor process hung | No heartbeat byte for 5 s | SIGTERM, then SIGKILL 2 s later | Restarted as above *(tested: `test_sigstop_hung`)* | `<name> pid=N hung: no heartbeat for … ms`, `restarting …` |
| Restart storm (> 5 deaths in 120 s) | Supervisor death count | That child becomes FAILED-BACKOFF and is retried every 60 s. The other children keep running | A child that stays up 60 s resets its backoff; `RECOVERED` is logged *(tested: `test_storm_limit`)* | `FAILED-BACKOFF`, later `RECOVERED` |
| Configuration error (exit 2) | Exit code | FAILED-CONFIG, retried at most every 300 s, never in a tight loop | When the configuration is fixed *(tested: `test_exit2_no_loop`)* | `FAILED-CONFIG` with the exit code |
| Simulated timeline exhausted (exit 3, past 400 simulated days) | Exit code | DONE, never restarted. `--speed`/`--hours` combinations that would reach 390 days are refused at start | None needed *(tested: `test_exit3_never`, `test_speed_margin_refused`)* | `DONE` |
| Supervisor dies | Children: EPIPE on the heartbeat write, or `getppid()` changes | All children exit 0 on their own, so no orphans are left | `gh_supervisor --continue` resumes the same run (same `sim.conf` and `events.txt`) *(tested: `test_supervisor_crash`, `test_continue_keeps_files`)* | Each child's last line; then a new supervisor startup line with `mode=continue` |
| Second supervisor on the same run dir | `flock` on `supervisor.lock` | The second one exits 1 | n/a *(tested: `test_second_supervisor_refused`)* | The refusal |

### IPC and hub (Reviewed by Awwad (2026-12-16); sender side is Abdullah's)

| Failure | Detected by | System does | Recovers | Log shows |
|---|---|---|---|---|
| Hub down or restarting | Sensor `connect`/`send` errors | Workers keep sampling and queue up to 256 records. When the queue is full, the oldest record is dropped and counted. The workers never exit because the hub is missing | Reconnect with backoff from 100 ms, doubling up to 5 s. The queue is sent oldest first. The supervisor restarts the hub like any child | sensor logs: rate-limited send/connect errors, drop counts in the 10-min stats line. supervisor: hub end and restart |
| Hub restart loses analysis history | — (by design, no persisted analysis state) | After the restart, every sensor starts UNKNOWN with the startup grace, the 2–3 h trend windows refill, and the counters restart from 0 | Diagnoses return once their windows refill (`docs/ANALYSIS.md` §11, review m10) | hub startup line |
| Bad packet (wrong length, magic, version, CRC, fields) | `gh_msg_decode` | Dropped and counted by error kind, under the connection's sensor. It never reaches the analysis or the store. The connection stays open | Next valid packet | Counters in `status` (`sensor.<S>.decode_errors.<kind>`) and the hub stats line |
| Records lost in transport | seq gap within one connection | Counted (`seq_gaps`, `records_lost`) | — | `status` and the stats line |
| Sensor silent (no records) | No record for `max(3 × period, 10 s)` (hub) / `max(10 periods, 10 s)` (analysis) | Hub health becomes DEGRADED. The analysis marks the sensor STALE, and `SENSOR_SUSPECT` goes to ALERT | First new record | hub: `data stale`, then `data RECOVERED` |
| Second hub | `connect()` to an existing `hub.sock` succeeds | The new hub exits 1 and leaves the socket alone | n/a | The supervisor logs that another hub answers on `hub.sock` |
| fd table full (EMFILE/ENFILE) | `accept4` error | Listener paused until the next 1 s tick, so there is no busy loop | Next tick | Counted, logged rate-limited |

### Storage (Reviewed by Awwad (2026-12-16))

| Failure | Detected by | System does | Recovers | Log shows |
|---|---|---|---|---|
| `write` or `fsync` fails | Return value, logged with `log_errno` | Store goes FAILED. The hub keeps running without storage and counts `records_dropped_store_down`. A record whose flush failed counts as `records_uncertain`, never as dropped | Close + reopen at 1, 2, 4 … 30 s *(tested: injected faults in `test_store.c`, store fault in `test_hub.c`)* | One `STORE DEGRADED` and one `STORE RECOVERED` line per outage. While the outage lasts, a `store still DEGRADED` WARN (attempts, records dropped, next try) at most once a minute (`HUB_STORE_SUMMARY_NS`) |
| Crash or power cut mid-write | Recovery scan on open | Torn tail truncated. RECOVERY COMMIT written for uncommitted DATA. Mid-segment corruption is sealed, not truncated | Writing resumes at last durable `rec_no` + 1 *(tested: `test_store_crash.c`, kill -9 loop)* | Discarded bytes, last good rec_no/seq/sensor; ERROR for mid-segment corruption |
| Disk fills over a long run | Bounded by design | Retention keeps at most 64 segments of 1 MiB | — | — |

### Sensor data (analysis; owner Abdullah)

| Failure | Detected by | System does | Recovers | Log shows |
|---|---|---|---|---|
| Sensor unplugged | Records with `status = FAULT` | `SENSOR_SUSPECT` ALERT within one tick. Diagnoses that need the sensor become `degraded` (dead reckoning for soil, held state for climate) | ≥ 10 good readings and ≥ 2 min, then OK *(tested; B5: `dropout` scenario)* | sensor log: fault window begins/ends, FAULT and OK-again transitions. hub: health transition. Analysis log: "recovered after N min (cause)" |
| Missing samples (random loss) | Estimated loss fraction from time gaps | WATCH at ≥ 10 % loss, ALERT at ≥ 50 % | Exit at < 5 % / < 30 % (hysteresis) | Analysis transitions |
| Stuck sensor | All channels identical for ≥ 12 readings and ≥ 10 min | ALERT. The sensor is unusable for the plant diagnoses | Recovery holdoff as above | Analysis transitions |
| Spikes | Hampel filter with per-channel floors | Spike rejected (never reaches the features). Repeated spikes → WATCH | — | Analysis counters and transitions |
| Drift (soil up, dew point up) | Regression slope ≥ threshold and ≥ 4 standard errors | WATCH after 30 min, ALERT after 90 min | Exit at the lower slope | Analysis transitions |
| Out of range | Fixed physical ranges (e.g. T −40…85 °C) | Reading rejected. 5 in a row → ALERT | — | Analysis transitions |
| Wall-clock step back > 1 s | `t_sample_ns` goes back | That sensor's history is reset and counted | Refills | Rate-limited WARN |

Known gaps in this table, from B5 (`eval/b5/SUMMARY.md`): a **downward**
soil drift, a slow soil drift and light stuck at night are not detected
(recall 0). A downward soil drift is read as faster drying.

### Shared run files (owner Abdullah: `src/sensors/evfile.c`, `simconf.c`)

| Failure | Detected by | System does | Recovers | Log shows |
|---|---|---|---|---|
| Torn line in `events.txt` (a writer crashed) | No trailing `\n` | The next append first ends it as one invalid line, so it is never merged with the next event | — | WARN for the invalid line in every worker |
| `events.txt` truncated, replaced or deleted during a run | Size shrinks, or the inode changes | The worker logs an ERROR and rebuilds its simulator from scratch | Same state as a freshly started worker | ERROR |
| `sim.conf` missing or invalid / unreadable | Parse / open error | Exit 2 (no restart loop) / exit 1 (restart with backoff) | When fixed | Worker error line; supervisor FAILED-CONFIG or restart |

## 8. Constraints and substitutions

**No hardware.** Andrew Roberts left the team and kept the Raspberry Pi and
all the sensors (`README.md`, `CLAUDE.md`). The system therefore runs on
plain Linux. A hardware abstraction layer offers three backends: `SIM`
(synthesized), `REPLAY` (recorded trace) and `REAL`. Only `SIM` is
implemented in the workers: `sim.conf` must say `backend=SIMULATED`
(CONTRACT §3).

**SIMULATED is labeled everywhere** (CONTRACT §0):

| Where | How |
|---|---|
| Log lines | `[SIMULATED]` label in every process (`log_set_label`) |
| IPC records | `backend` byte at offset 8 of every `gh_msg` |
| Storage | the whole `gh_msg`, `backend` byte included, inside every DATA record |
| Status file | first line `backend=SIMULATED`; also `analysis.backend` |
| `sim.conf` | `backend=SIMULATED` (required) |
| Datasets and replay | `gh_simgen` files and the `gh_analyze` CSV (`# SIMULATED` first line) |
| Reports | `EVALUATION.md` and `eval/b5/SUMMARY.md` say SIMULATED at the top |

The analysis reports the least real backend it has seen, so it never
claims REAL without evidence (`docs/ANALYSIS.md`).

| We wanted | We use | What it costs |
|---|---|---|
| Raspberry Pi + soil probe, BME280, light sensor | A simulator (`src/sim`) behind the HAL, on Linux (Docker `gcc:14` for asan/valgrind) | No real measurement anywhere in the project |
| Real faults (an unplugged cable, a failing probe) | Injected faults: `unplug missing stuck spike drift` in `events.txt`, built-in scenarios, and held-out fault files for B5 | The faults have the shapes we designed. B5 adds held-out faults and seeds, but they come from the same simulator |
| Ground truth from the real plant | The simulator's own truth files (`truth_*.csv`), never read by the analysis (`test_no_truth_leakage`) | Accuracy is measured against our own model of the plant |
| A 48 h soak on live sensors (spec §3.4, §5) | One soak of the full system on the SIMULATED backend (speed 1), planned for 15 h. A host reboot ended it after 6.7 h | **The spec's 48 h requirement is not met.** The soak ran about 14 % of the required length. It shows process, storage and supervision behavior, not sensor behavior |

**What simulation cannot show:**

- **Sensor noise and calibration.** This was the main risk in
  `PROBLEM.md` (cheap soil probes are inconsistent). The simulator's noise
  and fault shapes are our own, and the thresholds were fitted to it
  (`docs/ANALYSIS.md` §11: air moisture, where drift is added, soil
  physics, fault sizes).
- **Climate faults change only the temperature.** During a simulated
  climate fault, T and RH can be mismatched in a way a real sensor would
  not produce (`EVALUATION.md`).
- **Hardware timing.** There is no I2C, ADC or GPIO path, so sampling
  jitter, bus errors and read latency on a Pi are not measured.
- **Power loss.** kill -9 keeps the page cache, so a real power cut (lost
  or garbage suffixes) is covered only by the truncation and garbage tests
  (CONTRACT §5, limitation 3). SD-card wear is not exercised.
- **The demo fault.** Physically unplugging a sensor is replaced by an
  injected `unplug` event or kill -9 of a sensor process.

**The 48 h soak requirement is not met.** The spec asks for at least 48
continuous hours in the week before demos. The deadline had already passed
when the soak started, so a 48 h run was not possible. There was one
soak: Awwad's, on the SIMULATED backend at speed 1, `main` at `929ba16`,
planned for 15 h. It ran from 2026-12-14 22:42 to 2026-12-15 05:22 local
time: 6.7 h, about 14 % of 48 h. A reboot of the host ended it
(`soak/run-2026-12-14/host_reboot.txt`). The supervisor logged an orderly
SIGTERM shutdown: every child exited with code 0 and the store closed
normally. There is no time to repeat it.

The soak checker reports **FAIL, 6 of 8 checks**
(`soak/run-2026-12-14/soak_report.md`, SIMULATED):

- **Passed:** startup, labeling (0 of 1057 log lines without
  `[SIMULATED]`), heartbeats (399, every 60 s), RSS (no growth flagged),
  event counts, and store (52 722 DATA records, `rec_no` contiguous, 0 bad
  bytes).
- **Injections: FAIL.** `unplug_soil` and `kill_climate` passed; each
  recovered 2.0 s after the fault window ended or after the kill. The
  `heat` fault was detected (`HEAT_STRESS` WATCH → ALERT), but its planned
  end, and so its recovery, fell after the reboot. `kill_hub` and the
  scheduled stop never ran.
- **Shutdown: FAIL.** "Not orderly" is the checker's rule: it expects the
  scheduled stop step in `injections.log`. The supervisor's own log shows
  an orderly SIGTERM shutdown, caused by the reboot.

A short smoke run from the same commit is in `eval/smoke-929ba16/`; it is
not the soak. The simulator itself allows a 48 h wall-clock run only up to
`speed` 200 (400 simulated days; CONTRACT §3), and the B5 tests cover
speeds 1–200.

## 9. Evaluation plan

**Done: detection accuracy (B5, SIMULATED).** 570 replay runs, held-out
seeds 101–110, speeds 10/60/200, scored against the simulator's truth and
against a one-threshold baseline. Full results: `eval/b5/SUMMARY.md`. To
reproduce: `sh scripts/eval/b5_docker.sh`. Headline at speed 60:

- `HEAT_STRESS`: precision 1.0, recall 1.0, 0 false alarms/day. The
  baseline has precision 0.38, 0.53 false alarms/day and 9.5 alerts per
  episode.
- `SOIL_DRYING`: recall 1.0, ALERT a median 2.46 h before the soil reaches
  30 %, 0.042 false alarms/day (baseline 0.32). Precision is only 0.45:
  most false ALERTs start just above the 35 % gray zone, where the
  simulated owner waters.
- `SENSOR_SUSPECT`: precision 1.0 at ALERT. Recall is 0.45 at ALERT and
  0.80 at WATCH or worse. The baseline only finds unplugs (recall 0.13).

**Measured in the soak** (SIMULATED, speed 1, 6.7 h, ended by a host
reboot; §8). Source: `soak/run-2026-12-14/soak_report.md`.

| Measurement | Result | Source of the data |
|---|---|---|
| RSS per process | 6 process segments, none flagged. Hub flat at 2372 kB; sensor workers 2404–2520 kB; supervisor 1992–1996 kB | Supervisor heartbeat lines (`rss_kb`), `rss.png` |
| Liveness | 399 heartbeats, every 60 s; all 4 children alive in each | `logs/supervisor.log`, `heartbeats.csv` |
| Cumulative event counts | deaths 1, restarts 1, hung 0. Hub: 0 seq gaps, 0 records lost, 0 decode errors | Last heartbeat, shutdown stats lines |
| Mechanism E: sensor kill -9 (`kill_climate`) | Reaped at once, respawned after the 1 s backoff; the new worker's records reached the hub 2.0 s after the kill | `supervisor.log`, `hub.log` |
| Fault injection: `unplug_soil` | Detected at the start of the fault window (SOIL FAULT, `SENSOR_SUSPECT` ALERT); hub health OK 2.0 s after the window ended | `sensor-soil.log`, `hub.log` |
| Fault injection: `heat` | `HEAT_STRESS` WATCH → ALERT. Recovery not seen: the planned end fell after the reboot | `hub.log` |
| Store | 52 722 DATA, 14 501 COMMIT, `rec_no` contiguous, 0 RECOVERY commits, 0 bad bytes, 5 641 352 bytes | `data/`, read back by the checker |

**Not measured in the soak.** The hub kill and the scheduled stop never
ran, and the checker does not compute latency or CPU. Where each one is
covered instead:

| Measurement | Covered by (not the soak) |
|---|---|
| Mechanism D: crash recovery (kill -9 of the writer mid-batch; record contiguity and the recovery log) | `tests/test_store_crash.c` (kill -9 of a writing child, 20 times); `eval/a6` Exp 3 (100 kill -9 trials on one store dir) |
| Mechanism E: hub crash and restart | `tests/test_hub.c` (kill -9 of the hub with real workers); `eval/a6` Exp 2 (30 hub kill -9 trials) |
| Full soak schedule, `kill_hub` and stop included | `make soakcheck` miniature: **accelerated** (SIMULATED, speed 120, 10 simulated h in about 5 min), 8/8 PASS on the committed tree (`process/awwad/PROMPTLOG.md`). It is not a substitute for a long run |
| Sample-to-storage latency | `eval/a6` Exp 1 (`t_commit_ns − t_sample_ns` per record) |
| CPU per process | Recorded in every heartbeat (`cpu_ticks`), not analyzed |
| 48 h behavior | Not measured anywhere |

We do not commit to numeric targets that are not already in the code. The
bounds the code enforces are: hung detection at 5 s without a heartbeat,
restart backoff starting at 1 s, store batches at most 32 records or
1000 ms, and an unplugged sensor flagged within one analysis tick.

## 10. Ownership map

From `CLAUDE.md`:

| Partner | Owns |
|---|---|
| Awwad Alsubhi | `src/common`, `src/store` (D), `src/hub`, `src/supervisor` (E), `scripts/soak` |
| Abdullah Alshahrani | `src/sim`, `src/sensors`, `src/analysis`, `src/cli`, `scripts/eval` |
| Shared | `DESIGN.md`, `EVALUATION.md`, `README.md`, `docs/CONTRACT.md` |

Headers in `include/` belong to the owner of the matching `src/` directory.
Tests belong to the owner of the code under test. Changing a contract needs
both partners' agreement and an update to `docs/CONTRACT.md` in the same
commit.

## 11. AI use

- **Used for:** planning, exploring the code, writing tests, drafting code
  and documents, and reviews. Each partner works in their own clone and
  sessions. Each partner keeps a `PROMPTLOG.md` and raw transcripts under
  `process/<name>/`.
- **Not in the product:** no network access, Claude, LLM API, cloud
  inference or pretrained model at runtime (`CLAUDE.md` hard constraints).
  The decision logic in `src/analysis` is our own, and every threshold is
  explained in `docs/ANALYSIS.md`.
- **How to check the boundary:** the only sockets in `src/` are `AF_UNIX`
  (`src/sensors/uplink.c`, `src/hub/hub_net.c`, `src/supervisor/supervisor.c`;
  `grep -rn "socket(" src`). The product has no network interface at all.
  Python exists only in `scripts/eval/` (evaluation tooling, not the
  product).

## 12. Open items (as of 2026-12-15)

- **Fixed (merged, `0fcab13`): the hub did not build at HEAD.** `src/hub/hub.c`
  called `analysis_init()` with no argument, but B3 changed the API to
  `analysis_init(const struct gh_analysis_cfg *)`. `make` stopped there, so
  `make test`, `make asan` and `make memcheck` could not run either. The
  hub now calls `analysis_init(&acfg)`. This is
  Awwad's change (CONTRACT §2). B5 worked around it by compiling only
  `gh_simgen` and `gh_analyze` (`scripts/eval/b5_build.sh`).
- **A dead sensor process is not reported to the analysis.** CONTRACT §2
  says "process died → `analysis_sensor_health(s, FAULT)`". In
  `src/hub/hub.c`, `analysis_sensor_health` is called only from
  `health_changed()`, which runs on a record status change or on
  staleness. The analysis ignores DEGRADED calls. So the analysis's DOWN
  state is never set by the running system. A killed sensor shows up only
  as STALE, and only if the restart takes longer than the stale limit.
  **Fixed (merged, `ed8f144`).** The hub now calls
  `analysis_sensor_health(s, FAULT)` when the peer ends a sensor's last
  connection, and only then: unplug records do not trigger it. The kill -9
  row in §7 now describes the merged code (`test_kill9_sensor_process_down`;
  smoke run in `eval/smoke-929ba16/`).
- **Startup grace accepted by Awwad.** He keeps the proposed value: 60 s +
  1 period (`TH_STARTUP_GRACE_WALL_S`, `docs/ANALYSIS.md` §4). CONTRACT §2
  now records it as accepted (item 1).
- **Contract sections still pending:** the hub and supervisor sections and
  `supervisor.lock` are accepted by Abdullah (2026-12-14). Still pending:
  the analysis additions 2–5 (Awwad), the soak files (Abdullah) and the CLI
  entry (Awwad) (CONTRACT §2–3).
- **Built since the first version:** the CLI (`build/greenhousectl`) and the
  soak tooling (`scripts/soak`, `make soakcheck` miniature).
- **Soak: 6.7 h, not 48 h.** One SIMULATED speed-1 soak (`main` at
  `929ba16`), planned for 15 h, ran 2026-12-14 22:42 → 2026-12-15 05:22
  local, about 14 % of 48 h, and was ended by a host reboot. Checker: FAIL,
  6 of 8 (`soak/run-2026-12-14/soak_report.md`; details in §8). The spec's
  48 h requirement is not met.

## Changelog

- **2026-12-14 (M4), first version.** There was **no M2 version** of this
  document: `DESIGN.md` does not appear anywhere in the git history. At M2
  the design lived in `CLAUDE.md` (team rules, mechanisms D and E) and in
  `docs/CONTRACT.md` (message format, analysis API stub; commit `7c8d328`).
  This version was written at M4 from the code as built. Sections about
  Awwad's code are marked "Awwad to review".
- **2026-12-15 (M5).** After merging `origin/main`: the §7 kill -9 row
  matches the merged hub (FAULT to the analysis on connection loss,
  `ed8f144`). The two §12 hub items are marked fixed. The CLI and soak
  tooling are no longer listed as missing, and the smoke evidence
  (`eval/smoke-929ba16/`) is recorded. The speed-1 soak is recorded as
  about 15 h (2026-12-14 22:42 to about 13:42 the next day), not 48 h, and
  §8 states that the spec's 48 h requirement is not met.
- **2026-12-16 (M5), Awwad's review.** The soak result replaces the plan:
  it ran 6.7 h of the planned 15 h (22:42 → 05:22 local) and was ended by
  a host reboot, checker FAIL 6 of 8 (§8, §12, `soak/run-2026-12-14/`).
  §9 is split into what the soak measured and what it did not, with
  pointers to the tests, `eval/a6` and the accelerated `make soakcheck`
  miniature. §5 uses the soak's measured store size (≈ 41 MB per 48 h) and
  notes that the 1 s limit sets the batch size. §7 adds the once-a-minute
  `store still DEGRADED` WARN. The stale `hub.c:682` reference is gone.
  Every "Awwad to review" marker is now "Reviewed by Awwad (2026-12-16)".
