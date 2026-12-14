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

## Current Status

- M0–M2: repository, team rules (`CLAUDE.md`), problem memo, and the
  hardware abstraction with a SIMULATED backend (hardware left the team).
- M3 (B1–B2): SIMULATED sensor model and scenarios, the dataset generator
  with independent ground truth (`gh_simgen`), the storage layer
  (Mechanism D), and the sensor worker processes with IPC to the hub.
- B3: the analysis pipeline that replaces the stub (three diagnoses), and
  the `gh_analyze` replay tool.
- M3 (Awwad): the hub (`gh_hub`) and the supervisor (`gh_supervisor`),
  Mechanism E. Until the hub passes `struct gh_analysis_cfg` to
  `analysis_init` (Awwad's fix in progress), the hub does not compile
  against the B3 analysis API.
- Not yet built: the CLI, the 48-hour soak, and the formal evaluation (B5).
