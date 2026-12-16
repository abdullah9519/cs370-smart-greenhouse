# Interface Contract

Shared file (both partners). Any change to a section below is a contract
change: both partners agree, and the code, tests, and this file change in the
same commit.

## 0. Labeling rule

Every reading carries a `backend` (`SIM`, `REPLAY`, `REAL`). Data from `SIM`
is **synthesized** and must be labeled `SIMULATED` (and `REPLAY` labeled
`REPLAY`) everywhere it surfaces:

| Where            | How                                                         |
|------------------|-------------------------------------------------------------|
| Log lines        | `log_set_label("SIMULATED")` in every process using sim data |
| IPC records      | `backend` byte (offset 8)                                   |
| Storage records  | `gh_msg` stored whole, including `backend` (§5)            |
| Status file      | `backend=SIMULATED` line, always present                    |
| CLI / reports    | banner or column showing `gh_backend_name(...)`             |

`gh_backend_name()` returns the canonical strings: `SIMULATED`, `REPLAY`, `REAL`.

## 1. IPC message (`include/msg.h`, `src/common/msg.c`) — owner: Awwad

Fixed 64-byte record, explicit **little-endian** serialization (not a struct
dump; no padding, no host-endianness dependence).

| Off | Size | Field        | Notes                                              |
|----:|-----:|--------------|----------------------------------------------------|
|   0 | u32  | magic        | `0x47484D31` ("GHM1")                              |
|   4 | u16  | version      | `1`                                                |
|   6 | u8   | sensor_id    | 0 SOIL, 1 CLIMATE, 2 LIGHT                         |
|   7 | u8   | status       | 0 OK, 1 DEGRADED, 2 FAULT                          |
|   8 | u8   | backend      | 0 SIM, 1 REPLAY, 2 REAL                            |
|   9 | u8×3 | reserved     | must be 0                                          |
|  12 | u64  | seq          | per sensor process, increments by 1 from 0        |
|  20 | u64  | t_sample_ns  | `CLOCK_REALTIME` at sample time, ns since epoch    |
|  28 | f64  | soil_pct     | %, SOIL only                                       |
|  36 | f64  | temp_c       | °C, CLIMATE only                                   |
|  44 | f64  | rh_pct       | % relative humidity, CLIMATE only                  |
|  52 | f64  | lux          | lux, LIGHT only                                    |
|  60 | u32  | crc32        | CRC-32 (zlib/IEEE) of bytes 0..59                  |

f64 fields are IEEE-754 binary64 bit patterns.

**Field ownership / NaN rule.** SOIL owns `soil_pct`; CLIMATE owns `temp_c`
and `rh_pct`; LIGHT owns `lux`. Fields not owned by the sensor are always NaN.
Owned fields are finite when status is OK or DEGRADED; in a FAULT record they
may be NaN (no reading). Range plausibility (e.g. soil 140%) is *not* checked
here — it is the analysis' job (`GH_DIAG_SENSOR_SUSPECT`).

**API.**
- `gh_msg_init(m, sensor, backend)` — version set, status OK, all values NaN.
- `gh_msg_encode(m, out[64])` — validates first; refuses invalid records.
- `gh_msg_decode(buf, len, out)` — checks, in order: NULL, `len == 64`,
  magic, version, CRC, reserved bytes, enum ranges, field rule.
- `gh_msg_validate(m)`, `gh_msg_strerror(rc)`.

All return `0` or a negative `enum gh_msg_err`: `E_NULL`, `E_LEN`, `E_MAGIC`,
`E_VERSION`, `E_CRC`, `E_RESERVED`, `E_ENUM`, `E_FIELDS`. A record that fails
decode is dropped by the hub, counted, and logged; it never reaches analysis.

**Versioning.** Any layout or semantic change bumps `GH_MSG_VERSION`. Old
versions are rejected, not guessed at.

**Transport.** Sensor processes connect to `$GH_RUN_DIR/hub.sock`
(`AF_UNIX`, `SOCK_SEQPACKET`). One record per packet, exactly 64 bytes;
any other packet length is `E_LEN`.

**Sender behavior (`src/sensors/uplink.c`).** *Accepted by Awwad
(2026-12-14).*
- The worker only sends; the hub never replies. There is no handshake. The
  hub learns the sensor from `sensor_id`.
- Sends never block (`MSG_DONTWAIT`). Records wait in a fixed queue of 256.
  When it is full, the **oldest** record is dropped and counted.
- Connect retries back off from 100 ms, doubling up to 5 s, forever. A
  worker never exits because the hub is missing. On reconnect, the queued
  records are sent oldest first.
- A connection that dies within 10 s of `connect()` succeeding is
  **short-lived** and counts as a failed attempt: the backoff keeps growing
  (a hub that accepts and drops connections is not hammered once per
  record). Only a connection that stayed up 10 s resets the backoff; when
  such a connection drops, the worker reconnects at once. Repeated send
  errors and reconnects are rate-limited in the log (first 3 in full, then
  one line a minute with a suppressed count).
- **Delivery.** `send()` accepting a record only means the kernel queued it
  in the socket. It is not storage: records the hub has not read when its
  end closes are lost (they still count as sent by the worker).
- **seq**: +1 for every record the simulator produced for sending, from 0
  in each worker process. A missing sample (sim fault `missing`) produces no
  record and uses no seq.
  - A **reconnect** of a running worker keeps seq (no reset).
  - A **worker restart** resets seq to 0 (always on a new connection).
    Records still queued in a worker that is killed are lost and leave **no**
    gap in seq, because the new process starts again at 0.
  - So, within one worker process, a gap in seq at the hub means transport
    loss only (queue overflow, or records in a dead socket). Missing samples
    and slots that fell due while no worker ran show as time gaps (expected
    period vs received).
  - The hub should keep seq per connection and treat seq 0 on a new
    connection as a new worker process. (Proposed: identify the process with
    `SO_PEERCRED`, because a restarted worker's seq 0 can itself be lost to
    queue overflow.)
- `t_sample_ns` is CLOCK_REALTIME read right after the worker wakes for the
  sample, never the simulated time.

## 2. Analysis API (`include/analysis.h`) — owner: Abdullah

```c
struct gh_analysis_cfg {
    enum gh_backend backend;              /* label before any record      */
    uint32_t speed;                       /* simulated s per wall s       */
    uint32_t period_ms[GH_SENSOR_COUNT];  /* wall-clock sample periods    */
};
int  analysis_init(const struct gh_analysis_cfg *cfg);
void analysis_feed(const struct gh_msg *m);
void analysis_sensor_health(enum gh_sensor s, enum gh_status st);
void analysis_tick(uint64_t now_ns);          /* called ~1 Hz by hub */
int  analysis_report(struct gh_report *out);
void analysis_free(void);
```

Called only from the hub's single thread, in this pattern:
`init` once → many `feed` (each decoded record) / `sensor_health` (when the
hub or supervisor sees a sensor process die: FAULT; see below) / `tick`
(~1 Hz, `CLOCK_REALTIME` ns) → `report` any time after `init` → `free` once
at shutdown. `free` is safe without `init`. Functions do not block and do no
I/O except logging.

