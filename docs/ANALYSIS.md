# Analysis pipeline (B3)

Owner: Abdullah (`src/analysis`, `include/analysis.h`, `include/astats.h`,
`include/areplay.h`). The API contract is `docs/CONTRACT.md` §2. Every
**decision threshold** is in one commented table in
`src/analysis/analysis_internal.h`. The confidence formula also uses a few
plain scaling constants, which are inline in `diagnose.c` (§6, Confidence).

All the data the analysis sees today is **SIMULATED**. Its decisions are
labeled with the backend of the least real input it has seen (SIMULATED
before REPLAY before REAL). It starts from the backend the hub configures,
so it never claims REAL without evidence.

## 1. What it does

It turns three sensor streams into three diagnoses that a person can act on:

| Diagnosis | Question | Sensors combined |
|---|---|---|
| `SOIL_DRYING` | Does the plant need water, and how soon? | soil + climate + light |
| `HEAT_STRESS` | Are the leaves too hot to cool themselves? | climate + light |
| `SENSOR_SUSPECT` | Can we trust what the sensors say? | all three + process health |

Each diagnosis has a state (`OK`, `WATCH`, `ALERT`, `RECOVERING`), a
confidence from 0 to 1, a `degraded` flag and a one-line reason.

**Not diagnosed:** low light and overwatering. They exist in the simulator,
but here they are used only as **false-positive tests**: the analysis must
stay quiet in them. This is a deliberate, narrower claim (PDF §4.3: three
diagnoses with measured rates beat twelve without).

## 2. Why one threshold is not enough

- **The same soil reading needs different answers.** Soil at 34 % on a cool,
  humid night is a WATCH. On a hot, dry, bright afternoon it is an ALERT,
  because the plant is losing water fast (PROBLEM.md: dry soil + heat +
  strong light means act sooner).
  Test: `test_soil_demand_combination`.
- **The same temperature needs different answers.** At 33 °C in dry air the
  leaves cannot cool by evaporation: ALERT. At 33 °C in humid air: WATCH.
  Sunlit leaves run warmer than the air, so 31 °C air is a WATCH in the
  dark and an ALERT in full sun.
  Tests: `test_heat_needs_heat_and_dry_air`, `test_heat_light_fusion`.
- **A sensor can lie while every value it sends is in range.** A frozen,
  drifting or spiking sensor is only visible over **time** (rolling
  statistics) and **across sensors** (dew point from T and RH together).
- **A diagnosis must not flap.** Dwell times and hysteresis (a state
  machine) mean that one noisy reading cannot change what the user is told.

## 3. Pipeline and API

```
gh_msg ─► analysis_feed ─► [1] input tracker (per sensor) ─► [2] features ─┐
                             range, spike, stuck, drift,      EWMA levels,  │ analysis_tick
                             step, loss, fault, stale,        leaf T, leaf  ├─► [3] diagnoses
hub ────► analysis_sensor_health ─► process down              VPD, slopes  ─┘   (state machines)
                                                                              ─► report, logs, counters
```

