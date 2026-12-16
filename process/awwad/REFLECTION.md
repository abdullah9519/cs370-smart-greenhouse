# REFLECTION — Awwad Alsubhi

## Context
Our third teammate left with all of the hardware, so our system runs on a SIMULATED
backend. For me, "against real hardware" became "against real tools": the compiler,
AddressSanitizer, valgrind, kill -9, and a real speed-1 soak that ran 6.7 hours on a
shared Linux host until the machine rebooted. Everything below is measured against
those, not against a breadboard.

## Where the agent was most reliable
It was strongest on systems plumbing with clear rules: the crash-consistent append log,
fd hygiene across fork/exec, signalfd, and restart policy. Its plans were thorough and
found facts I didn't know (glibc hiding accept4 behind _GNU_SOURCE), and its debugging
found others (valgrind refusing a hard rlimit change). It also caught some of its own
mistakes before I did: it reverted a valgrind flag that weakened memcheck (Episode 2),
and it noticed its own test gate reported green while memcheck had failed (Episode 9).
When I asked for evidence, it gave real output, and its mutation checks proved the
tests could fail (Episodes 5, 9, 10).

## Where it was least reliable
Its tests tended to match its own assumptions. My store passed every test, but a
fresh-context review found that one bad record in the last segment would make recovery
discard every committed record after it and reuse record numbers; the failing test
written for it showed 1848 bytes of committed records lost (Episode 6). It also
trusted summary output too much: a grep pipeline printed rc=0 over a real valgrind
failure (Episode 9). And it wrote a test that could not fail: the unplug test passed on
the old, broken hub (Episode 11). The lesson I took is that "all tests pass" means
nothing until a test has been seen failing on broken code, and that review has to come
from a session that did not write the code.

## A bug it introduced that I caught
When we integrated Abdullah's analysis, an unplugged sensor was reported as "process
down" even though its worker was alive. The agent's fix was right, but its new unplug
test passed on both the old and the new hub, so it proved nothing. I noticed because I
asked it to run the new tests against the old hub.c. I worked out why: with 200 ms
periods the wrong state lasted less than one poll before the next FAULT record cleared
it. I had it rerun with SOIL at a 3000 ms period. Then the test failed on the old hub
(`!said_down`) and passed on the new one. Only then did I accept the fix.

## What I would do differently
Start the soak much earlier, and on a machine that doesn't reboot overnight. Ours was
cut to 6.7 hours, and the hub kill and heat recovery only ran in the accelerated
miniature. I would also run a fresh-context review after every component, not just the
store, and I'd make "show it failing on the old code" a standard step for every test
that claims to prove a fix.