**`analysis_init` configuration.** *Requested by Awwad (2026-12-14): his
hub already reads speed and periods from sim.conf and keeps them "for
analysis_init(cfg)" (`src/hub/hub.c`). Open, Awwad's side: the hub still
calls `analysis_init()` with no argument and must pass this struct; until
it does, the hub does not compile against this API.*
- `cfg == NULL` means backend SIM, speed 1, periods 5000/1000/1000 ms
  (soil, climate, light).
- `backend` labels the report before any record arrives. After that the
  least real backend wins (SIMULATED < REPLAY < REAL).
- `speed` (1..3600, simulated seconds per wall second, as in sim.conf)
  converts elapsed `t_sample_ns` into simulated time. Dwells and trends are
  in simulated time.
- `period_ms` (100..60000) are the **wall-clock** sample periods, used for
  staleness and loss.
- An invalid config returns -1 (ERROR logged) and the analysis stays
  uninitialised (`report` returns -1). Above speed 200 (the tested range)
  init logs a WARN.
- The hub fills it from `sim.conf` (`speed`, `period_ms_*`); without that,
  an accelerated run is analysed as speed 1.

**Process health vs sensor health.** *Accepted by Awwad (2026-12-14).* A
worker process can be
healthy while its sensor is not (an unplugged sensor sends FAULT records;
missing samples send nothing). A restarted worker can also be restarted in
the middle of an unplug. So:
- process died → `analysis_sensor_health(s, FAULT)` (as now);
- process restarted → **no** OK call. The sensor's health comes from the
  `status` of its records, starting with the first record of the new
  process (which is FAULT again if the unplug is still active);
- data silence is staleness, not a dead process. The worker heartbeats
  (§3) go only to the supervisor; the hub and the analysis never see them,
  so they cannot tell a hung worker from a silent sensor. Deciding that a
  worker is hung or dead is the supervisor's job (B2 review fix).

**Diagnoses** (`enum gh_diag`, exact):
`GH_DIAG_SOIL_DRYING`, `GH_DIAG_HEAT_STRESS`, `GH_DIAG_SENSOR_SUSPECT`,
`GH_DIAG_COUNT`.

**States** (`enum gh_state`): `OK`, `WATCH`, `ALERT`, `RECOVERING`.

**Report.**
```c
struct gh_diag_report {
    enum gh_state state;
    double confidence;     /* 0..1 */
    bool degraded;         /* this diagnosis uses missing/suspect inputs */
    char reason[96];       /* NUL-terminated */
};
struct gh_report {
    uint64_t generated_ns;
    struct gh_diag_report diag[GH_DIAG_COUNT];  /* indexed by enum gh_diag */
    bool degraded;          /* any input sensor not OK, or any diag degraded */
    enum gh_backend backend;/* source of the data; drives labeling */
};
```
Two degraded flags: per-diagnosis `degraded` says *this* conclusion was
reached with incomplete or suspect inputs (e.g. heat stress without light
data); top-level `degraded` says the system as a whole is running on less
than full sensor input. `backend` must be reported truthfully so the hub,
status file, and CLI can label output.

**Current state (B3).** The stub is replaced by the real pipeline
(`src/analysis/`, design and thresholds in `docs/ANALYSIS.md`). The enums,
`struct gh_report` and `gh_msg` above are **unchanged**; of the six
functions only `analysis_init` changed (the config above). Behavior a
caller can rely on:
- `analysis_report` returns -1 before `init` (and for NULL). Before any data
  every diagnosis is `OK`, confidence 0, degraded, reason "waiting for data".
- Reasons contain no comma (safe in CSV and key=value files).
- `backend` is the least real of the configured backend and every backend
  seen (SIMULATED < REPLAY < REAL).
- `sensor_health(s, FAULT)` marks the sensor DOWN until its next record. OK
  and DEGRADED calls are ignored (the agreed pattern sends none).
- Invalid records (failing `gh_msg_validate`) are ignored and counted.
- `tick` may come at any rate; about 1 Hz is assumed for the timing claims.
- No allocation: memory is fixed at build time.

**Additions — Proposed (B3); item 1 Accepted by Awwad (2026-12-14), items
2–5 pending Awwad.** Items 2–5 are additive and
optional: a hub that uses only the six calls above still works.
1. *Accepted by Awwad (2026-12-14).* **Startup grace** (behavior, not API). A sensor **never seen** since
   `init` stays UNKNOWN (its diagnoses degraded, no SUSPECT ALERT) until
   `max(10 periods, 60 s + 1 period)` of wall time after the first tick;
   then it becomes STALE (SUSPECT ALERT). The supervisor puts the sim.conf
   epoch 3 s ahead (`SUP_EPOCH_AHEAD_NS`), well inside the 60 s, which is
   the most a worker accepts (§3); the period covers the worker's connect
   backoff.
   **Ask Awwad:** the hub's start order, and whether 60 s is enough. The
   exact value is `TH_STARTUP_GRACE_WALL_S` in
   `src/analysis/analysis_internal.h`.
2. `int analysis_sensor_report(enum gh_sensor, struct gh_sensor_report *)`:
   per-sensor input state (`UNKNOWN OK SUSPECT FAULT STALE DOWN
   RECOVERING`), an issue bitmask, the age of the last record, the
   estimated loss, counters and a reason. For the status file and the CLI.
3. `int analysis_get_stats(struct analysis_stats *)`: cumulative counters
   (records, ignored, rejected, spikes, seq gaps, restarts, time
   regressions, waterings, ticks, problem episodes and recoveries per
   sensor, transitions per diagnosis). For the soak heartbeat's "cumulative
   event counts".
4. Name helpers `gh_diag_name`, `gh_state_name`, `gh_input_state_name`
   (stable strings, "INVALID" when out of range).
5. Status file (the format belongs to Awwad; his hub already writes the
   `analysis.*` keys of §3). Suggested additions in the same style:
   - `analysis.sensor.<S>.state=<INPUT_STATE>` and `.issues`, from item 2;
   - the item 3 counters as `analysis.stats.<name>`, and in the stats line.

All of these are in `include/analysis.h`. None is used by Awwad's code
until agreed.

## 3. Run directory — owner: Awwad

Root is `$GH_RUN_DIR`, default `./run`. Created by the supervisor at startup.

```
$GH_RUN_DIR/
  hub.sock        AF_UNIX SOCK_SEQPACKET listening socket (hub)
  status          current status, key=value text, one per line
  sim.conf        run configuration for the SIMULATED sensor workers (below)
  events.txt      shared, append-only list of injected events (below)
  supervisor.lock flock(LOCK_EX|LOCK_NB) held by the one supervisor of this
                  run dir (proposed by Awwad; Accepted by Abdullah (2026-12-14))
  data/           custom storage layer (Mechanism D) segment files
  logs/           one <component>.log per process (hub.log, supervisor.log,
                  sensor-soil.log, sensor-climate.log, sensor-light.log),
                  appended, O_APPEND
```

