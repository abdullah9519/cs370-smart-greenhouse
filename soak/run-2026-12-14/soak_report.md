# Soak report: SIMULATED run

> All sensor data in this run is **SIMULATED** (backend SIM). Nothing here is a real measurement.

**Result: FAIL** (6 of 8 checks passed)

| run | value |
|---|---|
| run dir | /s/bach/c/under/C836936906/Documents/cs370stuff/cs370-smart-greenhouse/soak/run-2026-12-14 |
| git | 929ba16b3c7d |
| dirty | no |
| host | ant |
| uname | Linux 5.14.0-687.39.1.el9_8.x86_64 x86_64 |
| start | 2026-12-15T05:42:27Z |
| planned | 15 simulated h at speed 1 (compress 1) |
| ran | 6.658 wall h (startup to shutdown) |
| run dir filesystem | ext2/ext3 |
| load average at start | 0.70 0.21 0.28 1/2759 3975862 |
| heartbeat interval | 60 s |
| plots | plots: rss.png, records.png |

## Summary

| check | result | summary |
|---|---|---|
| startup | PASS | git=929ba16b3c7d backend=SIMULATED speed=1 heartbeat_sec=60 |
| labeling | PASS | 1057 log lines, 0 without [SIMULATED], 0 not in the log format |
| heartbeats | PASS | 399 heartbeats every 60 s; first after 60.0 s, max gap 60.0 s, last 27.4 s before shutdown (limit 125.0 s) |
| injections | **FAIL** | unplug_soil PASS, kill_climate PASS, heat FAIL, kill_hub missing, stop missing |
| rss | PASS | 6 process segment(s), 0 flagged |
| event counts | PASS | 1 kills, 2 injected events, deaths=1 restarts=1 |
| store | PASS | 52722 DATA in 6 segment(s), rec_no 0..52721, 0 RECOVERY commit(s), 0 bad bytes |
| shutdown | **FAIL** | not orderly |

## Injections

| step | result | detected after | degraded | time to recover |
|---|---|---|---|---|
| unplug_soil | PASS | 18.5 s | yes | 2.0 s |
| kill_climate | PASS | 0.0 s | yes | 2.0 s |
| heat | FAIL | 2310.5 s | yes | - |
| kill_hub | missing | - | - | - |
| stop | missing | - | - | - |

## RSS per process segment

| process | pid | samples | first kB | last kB | min | max | slope kB/h | fitted growth kB | verdict |
|---|---|---|---|---|---|---|---|---|---|
| hub | 3975876 | 399 | 2372 | 2372 | 2372 | 2372 | 0.0 | 0 | ok |
| SOIL | 3975877 | 399 | 2436 | 2492 | 2436 | 2492 | 3.1 | 18 | ok |
| CLIMATE | 3975878 | 180 | 2412 | 2468 | 2412 | 2468 | 23.9 | 64 | ok |
| LIGHT | 3975879 | 399 | 2404 | 2460 | 2404 | 2460 | 3.1 | 18 | ok |
| supervisor | 3975870 | 399 | 1992 | 1996 | 1992 | 1996 | 0.0 | 0 | ok |
| CLIMATE | 3998817 | 219 | 2520 | 2520 | 2520 | 2520 | 0.0 | 0 | ok |

## Store (read back from data/)

| item | value |
|---|---|
| segments | 6 |
| DATA records | 52722 |
| per sensor SOIL/CLIMATE/LIGHT | 4793/23964/23965 |
| rec_no range | 0..52721 |
| COMMIT records | 14501 |
| RECOVERY commits | 0 |
| DATA after the last COMMIT | 0 |
| bad/corrupt bytes | 0 |
| records not SIM | 0 |
| embedded gh_msg bad | 0 |

## Evidence

### startup: PASS

