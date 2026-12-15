# Design: CS370 Smart Greenhouse

Shared file (Abdullah Alshahrani, Awwad Alsubhi). This document describes
the system **as built**, at M4. Every statement points at the code or at a
document in this repository. Interfaces are specified in `docs/CONTRACT.md`;
the analysis rules and thresholds are specified in `docs/ANALYSIS.md`. When
this file and those two disagree, those two win.

Sections marked **Awwad to review** describe code that Awwad owns (store,
hub, supervisor, run directory, logging). Abdullah wrote them from
`docs/CONTRACT.md` and the source, and Awwad has not checked them yet.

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

**Awwad to review** (supervisor, hub, store, run directory).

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

**Not built yet.** There is no CLI (`src/cli` does not exist), no soak
script (`scripts/soak` does not exist), and `make soakcheck` only prints a
TODO (`Makefile`). See §12.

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

**Awwad to review.**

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

**Awwad to review** (hub, supervisor). The sensor workers are Abdullah's.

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

**Awwad to review.** Source: CONTRACT §5.

| Question | Answer |
|---|---|
| What is stored | Every valid `gh_msg` record (64 bytes, with its `backend` byte) inside a 96-byte DATA record (`rec_no`, `t_append_ns`). There is also a 40-byte COMMIT record per flushed batch (`first_rec..last_rec`, `t_commit_ns`) |
| Rate | 2.2 records/s at the default periods (§2), written in batches of 32 records or every 1000 ms, whichever comes first, each batch fsynced |
| Format | `[len u32][crc u32][payload]`, little-endian, CRC-32 over len + payload. Segments `seg-NNNNNNNNNN.log`, 1 MiB each (default) |
| Retention | At most 64 segments (default), oldest deleted first, so at most 64 MiB on disk. 48 h at 2.2 records/s is about 380 000 DATA records (≈ 36 MB) plus at most one COMMIT per batch, which fits the bound. CONTRACT §5 gives the larger 3-records/s estimate (≈ 50 MB) |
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
process test. No row has been seen in a 48-hour soak yet (§8, §12). Rows
for the store, hub and supervisor are **Awwad to review**.

### Sensor workers and the supervisor (Awwad to review)

| Failure | Detected by | System does | Recovers | Log shows |
|---|---|---|---|---|
| Sensor process killed (kill -9) or crashes | Supervisor: heartbeat EOF on its pipe, then `waitpid` (SIGCHLD via signalfd). The hub only sees the connection close. It does **not** call `analysis_sensor_health(s, FAULT)` (see §12) | Other processes keep running. If the sensor stays silent past the stale limit, the hub marks it stale (DEGRADED). The analysis then marks it STALE, and `SENSOR_SUSPECT` goes to ALERT | Restart after a backoff of 1, 2, 4 … 60 s. The new process's seq restarts at 0 *(tested: `test_kill9_each_child`)* | supervisor: `heartbeat EOF`, `<name> pid=N killed by signal 9`, `restarting <name> in <ms>`, `spawned`. hub: the connection closing, then a new connection marked as a new worker process; `data stale` / `data RECOVERED` if the gap was long enough |
| Sensor process hung | No heartbeat byte for 5 s | SIGTERM, then SIGKILL 2 s later | Restarted as above *(tested: `test_sigstop_hung`)* | `<name> pid=N hung: no heartbeat for … ms`, `restarting …` |
| Restart storm (> 5 deaths in 120 s) | Supervisor death count | That child becomes FAILED-BACKOFF and is retried every 60 s. The other children keep running | A child that stays up 60 s resets its backoff; `RECOVERED` is logged *(tested: `test_storm_limit`)* | `FAILED-BACKOFF`, later `RECOVERED` |
| Configuration error (exit 2) | Exit code | FAILED-CONFIG, retried at most every 300 s, never in a tight loop | When the configuration is fixed *(tested: `test_exit2_no_loop`)* | `FAILED-CONFIG` with the exit code |
| Simulated timeline exhausted (exit 3, past 400 simulated days) | Exit code | DONE, never restarted. `--speed`/`--hours` combinations that would reach 390 days are refused at start | None needed *(tested: `test_exit3_never`, `test_speed_margin_refused`)* | `DONE` |
| Supervisor dies | Children: EPIPE on the heartbeat write, or `getppid()` changes | All children exit 0 on their own, so no orphans are left | `gh_supervisor --continue` resumes the same run (same `sim.conf` and `events.txt`) *(tested: `test_supervisor_crash`, `test_continue_keeps_files`)* | Each child's last line; then a new supervisor startup line with `mode=continue` |
| Second supervisor on the same run dir | `flock` on `supervisor.lock` | The second one exits 1 | n/a *(tested: `test_second_supervisor_refused`)* | The refusal |

### IPC and hub (Awwad to review; sender side is Abdullah's)

| Failure | Detected by | System does | Recovers | Log shows |
|---|---|---|---|---|
| Hub down or restarting | Sensor `connect`/`send` errors | Workers keep sampling and queue up to 256 records. When the queue is full, the oldest record is dropped and counted. The workers never exit because the hub is missing | Reconnect with backoff from 100 ms, doubling up to 5 s. The queue is sent oldest first. The supervisor restarts the hub like any child | sensor logs: rate-limited send/connect errors, drop counts in the 10-min stats line. supervisor: hub end and restart |
| Hub restart loses analysis history | — (by design, no persisted analysis state) | After the restart, every sensor starts UNKNOWN with the startup grace, the 2–3 h trend windows refill, and the counters restart from 0 | Diagnoses return once their windows refill (`docs/ANALYSIS.md` §11, review m10) | hub startup line |
| Bad packet (wrong length, magic, version, CRC, fields) | `gh_msg_decode` | Dropped and counted by error kind, under the connection's sensor. It never reaches the analysis or the store. The connection stays open | Next valid packet | Counters in `status` (`sensor.<S>.decode_errors.<kind>`) and the hub stats line |
| Records lost in transport | seq gap within one connection | Counted (`seq_gaps`, `records_lost`) | — | `status` and the stats line |
| Sensor silent (no records) | No record for `max(3 × period, 10 s)` (hub) / `max(10 periods, 10 s)` (analysis) | Hub health becomes DEGRADED. The analysis marks the sensor STALE, and `SENSOR_SUSPECT` goes to ALERT | First new record | hub: `data stale`, then `data RECOVERED` |
| Second hub | `connect()` to an existing `hub.sock` succeeds | The new hub exits 1 and leaves the socket alone | n/a | The supervisor logs that another hub answers on `hub.sock` |
| fd table full (EMFILE/ENFILE) | `accept4` error | Listener paused until the next 1 s tick, so there is no busy loop | Next tick | Counted, logged rate-limited |

### Storage (Awwad to review)

| Failure | Detected by | System does | Recovers | Log shows |
|---|---|---|---|---|
| `write` or `fsync` fails | Return value, logged with `log_errno` | Store goes FAILED. The hub keeps running without storage and counts `records_dropped_store_down`. A record whose flush failed counts as `records_uncertain`, never as dropped | Close + reopen at 1, 2, 4 … 30 s *(tested: injected faults in `test_store.c`, store fault in `test_hub.c`)* | One `STORE DEGRADED` and one `STORE RECOVERED` line per outage |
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