**Configuration (Awwad's requested API, CONTRACT §2):**

```c
struct gh_analysis_cfg {
    enum gh_backend backend;              /* label before any record      */
    uint32_t speed;                       /* simulated s per wall s, 1..3600 */
    uint32_t period_ms[GH_SENSOR_COUNT];  /* wall-clock sample periods    */
};
int analysis_init(const struct gh_analysis_cfg *cfg);
```

- `NULL` means SIM, speed 1, periods 5000/1000/1000 ms (soil, climate,
  light).
- A bad value (speed 0 or above 3600, a period outside 100–60 000 ms, an
  unknown backend) is refused with −1 and an ERROR log. The analysis then
  stays uninitialised: `analysis_report` returns −1.
- Above speed 200 (the tested range) init logs a WARN.
- The hub fills the struct from `sim.conf` (`speed`, `period_ms_*`).
- `gh_analyze` fills it from `meta.txt`.

**Time.**
- Data time is *simulated* seconds: `(t_sample_ns − t0) × speed / 1e9`.
  Dwell times, trend windows and event windows are in simulated time.
- Freshness, loss counting and the startup grace use *wall* time and the
  wall-clock `period_ms`, because they are about data flow, not physics.

**Memory.** All state is one static struct (fixed size, logged at init).
Nothing is allocated, and the rings (9 readings and 240 one-minute buckets
per sensor) wrap. `test_bounded_memory` runs 35 simulated days through the
analysis: its peak RSS must not grow by more than 512 KiB over a short run
(Linux, without ASan).

## 4. Stage 1: can each reading be trusted?

| Check | Rule | Why this number |
|---|---|---|
| Reported fault | record `status = FAULT` → sensor FAULT at once | the sensor itself says it has no reading |
| Sensor degraded | `status = DEGRADED` → WATCH, value still used | the sensor flags its own value |
| Process down | `sensor_health(FAULT)` → DOWN until the next record | the supervisor sends no OK call on restart (CONTRACT §2); the next record ends DOWN |
| Startup grace (**proposed, pending Awwad**) | a sensor **never seen** since init stays UNKNOWN, not STALE, for `max(10 periods, 60 s + 1 period)` of wall time after the first tick | B2 lets the simulated epoch start up to 60 s ahead, and a worker's connect backoff reaches 5 s. Without the grace, every hub start raised a false SUSPECT ALERT (review M1). A sensor that never arrives still becomes STALE → ALERT, at 61 s for light (`test_never_seen_becomes_stale`) |
| Stale | a sensor that **was** seen sends nothing for `max(10 periods, 10 s)` of wall time | with 30 % random loss, 10 misses in a row happen with chance 6e-6 |
| Lost samples | estimated fraction from time gaps (EWMA over slots, β = 1/50): WATCH ≥ 10 % (exit < 5 %), ALERT ≥ 50 % (exit < 30 %) | `seq` cannot show missing samples (CONTRACT §1). A long silence is STALE, not loss |
| Out of range | soil/RH outside 0–100, T outside −40–85 °C (BME280), lux outside 0–200 000. Rejected; 5 in a row → ALERT | plausibility belongs to the analysis (CONTRACT §1) |
| Spike | Hampel: \|x − median₉\| > max(3 × 1.4826 × MAD, floor). Floors: soil 5 %, T 2 °C, RH 8 %, lux 30 % + 50. Rejected. Counted only if **isolated**: the next reading is fine **and back near the old level** (within half the jump). 2 in 30 min (or 12 readings, if longer) → WATCH | the floors are 5–10× sensor noise. A brightening sky moves on and does not come back, so it is a trend, not a spike (`test_trend_is_not_spike`) |
| Level change | two outliers **in a row** that agree (same side, within the floor of each other) are a real level change: accepted at the second reading, and the window restarts from them | without this, a watering needed 5 of 9 readings to move the median (25 min at speed 60, 83 min at speed 200) |
| Stuck | all channels identical for ≥ 12 readings **and** ≥ 10 min. Exempt: soil ≤ 0.5 or ≥ 99.5, RH ≥ 99.5, lux ≤ 5. Climate needs T **and** RH frozen | real noise never repeats exactly; saturated values and night may |
| Soil step | median soil **falls** > 5 % within the event window → WATCH for 30 min | soil dries at most ~1–2 %/h, so a fast fall is the sensor |
| Watering | median soil **rises** > 2 % within the event window → trend reset, 2 h drift blackout | water is the only fast physical change. The median's noise is ~0.3 %, so 2 % is more than 6 SD |
| Event window | 10 min, or 2.5 soil readings if longer. When a run of rejected readings ends, the median **before the run** is also compared | review C1: at speed ≥ 30 the 10 min window was empty after a watering, so the watering was never seen and its +40 % jump read as a +15 %/h drift |
| Soil drift | regression slope over 3 h (or 30 readings) of the **raw** readings ≥ +0.2 %/h (exit < 0.1) **and** ≥ 4 standard errors; ≥ 1 h (or 10 readings) of data since the last watering, ≥ 2 h after it, soil < 95 %: WATCH after 30 min, ALERT after 90 min | in our simulator soil gains water only by watering. 4 SE: the test runs once per reading; at 3 SE a flat noisy soil still tripped it at speed 60 (`test_soil_drift_noise_at_high_speed`) |
| Climate drift | dew point 2 h slope ≥ +0.25 °C/h (exit < 0.1) **and** ≥ 4 SE, **and** each 1 h half rises ≥ half that rate: WATCH after 30 min, ALERT after 90 min | in our simulator the air's moisture is constant apart from the dry-air event, and a drift is added to the temperature only, so the implied dew point climbs (+0.45 °C/h for +0.5 °C/h). The halves check separates a steady ramp from a step |
| Recovery | after an ALERT-level problem ends: ≥ 10 good readings **and** ≥ 2 min → OK; logged "recovered after N min (cause)" | do not trust the first reading after a fault |
| Clock and seq | `t` back > 1 s → that sensor's history is reset (counted, rate-limited WARN). `seq` jump → transport loss counted. `seq` back → worker restart counted | clock steps and restarts are expected events. Two cases are not told apart (review m7): a **duplicate** seq (== last) is accepted as a new reading, and a restart whose first seq is above last + 1 is counted as a gap, not a restart |

Rejected readings never reach the features. A sensor with an ALERT-level
issue is **unusable** for the environment diagnoses.

## 5. Stage 2: features

- **Levels:** time-aware EWMA (`a = 1 − e^(−Δt/τ)`), τ = 5 min for climate
  and light, 10 min for soil. The same τ in seconds works at any sampling
  rate (`test_ewma_rate_independent`).
- **Leaf temperature:** `T_leaf = T_air + 2 °C × min(lux / 20 000, 1.5)`.
  Sunlit leaves run warmer than the air (at most +3 °C). This is our own
  heuristic, not a cited model.
- **Leaf VPD:** `es(T_leaf) − RH/100 × es(T_air)` (Tetens, `vpd.h`). This is
  how light fuses with temperature and humidity.
- **Soil drying rate:** least-squares slope of the raw readings over 2 h
  (or 30 readings, if longer), with at least 30 min of data and 6 points.
  It is used only when its standard error is ≤ 0.35 %/h. Until then the
  rate is "unknown" (soil counts as falling, and there is no projection).
  **Projection:** hours to 30 % = (level − 30) / −rate.
- **Dew point** (`gh_dewpoint_c`, the inverse of Tetens) feeds the climate
  drift check.

## 6. Stage 3: diagnoses

Each diagnosis computes a raw level every tick (NONE, WATCH or ALERT). A
state machine (`as_fsm`, table-tested in `test_astats.c`) turns the level
into the reported state:

| Transition | Condition |
|---|---|
| OK → WATCH or ALERT | the level is held for `enter` |
| WATCH → OK | NONE for `exit` |
| ALERT → RECOVERING | below ALERT for `exit` |
| RECOVERING → OK | NONE for `clear`, counted from the **first** NONE tick (so it overlaps the `exit` dwell: after an ALERT that ends straight in NONE, HEAT spends `clear − exit` = 15 min in RECOVERING, not 30; review m4) |
| RECOVERING → WATCH | WATCH for `clear` |
| RECOVERING → ALERT | ALERT for `enter` |

**Hysteresis:** a state is left at a different, easier threshold than the
one that entered it.

**Dwells and slow sampling:** every dwell spans at least **2 readings** of
the input the diagnosis is about. Below speed 60 this changes nothing. At
speed 200 the soil dwell is 2000 s instead of 600 s, so one noisy reading
can never decide.

**Gaps:** while a diagnosis has no usable input, its state is **held**
(`as_fsm_hold`): the state is kept, but the dwell timers are forgotten. Data
from before a gap never counts toward a dwell after it
(`test_heat_dwell_restarts_after_gap`, review m3).

### HEAT_STRESS (dwell: enter 10 / exit 15 / clear 30 min)

| | Enter | Stay (exit) |
|---|---|---|
| WATCH | T_leaf ≥ 30 °C **or** leaf VPD ≥ 2.6 kPa | ≥ 29 °C or ≥ 2.3 kPa |
| ALERT | (T_leaf ≥ 32 °C **and** VPD ≥ 3.0 kPa) **or** T_leaf ≥ 35 °C | (≥ 31 and ≥ 2.7) or ≥ 34 |

**Why these numbers:**
- In the simulator the worst normal afternoon reaches a leaf VPD of 2.4
  kPa, so normal days stay OK.
- Above about 1.6 kPa most plants are stressed (`vpd.h`); 3 kPa is severe.
- The ALERT needs **heat and dry air** together, because humid heat lets
  the leaves cool. 35 °C on its own is extreme.

**Degraded operation:**

| Missing input | What happens |
|---|---|
| Light | no sun offset; confidence ×0.7; reason says "no light" |
| Climate (stale, stuck, down) | the last state is **held**, `degraded` is set, and the confidence decays to 0.1 over 30 min |

### SOIL_DRYING (dwell: enter 10 / exit 10 / clear 30 min, ≥ 2 readings)

| | Enter | Stay (exit) |
|---|---|---|
| WATCH | soil ≤ 40 % and falling, **or** projected ≤ 12 h to 30 % | soil ≤ 42 % or projected ≤ 18 h |
| ALERT | soil ≤ 30 %, **or** soil ≤ 35 % and falling **and** high demand | soil ≤ 33 %, or ≤ 38 % and not rising |

- **High demand:** leaf VPD ≥ 2.0 kPa **or** lux ≥ 10 000.
- **"Falling":** the slope is below −0.05 %/h (or not known yet).
- **A jump in doubt:** while the first reading of a possible watering is
  waiting for the next one to confirm it, the soil state is held. It never
  escalates on the old level meanwhile. Over 203 watering times at speed
  200, without this hold 27 runs raised an ALERT after the watered reading
  had arrived; with it, none did.

**Why these numbers:**
- 30 % is below the owner's routine watering level (35 %).
- 35 % plus high demand is the "act sooner" rule.
- The 12 h projection gives half a day of warning.
- In the normal scenario the soil touches 35 % for a few minutes before the
  owner waters. The 10-minute dwell stops that from becoming an ALERT.

**Degraded operation:**

| Missing input | What happens |
|---|---|
| Soil (stale, stuck, faulty) | **dead reckoning**: estimate = last level + last drying rate × age, for up to 12 h. `degraded` is set, the confidence falls with age, and the reason says "est". A soil sensor unplugged during a drought can still raise a (low-confidence) ALERT |
| Climate | demand comes from light alone; `degraded` is set |

Limitation (review m2): dead reckoning carries the last (often daytime)
drying rate through the night, so it under-estimates the soil overnight
(seen: 40 % estimated vs 41.9 % true after 5.7 h, which gave a brief WATCH).

### SENSOR_SUSPECT

This is the worst sensor state. It has **no state machine of its own**: the
checks in §4 already include their own time rules.

- **ALERT:** fault, down, stale, stuck, drift, out of range, or ≥ 50 % lost.
  Fault, down and stale are reported at once, so an unplugged sensor is
  flagged within one tick.
- **WATCH:** drift starting, samples lost, spikes, step, or the sensor
  reporting degraded.
- **RECOVERING:** a sensor is in its recovery holdoff.

### Confidence

`confidence = input quality × (0.5 + 0.5 × margin)`, both in 0..1.

- **Quality** is 1 with fresh, OK inputs. It is ×0.8 for a recovering input
  or one with a WATCH-level issue, and ×0.7 without light. It decays with the
  age of held or estimated values.
- **Margin** is how far the evidence is past the relevant boundary, scaled
  (for example `(T_leaf − 32) / 3` for a heat ALERT).
- So a clear case with full data is about 0.9–1.0, a borderline one about
  0.5, and no data is 0 ("waiting for data").
- For SENSOR_SUSPECT the confidence is set by the kind of evidence:
  - 1.0 for a reported fault, down or stale;
  - 0.9 for stuck or out of range;
  - 0.8 for drift or loss.
- The margin divisors (3, 7, 8, 10, 12, 20) and the factors 0.5 and 0.6 are
  **hand-chosen scaling constants** in `diagnose.c`, not decision
  thresholds and not calibrated probabilities (review m5). They only
  decide how "sure" a state reads; they never change a state.

## 7. What depends on the sampling speed

Most rules are in simulated **time** and do not depend on speed. Some must
count **readings**, because a median, a "stuck" run or a regression needs a
number of samples, not a number of seconds. Where a time window would hold
too few readings at high speed, it grows to a minimum number of readings.
Each floor only acts above the speed shown.

| Rule | Time | Readings | Floor acts above |
|---|---|---|---|
| Hampel median | – | 9 | (always counts; soil: 7.5 min at speed 10, 2.5 h at 200) |
| Level change confirmed | – | 2 agreeing outliers | – |
| Stuck | 10 min | 12 | climate: speed 50; soil: speed 10 |
| Recovery holdoff | 2 min | 10 | climate: speed 12; soil: speed 2.4 |
| Spike window | 30 min | 12 | soil: speed 30 |
| Soil event window | 10 min | 2.5 | soil: speed 48 |
| Diagnosis dwells | 10–30 min | 2 | soil: speed 60 |
| Soil drying-rate window | 2 h | 30 (and SE ≤ 0.35 %/h) | soil: speed 48 |
| Soil drift window / span | 3 h / 1 h | 30 / 10 (and ≥ 4 SE) | soil: speed 72 |
| Stale, loss, startup grace | wall clock | – | (speed-independent) |
| EWMA levels | τ 5–10 min | – | (time only: at speed 200, soil τ 600 s < spacing 1000 s, so the soil level is nearly the last reading) |

**Supported speeds:** tested from 1 (the planned 48 h soak) to 200 (B5).
Speeds up to 3600 are accepted, with a WARN above 200.

**What still differs at high speed (measured, `gh_analyze`, 48 h):**
- Detection is later when it needs readings. Climate stuck: 10 min at
  speed 10, 37 min at 200. Soil drift ALERT: 2.9 h after onset at speed
  10, 4.9–6.7 h at 200 (`drift` seed 3 at speed 60 reached only WATCH).
- Soil WATCH can come early at speeds 30–60. A young trend with few
  readings can still overstate the drying rate: 4 of 90 clean runs at
  speeds 30/60 got a WATCH at 13–18 h (speed 10: 31–35 h). In a synthetic
  test (soil ≥ 17 h from 30 %), 8–16 % of noise seeds at speeds ≥ 30 gave
  such a WATCH, against 0 % at speed 10.
- Soil near the 35 % ALERT line: one clean run (normal, speed 60, seed 11)
  raised a soil ALERT with the true soil at 35.0–35.2 %, 17 min before the
  owner watered. The soil EWMA averages fewer readings at high speed.

**Speed equivalence:** `test_speed_equivalence` (speed 1 vs 60, same
transitions within one sample) and `test_realtime_vs_accelerated` (speed 1
vs 10 on the real simulator) still pass unchanged.

## 8. Replay tool `gh_analyze` (input for B5)

```
build/bin/gh_analyze --dataset DIR [--out FILE] [--every-s N] [--verbose]
```

**What it reads:** only `measurements.csv` and these keys of `meta.txt`:
`format`, `backend`, `speed`, `period_ms_*`, `epoch_real_ns`, `complete`.
It never opens a truth file and never reads the scenario name.
`test_no_truth_leakage` deletes every truth file and edits `scenario=`; the
output must be byte-identical.

**How it runs:** it ticks once per wall-clock second of the records'
timestamps, before feeding them, the same call pattern as the hub. It
passes backend, speed and periods through `analysis_init`.

**What it writes:** a deterministic CSV with a `# SIMULATED` first line and
`AREPLAY_HEADER` (`include/areplay.h`). It writes a row every N simulated
seconds and at every state change.

**For B5 (review m8, m1):**
- Replay uses the ideal `t_sample_ns` of the dataset: no timing jitter and
  no transport loss. The stale and loss paths are therefore only exercised
  by the unit tests and by the live system, not by replay.
- B5 must define the truth label for a SOIL ALERT. Our ALERT line (35 % with
  high demand) equals the simulated owner's watering trigger, so a run
  where the soil sits at 35.0–35.2 % for a while may ALERT before the owner
  waters (normal speed 60 seed 11; `recovery` seed 7 at speed 10). Decide
  whether that counts as true or false before scoring.

## 9. Evidence (`gh_analyze`, 48 h, SIMULATED)

First WATCH (W) and ALERT (A) times, in simulated hours, seeds 1–3. Event
times come from `gh_simgen --list`.

| Scenario | What happens | Speed 10 | Speed 60 | Speed 200 |
|---|---|---|---|---|
| normal | owner waters at 35 % | SOIL W 30.7–34.7 h, never A; SUSPECT never | as 10 (one SOIL A, see §7) | SOIL W 28.9–36.4 h, never A |
| lowlight | light 15 % from day 2 | SOIL W 30.7–35.6 h, never A | as normal | as normal |
| overwater | extra waterings day 1 | nothing | nothing | nothing |
| drought | nobody waters | SOIL W 37–39 h (A 56.8–58.8 h in the 72 h test) | W 36.7–39.3 h | W 38.7–39.8 h |
| heat | +10 °C from 33 h | HEAT A 33.68–33.76 h | A 33.70–33.78 h | A 33.72–33.83 h |
| combined | heat, dry air, no water | HEAT A 33.6 h; SOIL A 35.4–36.2 h (truth < 30 %: 37.7–38.3 h) | SOIL A 35.7–36.2 h | SOIL A 36.4–37.0 h |
| dropout | soil unplugged 20 h | SUSPECT A 20.00 h | A 20.02 h | A 20.06 h |
| missing | 30 % climate loss 14–16 h | SUSPECT W 14.04–14.08 h, never A | W 14.3–14.5 h | W 14.5–15.7 h |
| stuck | climate frozen 26–32 h | SUSPECT A 26.17 h | A 26.20 h | A 26.67 h |
| spike | soil spikes 12–36 h | SUSPECT W 12.2–13.2 h (spikes), never A | W 13.9–18.8 h | W 13.9–31.7 h (one as "step") |
| drift | soil +1 %/h from 30 h | SUSPECT W 31.9–32.1 h, A 32.9–33.1 h | A 33.0–33.4 h (seed 3: W only) | A 35.9–36.7 h |
| recovery | light unplug 10 h, soil stuck 20 h, climate drift 40 h | SUSPECT A 10.00 h; all three recover | A 10.02 h | A 10.06 h |

**Clean runs, false alarms** (normal, lowlight, overwater × seeds 1–15 ×
speeds 10, 30, 60, 200, plus normal and overwater × seeds 1–3 at speed 1
for 24 h; 186 runs):
- SENSOR_SUSPECT: none in any run (before the fixes, every watering at
  speed ≥ 30 gave a SUSPECT ALERT; review C1).
- HEAT ALERT: none.
- SOIL ALERT: one (normal, speed 60, seed 11; §7).

The automated version of these checks, with tolerances taken from the
design, is `tests/test_analysis_scenarios.c`. B5 does the formal scoring
against the truth files.

## 10. Tests and mutation check

| File | What it covers |
|---|---|
| `tests/test_astats.c` | the statistics (including the slope's standard error) and the state machine (closed-form values, every transition, no flapping, `as_fsm_hold`) |
| `tests/test_vpd.c` | the dew point |
| `tests/test_analysis_inputs.c` | every stage-1 check through the public API: the config API, the startup grace (late start: no alarm; missing sensor: ALERT), watering at coarse spacing, trend vs spike, level change, drift noise at high speed, spikes at high speed |
| `tests/test_analysis_diag.c` | the combination proofs, hysteresis, dead reckoning, gaps, no soil ALERT across a watering at speed 200 (203 watering times), drying-rate noise, speed 1 vs 60 |
| `tests/test_analysis_scenarios.c` | the real simulator: false-positive scenarios at speed 10 **and** at 30, 60, 200 (normal and overwater, 48 h); a 24 h run at speed 1 (soak); real time vs accelerated; the leakage guard; bounded memory; the `gh_analyze` binary |
| `tests/test_analysis_stub.c` | the original contract checks (only the call changed to `analysis_init(NULL)`) |

`scripts/eval/mutate_analysis.sh` makes 29 single-line bugs, and all must
be KILLED by the tests. They include:
- no hysteresis, no dwell, an off-by-one stale boundary;
- light ignored, "hot OR dry";
- no spike floor, no stuck exemption, no recovery holdoff;
- a REAL label, ground-truth leakage, the speed ignored;
- every review fix removed one at a time: the pre-jump reference (C1), the
  came-back rule, the startup grace, the 2-reading level change, the
  2-reading dwell, the drift significance test, the drift and spike
  reading floors, the drying-rate SE gate, the hold across gaps, the hold
  while a jump is in doubt.

## 11. Known limitations

**Fitted to our simulator (review M3).** These rules hold *in our
simulator*. Real hardware would need them re-checked:
- **Air moisture.** The simulator keeps the vapor pressure constant apart
  from the dry-air event. A real greenhouse's dew point swings during the
  day (plants transpiring, vents opening), so the climate drift rule could
  fire on real air.
- **Where drift is added.** The simulator adds drift to the temperature
  only. A sensor drifting in RH, or in T and RH together, may not move the
  dew point.
- **Soil.** In the simulator soil gains water only through watering, and
  dries only through VPD and light. Real capacitive probes also drift with
  temperature during the day.
- **Fault sizes.** The simulated fault sizes (drift 1 %/h and 0.5 °C/h,
  spikes +40 %, exact repeats when stuck) are the ones the thresholds were
  designed around. B5 should also score held-out fault parameters (smaller
  drifts, downward soil drift, light stuck at night, 60 % loss) and
  held-out seeds.

**Other limitations:**
- **Drift direction.** Only **upward** soil drift and **rising** dew-point
  drift are detected. A downward soil drift looks like faster drying (and
  would raise SOIL_DRYING early).
- **Stuck on real hardware.** Stuck detection relies on sensor noise. A real
  ADC needs an "identical within one quantisation step" epsilon
  (`TH_STUCK_EPS`).
- **High speeds.** See §7.
- **The hub must pass the config.** If the hub calls `analysis_init(NULL)`
  for an accelerated run, the run is analysed as speed 1 and the trends
  are scaled wrongly. The hub should fill `struct gh_analysis_cfg` from
  `sim.conf` (Awwad's request; his hub change is pending). With a
  temporary local patch that does this, a supervised run at speed 60
  logged `analysis_init(cfg): backend=SIMULATED speed=60
  period_ms=5000/1000/1000` and moved SENSOR_SUSPECT through ALERT,
  RECOVERING and OK around an injected soil unplug.
- **A hub restart loses the analysis history** (review m10). There is no
  persisted analysis state: after a restart the 2–3 h trend windows refill,
  every sensor starts UNKNOWN (with the startup grace) and the counters
  restart from 0. A drift or drying trend under way is found again only
  after its window refills. This belongs in the failure-mode table of the
  design document once it exists.
- **Wall-clock steps.** A jump in `CLOCK_REALTIME` can distort freshness.
  A backward step in a sensor's time resets that sensor's history.
