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
| Storage records  | backend stored per record, never dropped                    |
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

**data/.** Every stored record keeps its `backend`; record format is defined
in the store design (DESIGN.md) when `src/store` is implemented.

## 4. Logging (`include/log.h`) — owner: Awwad

Line format: `YYYY-MM-DDTHH:MM:SS.mmmZ LEVEL component[pid] [LABEL] message`.
Each process calls `log_init("<component>", "$GH_RUN_DIR/logs/<component>.log")`
and, when using non-REAL data, `log_set_label(gh_backend_name(backend))`.
System call failures are logged with `log_errno("call(args)")`.