- supervisor startup: logs/supervisor.log:1 `2026-12-15T05:42:27.752Z INFO  supervisor[3975870] [SIMULATED] startup: gh_supervisor 0.3.0 (M3) git=929ba16b3c7d pid=3975870 run_dir=/tmp/C836936906-gh-soak-2026-12-14/run backend=SIMULATED scenario=normal seed=0 speed=1 hours=15 mode=new-run epoch_mono_ns=9997623056717497 epoch_real_ns=1797313350747166007 boot_id=ffeb99ba-0945-43e8-b861-fc0beb444f36 heartbeat_sec=60 bin_dir=/tmp/C836936906-soak-...`
- hub: 1 startup line(s), first logs/hub.log:1 `2026-12-15T05:42:27.754Z INFO  hub[3975876] [SIMULATED] startup: gh_hub 0.3.0 (M3) pid=3975876 run_dir=/tmp/C836936906-gh-soak-2026-12-14/run backend=SIMULATED (from sim.conf) speed=1x period_ms soil=5000 climate=1000 light=1000 stale_after_ms soil=15000 climate=10000 light=10000 (floor 10000) store dir=/tmp/C836936906-gh-soak-2026-12-14/run/data seg_max_bytes=1048576 max_segments=64 batch_records...`
- SOIL: 1 startup line(s), first logs/sensor-soil.log:2 `2026-12-15T05:42:30.748Z INFO  sensor-soil[3975877] [SIMULATED] startup: sensor=SOIL backend=SIMULATED scenario=normal seed=0 speed=1x period_ms=5000 (5.000 simulated s per sample) sim_t=0.000 s epoch_real_ns=1797313350747166007; events in effect: 0 (events.txt: 0 applied, 0 invalid, 0 rejected); sensor state UNKNOWN until the first sample`
- CLIMATE: 2 startup line(s), first logs/sensor-climate.log:2 `2026-12-15T05:42:30.748Z INFO  sensor-climate[3975878] [SIMULATED] startup: sensor=CLIMATE backend=SIMULATED scenario=normal seed=0 speed=1x period_ms=1000 (1.000 simulated s per sample) sim_t=0.000 s epoch_real_ns=1797313350747166007; events in effect: 0 (events.txt: 0 applied, 0 invalid, 0 rejected); sensor state UNKNOWN until the first sample`
- LIGHT: 1 startup line(s), first logs/sensor-light.log:2 `2026-12-15T05:42:30.748Z INFO  sensor-light[3975879] [SIMULATED] startup: sensor=LIGHT backend=SIMULATED scenario=normal seed=0 speed=1x period_ms=1000 (1.000 simulated s per sample) sim_t=0.000 s epoch_real_ns=1797313350747166007; events in effect: 0 (events.txt: 0 applied, 0 invalid, 0 rejected); sensor state UNKNOWN until the first sample`

### labeling: PASS


### heartbeats: PASS

- liveness: 399 of 399 heartbeats show all 4 children alive
- first: logs/supervisor.log:7 `2026-12-15T05:43:27.753Z INFO  supervisor[3975870] [SIMULATED] heartbeat: uptime_s=60 sup_pid=3975870 sup_rss_kb=1992 deaths_total=0 restarts_total=0 hung_total=0 sigkills_total=0 | hub pid=3975876 alive=1 state=RUNNING restarts=0 deaths=0 hung=0 last_exit=- rss_kb=2372 cpu_ticks=3 | SOIL pid=3975877 alive=1 state=RUNNING restarts=0 deaths=0 hung=0 last_exit=- rss_kb=2436 cpu_ticks=0 | CLIMATE pid...`
- last: logs/supervisor.log:807 `2026-12-15T12:21:27.753Z INFO  supervisor[3975870] [SIMULATED] heartbeat: uptime_s=23940 sup_pid=3975870 sup_rss_kb=1996 deaths_total=1 restarts_total=1 hung_total=0 sigkills_total=0 | hub pid=3975876 alive=1 state=RUNNING restarts=0 deaths=0 hung=0 last_exit=- rss_kb=2372 cpu_ticks=1738 | SOIL pid=3975877 alive=1 state=RUNNING restarts=0 deaths=0 hung=0 last_exit=- rss_kb=2492 cpu_ticks=237 | CLI...`

