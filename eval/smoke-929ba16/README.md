# Smoke run: main @ 929ba16 (SIMULATED, speed 60)

**This is a short smoke run, not the 48-hour soak.** It ran for about
126 s of wall time (about 2 simulated hours). All data in it is
**SIMULATED**: no hardware was involved, and every log line and the status
file carry the `SIMULATED` label.

- Code: `main` at `929ba16` (M3 soak tooling, with the hub's FAULT on
  connection loss from `ed8f144`).
- Environment: Docker `gcc:14` (gcc 14.4.0, valgrind 3.24.0, aarch64).
- Run: `gh_supervisor` with `sim.conf` `backend=SIMULATED`, `speed=60`,
  default periods (soil 5000 ms, climate 1000 ms, light 1000 ms).

## Files

| File | What it is |
|---|---|
| `gate.log` | The whole gate in one log: compiler and valgrind versions, then `make clean`, `make`, `make test`, `make asan`, `make memcheck`, each with its rc (all 0; 25 test binaries) |
| `make_{clean,all,test,asan,memcheck}.log` | Full output of each gate step |
| `smoke_console.log` | The driver script's console, polling `status` every 2 s, with two injections: `unplug SOIL` (30 sim min) at 10:20:25, then `kill -9` of the CLIMATE worker at 10:21:55, then SIGTERM to the supervisor |
| `run/logs/*.log` | The run's `supervisor.log`, `hub.log` and the three sensor logs |
| `run/status` | The hub's last status file, written at shutdown (so `store.state=CLOSED`) |

Not copied: the store segments (`data/`), lock files, `sim.conf`,
`events.txt`, and the build tarball.

## What it shows

- **Unplug SOIL:** the sensor reports FAULT, and `SENSOR_SUSPECT` goes
  OK → ALERT → RECOVERING (10 good samples) → OK (`hub.log`, 10:20:32–10:21:48).
- **kill -9 CLIMATE:** the supervisor logs `killed by signal 9` and restarts
  it in 1000 ms. The hub logs `last connection ended (EOF)`, and the analysis
  marks CLIMATE DOWN, so `SENSOR_SUSPECT` goes to ALERT at once, then
  RECOVERING → OK once the new worker sends data (10:21:55–10:22:06).
- **Orderly shutdown:** `restarts=1 deaths=1`, 272 records appended and
  committed, no seq gaps, no decode errors.

Known noise: two `smoke.sh: /proc/<pid>/cmdline: No such file` lines in
`smoke_console.log` come from the driver script looking up a pid that had
already exited. They are not system errors. At shutdown the hub logs
`CLIMATE ... DOWN` once more, because the sensors stop before the hub.