**Soak files** (*Proposed by Awwad (2026-12-14), pending Abdullah*). These are
written only by `scripts/soak` and are never read by the system's processes:
- `soak_meta.txt` (run_soak.sh): key=value. It holds the git hash, the dirty flag,
  host, start time, hours, compress/speed, heartbeat interval, the run dir's
  filesystem type, the load average at start, and the supervisor and inject.py pids.
- `injections.log` (inject.py): the ground truth of the fault schedule. It is
  append-only, with one fsynced tab-separated line per action (`wall_iso wall_ns
  sim_s step action target result details`).
- `supervisor.stdout`, `inject.stdout`: the nohup'd stdout/stderr.
- `soak_report.md`, `heartbeats.csv`, `rss.png`, `records.png` (check_soak.py).

inject.py writes `events.txt` directly, by the evfile_append rules below.
Because it cannot run the admission check, it verifies that every worker
logs `events.txt line N applied`. `greenhousectl inject` (CLI section below)
is the manual tool; it goes through `evfile_append_checked`.

**status file.** Written by the hub to `status.tmp` then `rename()`d over
`status`, so readers (CLI, soak checker) never see a partial file. Always
contains at least `backend=SIMULATED|REPLAY|REAL` and a timestamp; the other
keys are listed under "Hub process" below.

**data/.** Holds the Mechanism D record log: `seg-<n>.log` segment files and a
`LOCK` file that only the writer locks. Every stored record keeps its `backend`
inside the embedded `gh_msg`. The format is in section 5.

### events.txt: shared injected events (B2)
Code: `include/evfile.h`, `src/sensors/evfile.c` (owner: Abdullah).

**Status.** The **format** below (file name, header line, the six fields
and their meaning) was Awwad's proposal. The **reading and writing rules**
after it were added by Abdullah in B2, and changed after Awwad's B2 review
(admission check on injection, no file creation by writers, a refused
header stops the worker). *Accepted by Awwad (2026-12-14, as reported by Abdullah). Awwad's own
notes at `b99a29d` still list this section as pending, so he confirms it
in his review of this change.*

Format:

```
# gh-events v1: type target start_s end_s mag prob
heat none 118800 154800 10 0
unplug SOIL 72000 72600 0 0
```
- Whitespace-separated, exactly 6 fields, at most 255 bytes per line.
  `type` is a `sim_event_name()` (`heat lowlight clearsky dryair water
  unplug missing stuck spike drift`). `target` is `none` for environment
  events, else a `gh_sensor_name()`: `SOIL`, `CLIMATE` or `LIGHT`, spelled
  exactly. Times are elapsed **simulated** seconds since sim t = 0, with the
  window `[start_s, end_s)`. `mag` and `prob` are as in `struct sim_event`
  (`include/sim.h`).

Rules (Abdullah, B2; accepted as above):
- **Append-only.** The supervisor creates the file with only the header at
  the start of a run (`evfile_create`: tmp + fsync + rename). Nobody edits,
  truncates or replaces it during a run.
- **Writers** (the CLI) append only through `evfile_append`: one line on an
  `O_APPEND` descriptor under `flock(LOCK_EX)`, short and interrupted writes
  completed, then `fsync`. The file must already exist (no `O_CREAT`): a
  writer never creates it without its header, and a mistyped run directory
  fails instead of "succeeding" with no worker reading.
