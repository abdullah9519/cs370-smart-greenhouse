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

## 2. Analysis API (`include/analysis.h`) — owner: Abdullah

```c
int  analysis_init(void);
void analysis_feed(const struct gh_msg *m);
void analysis_sensor_health(enum gh_sensor s, enum gh_status st);
void analysis_tick(uint64_t now_ns);          /* called ~1 Hz by hub */
int  analysis_report(struct gh_report *out);
void analysis_free(void);
```

Called only from the hub's single thread, in this pattern:
`init` once → many `feed` (each decoded record) / `sensor_health` (when the
hub or supervisor sees a sensor process change state, e.g. died → FAULT,
restarted → OK) / `tick` (~1 Hz, `CLOCK_REALTIME` ns) → `report` any time
after `init` → `free` once at shutdown. `free` is safe without `init`.
Functions do not block and do no I/O except logging.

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

Current state: `src/analysis/analysis.c` is a stub (all OK, confidence 0,
reason "stub: analysis not implemented").

## 3. Run directory — owner: Awwad

Root is `$GH_RUN_DIR`, default `./run`. Created by the supervisor at startup.

```
$GH_RUN_DIR/
  hub.sock        AF_UNIX SOCK_SEQPACKET listening socket (hub)
  status          current status, key=value text, one per line
  data/           custom storage layer (Mechanism D) segment files
  logs/           one <component>.log per process (hub.log, supervisor.log,
                  sensor-soil.log, ...), appended, O_APPEND
```

**status file.** Written by the hub to `status.tmp` then `rename()`d over
`status`, so readers (CLI, soak checker) never see a partial file. Always
contains at least `backend=SIMULATED|REPLAY|REAL` and a timestamp; other keys
are defined when the hub is implemented.

**data/.** Holds the Mechanism D record log: `seg-<n>.log` segment files and a
`LOCK` file that only the writer locks. Every stored record keeps its `backend`
inside the embedded `gh_msg`. The format is in section 5.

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
