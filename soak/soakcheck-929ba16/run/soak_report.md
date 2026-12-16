# Soak report: SIMULATED run

> All sensor data in this run is **SIMULATED** (backend SIM). Nothing here is a real measurement.

**Result: PASS** (8 of 8 checks passed)

| run | value |
|---|---|
| run dir | /tmp/gh-soak.pwqGY5/run |
| git | 929ba16b3c7d |
| dirty | no |
| host | ant |
| uname | Linux 5.14.0-687.39.1.el9_8.x86_64 x86_64 |
| start | 2026-12-15T05:27:26Z |
| planned | 10 simulated h at speed 120 (compress 120) |
| ran | 0.084 wall h (startup to shutdown) |
| run dir filesystem | ext2/ext3 |
| load average at start | 0.25 0.65 0.60 1/2766 3973213 |
| heartbeat interval | 10 s |
| plots | plots: rss.png, records.png |

## Summary

| check | result | summary |
|---|---|---|
| startup | PASS | git=929ba16b3c7d backend=SIMULATED speed=120 heartbeat_sec=10 |
| labeling | PASS | 198 log lines, 0 without [SIMULATED], 0 not in the log format |
| heartbeats | PASS | 30 heartbeats every 10 s; first after 10.0 s, max gap 10.0 s, last 3.0 s before shutdown (limit 25.0 s) |
| injections | PASS | unplug_soil PASS, kill_climate PASS, heat PASS, kill_hub PASS |
| rss | PASS | 7 process segment(s), 0 flagged |
| event counts | PASS | 2 kills, 2 injected events, deaths=2 restarts=2 |
| store | PASS | 662 DATA in 1 segment(s), rec_no 0..661, 1 RECOVERY commit(s), 0 bad bytes |
| shutdown | PASS | orderly |

## Injections

| step | result | detected after | degraded | time to recover |
|---|---|---|---|---|
| unplug_soil | PASS | 18.5 s | yes | 3.0 s |
| kill_climate | PASS | 0.0 s | yes | 2.0 s |
| heat | PASS | 35.0 s | yes | 10.0 s |
| kill_hub | PASS | 0.0 s | yes | 5.0 s |

## RSS per process segment

| process | pid | samples | first kB | last kB | min | max | slope kB/h | fitted growth kB | verdict |
|---|---|---|---|---|---|---|---|---|---|
| hub | 3973226 | 27 | 2376 | 2376 | 2376 | 2376 | 0.0 | 0 | ok |
| SOIL | 3973227 | 30 | 2380 | 2440 | 2380 | 2440 | 0.0 | 0 | ok |
| CLIMATE | 3973228 | 9 | 2388 | 2444 | 2388 | 2444 | - | - | not judged (< 10 samples) |
| LIGHT | 3973229 | 30 | 2380 | 2440 | 2380 | 2440 | 0.0 | 0 | ok |
| supervisor | 3973221 | 30 | 2000 | 2004 | 2000 | 2004 | 0.0 | 0 | ok |
| CLIMATE | 3973620 | 21 | 2500 | 2500 | 2500 | 2500 | 0.0 | 0 | ok |
| hub | 3974089 | 3 | 2416 | 2416 | 2416 | 2416 | - | - | not judged (< 10 samples) |

## Store (read back from data/)

| item | value |
|---|---|
| segments | 1 |
| DATA records | 662 |
| per sensor SOIL/CLIMATE/LIGHT | 61/300/301 |
| rec_no range | 0..661 |
| COMMIT records | 177 |
| RECOVERY commits | 1 |
| DATA after the last COMMIT | 0 |
| bad/corrupt bytes | 0 |
| records not SIM | 0 |
| embedded gh_msg bad | 0 |

## Evidence

### startup: PASS