- **Admission (B2 review fix).** Under the same lock, before writing,
  `evfile_append` rebuilds the event table exactly as a worker does
  (scenario and seed from the `sim.conf` next to the file, then every line)
  and runs `sim_event_check` on the new event. It returns
  `EVFILE_APPEND_FULL` (-2) when the table already holds `SIM_MAX_EVENTS` =
  16 events (the scenario's built-in ones plus accepted injected ones), and
  `EVFILE_APPEND_REJECTED` (-3) for any other refusal (overlapping fault,
  heat headroom, ranges); in both cases nothing is written and the reason
  is logged and returned (`evfile_append_checked`). Because check and write
  are one step under the lock, concurrent injectors cannot overfill the
  table. The capacity is per run: expired events are not freed (freeing
  them would make a restarted worker's table depend on when it started). The lock serialises writers, so a line is never
  interleaved with another writer's even if it needs several `write()`s;
  readers take no lock, because they only consume complete lines.
- **Torn lines.** If the file does not end in `\n` (a writer crashed or a
  write failed midway), the next `evfile_append` first writes
  ` !torn-append\n`. The fragment becomes ONE invalid line (never merged
  with the next event, and a truncated number in it can never be read as a
  different valid event). A failed append returns -1 and must be retried.
- **Order and duplicates.** Every worker applies `sim_init(scenario, seed)`,
  then each line in file order through `sim_add_event`: at startup, after a
  restart, and when polling. A line is identified by its position, and a
  consumed byte is never read again, so no event is applied twice. Each
  worker's event table is therefore a pure function of (scenario, file
  contents), and all workers and restarts agree.
- **Incomplete line** (no `\n` yet): waits, and is applied once complete.
- **Blank lines and `#` lines** are ignored. If line 1 starts with
  `# gh-events v`, it must say `v1`, or the whole file is refused: a worker
  then stops with exit 2 (configuration error), at startup or when a
  rewritten file has such a header, instead of running without its events.
- **Invalid line** (does not parse, or is over 255 bytes): WARN, counted,
  skipped. **Rejected line** (parses, but `sim_event_check` refuses it:
  table full at `SIM_MAX_EVENTS` = 16 including scenario events, an
  overlapping fault on the same sensor, heat headroom, ranges): WARN with
  the reason, counted, skipped. Every worker rejects the same lines. With
  the admission check such a line only appears if something bypassed
  `evfile_append`.
- **Retroactive event** (`start_s` before the current simulated time):
  still applied, with a WARN, because deciding by "now" would make workers
  disagree. Refusing them is the CLI's job; it should require `start_s` at
  least `speed` simulated seconds (one wall second of polling lag) plus a
  few periods ahead of now.
- **Polling.** Each worker polls at every wake (at most 1 s apart): one
  `stat()`, and it reads new bytes only when the size grew. Workers may
  apply a new line up to ~1 s apart, which is harmless for future events.
- **Contract broken.** If the file shrinks, gets a new inode, or is
  deleted after being read, the worker logs an ERROR and rebuilds its
  simulator from scratch. It then equals a freshly started worker.
- **File errors** other than "does not exist yet" are logged with
  `log_errno` (once per errno). The current table is kept, and the read is
  retried at the next poll.

### sim.conf: SIMULATED run configuration
*Accepted by Awwad (2026-12-14, as reported by Abdullah). Awwad's own
notes at `b99a29d` still list this section as pending, so he confirms it
in his review of this change. Includes the
optional `boot_id` key.* Code:
`include/simconf.h`, `src/sensors/simconf.c`.

```
# gh-simconf v1 (SIMULATED run configuration; written by the supervisor)
version=1
backend=SIMULATED
scenario=normal
seed=42
speed=1
epoch_mono_ns=123456789000
epoch_real_ns=1765530000000000000
period_ms_soil=5000
period_ms_climate=1000
period_ms_light=1000
boot_id=0f3c2a51-8e4d-4b7e-9a10-3d2b1c0e9f88
```
- Written by the supervisor at the start of a run, **before** it starts the
  workers, with `simconf_write_atomic` (tmp + fsync + rename + directory
  fsync). Workers read it once at startup. Missing or invalid: exit 2. It
  exists but cannot be read (EACCES, EMFILE, EIO...): exit 1, so the
  supervisor retries with backoff (B2 review fix).
- **One run, one sim.conf.** A supervisor that restarts and continues the
  same run must keep the existing `sim.conf` (same epoch, scenario, seed,
  speed) and never rewrite it: workers already running keep their copy, so
  restarted workers would otherwise live on a different timeline. A new
  `sim.conf` means a new run (new `events.txt` too).
- The format is strict `key=value`: unknown, duplicate or missing keys are
  errors, as are numbers that are not plain decimal digits. The
  `period_ms_*` keys are optional (defaults 5000/1000/1000, range
  100..60000).
- `backend` must be `SIMULATED` (the B2 workers implement no other), so the
  file itself is labeled.
- `scenario`: a `sim_scenario_name()`. `seed`: u64. All three workers use
  the same values, so they share one simulated greenhouse.
- `epoch_mono_ns`: CLOCK_MONOTONIC at sim t = 0, the scheduling clock that
  every process on this boot shares. `epoch_real_ns`: CLOCK_REALTIME at the
  same moment; it only labels the run (logs, ground-truth alignment).
  The epoch may lie up to 60 s in the future (a synchronised start: workers
  heartbeat and wait, and the first sample is slot 0). More than 60 s ahead
  is a configuration error (exit 2).
- `boot_id` (optional): `/proc/sys/kernel/random/boot_id` of the boot on
  which `epoch_mono_ns` was read, lower-case UUID. CLOCK_MONOTONIC restarts
  at every boot, so a worker refuses (exit 2) a `sim.conf` whose `boot_id`
  is not the current boot's. Without `boot_id`, a worker only WARNs when the
  two epochs disagree with the two clocks by more than 5 min (a stepped wall
  clock or a suspend can also do that). The supervisor should write it
  (`simconf_local_boot_id`).
- `speed`: an **integer** 1..3600, in simulated seconds per wall second.
  1 = real time; anything higher is an accelerated run. Slot k of a sensor
  is due at `epoch_mono_ns + k·period` and simulates
  `t = k·period_ms·speed` ms, an exact integer, so the same simulated
  instant gives bit-identical readings in every worker, at any period and
  after any restart. `t_sample_ns` stays CLOCK_REALTIME even in accelerated
  runs, so the hub/analysis must read `speed` to interpret rates.
  The simulated timeline ends at 400 simulated days (workers exit 3), so a
  48-hour wall-clock run (the soak) needs `speed` <= 200.

### Sensor worker processes
*Accepted by Awwad (2026-12-14, as reported by Abdullah). Awwad's own
notes at `b99a29d` still list this section as pending, so he confirms it
in his review of this change.* Code: `include/sensor.h`,
`src/sensors/sensor.c`, binary `build/bin/gh_sensor`.

- **Invocation.** `gh_sensor <SOIL|CLIMATE|LIGHT>` (exact upper case, as in
  `events.txt`; anything else is exit 2), one process per sensor.
  Env `GH_RUN_DIR` (default `./run`). The worker never forks and opens every
  fd close-on-exec. It logs to `logs/sensor-<soil|climate|light>.log` with
  the `[SIMULATED]` label.
- **Heartbeat** (liveness, separate from data). The supervisor creates one
  pipe per worker and passes the write end's number in `GH_HEARTBEAT_FD`.
  The worker writes one byte at every loop wake, **at least once a second**,
  no matter what the sensor reports (unplug, missing) or whether the hub is
  up. The supervisor should treat no byte for ~5 s as a hung worker. EOF on
  the pipe means the worker exited. Without `GH_HEARTBEAT_FD` there is no
  heartbeat and no supervision check (manual runs, tests).
- **Liveness is not sensor health.** The heartbeat says the worker's loop
  runs. Whether the sensor works is in the records' `status` (an unplugged
  sensor sends FAULT records; missing samples send nothing) while the
  heartbeat continues.
- **Supervisor obligations** (so a dead supervisor leaves no orphan):
  - create every heartbeat pipe with `pipe2(O_CLOEXEC)`;
  - in the child, keep **only** that worker's write end across `exec`
    (e.g. `dup2` it to a fixed fd, which clears close-on-exec on the copy)
    and close every other descriptor; the read end must exist only in the
    supervisor;
  - `fork` + `exec` the worker directly (no shell in between), so the
    worker's parent is the supervisor.
