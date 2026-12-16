# cs370-smart-greenhouse: team rules

## Project Goal
Build a smart greenhouse monitoring system for CS370 that watches plant
conditions (soil moisture, temperature, humidity, light) unattended and tells
the user when the plant environment needs attention.

The hardware (Raspberry Pi + sensors) left the team with Andrew Roberts. The
system therefore runs on plain Linux with a **SIMULATED** sensor backend
behind a hardware abstraction layer (HAL). Backends: `SIM` (synthesized),
`REPLAY` (recorded trace), `REAL` (hardware, if it ever returns). The rest of
the system must not care which backend produced a reading, except to label it.

## Commands
- `make`            build everything into `build/` (gcc -std=c17 -Wall -Wextra -Werror -O2 -g)
- `make test`       build, then run all unit tests
- `make asan`       rebuild tests with -fsanitize=address,undefined into `build/asan/` and run them
- `make memcheck`   run every test binary under valgrind --leak-check=full --error-exitcode=1
- `make soakcheck`  run an accelerated miniature SIMULATED soak (speed 120, about 5 min) and check it with `scripts/soak/check_soak.py`
- `make clean`      remove `build/`

Before every commit: `make clean && make && make test && make asan && make memcheck`
must all pass.

## Hard Constraints
- Systems core is C17 (`-std=c17`), compiled with `-Wall -Wextra -Werror`.
  No warnings, ever; do not silence a warning with a pragma or cast you
  cannot explain.
- No network access, Claude, LLM APIs, cloud inference, or unapproved
  pretrained models at runtime. The product must work fully offline.
- Every allocation is checked.
- Every important system call error is handled and logged (use `log_errno`).
- Sensor/process failures must not silently crash the whole system.
- At least two sensors cooperate in one shared analysis pipeline.
- Never weaken, skip, or delete tests to make them pass. Fix the code.
- **SIMULATED data is always labeled as such**, everywhere it appears: log
  lines, storage records, the status file, CLI output, and reports. Same for
  REPLAY. Never present synthesized data as a real measurement.

## OS Mechanisms
- Mechanism D: custom storage layer (`src/store`).
- Mechanism E: multi-process architecture with a supervisor (`src/hub`,
  `src/supervisor`). Sensor processes send fixed-size records to the hub over
  IPC; the supervisor detects dead/hung children and restarts them.

Interfaces between subsystems are defined in `docs/CONTRACT.md`. Changing a
contract (message format, analysis API, run directory layout) needs both
partners' agreement and an update to that file in the same commit.

## Intelligence
The decision-making logic is written by us. Do not solve the project with one
simple threshold. Use combinations of sensor readings, trends, rolling
statistics, state machines, or other logic we understand and can explain.

## Reliability
The final system must survive the required 48-hour unattended soak test and:
- log startup
- record regular heartbeats
- monitor process liveness
- record RSS/resource information
- record cumulative event counts
- detect an injected fault
- degrade gracefully
- recover when possible
- log the recovery

## Ownership
- **Awwad Alsubhi**: `src/common`, `src/store` (D), `src/hub`,
  `src/supervisor` (E), `scripts/soak`
- **Abdullah Alshahrani**: `src/sim`, `src/sensors`, `src/analysis`,
  `src/cli`, `scripts/eval`
- **Shared**: `DESIGN.md`, `EVALUATION.md`, `README.md`, `docs/CONTRACT.md`
- Headers in `include/` belong to the owner of the matching `src/` directory.
- Tests belong to the owner of the code under test.

Both partners must understand the overall system even when one partner is the
primary owner of a subsystem.

**Agent rule:** a Claude Code session edits files only inside the session
owner's area (plus shared files). It edits another partner's area only when
the session owner says so explicitly for that change.

## Claude Code Workflow
- Explore the existing code before editing.
- For multi-file or algorithmic changes, plan first.
- Keep changes small and focused.
- Ask for evidence instead of accepting claims that something works: paste
  real build/test output.
- Review generated diffs before accepting them.
- Do not accept code we cannot explain.
- Each partner works from their own clone and Claude Code sessions.
- Each partner saves their own raw .jsonl transcripts at every milestone
  (`transcripts/`).
- Each milestone includes both an AI-assisted review and a human review by
  the other partner.

## Git Discipline
- Commit message format: `M<n>: <what changed>` (e.g. `M2: add msg encode/decode`).
- Make meaningful commits throughout the semester; both partners must be
  represented in the history.
- Commit messages describe what actually changed.
- Do not commit known-broken code unless the commit is explicitly a
  debugging checkpoint.
- The agent does not push unless asked.