- supervisor startup: logs/supervisor.log:1 `2026-12-15T05:27:26.124Z INFO  supervisor[3973221] [SIMULATED] startup: gh_supervisor 0.3.0 (M3) git=929ba16b3c7d pid=3973221 run_dir=/tmp/gh-soak.pwqGY5/run backend=SIMULATED scenario=normal seed=0 speed=120 hours=10 mode=new-run epoch_mono_ns=9996721425770741 epoch_real_ns=1797312449116219262 boot_id=ffeb99ba-0945-43e8-b861-fc0beb444f36 heartbeat_sec=10 bin_dir=/s/bach/c/under/C836936906/Documen...`
- hub: 2 startup line(s), first logs/hub.log:1 `2026-12-15T05:27:26.128Z INFO  hub[3973226] [SIMULATED] startup: gh_hub 0.3.0 (M3) pid=3973226 run_dir=/tmp/gh-soak.pwqGY5/run backend=SIMULATED (from sim.conf) speed=120x period_ms soil=5000 climate=1000 light=1000 stale_after_ms soil=15000 climate=10000 light=10000 (floor 10000) store dir=/tmp/gh-soak.pwqGY5/run/data seg_max_bytes=1048576 max_segments=64 batch_records=32 batch_ms=1000 heartbeat=...`
- SOIL: 1 startup line(s), first logs/sensor-soil.log:2 `2026-12-15T05:27:29.117Z INFO  sensor-soil[3973227] [SIMULATED] startup: sensor=SOIL backend=SIMULATED scenario=normal seed=0 speed=120x period_ms=5000 (600.000 simulated s per sample) sim_t=0.000 s epoch_real_ns=1797312449116219262; events in effect: 0 (events.txt: 0 applied, 0 invalid, 0 rejected); sensor state UNKNOWN until the first sample`
- CLIMATE: 2 startup line(s), first logs/sensor-climate.log:2 `2026-12-15T05:27:29.117Z INFO  sensor-climate[3973228] [SIMULATED] startup: sensor=CLIMATE backend=SIMULATED scenario=normal seed=0 speed=120x period_ms=1000 (120.000 simulated s per sample) sim_t=0.000 s epoch_real_ns=1797312449116219262; events in effect: 0 (events.txt: 0 applied, 0 invalid, 0 rejected); sensor state UNKNOWN until the first sample`
- LIGHT: 1 startup line(s), first logs/sensor-light.log:2 `2026-12-15T05:27:29.117Z INFO  sensor-light[3973229] [SIMULATED] startup: sensor=LIGHT backend=SIMULATED scenario=normal seed=0 speed=120x period_ms=1000 (120.000 simulated s per sample) sim_t=0.000 s epoch_real_ns=1797312449116219262; events in effect: 0 (events.txt: 0 applied, 0 invalid, 0 rejected); sensor state UNKNOWN until the first sample`

### labeling: PASS


### heartbeats: PASS

- liveness: 30 of 30 heartbeats show all 4 children alive
- first: logs/supervisor.log:7 `2026-12-15T05:27:36.126Z INFO  supervisor[3973221] [SIMULATED] heartbeat: uptime_s=10 sup_pid=3973221 sup_rss_kb=2000 deaths_total=0 restarts_total=0 hung_total=0 sigkills_total=0 | hub pid=3973226 alive=1 state=RUNNING restarts=0 deaths=0 hung=0 last_exit=- rss_kb=2376 cpu_ticks=0 | SOIL pid=3973227 alive=1 state=RUNNING restarts=0 deaths=0 hung=0 last_exit=- rss_kb=2380 cpu_ticks=0 | CLIMATE pid...`
- last: logs/supervisor.log:73 `2026-12-15T05:32:26.125Z INFO  supervisor[3973221] [SIMULATED] heartbeat: uptime_s=300 sup_pid=3973221 sup_rss_kb=2004 deaths_total=2 restarts_total=2 hung_total=0 sigkills_total=0 | hub pid=3974089 alive=1 state=RUNNING restarts=1 deaths=1 hung=0 last_exit=sig=9 rss_kb=2416 cpu_ticks=1 | SOIL pid=3973227 alive=1 state=RUNNING restarts=0 deaths=0 hung=0 last_exit=- rss_kb=2440 cpu_ticks=2 | CLIMAT...`

