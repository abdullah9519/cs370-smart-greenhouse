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

## Current Status

M0/M1:
- Repository initialized
- CLAUDE.md initialized
- Problem memo drafted
- Hardware planning in progress
