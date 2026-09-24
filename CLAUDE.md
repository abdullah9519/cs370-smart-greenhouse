# cs370-smart-greenhouse: team rules

## Project Goal
Build a Raspberry Pi smart greenhouse monitoring system for CS370.

The device will use at least two cooperating sensors to monitor plant
conditions such as soil moisture, temperature, humidity, and light.

The system must work unattended and help the user understand when the
plant environment needs attention.

## Planned Hardware
- Raspberry Pi with 40-pin GPIO header
- Soil moisture sensor
- BME280 temperature/humidity sensor
- Light sensor
- Additional hardware may change as the design develops

## Hard Constraints
- Systems core must be written in C17 or C23.
- Compile cleanly with:
  -Wall -Wextra -Werror
- The product must not use Claude, LLM APIs, cloud inference, or
  unapproved pretrained models at runtime.
- The core product must still work without an Internet connection.
- At least two sensors must cooperate in one shared analysis pipeline.
- Initial OS mechanism choices:
  - Mechanism D: custom storage layer
  - Mechanism E: multi-process architecture with supervision
- Every allocation must be checked.
- Every important system call error must be handled and logged.
- Sensor/process failures must not silently crash the entire system.
- Do not weaken, skip, or delete tests just to make them pass.

## Intelligence
The decision-making logic must be written by us.

Do not solve the project using only one simple threshold.

Use combinations of sensor readings, trends, rolling statistics,
state machines, or other logic that we understand and can explain.

## Reliability
The final system must survive the required 48-hour unattended soak test.

The system must:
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
- Abdullah Alshahrani: TBD
- Andrew Roberts  : TBD
- Shared components: TBD

Ownership will be finalized in the M2 design document.

Both partners must understand the overall system even when one partner
is the primary owner of a subsystem.

## Claude Code Workflow
- Explore the existing code before editing.
- For multi-file or algorithmic changes, plan first.
- Keep changes small and focused.
- Ask for evidence instead of accepting claims that something works.
- For hardware problems, use real evidence such as logs, measurements,
  dmesg, or other tool output.
- Review generated diffs before accepting them.
- Do not accept code we cannot explain.
- Each partner works from their own clone and Claude Code sessions.
- Each partner saves their own raw .jsonl transcripts at every milestone.
- Each milestone includes both an AI-assisted review and a human review
  by the other partner.

## Git Discipline
- Make meaningful commits throughout the semester.
- Both partners must be represented in the Git history.
- Do not wait until the end of the project to commit everything.
- Commit messages should describe what actually changed.
- Do not commit known-broken code unless the commit is specifically
  documenting a debugging checkpoint.

## Commands
Build, test, sanitizer, deployment, and soak-check commands will be
added here as the project implementation is created.