### injections: PASS

- event budget: builtin=0 events_txt_lines=0 planned=2 total=2 limit=16

**unplug_soil** (unplug SOIL at 2026-12-15T05:28:00.654Z, sim t=3785 s): line_no=2 start_s=5644 end_s=9244 mag=0 expect_wall_start_ns=1797312496149552595 expect_wall_end_ns=1797312526149552595 writer=python-evfile-rules verify=SOIL:applied,CLIMATE:applied,LIGHT:applied
- detection (worker): logs/sensor-soil.log:7 `2026-12-15T05:28:19.117Z WARN  sensor-soil[3973227] [SIMULATED] injected fault window begins: unplug on SOIL (SIMULATED fault, mag 0, prob 0) at sim t=6000.000 s, until 9244.000 s`
- detection (FAULT record): logs/sensor-soil.log:8 `2026-12-15T05:28:19.117Z WARN  sensor-soil[3973227] [SIMULATED] SOIL reports FAULT (no reading) at sim t=6000.000 s`
- degradation (hub health): logs/hub.log:18 `2026-12-15T05:28:19.117Z WARN  hub[3973226] [SIMULATED] SOIL health OK -> FAULT (record seq 10 status FAULT from pid 3973227)`
- analysis: logs/hub.log:17 `2026-12-15T05:28:19.117Z WARN  hub[3973226] [SIMULATED] analysis: sensor SOIL OK -> FAULT: SOIL reports FAULT (no reading) (SIMULATED data)`
- analysis: logs/hub.log:19 `2026-12-15T05:28:19.131Z WARN  hub[3973226] [SIMULATED] analysis: diag SENSOR_SUSPECT OK -> ALERT conf=1.00: SOIL reports FAULT (no reading) (SIMULATED data)`
- analysis: logs/hub.log:20 `2026-12-15T05:28:49.116Z INFO  hub[3973226] [SIMULATED] analysis: sensor SOIL FAULT -> RECOVERING: SOIL recovering (1/10 good samples) (SIMULATED data)`
- analysis: logs/hub.log:22 `2026-12-15T05:28:49.135Z INFO  hub[3973226] [SIMULATED] analysis: diag SENSOR_SUSPECT ALERT -> RECOVERING conf=0.70: SOIL recovering (1/10 good samples) (SIMULATED data)`
- fault window ends (worker): logs/sensor-soil.log:9 `2026-12-15T05:28:49.116Z INFO  sensor-soil[3973227] [SIMULATED] injected fault window ends: unplug on SOIL (SIMULATED fault, window 5644.000..9244.000 s) at sim t=9600.000 s`
- recovery (hub health OK): logs/hub.log:21 `2026-12-15T05:28:49.116Z INFO  hub[3973226] [SIMULATED] SOIL health FAULT -> OK (record seq 16 status OK from pid 3973227)`
- time to recover: 3.0 s (from planned window end)