- **Worker side.** `GH_HEARTBEAT_FD` must be the write end of a pipe:
  fd >= 3, a FIFO, opened `O_WRONLY`. A standard stream (0-2), the read end,
  or a FIFO opened `O_RDWR` (it never reports EPIPE, so the worker could not
  see the supervisor die) is a configuration error (exit 2) (B2 review fix).
  A supervised worker stops with exit 0 when the heartbeat write fails with
  EPIPE (supervisor's read end closed), **or** when its parent process
  changes (`getppid()` differs from startup). The second check catches a
  supervisor that died while a leaked read end kept the pipe open; it
  cannot see a supervisor that died before the worker read its parent pid.
- **Exit codes.**

  | code | meaning | supervisor |
  |---|---|---|
  | 0 | clean stop: SIGTERM/SIGINT (also during startup, before the first sample), or supervisor gone (heartbeat EPIPE or parent changed) | none |
  | 1 | retryable runtime failure: a `sim.conf` that exists but cannot be read (EACCES, EMFILE, EIO...), a failed clock read, `pselect` or signal setup | restart with backoff |
  | 2 | fatal configuration error (argv, env, sim.conf missing or invalid, path length, heartbeat fd not open / fd 0-2 / not a pipe / not `O_WRONLY`, `boot_id` of another boot, epoch more than 60 s in the future, `events.txt` header not v1) | do not restart in a loop; log it |
  | 3 | simulated timeline exhausted (past 400 simulated days) | do not restart |
- **Signals.** SIGTERM/SIGINT stop it cleanly: it flushes what it can
  without blocking, closes the socket (the hub sees EOF) and the heartbeat
  pipe, and logs a final stats line. The handlers are installed first thing
  in `main`; a stop that arrives during startup is honoured before the first
  sample (exit 0). Only a signal in the few microseconds between `exec` and
  that point still has its default action. SIGPIPE and SIGHUP are ignored.
- **Logged evidence for the soak.** A startup line (scenario, seed, speed,
  period, events, current injected fault; the sensor state is "UNKNOWN until
  the first sample"). Injected fault windows beginning and ending. Sensor
  FAULT / OK-again / missing-run transitions. A stats line every 10 min
  (slots, records, missing, skipped, sent, queued, dropped, connects, events,
  heartbeats, `rss_kb`). Repeating errors are rate-limited (measure/encode
  errors: first, then one a minute with a suppressed count).

### Hub process (gh_hub)
*Proposed (M3 hub) by Awwad. Accepted by Abdullah (2026-12-14).* Code: `include/hub.h`,
`src/hub/`, binary `build/bin/gh_hub`.

- **Invocation.** `gh_hub` (no arguments). Env `GH_RUN_DIR` (default
  `./run`), optional `GH_HEARTBEAT_FD`, optional `GH_HUB_STALE_MIN_MS`. Reads
  `sim.conf` if present (absent: defaults, speed 1, periods 5000/1000/1000).
  Logs to `logs/hub.log`, labeled with the sim.conf backend. One single
  thread; it never forks (§5 single-writer rule).
- **Socket.** An existing `hub.sock` is removed only after `connect()` to it
  fails (nobody listening). If a hub is listening, the new one exits 1 and
  leaves the socket alone. At shutdown it unlinks the socket only if the file
  is still the one it created.
- **Per connection** (seq state is kept per connection and never per sensor,
  because an old and a new worker of one sensor can overlap during a restart):
  - The connection's peer pid is read with `SO_PEERCRED`.
  - The first valid record binds the connection to its `sensor_id`. A later
    valid record for another sensor is a protocol error: it is counted and
    the connection is closed.
  - A seq gap within one connection is transport loss (`seq_gaps`,
    `records_lost`).
  - A packet that fails `gh_msg_decode` is counted by error code, under the
    connection's sensor (or `unidentified` before the first valid record),
    and is dropped. The connection stays open.
  - The hub drains at most 64 packets per connection per wake.
- **Store.** Valid records go to `gh_store_append`. A FAILED store is closed
  and reopened at 1, 2, 4 ... 30 s. The hub logs one `STORE DEGRADED` line and
  one `STORE RECOVERED` line per outage, and keeps running without storage
  meanwhile (`records_dropped_store_down`). An append that returns -2 counts
  as `records_uncertain`, never as dropped.
- **Health** (§2): the newest record's status, made at least DEGRADED while
  the sensor's data is **stale**. A sensor is stale when no record came for
  more than `max(3 × period_ms, stale_min_ms)` (CLOCK_MONOTONIC).
  - `stale_min_ms` defaults to 10000 and can be set with `GH_HUB_STALE_MIN_MS`
    (plain decimal, 0..3600000; anything else is exit 2). The floor exists
    because the `missing` fault drops up to 30% of samples at random: with
    3 × 1 s alone, three misses in a row (~2.7% per slot) would flap the
    health about once a minute.
  - Before the first record, staleness is counted from hub start.
  - A new connection or worker never sets OK by itself.
  - This health is the hub's own (logs, `sensor.<S>.state`). It is **not**
    forwarded to the analysis, which sees record status through
    `analysis_feed` and judges staleness itself (§2).
  - The hub cannot see worker heartbeats, so it reports silence as staleness
    only. Deciding that a worker is hung is the supervisor's job.
- **Process down → analysis** (§2). The hub calls
  `analysis_sensor_health(s, FAULT)` only when the **last** open connection
  bound to sensor `s` is ended by the peer (EOF, ECONNRESET or another recv
  error), and logs `<S>: last connection ended (<why>): analysis marks the
  sensor process down until its next record`. It never calls it for a
  connection it closes itself (protocol error, shutdown), for FAULT records,
  or for staleness, and it never sends OK or DEGRADED. A worker that drops
  and reopens its uplink without dying also counts as down until its next
  record (at most the uplink backoff).
- **Heartbeat.** Same rules as the workers (`GH_HEARTBEAT_FD` checks, EPIPE or
  parent change → clean exit 0), one byte per 1 s tick.
- **Accept errors.** On EMFILE/ENFILE (or any other persistent `accept4`
  error) the listener is left out of `poll()` until the next 1 s tick, so a
  full fd table costs one attempt a second, not a busy loop. Counted and
  logged rate-limited.
- **Exit codes.** 0 clean stop (SIGTERM/SIGINT, or supervisor gone); 1
  runtime failure (socket, poll, `analysis_init`, another hub listening); 2
  configuration error (usage, invalid sim.conf, bad `GH_HEARTBEAT_FD` or
  `GH_HUB_STALE_MIN_MS`, run dir too long for the socket path).
- **Logged evidence.** The hub logs:
  - a startup line: version, pid, run dir, backend label, speed, periods,
    stale limits and store config;
  - each connection, with its pid, and whether it is a new worker process (first
    seq 0), a reconnect of the same pid, or a running worker that this hub has
    not seen before (seq continues, e.g. after a hub restart);
  - health transitions, `data stale` / `data RECOVERED`, and store outages;
  - a stats line every 10 min and at shutdown, with `rss_kb`.

**Status file keys** (rewritten every second; `backend=` is always the first
line). The hub writes `status.tmp` and `rename()`s it, with **no fsync**: the
rename alone is atomic for readers, and a status file lost to a power cut is
rewritten within a second, so there is nothing to make durable.
```
backend timestamp_ns hub_version pid uptime_s loop_iterations rss_kb heartbeats
sim_conf speed period_ms_soil period_ms_climate period_ms_light stale_min_ms
conns_open conns_accepted conns_rejected accept_fd_exhausted accept_errors
sensor.<S>.state            UNKNOWN | OK | DEGRADED | FAULT
sensor.<S>.stale stale_ms backend last_status last_seq last_t_sample_ns age_ms
sensor.<S>.soil_pct | temp_c rh_pct | lux     (owned fields; nan in FAULT; - if none)
sensor.<S>.peer_pid connections open_connections records seq_gaps records_lost
sensor.<S>.seq_regress protocol_errors stale_events backend_mismatch
sensor.<S>.decode_errors and .decode_errors.<len|magic|version|crc|reserved|enum|fields>
unidentified.decode_errors and .decode_errors.<kind>
store.state                 OK | DEGRADED | CLOSED
store.records_appended records_committed batches fsync_file fsync_dir bytes_written
store.write_errors last_commit_latency_ns max_commit_latency_ns next_rec_no
store.records_dropped_store_down records_dropped_store_refused records_uncertain
store.reopens reopen_failures degraded_events
analysis.backend generated_ns degraded
analysis.<SOIL_DRYING|HEAT_STRESS|SENSOR_SUSPECT>.state confidence degraded reason
```
`<S>` is `SOIL`, `CLIMATE` or `LIGHT`. Store counters are summed over every
reopen of this hub process. Reasons are made single-line (control
characters become spaces).

### Supervisor process (gh_supervisor)
*Proposed (M3 supervisor) by Awwad. Accepted by Abdullah (2026-12-14).* Code:
`include/supervisor.h`, `src/supervisor/`, binary `build/bin/gh_supervisor`.

- **Invocation.**
  `gh_supervisor (--new-run | --continue) [--scenario S] [--seed N] [--speed N] [--hours H]`.
  Exactly one mode is required. Defaults: `normal`, seed 0, speed 1, 72 h.
  - Env `GH_RUN_DIR` (default `./run`).
  - Env `GH_SUP_HEARTBEAT_SEC` (1..3600, default 60).
  - Env `GH_SUP_BIN_DIR`: where `gh_hub` and `gh_sensor` are; default is
    the supervisor's own directory.
  - Logs to `logs/supervisor.log`, labeled with the run's backend.
- **One supervisor per run dir.** It holds `supervisor.lock` for the whole
  run. A second one exits 1.
- **--new-run** is refused (exit 2) if `sim.conf` or `events.txt` already
  exists, or if `data/` is not empty. Otherwise it writes, in this order and
  before any child is started:
  1. `sim.conf` with `simconf_write_atomic`, including `boot_id`, with the
     epoch 3 s in the future;
  2. `events.txt` with `evfile_create`.
- **--continue** never writes, recreates or touches either file. It is
  refused (exit 2) if:
  - either file is missing;
  - `boot_id` is missing or belongs to another boot;
  - a given `--scenario`, `--seed` or `--speed` differs from `sim.conf`.
- **Speed margin.** The run is refused (exit 2) when
  `speed × (elapsed + hours) ≥ 390` simulated days. For a new run, elapsed
  is 0. The simulated timeline ends at 400 days, where workers exit 3. Both
  refusals happen before anything is written.
- **Children.** `gh_hub` starts first, then `gh_sensor SOIL`, `CLIMATE` and
  `LIGHT`. Each child gets the §3 obligations (`pipe2(O_CLOEXEC)`, fork,
  execve with no shell). In addition:
  - the child gets its own process group;
  - the signal mask, SIGPIPE and SIGHUP are reset before exec;
  - the write end is on fd 3 (`GH_HEARTBEAT_FD=3`), stdin is `/dev/null`,
    and every other fd is closed;
  - the supervisor closes its copy of the write end right after fork.
  - The supervisor never opens the store (§5).
- **Liveness.**
  - **Hung:** no heartbeat byte for 5 s. The child gets SIGTERM, then
    SIGKILL 2 s later, and is restarted.
  - **EOF:** a heartbeat EOF means the child exited. If it is still not
    reaped 2 s later, it is handled as hung.
  - Children are reaped with `waitpid(-1, WNOHANG)` on SIGCHLD (signalfd)
    and on every loop.
- **Restart policy.** These rules apply to any end the supervisor did not
  request (exit 0 included, and death by any signal):

  | end | handling |
  |---|---|
  | exit 2 | FAILED-CONFIG, retried at most every 300 s |
  | exit 3 (sensor) | DONE, never restarted |
  | anything else | restarted after a backoff of 1, 2, 4 ... 60 s |
  | more than 5 deaths in 120 s | FAILED-BACKOFF for that child only, retried every 60 s; the other children keep running |

  - A child that stays up for 60 s resets its backoff.
  - If that child had been FAILED-*, the supervisor logs `RECOVERED`.
- **Hub exit 1.** If another hub still answers on `hub.sock`, the
  supervisor logs that as the cause.
- **Shutdown (SIGTERM or SIGINT).**
  1. The sensors get SIGTERM, up to 5 s, then SIGKILL.
  2. Then the hub gets the same, so it flushes the store last.
  3. The supervisor logs `orderly shutdown` with totals and exits 0.
- **If the supervisor dies,** its children exit on their own (heartbeat
  EPIPE, or `getppid()` changes). The process test sees all four gone about
  1 s after a `kill -9` of the supervisor. `--continue` then resumes the
  same run.
- **Exit codes.**
  - 0: orderly shutdown.
  - 1: runtime failure, including a lock held by another supervisor.
  - 2: usage error or refused run.
- **Logged evidence.**
  - A startup line: version, `git=` hash, pid, run dir,
    `backend=SIMULATED`, scenario, seed, speed, hours, mode, epoch, boot id.
  - A policy line.
  - `spawned <name> pid=`.
  - Every end, with its exit code or signal, uptime, and whether it was
    requested.
  - `heartbeat EOF`, `hung`, `SIGKILL`, `restarting <name> in <ms>`,
    `FAILED-CONFIG`, `FAILED-BACKOFF`, `DONE`, `RECOVERED`.
  - Every `GH_SUP_HEARTBEAT_SEC`, two lines:
    - each child's pid, alive, state, restarts, deaths, hung kills, last
      exit, `rss_kb` (VmRSS) and `cpu_ticks` (utime+stime), plus the
      supervisor's own `rss_kb` and totals. The line is never cut silently:
      its worst case (every counter at its maximum, ~1150 bytes) fits the
      buffers, and a cut would be counted (`hb_lines_cut=` in the
      `orderly shutdown` line, one WARN on the first);
    - from the hub's status file: its age, each sensor's
      state/records/stale, and the store state and counters.
  - The final `orderly shutdown` line.

### CLI (greenhousectl)
*Proposed (B4) by Abdullah. Accepted by Awwad (2026-12-16), with open notes:*
1. The heartbeat stale limit uses the CLI's own `GH_SUP_HEARTBEAT_SEC`, not
   the supervisor's logged `heartbeat_sec`, so it is too lax when they
   differ (e.g. `make soakcheck`: 125 s instead of 25 s).
2. A stale status file, a dead hub pid and an unreadable boot id all exit 3;
   this entry does not list them.
3. The supervisor's `heartbeat: hub_status=missing (…)` form is handled but
   not listed below.

Code: `include/cli.h`, `src/cli/`, binary `build/greenhousectl`; usage in
`README.md`.

The CLI is a reader of formats that other components own. This entry lists
exactly what it depends on, so a change to any of them is known to be a
contract change:
- **status** (hub): `backend` and `timestamp_ns` (required: without them
  the file is malformed, exit 1), `pid`, `uptime_s`, `hub_version`,
  `speed`, `sim_conf`, `sensor.<S>.state/last_status/age_ms/backend` and
  the owned value keys, `store.state/records_appended/records_committed/
  records_dropped_store_down`, and `analysis.backend/degraded` and
  `analysis.<DIAG>.state/confidence/degraded/reason`. The file is stale
  when `timestamp_ns` is more than 5 s old (the hub rewrites it every
  second), or when `kill(pid, 0)` says the pid does not exist.
- **logs/hub.log** (analysis, Abdullah): diagnosis changes logged by
  `src/analysis/diagnose.c`:
  `<ts> <LEVEL> hub[<pid>] [<LABEL>] analysis: diag <DIAG> <FROM> -> <TO> conf=<x.xx>[ degraded]: <reason> (<LABEL> data)`.
- **logs/supervisor.log** (supervisor): the two `heartbeat:` lines (the
  `heartbeat: uptime_s=… | <child> pid=… | …` totals line, and
  `heartbeat: hub_status …`, logged right after it), `startup: gh_supervisor`
  and `orderly shutdown`. The heartbeat is stale after
  `2 × GH_SUP_HEARTBEAT_SEC + 5` s.
- Log line timestamps are `YYYY-MM-DDTHH:MM:SS.mmmZ` (§4).
- **data/**: through `gh_store_scan` only (§5).
- **events.txt**: through `evfile_append_checked` only. Fault start = now +
  (1 s + 2 sample periods of the sensor) × `speed`, in simulated seconds,
  rounded up to a whole second. This is the retroactive-event rule above.
  It writes nothing when the admission check refuses the event.
- **sim.conf**: `simconf_load`. If `boot_id` is present it must match this
  boot, or inject refuses (exit 3).

The CLI never writes to the run directory except through
`evfile_append_checked`, and it never creates a file there.

## 4. Logging (`include/log.h`) — owner: Awwad

Line format: `YYYY-MM-DDTHH:MM:SS.mmmZ LEVEL component[pid] [LABEL] message`.
Each process calls `log_init("<component>", "$GH_RUN_DIR/logs/<component>.log")`
and, when using non-REAL data, `log_set_label(gh_backend_name(backend))`.
System call failures are logged with `log_errno("call(args)")`.

## 5. Storage (`include/store.h`, `src/store/`) — owner: Awwad

An append-only, segmented record log of `gh_msg` records, kept in
`$GH_RUN_DIR/data/`. It has one writer (the hub) and any number of readers
(CLI history, evaluation, soak checker).

### Files
- `seg-NNNNNNNNNN.log` is a segment. Its number is zero-padded to 10 digits,
  so sorting by name gives age order. Numbers increase and are never reused.
- `LOCK` is the file the writer holds `flock(LOCK_EX|LOCK_NB)` on. A second
  writer is refused. Readers take no lock.
- **Single-writer rule.** Only `gh_hub` opens the store for writing, and
  `gh_hub` never forks. The supervisor fork+execs its children and never
  opens the store. (An flock belongs to the open file description, and
  O_CLOEXEC acts only on exec. A child forked without exec after the store
  was opened would keep LOCK held after the hub died, and the restarted hub
  would be refused.)

### Record framing
```
[len u32 LE][crc u32 LE][payload: len bytes]
crc = CRC-32 (gh_crc32_update) over the 4 len bytes, then the payload
```
`len` must be exactly 88 (DATA) or 32 (COMMIT). Any other value counts as
corruption. All integers are little-endian.

| kind | payload layout | payload | record |
|---|---|---:|---:|
| 1 DATA | kind u8, pad u8×7 (0), rec_no u64, t_append_ns u64, gh_msg wire (64, §1) | 88 | 96 |
| 2 COMMIT | kind u8, flags u8 (0 NORMAL, 1 RECOVERY), pad u8×6 (0), first_rec u64, last_rec u64, t_commit_ns u64 | 32 | 40 |

- **`rec_no`** is assigned by the store. It is unique and contiguous across
  all segments and across restarts. It is not the per-sensor `msg.seq`, which
  restarts whenever a sensor process restarts.
- **`t_append_ns`** is `CLOCK_REALTIME` at the moment the store buffered the
  record.
- **`t_commit_ns`** is `CLOCK_REALTIME` taken right after the `fsync` that made
  DATA records `first_rec..last_rec` durable. The time is only known once the
  data is already on disk, so it is written as its own COMMIT record. The
  COMMIT goes at the start of the next flush, or at close. Readers join it
  back onto the DATA records.
- **Latency.** Sample-to-storage latency is `t_commit_ns − msg.t_sample_ns`.
  Time spent inside the store is `t_commit_ns − t_append_ns`. Both are wall
  clock, so a clock step can skew them.
- **RECOVERY COMMIT.** Recovery writes one for DATA that survived a crash
  without its COMMIT. Its time is the recovery time, so evaluation must
  exclude these records from latency statistics.

### Writer behavior
- **Batching.** Records are buffered and then written and `fsync`ed once N
  records (`batch_records`, 1..1023, default 32) are buffered, or once the
  oldest buffered record is T ms old (`batch_ms`, default 1000, 0 = off). The
  T check runs in `gh_store_append` and `gh_store_poll`, so the hub must call
  `gh_store_poll` from its loop. When no new DATA arrives, `gh_store_poll`
  also writes and fsyncs the last batch's queued COMMIT once it is T ms old,
  so an idle writer's last batch does not stay UNKNOWN to readers (or turn
  into RECOVERY after a crash). `gh_store_flush` stays DATA-only.
- **Durability.** `append` returning 0 means "buffered". A record is durable
  only once a flush has succeeded. `append` returns -1 when the record was
  refused and not buffered (invalid, store already FAILED, or making room
  failed). It returns -2 when the record was accepted but the flush it
  triggered failed and the store is now FAILED. A -2 record may or may not be
  on disk, so the hub must not count it as dropped.
- **Creation.** When `gh_store_open` creates the store directory, it fsyncs
  the parent directory (counted in `fsync_dir`) so the new directory entry
  is durable. If that fsync fails, the open fails.
- **Rotation.** Segments rotate before any record that would not fit
  (`seg_max_bytes`, default 1 MiB). The sequence is: fsync the current
  segment, create the next one with `O_EXCL`, fsync the directory. This
  also holds when recovery rotates to fit a RECOVERY COMMIT: the segment a
  killed writer left behind may never have been fsynced, so recovery
  fsyncs it before creating its successor.
- **Retention.** After a rotation, and once at `gh_store_open` (so a
  lowered `max_segments` takes effect at once), the oldest segments are
  deleted until `max_segments` remain (default 64, minimum 2). Then the
  directory is fsynced. The minimum is 2 because the newest segment can hold
  no DATA right after a rotation; the previous segment keeps the last
  durable rec_no on disk.
- **Disk bound.** Disk use is at most `seg_max_bytes × max_segments`, which
  is 64 MiB with the defaults. For scale: 3 sensors at 1 Hz for 48 h is about
  518k DATA records, about 50 MB including COMMITs.
- **Counters.** `gh_store_get_stats` reports: fsyncs (file and directory
  separately), bytes written, batches, records appended and committed,
  segments created and deleted, write errors, last and max commit latency,
  and what recovery found.

### Invariants
1. **No corrupt record is ever returned.** A record is yielded only when all
   of these hold: `len` is a known size, the CRC matches, the kind and padding
   are valid, and the embedded `gh_msg_decode` returns 0.
2. **A record is never split across segments.** All DATA records of a batch
   land in one segment. Only that batch's COMMIT can land at the start of the
   next segment. Every segment ends exactly on a record boundary; the one
   exception is a torn tail on the last segment.
3. **Only the last segment can be torn.** Every segment is fsynced before
   its successor is created, and a segment is never written again after that.
4. **Durable `rec_no` values are contiguous.** The only gap is at the head,
   from retention. After a crash, writing resumes at last durable + 1.
5. **Disk use is bounded** as described above.
6. **Failures are never silent.** A failed `write` or `fsync` is logged with
   `log_errno` and puts the store in the FAILED state. From then on every
   call returns -1. The store never retries `fsync`, because on Linux a failed
   fsync can drop dirty pages. Recovery is `gh_store_close` + `gh_store_open`.
   The hub keeps running without storage, counts what it drops, and reopens.

### Crash consistency
| Crash point | Left on disk | After `gh_store_open` (recovery) |
|---|---|---|
| Records still buffered | nothing | at most one batch (N records / T ms) lost |
| During `write()` | a prefix of the batch, possibly cut mid-record | truncated to the last valid record and fsynced; the discarded bytes and the last good rec_no/seq/sensor are logged |
| After `write`, before `fsync` (power loss) | any suffix since the last fsync may be missing or garbage | same as the row above |
| After `fsync`, before COMMIT | DATA without a commit time | a RECOVERY COMMIT is written |
| During rotation | the new segment may be missing | the old segment was already fsynced, so nothing is lost |
| During retention | the old segment is present or gone | both states are valid |
| `fsync` failed (FAILED state), then close + reopen | the failed batch may be in the page cache but not on disk | **known limitation:** recovery reads it back through the page cache and covers it with a RECOVERY COMMIT, which may certify data that never reached disk (see Known limitations) |
| Not a crash: a bad record in the middle of the last segment, with valid records after it (bit rot, outside damage) | corruption, not a torn write | **not** truncated (that would destroy fsynced records and reuse their rec_nos); ERROR "mid-segment corruption at offset X" logged, `recovery_corrupt_regions` set, the segment is fsynced and sealed, and writing continues in a new segment |

Only the last segment is scanned and repaired on open. If it holds no DATA,
older segments are read to find the last `rec_no`. Older segments are never
modified. Every scan (recovery and readers) **resyncs** past a bad record: it
searches forward byte by byte for the next valid record. A bad record with a
valid record after it is a *corrupt region*. A bad or incomplete record with
nothing valid after it is the segment's *tail*. Only a tail is ever truncated.
A sealed corrupt segment keeps its bytes as they are, so it is the one other
exception to "every segment ends on a record boundary" (invariant 2).

### Known limitations
These are not fixed. They are documented so that evaluation and the soak
report do not claim more than the store guarantees.
1. **Recovery after a failed fsync can over-certify.** On Linux, a failed
   `fsync` may mark dirty pages clean without writing them. A file
   descriptor opened later (the reopen) does not see the old error (errseq).
   Recovery then reads the batch back from the page cache, writes a RECOVERY
   COMMIT, and its own fsync succeeds, so records that may never have
   reached disk are labeled as surviving. A fix needs a persistent "fsync
   failed at offset X" marker written before close. In our simulated build
   this path is reachable only through the test fault hook.
2. **Walk-back after corruption at the very end of an older segment.** When
   the last segment holds no DATA, recovery reads older segments to find the
   last `rec_no`. The resync scan sees past mid-file corruption, but if the
   corrupt bytes are at the *end* of that older segment, the records there
   are invisible and their `rec_no`s can be reused by new records. Readers
   detect the reuse (`rec_no_out_of_order`, WARN) and skip the duplicates.
   The walk-back itself is not redesigned.
3. **kill -9 does not model power loss.** SIGKILL keeps the page cache, so
   the crash tests exercise process crashes only. Power-loss tearing (lost
   or garbage suffixes) is covered only by the every-offset truncation and
   appended-garbage tests, not by a real power cut.

### Reading: `gh_store_scan(dir, opts, cb, ctx, stats)`
- **What it yields.** Records with `t_from ≤ msg.t_sample_ns < t_to`, in
  `rec_no` order. `t_to_ns == 0` means no upper bound, so zero-initialized
  opts (or opts NULL) yield everything. Each one carries `seg_no`, `t_append_ns`, and, once joined,
  `t_commit_ns`, `commit_seg_no` and `commit_flags`. `commit_flags` is
  NORMAL, RECOVERY, or −1 for unknown.
- **Snapshot.** The segment list is taken once, at the start. Segments
  created after that are not read.
- **Live writer.** A bad or incomplete tail in the **last** listed segment is
  treated as a write in progress: DEBUG log, `tail_incomplete` counter. A bad
  tail in any other segment is real corruption: WARN log, `corrupt_records`
  counter. A corrupt region (valid records after the bad one) is corruption
  in **any** segment, the last one included, because a write in progress is
  only ever a tail: WARN log, `corrupt_records` += regions, and the reader
  resyncs at the next valid record, so every intact record is still
  yielded.
- **rec_no order.** DATA records must arrive with strictly increasing
  `rec_no`. A valid record whose `rec_no` is not greater than the previous
  one is skipped: WARN log, `rec_no_out_of_order` counter. This keeps a
  reused rec_no from being joined to the wrong COMMIT.
- **Retention race.** A listed segment that is gone when the scan reaches it
  (`ENOENT`) is skipped and counted in `segments_vanished`. Retention deletes
  oldest-first, so if every older listed segment is also gone, this is
  retention and it is silent. If an older listed segment still exists,
  retention cannot explain the gap: WARN log.
- **COMMIT join.** DATA records wait in a FIFO until their COMMIT arrives.
  The FIFO carries over across segments, because a COMMIT can land at the
  start of the next one.
  - The capacity must be at least `batch_records + 1`. The default is 1024,
    and the writer rejects `batch_records > 1023`, so the default always
    satisfies this.
  - On overflow, the oldest record is yielded with `commit_flags = −1` and
    `pending_overflow` is incremented.
  - Records still pending at the end of the scan (for example the newest
    batch of a live writer) are yielded with −1 and counted in
    `commit_unknown`.

### Tests (`tests/test_store.c`, `tests/test_store_crash.c`)
The tests cover:
- round trip and time-range filtering;
- batching counters;
- rotation, including the record-boundary and cross-segment join checks and
  an exact-fit segment;
- retention;
- a truncated tail at every offset inside the last DATA record and inside
  the last COMMIT record;
- three kinds of appended garbage;
- corruption in an older segment (resync);
- corruption in the middle of the last segment (reader WARN, recovery seals
  instead of truncating, no rec_no reuse);
- recovery that must rotate to fit its RECOVERY COMMIT (old segment fsynced);
- reopen when the last segment holds only a COMMIT (walk-back);
- a duplicate rec_no skipped by readers;
- parent directory fsync on store creation;
- a segment vanishing mid-scan;
- the FAILED state, using injected write and fsync faults;
- a truncated tail at every offset of the last DATA record in a segment
  other than seg 0, after rotations;
- kill -9 of a writing child, 20 times, with rotation and retention running
  (records contiguous from the moving head, tail rec_no never decreasing);
- a live reader running against a live writer (NORMAL records must carry
  `t_commit_ns >= t_append_ns`).

Fault injection uses `gh_store_test_fault()`. It exists only when compiled
with `-DGH_STORE_TEST_HOOKS`, which the Makefile sets for test builds only.
The product library `build/libgh.a` contains no hook symbol.