### injections: FAIL

- event budget: builtin=0 events_txt_lines=0 planned=2 total=2 limit=16

**unplug_soil** (unplug SOIL at 2026-12-15T06:42:32.280Z, sim t=3602 s): line_no=2 start_s=3618 end_s=4218 mag=0 expect_wall_start_ns=1797316968747166007 expect_wall_end_ns=1797317568747166007 writer=python-evfile-rules verify=SOIL:applied,CLIMATE:applied,LIGHT:applied
- detection (worker): logs/sensor-soil.log:13 `2026-12-15T06:42:50.747Z WARN  sensor-soil[3975877] [SIMULATED] injected fault window begins: unplug on SOIL (SIMULATED fault, mag 0, prob 0) at sim t=3620.000 s, until 4218.000 s`
- detection (FAULT record): logs/sensor-soil.log:14 `2026-12-15T06:42:50.747Z WARN  sensor-soil[3975877] [SIMULATED] SOIL reports FAULT (no reading) at sim t=3620.000 s`
- degradation (hub health): logs/hub.log:24 `2026-12-15T06:42:50.748Z WARN  hub[3975876] [SIMULATED] SOIL health OK -> FAULT (record seq 724 status FAULT from pid 3975877)`
- analysis: logs/hub.log:23 `2026-12-15T06:42:50.747Z WARN  hub[3975876] [SIMULATED] analysis: sensor SOIL OK -> FAULT: SOIL reports FAULT (no reading) (SIMULATED data)`
- analysis: logs/hub.log:25 `2026-12-15T06:42:50.763Z WARN  hub[3975876] [SIMULATED] analysis: diag SENSOR_SUSPECT OK -> ALERT conf=1.00: SOIL reports FAULT (no reading) (SIMULATED data)`
- analysis: logs/hub.log:27 `2026-12-15T06:52:50.748Z INFO  hub[3975876] [SIMULATED] analysis: sensor SOIL FAULT -> RECOVERING: SOIL recovering (1/10 good samples) (SIMULATED data)`
- analysis: logs/hub.log:29 `2026-12-15T06:52:50.761Z INFO  hub[3975876] [SIMULATED] analysis: diag SENSOR_SUSPECT ALERT -> RECOVERING conf=0.70: SOIL recovering (1/10 good samples) (SIMULATED data)`
- analysis: logs/hub.log:30 `2026-12-15T06:54:55.748Z INFO  hub[3975876] [SIMULATED] analysis: sensor SOIL recovered after 12.1 min (fault) (SIMULATED data)`
- analysis: logs/hub.log:31 `2026-12-15T06:54:55.748Z INFO  hub[3975876] [SIMULATED] analysis: sensor SOIL RECOVERING -> OK: SOIL ok (SIMULATED data)`
- analysis: logs/hub.log:32 `2026-12-15T06:54:55.762Z INFO  hub[3975876] [SIMULATED] analysis: diag SENSOR_SUSPECT RECOVERING -> OK conf=0.90: all 3 sensors ok (SIMULATED data)`
- fault window ends (worker): logs/sensor-soil.log:16 `2026-12-15T06:52:50.748Z INFO  sensor-soil[3975877] [SIMULATED] injected fault window ends: unplug on SOIL (SIMULATED fault, window 3618.000..4218.000 s) at sim t=4220.000 s`
- recovery (hub health OK): logs/hub.log:28 `2026-12-15T06:52:50.748Z INFO  hub[3975876] [SIMULATED] SOIL health FAULT -> OK (record seq 844 status OK from pid 3975877)`
- time to recover: 2.0 s (from planned window end)