**kill_climate** (kill CLIMATE at 2026-12-15T05:28:59.131Z, sim t=10802 s): pid=3973228 signal=9 kill_ns=1797312539131907989 status_key=sensor.CLIMATE.peer_pid status_age_ms=1000
- detection (supervisor reaps): logs/supervisor.log:26 `2026-12-15T05:28:59.132Z INFO  supervisor[3973221] [SIMULATED] CLIMATE pid=3973228 killed by signal 9 (SIGKILL) after 93007 ms (not requested)`
- degradation (hub: process down to analysis): logs/hub.log:24 `2026-12-15T05:28:59.132Z INFO  hub[3973226] [SIMULATED] CLIMATE: last connection ended (EOF): analysis marks the sensor process down until its next record`
- restart (supervisor): logs/supervisor.log:28 `2026-12-15T05:29:00.133Z INFO  supervisor[3973221] [SIMULATED] spawned CLIMATE pid=3973620 (attempt 2)`
- recovery (new worker's records reach the hub): logs/hub.log:28 `2026-12-15T05:29:01.117Z INFO  hub[3973226] [SIMULATED] CLIMATE: pid 3973620 on a new connection, first seq 0 (new worker process)`
- time to recover: 2.0 s (from kill)

**heat** (heat none at 2026-12-15T05:30:00.125Z, sim t=18121 s): line_no=3 start_s=20041 end_s=27241 mag=15 expect_wall_start_ns=1797312616124552595 expect_wall_end_ns=1797312676124552595 writer=python-evfile-rules verify=SOIL:applied,CLIMATE:applied,LIGHT:applied
- detection (analysis leaves OK): logs/hub.log:37 `2026-12-15T05:30:35.130Z INFO  hub[3973226] [SIMULATED] analysis: diag HEAT_STRESS OK -> WATCH conf=1.00: leaf 33.3C VPD 3.6kPa (air 33.3C RH 30%) (SIMULATED data)`
- response (ALERT): logs/hub.log:38 `2026-12-15T05:30:38.135Z WARN  hub[3973226] [SIMULATED] analysis: diag HEAT_STRESS WATCH -> ALERT conf=0.72: leaf 33.8C VPD 3.7kPa (air 33.7C RH 31%) (SIMULATED data)`
- recovery (analysis back to OK after the heat): logs/hub.log:40 `2026-12-15T05:31:26.130Z INFO  hub[3973226] [SIMULATED] analysis: diag HEAT_STRESS RECOVERING -> OK conf=1.00: leaf 20.5C VPD 0.8kPa (air 20.2C RH 67%) (SIMULATED data)`
- time to recover: 10.0 s (from planned heat end)

**kill_hub** (kill hub at 2026-12-15T05:31:59.134Z, sim t=32402 s): pid=3973226 signal=9 kill_ns=1797312719134549423 status_key=pid status_age_ms=1003
- detection (supervisor reaps): logs/supervisor.log:66 `2026-12-15T05:31:59.136Z INFO  supervisor[3973221] [SIMULATED] hub pid=3973226 killed by signal 9 (SIGKILL) after 273011 ms (not requested)`
- degradation (SOIL loses the hub, queues records): logs/sensor-soil.log:12 `2026-12-15T05:32:04.116Z ERROR sensor-soil[3973227] [SIMULATED] send(/tmp/gh-soak.pwqGY5/run/hub.sock) [connection up 275.0 s]: Broken pipe (errno=32)`
- SOIL uplink back: logs/sensor-soil.log:13 `2026-12-15T05:32:04.116Z INFO  sensor-soil[3973227] [SIMULATED] connected to hub (after 0 failed attempts, 0.0 s outage), 1 records queued`
- degradation (CLIMATE loses the hub, queues records): logs/sensor-climate.log:13 `2026-12-15T05:32:00.116Z ERROR sensor-climate[3973620] [SIMULATED] send(/tmp/gh-soak.pwqGY5/run/hub.sock) [connection up 180.0 s]: Broken pipe (errno=32)`
- CLIMATE uplink back: logs/sensor-climate.log:14 `2026-12-15T05:32:00.216Z INFO  sensor-climate[3973620] [SIMULATED] connected to hub (after 1 failed attempts, 0.1 s outage), 1 records queued`
- degradation (LIGHT loses the hub, queues records): logs/sensor-light.log:8 `2026-12-15T05:32:00.117Z ERROR sensor-light[3973229] [SIMULATED] send(/tmp/gh-soak.pwqGY5/run/hub.sock) [connection up 271.0 s]: Broken pipe (errno=32)`
- LIGHT uplink back: logs/sensor-light.log:9 `2026-12-15T05:32:00.217Z INFO  sensor-light[3973229] [SIMULATED] connected to hub (after 1 failed attempts, 0.1 s outage), 1 records queued`
- restart (supervisor): logs/supervisor.log:68 `2026-12-15T05:32:00.138Z INFO  supervisor[3973221] [SIMULATED] spawned hub pid=3974089 (attempt 2)`
- new hub startup: logs/hub.log:41 `2026-12-15T05:32:00.141Z INFO  hub[3974089] [SIMULATED] startup: gh_hub 0.3.0 (M3) pid=3974089 run_dir=/tmp/gh-soak.pwqGY5/run backend=SIMULATED (from sim.conf) speed=120x period_ms soil=5000 climate=1000 light=1000 stale_after_ms soil=15000 climate=10000 light=10000 (floor 10000) store dir=/tmp/gh-soak.pwqGY5/run/data seg_max_bytes=1048576 max_segments=64 batch_records=32 batch_ms=1000 heartbeat=...`
- store reopened (recovery): logs/hub.log:43 `2026-12-15T05:32:00.145Z INFO  hub[3974089] [SIMULATED] store open: seg-0000000000.log clean (63536 bytes), next rec_no=596`
- store: logs/hub.log:44 `2026-12-15T05:32:00.152Z INFO  hub[3974089] [SIMULATED] store recovery: rec_no 591..595 had no COMMIT; wrote RECOVERY COMMIT`
- recovery (SOIL reconnected): logs/hub.log:56 `2026-12-15T05:32:04.116Z INFO  hub[3974089] [SIMULATED] SOIL: pid 3973227 on a new connection, first seq 55 (worker already running (seq continues), not seen by this hub before)`
- recovery (CLIMATE reconnected): logs/hub.log:48 `2026-12-15T05:32:00.217Z INFO  hub[3974089] [SIMULATED] CLIMATE: pid 3973620 on a new connection, first seq 179 (worker already running (seq continues), not seen by this hub before)`
- recovery (LIGHT reconnected): logs/hub.log:52 `2026-12-15T05:32:00.217Z INFO  hub[3974089] [SIMULATED] LIGHT: pid 3973229 on a new connection, first seq 271 (worker already running (seq continues), not seen by this hub before)`
- time to recover: 5.0 s (from kill)

### rss: PASS


### event counts: PASS

- last heartbeat totals: deaths=2 restarts=2 hung=0 sigkills=0
- orderly shutdown totals: spawns=6 restarts=2 deaths=2 hung_kills=0 sigkills=0 unknown_reaped=0 hb_lines_cut=0
- SOIL final: logs/sensor-soil.log:14 `2026-12-15T05:32:29.147Z INFO  sensor-soil[3973227] [SIMULATED] shutdown (SIGTERM): stats: sensor=SOIL slots=61 records=61 missing=0 skipped=0 sent=61 queued=0 dropped=0 connects=2 disconnects=1 events_applied=2 events_invalid=0 events_rejected=0 rebuilds=0 heartbeats=303 rss_kb=2440`
- CLIMATE final: logs/sensor-climate.log:15 `2026-12-15T05:32:29.147Z INFO  sensor-climate[3973620] [SIMULATED] shutdown (SIGTERM): stats: sensor=CLIMATE slots=209 records=209 missing=0 skipped=0 sent=209 queued=0 dropped=0 connects=2 disconnects=1 events_applied=2 events_invalid=0 events_rejected=0 rebuilds=0 heartbeats=209 rss_kb=2500`
- LIGHT final: logs/sensor-light.log:10 `2026-12-15T05:32:29.147Z INFO  sensor-light[3973229] [SIMULATED] shutdown (SIGTERM): stats: sensor=LIGHT slots=301 records=301 missing=0 skipped=0 sent=301 queued=0 dropped=0 connects=2 disconnects=1 events_applied=2 events_invalid=0 events_rejected=0 rebuilds=0 heartbeats=303 rss_kb=2440`
- hub final: logs/hub.log:71 `2026-12-15T05:32:29.154Z INFO  hub[3974089] [SIMULATED] shutdown (SIGTERM): stats: uptime_s=29 loops=80 conns open=0 accepted=3 rejected=0 fd_exhausted=0 unidentified_decode=0 | SOIL=OK records=6 gaps=0 lost=0 decode=0 proto=0 stale_events=0 | CLIMATE=OK records=30 gaps=0 lost=0 decode=0 proto=0 stale_events=0 | LIGHT=OK records=30 gaps=0 lost=0 decode=0 proto=0 stale_events=0 | store=CLOSED appen...`

### store: PASS

- hub pid 3974089 last stats: appended=66 committed=66 dropped_down=0 refused=0 uncertain=0 reopens=0 (logs/hub.log:71)
- heartbeat store.records_appended, max per hub pid: 3973226=587, 3974089=57
- store event: logs/hub.log:44 `2026-12-15T05:32:00.152Z INFO  hub[3974089] [SIMULATED] store recovery: rec_no 591..595 had no COMMIT; wrote RECOVERY COMMIT`

### shutdown: PASS

- injections.log stop: 2026-12-15T05:32:29.347Z pid=3973221 signal=15 exited=yes wait_ms=200
- supervisor: logs/supervisor.log:88 `2026-12-15T05:32:29.154Z INFO  supervisor[3973221] [SIMULATED] orderly shutdown (SIGTERM): uptime_s=303 spawns=6 restarts=2 deaths=2 hung_kills=0 sigkills=0 unknown_reaped=0 hb_lines_cut=0 | hub=STOPPED last_exit=code=0 | SOIL=STOPPED last_exit=code=0 | CLIMATE=STOPPED last_exit=code=0 | LIGHT=STOPPED last_exit=code=0`
- hub stopping: logs/hub.log:68 `2026-12-15T05:32:29.152Z INFO  hub[3974089] [SIMULATED] stopping: SIGTERM`
- store close: logs/hub.log:69 `2026-12-15T05:32:29.154Z INFO  hub[3974089] [SIMULATED] store close: /tmp/gh-soak.pwqGY5/run/data next rec_no=662 fsyncs=20+0 bytes=7096`
- hub final stats: logs/hub.log:71 `2026-12-15T05:32:29.154Z INFO  hub[3974089] [SIMULATED] shutdown (SIGTERM): stats: uptime_s=29 loops=80 conns open=0 accepted=3 rejected=0 fd_exhausted=0 unidentified_decode=0 | SOIL=OK records=6 gaps=0 lost=0 decode=0 proto=0 stale_events=0 | CLIMATE=OK records=30 gaps=0 lost=0 decode=0 proto=0 stale_events=0 | LIGHT=OK records=30 gaps=0 lost=0 decode=0 proto=0 stale_events=0 | store=CLOSED appen...`
- SOIL final stats: logs/sensor-soil.log:14 `2026-12-15T05:32:29.147Z INFO  sensor-soil[3973227] [SIMULATED] shutdown (SIGTERM): stats: sensor=SOIL slots=61 records=61 missing=0 skipped=0 sent=61 queued=0 dropped=0 connects=2 disconnects=1 events_applied=2 events_invalid=0 events_rejected=0 rebuilds=0 heartbeats=303 rss_kb=2440`
- CLIMATE final stats: logs/sensor-climate.log:15 `2026-12-15T05:32:29.147Z INFO  sensor-climate[3973620] [SIMULATED] shutdown (SIGTERM): stats: sensor=CLIMATE slots=209 records=209 missing=0 skipped=0 sent=209 queued=0 dropped=0 connects=2 disconnects=1 events_applied=2 events_invalid=0 events_rejected=0 rebuilds=0 heartbeats=209 rss_kb=2500`
- LIGHT final stats: logs/sensor-light.log:10 `2026-12-15T05:32:29.147Z INFO  sensor-light[3973229] [SIMULATED] shutdown (SIGTERM): stats: sensor=LIGHT slots=301 records=301 missing=0 skipped=0 sent=301 queued=0 dropped=0 connects=2 disconnects=1 events_applied=2 events_invalid=0 events_rejected=0 rebuilds=0 heartbeats=303 rss_kb=2440`
- none of the 7 run pids is alive