**kill_climate** (kill CLIMATE at 2026-12-15T08:42:30.770Z, sim t=10800 s): pid=3975878 signal=9 kill_ns=1797324150769972504 status_key=sensor.CLIMATE.peer_pid status_age_ms=13
- detection (supervisor reaps): logs/supervisor.log:368 `2026-12-15T08:42:30.770Z INFO  supervisor[3975870] [SIMULATED] CLIMATE pid=3975878 killed by signal 9 (SIGKILL) after 10803017 ms (not requested)`
- degradation (hub: process down to analysis): logs/hub.log:44 `2026-12-15T08:42:30.770Z INFO  hub[3975876] [SIMULATED] CLIMATE: last connection ended (EOF): analysis marks the sensor process down until its next record`
- restart (supervisor): logs/supervisor.log:370 `2026-12-15T08:42:31.771Z INFO  supervisor[3975870] [SIMULATED] spawned CLIMATE pid=3998817 (attempt 2)`
- recovery (new worker's records reach the hub): logs/hub.log:48 `2026-12-15T08:42:32.748Z INFO  hub[3975876] [SIMULATED] CLIMATE: pid 3998817 on a new connection, first seq 0 (new worker process)`
- time to recover: 2.0 s (from kill)

**heat** (heat none at 2026-12-15T10:42:32.277Z, sim t=18002 s): line_no=3 start_s=18018 end_s=25218 mag=15 expect_wall_start_ns=1797331368747166007 expect_wall_end_ns=1797338568747166007 writer=python-evfile-rules verify=SOIL:applied,CLIMATE:applied,LIGHT:applied
- detection (analysis leaves OK): logs/hub.log:71 `2026-12-15T11:21:02.755Z INFO  hub[3975876] [SIMULATED] analysis: diag HEAT_STRESS OK -> WATCH conf=0.98: leaf 32.9C VPD 3.4kPa (air 32.9C RH 32%) (SIMULATED data)`
- response (ALERT): logs/hub.log:73 `2026-12-15T11:26:04.756Z WARN  hub[3975876] [SIMULATED] analysis: diag HEAT_STRESS WATCH -> ALERT conf=0.67: leaf 33.2C VPD 3.5kPa (air 33.2C RH 31%) (SIMULATED data)`
- **FAIL**: recovery (analysis back to OK after the heat): no matching line
- time to recover: n/a (from planned heat end)
- **FAIL**: kill_hub was planned but has no result line
- **FAIL**: stop was planned but has no result line

### rss: PASS


### event counts: PASS

- last heartbeat totals: deaths=1 restarts=1 hung=0 sigkills=0
- orderly shutdown totals: spawns=5 restarts=1 deaths=1 hung_kills=0 sigkills=0 unknown_reaped=0 hb_lines_cut=0
- SOIL final: logs/sensor-soil.log:51 `2026-12-15T12:21:55.168Z INFO  sensor-soil[3975877] [SIMULATED] shutdown (SIGTERM): stats: sensor=SOIL slots=4793 records=4793 missing=0 skipped=0 sent=4793 queued=0 dropped=0 connects=1 disconnects=0 events_applied=2 events_invalid=0 events_rejected=0 rebuilds=0 heartbeats=23943 rss_kb=2492`
- CLIMATE final: logs/sensor-climate.log:52 `2026-12-15T12:21:55.168Z INFO  sensor-climate[3998817] [SIMULATED] shutdown (SIGTERM): stats: sensor=CLIMATE slots=13163 records=13163 missing=0 skipped=0 sent=13163 queued=0 dropped=0 connects=1 disconnects=0 events_applied=2 events_invalid=0 events_rejected=0 rebuilds=0 heartbeats=13157 rss_kb=2520`
- LIGHT final: logs/sensor-light.log:47 `2026-12-15T12:21:55.168Z INFO  sensor-light[3975879] [SIMULATED] shutdown (SIGTERM): stats: sensor=LIGHT slots=23965 records=23965 missing=0 skipped=0 sent=23965 queued=0 dropped=0 connects=1 disconnects=0 events_applied=2 events_invalid=0 events_rejected=0 rebuilds=0 heartbeats=23956 rss_kb=2460`
- hub final: logs/hub.log:85 `2026-12-15T12:21:55.171Z INFO  hub[3975876] [SIMULATED] shutdown (SIGTERM): stats: uptime_s=23967 loops=62411 conns open=0 accepted=4 rejected=0 fd_exhausted=0 unidentified_decode=0 | SOIL=OK records=4793 gaps=0 lost=0 decode=0 proto=0 stale_events=0 | CLIMATE=OK records=23964 gaps=0 lost=0 decode=0 proto=0 stale_events=0 | LIGHT=OK records=23965 gaps=0 lost=0 decode=0 proto=0 stale_events=0 | sto...`

### store: PASS

- hub pid 3975876 last stats: appended=52722 committed=52721 dropped_down=0 refused=0 uncertain=0 reopens=0 (logs/hub.log:85)
- heartbeat store.records_appended, max per hub pid: 3975876=52661

### shutdown: FAIL

- **FAIL**: injections.log: stop missing
- supervisor: logs/supervisor.log:822 `2026-12-15T12:21:55.172Z INFO  supervisor[3975870] [SIMULATED] orderly shutdown (SIGTERM): uptime_s=23967 spawns=5 restarts=1 deaths=1 hung_kills=0 sigkills=0 unknown_reaped=0 hb_lines_cut=0 | hub=STOPPED last_exit=code=0 | SOIL=STOPPED last_exit=code=0 | CLIMATE=STOPPED last_exit=code=0 | LIGHT=STOPPED last_exit=code=0`
- hub stopping: logs/hub.log:79 `2026-12-15T12:21:55.168Z INFO  hub[3975876] [SIMULATED] stopping: SIGTERM`
- store close: logs/hub.log:83 `2026-12-15T12:21:55.171Z INFO  hub[3975876] [SIMULATED] store close: /tmp/C836936906-gh-soak-2026-12-14/run/data next rec_no=52722 fsyncs=14502+6 bytes=5641352`
- hub final stats: logs/hub.log:85 `2026-12-15T12:21:55.171Z INFO  hub[3975876] [SIMULATED] shutdown (SIGTERM): stats: uptime_s=23967 loops=62411 conns open=0 accepted=4 rejected=0 fd_exhausted=0 unidentified_decode=0 | SOIL=OK records=4793 gaps=0 lost=0 decode=0 proto=0 stale_events=0 | CLIMATE=OK records=23964 gaps=0 lost=0 decode=0 proto=0 stale_events=0 | LIGHT=OK records=23965 gaps=0 lost=0 decode=0 proto=0 stale_events=0 | sto...`
- SOIL final stats: logs/sensor-soil.log:51 `2026-12-15T12:21:55.168Z INFO  sensor-soil[3975877] [SIMULATED] shutdown (SIGTERM): stats: sensor=SOIL slots=4793 records=4793 missing=0 skipped=0 sent=4793 queued=0 dropped=0 connects=1 disconnects=0 events_applied=2 events_invalid=0 events_rejected=0 rebuilds=0 heartbeats=23943 rss_kb=2492`
- CLIMATE final stats: logs/sensor-climate.log:52 `2026-12-15T12:21:55.168Z INFO  sensor-climate[3998817] [SIMULATED] shutdown (SIGTERM): stats: sensor=CLIMATE slots=13163 records=13163 missing=0 skipped=0 sent=13163 queued=0 dropped=0 connects=1 disconnects=0 events_applied=2 events_invalid=0 events_rejected=0 rebuilds=0 heartbeats=13157 rss_kb=2520`
- LIGHT final stats: logs/sensor-light.log:47 `2026-12-15T12:21:55.168Z INFO  sensor-light[3975879] [SIMULATED] shutdown (SIGTERM): stats: sensor=LIGHT slots=23965 records=23965 missing=0 skipped=0 sent=23965 queued=0 dropped=0 connects=1 disconnects=0 events_applied=2 events_invalid=0 events_rejected=0 rebuilds=0 heartbeats=23956 rss_kb=2460`
- none of the 6 run pids is alive

