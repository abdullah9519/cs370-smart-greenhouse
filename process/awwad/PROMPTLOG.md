# PROMPTLOG — Awwad Alsubhi

Episodes are annotated by me; the agent drafted each one from the session, and I verified each claim.

---

## Episode 1 — Tool-output debugging loop: `make asan` failed on the lab machine

### Context
M2 shared-skeleton task (commits `1d7af6c`, `8d0a166`, `7c8d328`). `make`, `make test`
and `make memcheck` all passed, but the first `make asan` failed at link time. The machine
is a CS lab RHEL-family box. `hostname` printed `ant`; the full name
`ant.cs.colostate.edu` comes from me and does not appear in any tool output.
- Distribution: AlmaLinux (from clang's version string).
- System gcc: 11.5.0.
- valgrind: 3.26.0.

The spec asks for an episode built on real hardware evidence. We can't do that one:
Andrew Roberts left the team with all of the hardware, and the system now runs on a
SIMULATED backend. This compiler/linker episode takes its place, because compiler and
linker output is the real tool evidence we have.

### What I asked
The skeleton task prompt ended with step 8:
> Run make clean && make && make test && make asan && make memcheck. Paste REAL output.
> Fix until clean without weakening tests.

I gave no instruction specific to the asan failure. The agent diagnosed and fixed it
as part of that step.

### What the agent did
1. Ran `make asan` and got the linker error below.
2. Checked whether the sanitizer runtimes exist for system gcc, which gcc-toolsets are
   installed, and whether clang is present:
   ```
   ls -la /usr/lib64/libasan* /usr/lib64/libubsan* 2>&1; ls /opt/rh 2>&1; which clang 2>&1 && clang --version | head -1; find / -name 'libasan.so*' -o -name 'libclang_rt.asan*' 2>/dev/null | head
   ```
   The `find /` part ran past the 120 s tool timeout. The agent stopped it, so it gave
   no results.
3. Looked for an asan runtime in each gcc-toolset (12–15) and in clang's resource dir:
   ```
   ls /opt/rh/gcc-toolset-1*/root/usr/lib/gcc/x86_64-redhat-linux/*/ 2>/dev/null | grep -iE 'asan|ubsan|^/' ; ls /opt/rh/gcc-toolset-*/root/usr/lib64/ 2>/dev/null | grep -i asan; ls $(clang -print-resource-dir)/lib/*/ 2>/dev/null | grep -iE 'asan|ubsan' | head
   ```
4. Changed the Makefile:
   - `make asan` now picks its compiler by test-linking a tiny `-fsanitize=address,undefined`
     program. It tries `gcc` first, then `clang`.
   - You can override the choice with `make asan ASAN_CC=...`.
   - The probe runs only when `asan` is one of the make goals.
   - The asan rules use `$(ASAN_CC)`, and the target prints which compiler it chose.

   Correction to how I first described this: the probe tests the literal names `gcc`
   and `clang`. It does not test `$(CC)`.
5. Ran `rm -rf build/asan && make asan` again. All tests passed under ASan+UBSan.

### Evidence (verbatim tool output)
The failing `make asan` (last lines):
```
gcc -std=c17 -Wall -Wextra -Werror -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all -fsanitize=address,undefined build/asan/obj/tests/test_crc32.o build/asan/libgh.a -lm -o build/asan/tests/test_crc32
/bin/ld: cannot find /usr/lib64/libasan.so.6.0.0
collect2: error: ld returned 1 exit status
make: *** [Makefile:59: build/asan/tests/test_crc32] Error 1
```

Diagnosis command 1 (step 2 above):
```
ls: cannot access '/usr/lib64/libasan*': No such file or directory
ls: cannot access '/usr/lib64/libubsan*': No such file or directory
gcc-toolset-12
gcc-toolset-13
gcc-toolset-14
gcc-toolset-15
/bin/clang
clang version 21.1.8 (AlmaLinux OS Foundation 21.1.8-2.el9)
```
(This was followed by the tool timeout on `find /`, which the agent then stopped.)

Diagnosis command 2 (step 3 above). It shows no asan/ubsan files in any gcc-toolset,
and clang shipping the ASan runtime:
```
/opt/rh/gcc-toolset-12/root/usr/lib/gcc/x86_64-redhat-linux/12/:
/opt/rh/gcc-toolset-13/root/usr/lib/gcc/x86_64-redhat-linux/13/:
/opt/rh/gcc-toolset-14/root/usr/lib/gcc/x86_64-redhat-linux/14/:
/opt/rh/gcc-toolset-15/root/usr/lib/gcc/x86_64-redhat-linux/15/:
libclang_rt.asan.a
libclang_rt.asan.a.syms
libclang_rt.asan_cxx.a
libclang_rt.asan_cxx.a.syms
libclang_rt.asan-preinit.a
libclang_rt.asan.so
libclang_rt.asan_static.a
libclang_rt.gwp_asan.a
libclang_rt.hwasan.a
libclang_rt.hwasan_aliases.a
```
`| head` cut this listing off, so clang's UBSan runtime file never appears in it. We
know it works only because the rerun below built and ran with
`-fsanitize=address,undefined`.

Final Makefile lines (current `Makefile`, lines 10–20):
```make
# Sanitizer compiler: gcc if its libasan/libubsan runtime links on this machine,
# else clang (the CS lab RHEL image ships gcc without libasan). Override with
# `make asan ASAN_CC=...`. Probed only when the asan goal is requested.
ifneq ($(filter asan,$(MAKECMDGOALS)),)
ASAN_PROBE = printf 'int main(void){return 0;}\n' | $(1) -fsanitize=address,undefined \
             -x c - -o /dev/null >/dev/null 2>&1 && echo $(1)
ifndef ASAN_CC
ASAN_CC := $(firstword $(shell $(call ASAN_PROBE,gcc)) $(shell $(call ASAN_PROBE,clang)) \
                       NO_SANITIZER_CAPABLE_COMPILER)
endif
endif
```
The rules that use it (current `Makefile`, from `grep -n 'ASAN_CC)' Makefile`):
```
62:	$(ASAN_CC) $(CPPFLAGS) $(ASAN_CFLAGS) $(DEPFLAGS) -c $< -o $@
70:	$(ASAN_CC) $(ASAN_CFLAGS) $(ASAN_LDFLAGS) $< $(ASAN_LIB) $(LDLIBS) -o $@
82:	@echo "== sanitizer compiler: $(ASAN_CC)"
```

The rerun after the fix (excerpt):
```
clang -Iinclude -D_DEFAULT_SOURCE -std=c17 -Wall -Wextra -Werror -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all -MMD -MP -c tests/test_msg.c -o build/asan/obj/tests/test_msg.o
== sanitizer compiler: clang
...
== all 3 asan test binaries passed
```
(There were 3 test binaries at that point. `test_analysis_stub` came later. The final
full run printed `== all 4 asan test binaries passed`.)

### My judgment
I accepted the clang fallback. AddressSanitizer and UBSan instrument our source code,
not the compiler, so a memory bug in our C code shows up under clang just as it would
under gcc. The goal of `make asan` is to catch our bugs, not to test a specific
toolchain. Installing gcc's libasan wasn't an option on a shared lab machine. The
fallback also gives us a second compiler running -Wall -Wextra -Werror over the same
code, and that has caught nothing so far, which is good evidence the code is portable.

What I watch for: the fallback must never hide which compiler ran. The Makefile prints
"== sanitizer compiler: <name>" on every run, so every log shows it. We have no Pi
(our teammate left with the hardware), so I can't confirm gcc gets picked there. If
we get one, the check is to run `make asan` once and look at that line. Until then
this is untested, and it stays listed under limitations.

### What changed
- `Makefile`: the asan build uses a probed `ASAN_CC` (gcc first, then clang) and accepts
  an `ASAN_CC=` override. Committed in `8d0a166`.
- Side benefit: on this machine, `make asan` also builds the whole tree with a second
  compiler (clang 21, `-std=c17 -Wall -Wextra -Werror`). It produced zero warnings, so
  gcc's lack of warnings isn't a quirk of one compiler.
- Unchanged: the sanitizer flags (`-fsanitize=address,undefined -fno-sanitize-recover=all`)
  and every test.

---

## Episode 2 — Test-weakening caught: valgrind leak kinds narrowed in `memcheck`

### Context
Same M2 skeleton task. CLAUDE.md says: "Never weaken, skip, or delete tests to make them
pass." The task told the agent to set up memcheck as
`valgrind --leak-check=full --error-exitcode=1` on the test binaries.

### What I asked
Step 2 of the skeleton prompt:
> memcheck (valgrind --leak-check=full --error-exitcode=1 on the test binaries)

I did not ask for `--errors-for-leak-kinds`.

### What the agent did
- In its first draft of the Makefile, the agent added
  `--errors-for-leak-kinds=definite,indirect`. That changes which leak kinds make
  valgrind exit with an error.
- Valgrind's default is `definite,possible` (evidence below). The draft dropped
  "possible" leaks as errors and added "indirect" ones, so it did not match the spec'd
  command.
- With that flag in place, `make memcheck` passed once.
- Then, before any commit, the agent flagged the flag itself as loosening the check.
  It removed the flag and reran memcheck.
- The narrowed version was never committed.

I did not catch this myself. The agent flagged it in its own output, and I then checked
the before/after lines.

### Evidence (verbatim tool output)
Before (the agent's first Makefile draft, from this session):
```make
VALGRIND := valgrind --leak-check=full --errors-for-leak-kinds=definite,indirect \
            --error-exitcode=1 --quiet
```

After (current `Makefile`, from `grep -n 'VALGRIND :=' Makefile`):
```
26:VALGRIND := valgrind --leak-check=full --error-exitcode=1 --quiet
```

Valgrind's default for that option on this machine (`valgrind --help`, valgrind-3.26.0):
```
    --errors-for-leak-kinds=kind1,kind2,..  which leak kinds are errors?
                                            [definite,possible]
```

memcheck after the revert, before commit `8d0a166`:
```
== valgrind build/tests/test_crc32
  4/4 tests passed, 528/528 checks passed
== valgrind build/tests/test_log
  4/4 tests passed, 17/17 checks passed
== valgrind build/tests/test_msg
  14/14 tests passed, 895/895 checks passed
== all 3 test binaries clean under valgrind
exit=0
```
The `exit=0` there comes from `echo` after a `grep` pipeline. The full-chain run that
matters is the final `make clean && make && ... && make soakcheck`, which printed
`exit=0` and `== all 4 test binaries clean under valgrind`.

### My judgment
Narrowing which leak kinds valgrind treats as errors is still weakening a test, even
though it lives in a Makefile flag and not in a test file. CLAUDE.md forbids weakening
tests, so the revert was right. It matters most for this project: we have to survive
a 48-hour soak, and a slow leak can first show up as a "possible" leak (a pointer into
the middle of a block) before it turns into a "definite" one. Dropping "possible" would
have hidden exactly the kind of leak the soak exists to catch. Since valgrind's default
is [definite,possible], the plain `--leak-check=full --error-exitcode=1` is the
strictest setting we agreed to, and I want the default, not a tuned version.

The agent caught this itself before committing, so it isn't a diff I rejected. I count
it as a review: I checked the final Makefile and confirmed the flags myself. My takeaway
is to read Makefile and tool-flag changes in every diff, not only the C code.

Verified by Awwad: checked Makefile line 26 on 2026-12-12; memcheck uses
`--leak-check=full --error-exitcode=1 --quiet`. `--quiet` only hides valgrind's banner
and summary on clean runs; errors and leaks still print and still fail the build, so
the check isn't weakened.

### What changed
- `Makefile`: `VALGRIND` uses exactly the spec'd flags plus `--quiet`. `--quiet` only
  cuts valgrind's banner output and does not change which errors fail the run. Fixed
  before the first commit of the Makefile (`8d0a166`).
- No test was changed.

---

## Episode 3 — Revised plan: the store design before and after my four changes

### Context
M3, `src/store`, Mechanism D. I asked for a plan first: invariants and the
crash-consistency story, with no code until I approved. The agent wrote a plan, and I
rejected it with four required changes. Only the revised plan was implemented
(commits `63798af`, `21e4554`, `44a6442`, `6901562`).

### What I asked
The task prompt (excerpt):
> Plan first; list invariants and the crash-consistency story before writing code.
> ...
> Wait for my approval of the plan before coding.

My feedback on the first plan, verbatim (the reason given when I rejected it):
> Good plan. Revise these before coding:1. Live reader vs writer: in gh_store_scan, an incomplete/bad record at the tail of   the LAST segment is end-of-data (log at DEBUG, not WARN) because the writer may be   mid-write. Bad records in non-last segments stay WARN. If a listed segment returns   ENOENT on open (retention deleted it), skip it silently. Add a test: scan while a   forked writer is appending; no WARN lines, no corrupt records.2. COMMIT join across segments: the pending DATA buffer must persist across segment   boundaries, since a batch's COMMIT can land in the next segment after rotation.   State the bound (>= batch_records + 1) and on overflow yield records with   commit_flags = -1 and count it in stats. Extend the rotation test: every record   except possibly the final batch gets a NORMAL commit time.3. FAILED state must be tested. Add a test-only fault hook (compiled only into test   builds via -DGH_STORE_TEST_HOOKS, never into the product) that makes write or   fsync fail after N calls. Test: store enters FAILED, appends return -1, the error   is logged, and close + reopen recovers with all previously committed records   intact.4. State explicitly that a single record is never split across segments, and add   an assertion in the rotation test that every segment ends on a record boundary.Keep everything else. Wait for my approval of the revised plan.

### What the agent did
It edited the plan file to address each point, then asked for approval again, which I
gave. It wrote no code before that approval.

### Evidence (verbatim)
The first plan's scan API, as it stood before revision (`grep -n -A8 'Read-only, no
lock'` on the plan file during the revision):
```
59:/* Read-only, no lock, no truncation; safe while a writer runs. */
60-struct gh_store_rec { uint64_t rec_no, t_append_ns, t_commit_ns; int commit_flags; /* -1 unknown */
61-                      struct gh_msg msg; };
62-typedef int (*gh_store_cb)(const struct gh_store_rec *, void *ctx);   /* nonzero = stop */
63-int  gh_store_scan(const char *dir, uint64_t t_from_ns, uint64_t t_to_ns, gh_store_cb, void *ctx);
64-```
65-- `gh_store_scan` returns records with `t_from ≤ msg.t_sample_ns < t_to`, in rec_no order.
```

The first plan's rotation test, replaced during the revision (this is the exact
`old_string` of the agent's plan edit):
```
- **Rotation:** small `seg_max_bytes`.
  - Several segments are created, each `≤ seg_max_bytes`.
  - A scan across them is contiguous.
  - Reopening continues the rec_no sequence.
```

The first plan's invariant 1 and its files line for the scanner, as the agent wrote
them in the first plan:
```
1. **No corrupt record is ever returned.** A record is yielded only if its `len` is a
   known size, its CRC matches, its kind is valid, and the embedded `gh_msg_decode`
   returns 0. On a bad record, the reader stops reading that segment, logs the offset,
   and moves on to the next segment.
```
```
- `src/store/store_scan.c`: `gh_store_scan`, including the COMMIT join. A bounded pending
  buffer of DATA records waits for their COMMIT; whatever is left at end-of-log is
  yielded with `commit_flags = -1`.
```
In the first plan, the FAILED state appeared only as invariant 7 ("the store enters a
FAILED state, where later appends return -1"). No test exercised it; its "Errors" test
covered only flock, bad config and a missing directory.

There was also no statement that a record never splits across segments. The plan said
only: "Every segment is at most `seg_max_bytes`: the store rotates before any record
that would not fit."

**Summary of what the revised plan added** (all of it is in the approved plan text):
1. **Live reader.** A bad or incomplete tail in the *last* listed segment is
   end-of-data: DEBUG log, `tail_incomplete` counter. A bad record in a non-last
   segment is corruption: WARN log, `corrupt_records` counter. A segment that hits
   `ENOENT` is skipped silently and counted in `segments_vanished`. The segment list is
   a snapshot taken once. There is a new live-reader test with a forked writer: 30
   scans, in two variants (large and tight retention), checking for zero ` WARN ` and
   ` ERROR ` lines.
2. **COMMIT join.** The pending FIFO persists across segments. The bound is stated:
   `pending_cap ≥ batch_records + 1`. The default is 1024 and the writer rejects
   `batch_records > 1023`. On overflow a record is yielded with `-1` and
   `pending_overflow` is counted. New fields: `seg_no` and `commit_seg_no` in
   `gh_store_rec`, plus `struct gh_store_scan_opts` and `struct gh_store_scan_stats`.
   The rotation test gained a mid-run check (every record except the final batch is
   NORMAL), a `commit_seg_no > seg_no` check, and a `pending_cap = 2` overflow case.
3. **FAILED state.**
   - Test-only hook: `st_write`/`st_fsync` wrappers and
     `gh_store_test_fault(kind, after_ok_calls, err)`, compiled only with
     `-DGH_STORE_TEST_HOOKS`.
   - A WRITE fault writes half the bytes first, so the tail is really torn.
   - Separate Makefile test-object tree, with an `nm` check that the product library
     has no hook symbol.
   - Test plan: write and fsync fault cases, then reopen and check that every
     committed record is intact.
4. **No split records.** New invariant 4a: "A record is never split across
   segments", enforced by the `seg_bytes + buffered + new_record ≤ seg_max_bytes`
   check. The rotation test now checks that "every segment ends on a record
   boundary" by walking each file independently.

### My judgment
The first plan was solid on crash consistency but it was designed as if nothing reads
the store while the hub writes. In our system the CLI and the evaluation both read
while it writes, so a partial record at the end of the last segment is normal there.
Treating it as corruption would have filled the soak logs with false warnings that
nobody could tell apart from real corruption. I also wanted the FAILED state tested,
because the soak and the failure-mode table depend on that path and "it's logged"
means nothing until a test makes it happen. The fault hook is compiled only into test
builds, and the `nm` check proves that, which keeps test code out of the product.

### What changed
- The plan file was revised before any code existed. All four changes were then
  implemented:
  - live-reader handling: `src/store/store_scan.c`, plus `tests/test_store_crash.c`;
  - cross-segment join with the stated bound: `store_scan.c`, plus
    `test_rotation_and_commit_join`;
  - fault hook and FAILED tests: `src/store/store.c`, `Makefile`, plus
    `test_failed_state_*`;
  - record-boundary check: `segments_tile()` in `tests/test_store.c`.
- Beyond the plan: point 1's live test turned out to rarely hit the race paths it was
  meant to cover. The agent added deterministic tests for them, which are covered in
  Episode 5's mutation table (M6, M7).

---

## Episode 4 — The agent's own test expectation was wrong; the log corrected it

### Context
This happened while implementing the FAILED-state test (commit `21e4554`). The test
works like this:
1. Commit 12 records with `batch_records = 4`.
2. Arm a one-shot fault.
3. Append until a flush fails. The append of rec 15 completes the batch 12..15 and
   triggers that flush.
4. Reopen, then scan.

The first version of the test expected between 12 and 15 records to survive.

### What I asked
Nothing specific to this. The standing instruction was: "Run make test, make asan,
make memcheck; paste real output." CLAUDE.md also says "Never weaken, skip, or delete
tests to make them pass."

### What the agent did
1. Ran the test. The fsync-fault case failed.
2. Before changing anything, it read the test log and the kept temp directory to see
   what really happened.
3. From the log line `rec_no 12..15 had no COMMIT`, it concluded that the whole batch
   12..15 had reached the file before the injected fsync failure. So 16 records
   (0..15) legitimately survive, and its own bound `<= 15` was off by one: it left out
   rec 15, the append that triggered the failing flush.
4. It did not widen the bound. It replaced the range with exact expected counts per
   fault kind, and exact discarded-byte counts as well.
5. It also fixed a misleading log message the same log revealed.

The value `a.n == 16` was not printed when the test first failed. The agent inferred
it from the log line above. It was confirmed when the exact check
`CHECK_EQ_INT(a.n, ... 16)` passed.

### Evidence (verbatim)
The failing run:
```
  FAIL tests/test_store.c:678: a.n >= 12 && a.n <= 15
...
  ok   test_failed_state_write_fault
  FAIL test_failed_state_fsync_fault
  ok   test_errors
  11/12 tests passed, 497/498 checks passed
  kept /tmp/gh_store_RKO7de for inspection (log: /tmp/gh_store_RKO7de/test.log)
```
The test log, from `grep -E 'recovery|FAILED|Input/output' test.log | tail -6`:
```
2026-12-13T03:53:51.890Z WARN  test_store[3522116] store recovery: seg-0000000000.log: discarded 76 bytes of torn tail; last good rec_no=12 seq=12 sensor=SOIL
2026-12-13T03:53:51.891Z INFO  test_store[3522116] store recovery: rec_no 12..12 had no COMMIT; wrote RECOVERY COMMIT
2026-12-13T03:53:51.895Z ERROR test_store[3522116] fsync(segment): Input/output error (errno=5)
2026-12-13T03:53:51.895Z ERROR test_store[3522116] store /tmp/gh_store_RKO7de/case12/data: entering FAILED state; close and reopen to recover
2026-12-13T03:53:51.895Z WARN  test_store[3522116] store /tmp/gh_store_RKO7de/case12/data: closing in FAILED state; 4 buffered records dropped
2026-12-13T03:53:51.896Z INFO  test_store[3522116] store recovery: rec_no 12..15 had no COMMIT; wrote RECOVERY COMMIT
```
- The first two lines are the write-fault case. Half of the 424-byte buffer
  `[COMMIT 40][4 × DATA 96]` was written, which is 212 bytes. That covers the COMMIT,
  rec 12, and 76 torn bytes. So 13 records survive and 76 bytes are discarded.
- The last four lines are the fsync-fault case. All four DATA records were on disk.
  The WARN line claims they were "dropped", but recovery then found and covered
  12..15, so the message was wrong.

The test change (the agent's edit, old → new):
```
    CHECK(a.n >= 12 && a.n <= 15);
```
```
    /* WRITE fault wrote half of [COMMIT(8..11)][DATA 12..15] = 212 bytes:
     * the COMMIT, rec 12, and 76 torn bytes -> 13 records survive.
     * FSYNC fault: the whole batch was written, only fsync failed -> 16. */
    CHECK_EQ_INT(a.n, kind == GH_STORE_FAULT_WRITE ? 13 : 16);
```
and
```
    if (kind == GH_STORE_FAULT_WRITE)
        CHECK(s.recovered_bytes_discarded > 0); /* half-written batch was torn */
```
```
    CHECK_EQ_INT(s.recovered_bytes_discarded, kind == GH_STORE_FAULT_WRITE ? 76 : 0);
```
The log-message change in `src/store/store.c` (old → new):
```
        LOG_WARN("store %s: closing in FAILED state; %u buffered records dropped", st->dir,
                 st->buf_records);
```
```
        LOG_WARN("store %s: closing in FAILED state; %u records of the failed batch are not "
                 "confirmed durable (reopen recovers whatever reached the file)",
                 st->dir, st->buf_records);
```
The rerun:
```
  ok   test_failed_state_write_fault
  ok   test_failed_state_fsync_fault
  ok   test_errors
  12/12 tests passed, 499/499 checks passed
```

**Why exact counts are stricter, not weaker.**
- **Fewer outcomes pass.** The old check accepted any of 4 outcomes (12, 13, 14 or 15
  records) and rejected the correct one (16). The new check accepts exactly one outcome
  per fault kind: 13 for a write fault, 16 for an fsync fault. A store that lost rec 15
  after an fsync failure, or kept a half-written record after a write failure, fails
  now. Under the old check, the first case would have passed.
- **The byte count is exact.** The discarded-bytes check went from "> 0, write fault
  only" to exactly 76 (write) and exactly 0 (fsync). So the fsync case now also proves
  recovery threw nothing away.
- **The rest is unchanged.** Records 0..11 must be NORMAL, later ones RECOVERY,
  `records_ok` must hold (contiguous, exact content), and there must be zero corrupt or
  incomplete records.

### My judgment
The fsync failed, but the write had already put records 12–15 into the file. They
are "not confirmed durable": the store couldn't promise they'd survive a power cut.
After a process crash they're still on disk, they pass every CRC check, so recovery
keeps them, but they never get a NORMAL commit time. The agent's first expectation
was a guess. The log was the evidence. Changing "at most 15" to "exactly 16" made the
test stricter, because the old check would have accepted wrong outcomes and rejected
the right one.

### What changed
- `tests/test_store.c`: exact survivor and discarded-byte counts in `failed_case()`.
- `src/store/store.c`: accurate wording when a FAILED store closes.
- Both are in commit `21e4554`.
- No product behavior changed. The test now pins down the behavior the log showed.

---

## Episode 5 — Proving the tests can fail: mutation checks

### Context
During M3, several new store tests passed on their first run. The agent treated that
as a reason for suspicion, not success. It deliberately broke the code to check that
the tests can actually fail.

### What I asked
Nothing specific. Standing instructions: "Ask for evidence instead of accepting claims
that something works" (CLAUDE.md), and "Tests (must exist and pass)" (the M3 prompt).

### What the agent did
- It copied `store.c` / `store_scan.c` into the session scratchpad and broke one thing
  per copy with `sed`/`python`, each edit guarded by an `assert` that the target text
  existed. It built each copy with the real tests and ran them.
- The repo was never modified. Each mutation is a separate build.
- The mutation builds used `gcc -std=c17 -Wall -Wextra -O1`, without `-Werror`. M3's
  build printed an "unused function" warning for that reason.
- M1–M3 were built without `-DGH_STORE_TEST_HOOKS`, because the hook did not exist yet.
  M4–M7 were built with it.

| # | Deliberate break | Result |
|---|---|---|
| M1 | Flush the pending FIFO at every segment start (no cross-segment COMMIT join) | caught by `test_rotation_and_commit_join` |
| M2 | Remove the rotate in `flush_raw` when a queued COMMIT overflows the cap | **survived**: all tests passed |
| M3 | `ensure_room` never rotates, only flushes | caught by `test_rotation_and_commit_join` and `test_rotation_exact_fit` |
| M4 | No `ftruncate` of the torn tail during recovery | caught by `test_torn_every_offset_data`, `..._commit`, `test_garbage_appended`, `test_failed_state_write_fault` |
| M5 | No RECOVERY COMMIT during recovery | caught by both torn tests and both FAILED tests |
| M6 | Bad last-segment tail logged at WARN instead of DEBUG | caught by `test_garbage_appended` |
| M7 | `ENOENT` on a listed segment treated as a scan error | caught by `test_scan_segment_vanishes` |

**Why M2 survived.** The agent traced it to the guard being redundant. Every path that
writes the buffer goes through `ensure_room()`, and `ensure_room()` already rotates when
a queued COMMIT would not fit, so the guard in `flush_raw` could never change the
outcome. The agent chose not to keep code it couldn't defend. It:
- removed the guard;
- documented that `ensure_room()` is the one place the segment cap is enforced;
- added `test_rotation_exact_fit`. With `batch_records = 1` and
  `seg_max_bytes = 96 + 30 × 136 = 4176`, segment 0 fills to exactly its cap, so every
  queued COMMIT, including the final one written at close, has to move to segment 1.

M3, run after that change, broke `ensure_room` itself. The new test caught it, with the
file 40 bytes over the cap (one COMMIT).

M6 and M7 target tests added because the live-reader runs never hit those paths
(`in-progress tails seen 0, vanished segments 0` in every normal run; see Episode 3).

### Evidence (verbatim)
M1 and M2 (on the commit-1 code, before the guard was removed):
```
### M1: reset pending FIFO at each segment (no cross-segment join)
1
  FAIL tests/test_store.c:219: unknown <= 7
  FAIL tests/test_store.c:220: unknown == 0 || first_unknown + unknown == a.n
  FAIL tests/test_store.c:221: cross > 0
  FAIL tests/test_store.c:232: ss.commit_unknown == 35, want 0
  FAIL tests/test_store.c:236: all_normal
  FAIL tests/test_store.c:252: ss.commit_unknown == 35, want 0
### M2: no rotate when queued COMMIT overflows the segment cap
1
  5/5 tests passed, 380/380 checks passed
```
(The lone `1` is `grep -c` confirming that the mutation was applied.)

After removing the guard and adding `test_rotation_exact_fit`:
```
  ok   test_rotation_exact_fit
...
  6/6 tests passed, 391/391 checks passed
### M3: ensure_room never rotates (only flushes)
/tmp/claude-5993/s/681893791670/scratchpad/mut/store.c:173:12: warning: ‘rotate’ defined but not used [-Wunused-function]
  173 | static int rotate(struct gh_store *st)
      |            ^~~~~~
  FAIL tests/test_store.c:205: a.n > 0 && a.n <= 300 && a.n % 7 == 0
  FAIL tests/test_store.c:221: cross > 0
  FAIL tests/test_store.c:227: segments_tile(dir, c.seg_max_bytes, &nseg)
  FAIL tests/test_store.c:228: nseg >= 3
  FAIL tests/test_store.c:254: segments_tile(dir, c.seg_max_bytes, &nseg)
  FAIL tests/test_store.c:287: file_size(p0) == 4216, want 4176
  FAIL tests/test_store.c:290: segments_tile(dir, c.seg_max_bytes, &nseg)
  FAIL tests/test_store.c:291: nseg == 0, want 2
```
The output was cut to its first 8 lines (`| head -8`), so which test names failed is not
shown for M3. The line numbers 287–291 fall in `test_rotation_exact_fit`; 205–254 fall
in `test_rotation_and_commit_join`.

M4 and M5 (recovery):
```
### M4: no ftruncate of torn tail
  FAIL test_torn_every_offset_data
  FAIL test_torn_every_offset_commit
  FAIL test_garbage_appended
  FAIL test_failed_state_write_fault
  8/12 tests passed, 492/499 checks passed
### M5: no RECOVERY COMMIT
  FAIL test_torn_every_offset_data
  FAIL test_torn_every_offset_commit
  FAIL test_failed_state_write_fault
  FAIL test_failed_state_fsync_fault
  8/12 tests passed, 495/499 checks passed
```
M6 and M7 (reader race paths):
```
### M6: last-segment tail logged at WARN
  FAIL tests/test_store.c:568: log_count(" WARN ") == 135, want 134
  FAIL tests/test_store.c:570: log_count("DEBUG test_store[") > 0
  FAIL tests/test_store.c:568: log_count(" WARN ") == 137, want 136
  FAIL tests/test_store.c:570: log_count("DEBUG test_store[") > 0
  FAIL tests/test_store.c:568: log_count(" WARN ") == 139, want 138
  FAIL tests/test_store.c:570: log_count("DEBUG test_store[") > 0
  FAIL test_garbage_appended
  12/13 tests passed, 515/521 checks passed
### M7: ENOENT treated as a scan error
  FAIL tests/test_store.c:687: gh_store_scan(dir, NULL, vanish_cb, &vc, &ss) == -1, want 0
  FAIL tests/test_store.c:689: ss.segments_vanished == 0, want 1
  FAIL tests/test_store.c:702: gaps == 0, want 1
  FAIL tests/test_store.c:703: vc.v.n > 0 && vc.v.v[vc.v.n - 1].rec_no == 199
  FAIL test_scan_segment_vanishes
  12/13 tests passed, 517/521 checks passed
```
The fault hook is absent from the product library. Output from the commit-2 gate:
```
--- hook symbol count, product lib:
0
--- test lib:
00000000000006f0 T gh_store_test_fault
```
Re-checked while writing this episode, against the current `build/`:
```
$ nm build/libgh.a | grep -c gh_store_test_fault
0
$ nm -A build/test/libgh.a | grep gh_store_test_fault
build/test/libgh.a:store.o:00000000000006f0 T gh_store_test_fault
```

### My judgment
Passing tests only mean something if they can fail. Breaking the code on purpose
showed six of seven breaks were caught. The one survivor showed that a guard was dead
code, not that a test was missing. Removing it and adding the exact-fit test is the
better result. I count this as evidence for the defense: I can point to which test
protects each invariant in CONTRACT.md §5.

### What changed
- `src/store/store.c`: removed the redundant post-flush rotate in `flush_raw`, and
  documented `ensure_room()` as the single place the segment cap is enforced (commit
  `63798af`).
- `tests/test_store.c`: added `test_rotation_exact_fit` (commit `63798af`), and the
  deterministic race-path tests `test_scan_segment_vanishes` plus the DEBUG/WARN
  assertions in `test_garbage_appended` (commit `44a6442`).
- The mutation copies lived only in the scratchpad. Nothing from them is in the repo.
  The mutation commands are recorded only in this session's transcript.

---

## Episode 6 — Adversarial review of my store, and my triage (includes rejected findings)

### Context
M3. The store (`src/store/`, commits `63798af..6901562`) was complete and passing its
tests. I asked for an adversarial review in a fresh context (`/clear` first, so the
reviewer had not written the code). The session started in plan mode, so the review
was read-only and the findings went into the plan file. I triaged the findings myself,
and the same session then carried out the fixes.
- Baseline before any change: `make test` passed, `3/3 tests passed, 254/254 checks
  passed` for `test_store_crash`, and `== all 6 test binaries passed`.
- Session date: 2026-12-12.
- The review ran from code reading only. It built and ran nothing.

### What I asked
The review prompt:
> Adversarially review src/store/ and its tests (commits 63798af..6901562). You did
> not write this code. Find: bugs, unchecked errors, fd/memory leaks, integer
> overflow, races between writer and live readers, crash-consistency gaps vs
> docs/CONTRACT.md §5, and invariants the tests don't actually exercise. Rank by
> severity with file:line. Do not edit anything.

My triage, given when I rejected the agent's first ExitPlanMode (verbatim):
> Triage decisions (mine). Write failing tests first, then fix.FIX:- H1: rotate() must fsync the current segment before closing it whenever it has  unsynced bytes (covers the recovery path). Test: fill last segment, reopen with an  uncovered batch so recovery rotates; verify the old segment was fsynced (fsync  counter / fault hook) and both segments parse clean.- M3: gh_store_append returns 0 = buffered, -1 = refused (not buffered),  -2 = accepted but the store then FAILED. Update store.h docs and the FAILED tests.- M5: fsync the parent directory after mkdir of the store dir.- M1 + M6: shared helper: after a BAD record, search forward for any valid record.  If one exists it is corruption, not a tear: recovery does NOT truncate, logs ERROR  "mid-segment corruption at offset X", seals that segment and rotates to a new one;  the reader logs WARN, counts corrupt_records. Only a bad record with nothing valid  after it is a torn tail. Test: flip a byte early in the last segment, reopen, all  records after the flip are still readable, no rec_no reuse.- M2 (partial): readers verify rec_no strictly increases; a violation is WARN +  counted, record skipped. Do NOT redesign walk-back; add a test with a last segment  holding only a COMMIT that reopens and continues rec_no correctly.- L1: poll flushes a COMMIT-only buffer after batch_ms.- L2, L6: save errno first; use log_errno on every recovery error path.- L5: log clock_gettime failure.- L3: a vanished segment that is not at the head of the listing is WARN.- L4: apply retention at open.- Nit: t_to_ns == 0 means no upper bound.- Test gaps 4 (torn tail on seg > 0), 5 (fix the comment/check contradiction), and  8 (live reader checks t_commit_ns >= t_append_ns for NORMAL records).DOCUMENT ONLY (in CONTRACT.md §5 crash table + a "Known limitations" list):- H2: after an fsync failure, close+reopen can certify page-cache data that never  reached disk (Linux errseq behavior). Not fixed: needs a persistent marker; only  reachable via test hook in our sim build.- M2 walk-back after mid-file corruption in an older segment.- Gap 9: power loss cannot be modeled by kill -9; covered only by truncation tests.REJECT:- M4: not reachable. Only gh_hub opens the store and gh_hub never forks; the  supervisor fork+execs and never opens the store. Add that as a rule in CONTRACT.md.- Other nits (11-digit segment names, pending_cap wrap, seg_max x max_segments): no  action.Run make clean && make && make test && make asan && make memcheck, paste real output.Separate small commits per fix ("M3: store: ..."). No push.

(The run-together line breaks are as the tool recorded them.)

After the auto-mode block described below:
> Don't use Python/sed scripts to rewrite source files. Make every code change with
> the Edit tool, one focused edit at a time, so each diff is reviewable. Continue with
> commit 1 (L2, L5, L6) and then the rest of the approved plan in order.

### What the agent did
1. **Review (read-only).** Read every file in `src/store/`, `include/store.h`,
   `tests/test_store.c`, `tests/test_store_crash.c`, `tests/store_testutil.h`, and
   CONTRACT.md §5. Wrote ranked findings to the plan file. In brief (the reviewer's
   own words, shortened):
   - **H1** `store.c:408` → `rotate` (`store.c:214`): "A recovery-time rotation
     closes a segment that was never fsynced (breaks inv. 3)."
   - **H2** `store.c:398-412`: "Recovery after an fsync failure certifies data that
     may not be on disk." The reopen's fresh fd does not see the old errseq error.
   - **M1** `store.c:343-356`: "One bad record anywhere in the last segment truncates
     every valid, fsynced record after it," and those rec_nos get reused.
   - **M2** `store.c:359-372`: "Walk-back after corruption in an older segment
     produces duplicate rec_nos (breaks inv. 4)."
   - **M3** `store.c:561-568`: "`gh_store_append` returns -1 for a record it has
     already accepted."
   - **M4** `store.c:478-484`: "The writer lock leaks into forked children" (flock
     belongs to the open file description; O_CLOEXEC acts only on exec).
   - **M5** `store.c:467`: "The new store directory is never made durable in its
     parent."
   - **M6** `store_scan.c:150-154`: "The last-segment reader downgrades real
     corruption to DEBUG."
   - **L1** an idle writer's queued COMMIT waits indefinitely. **L2** recovery error
     paths skip `log_errno`, and a walk-back ENOENT is silent. **L3** a vanished
     segment in the middle is treated as retention. **L4** no retention at open.
     **L5** `clock_gettime` failure is silent. **L6** `snprintf` before
     `set_failed`→`log_errno` can clobber errno.
   - **Test gaps 1-9**, including: no test of recovery that rotates, of walk-back,
     of mid-last-segment corruption, or of a torn tail outside seg 0. Gap 5: kill -9
     "never reaches retention. `test_store_crash.c:163-164` says retention happens,
     but `max_segments=1000` … and `verify(&a,1,0)` … *requires* rec_no to be
     contiguous from 0." Gap 9: kill -9 cannot model power loss.
2. **Plan.** After my triage, rewrote the plan into 12 commits, with a failing test
   first for each fix. I approved it.
3. **Auto mode blocked the first edit.** For commit 1 the agent ran one Bash call. It
   used a `python3` heredoc doing `str.replace` rewrites of `src/store/store.c` and
   `src/store/store_format.c`, then `make clean` and the suite. The auto-mode
   classifier denied it as "[Destructive or Unwanted Actions]". No file changed. The
   agent did not route around the block and ended its turn. I then told it to make
   every change with the Edit tool, one focused edit at a time. It saved that as a
   memory (`edit-tool-only`) and continued.
4. **Implementation.** It made every source change with Edit. It wrote a scratchpad
   script that runs `make clean`, `all`, `test`, `asan`, `memcheck` in turn and stops
   at the first failure. For each fix it added the test, ran it and recorded the
   failure, fixed the code (plus `store.h` / CONTRACT.md §5 where needed), ran the
   full suite, and committed.

### Evidence (verbatim)
The auto-mode denial (first line of the tool result):
```
Permission for this action was denied by the Claude Code auto mode classifier. Reason: [Destructive or Unwanted Actions].
```

Baseline kill -9 output before the change, which confirmed gap 5 (about 4.9k records
of 8 KiB segments is about 57 segments, far below the cap of 1000):
```
    iter 19: killed after  25 ms,   4883 records, clean tail
    0/20 iterations needed tail truncation; RECOVERY commits present: yes
```

Failing test output before each fix, and the commit after it:

**L2, L5, L6** — not injectable, so no failing test. Full suite passed. Commit `98c08db`.

**H1** — fsync before rotating away (commit `4530b39`):
```
  FAIL tests/test_store.c:426: s.fsync_file == 1, want 2
test_store
  FAIL test_recovery_rotates
  13/14 tests passed, 540/541 checks passed
```

**M5** — parent-directory fsync (commit `48e88cc`):
```
  FAIL tests/test_store.c:225: s.fsync_dir == 1, want 2
  FAIL tests/test_store.c:878: log_contains("fsync(parent of")
test_store
  FAIL test_batching_counts
  FAIL test_parent_dir_fsync
  13/15 tests passed, 546/548 checks passed
```

**M3** — append returns -2 (commit `40eddc4`):
```
  FAIL tests/test_store.c:803: failed_rc == -1, want -2
  FAIL tests/test_store.c:803: failed_rc == -1, want -2
test_store
  FAIL test_failed_state_write_fault
  FAIL test_failed_state_fsync_fault
  13/15 tests passed, 548/550 checks passed
```

**M1 + M6** — resync past mid-segment corruption (commit `151de67`). One flipped
byte in rec 3 of the last segment. Recovery discarded 1848 bytes of committed records
(`file_size` 2136 → 328) and restarted at rec_no 3, which reuses rec_nos 3..20:
```
  FAIL tests/test_store.c:701: a.n == 165, want 199
  FAIL tests/test_store.c:731: log_count(" WARN ") == 138, want 139
  FAIL tests/test_store.c:732: ss.corrupt_records == 0, want 1
  FAIL tests/test_store.c:733: ss.tail_incomplete == 1, want 0
  FAIL tests/test_store.c:734: a.n == 3, want 20
  FAIL tests/test_store.c:748: s.recovered_bytes_discarded == 1848, want 0
  FAIL tests/test_store.c:749: s.recovery_corrupt_regions == 0, want 1
  FAIL tests/test_store.c:750: s.cur_seg_no == 0, want 1
  FAIL tests/test_store.c:751: s.next_rec_no == 3, want 21
  FAIL tests/test_store.c:752: log_contains("mid-segment corruption at offset 288")
  FAIL tests/test_store.c:753: file_size(p0) == 328, want 2136
  FAIL tests/test_store.c:758: a.n == 8, want 25
  FAIL tests/test_store.c:759: ss.corrupt_records == 0, want 1
  FAIL tests/test_store.c:767: ok
test_store
  FAIL test_corrupt_older_segment
  FAIL test_corrupt_mid_last_segment
  14/16 tests passed, 560/574 checks passed
```

**M2 (partial)** — readers reject a non-increasing rec_no (commit `81cc4f2`). The
commit-only walk-back test (`test_reopen_commit_only_last`) passed on its first run;
it adds coverage only.
```
  FAIL tests/test_store.c:794: records_ok(&a, 0, 21)
  FAIL tests/test_store.c:795: ss.rec_no_out_of_order == 0, want 1
  FAIL tests/test_store.c:796: ss.commit_unknown == 1, want 0
  FAIL tests/test_store.c:797: log_count(" WARN ") == 140, want 141
  FAIL tests/test_store.c:798: log_contains("out-of-order rec_no 5")
test_store
  FAIL test_rec_no_out_of_order
  17/18 tests passed, 593/598 checks passed
```

**L1** — poll flushes a COMMIT-only buffer (commit `61d8dfd`):
```
  FAIL tests/test_store.c:274: s.fsync_file == 1, want 2
  FAIL tests/test_store.c:275: file_size(seg0) == 288, want 328
  FAIL tests/test_store.c:280: ss.commit_unknown == 3, want 0
  FAIL tests/test_store.c:284: all_normal
  FAIL tests/test_store.c:288: s.fsync_file == 1, want 2
test_store
  FAIL test_batching_counts
  17/18 tests passed, 605/610 checks passed
```

**L3** — WARN for a vanished non-head segment (commit `1d13d82`). The in-order case
(`test_scan_retention_order_silent`) passed on its first run; it guards against
false WARNs.
```
  FAIL tests/test_store.c:958: log_count(" WARN ") == 141, want 142
  FAIL tests/test_store.c:959: log_contains("not retention")
test_store
  FAIL test_scan_segment_vanishes
  18/19 tests passed, 617/619 checks passed
```

**L4** — retention at open (commit `2dd0a75`):
```
  FAIL tests/test_store.c:538: tu_count_segments(dir) <= 2
  FAIL tests/test_store.c:539: s.segments_deleted > 0
  FAIL tests/test_store.c:549: first > 0
test_store
  FAIL test_retention_at_open
  19/20 tests passed, 629/632 checks passed
```

**Nit: `t_to_ns == 0` means no upper bound** (commit `9ab0a39`):
```
  FAIL tests/test_store.c:209: records_ok(&a, 10, 90)
test_store
  FAIL test_round_trip
  19/20 tests passed, 633/634 checks passed
```

**Test gaps 4, 5, 8** — tests only (commit `a23ca1e`). Gap 4
(`test_torn_every_offset_rotated`) passed on its first run. Gap 5: after the change,
retention moves the head on every kill -9 iteration:
```
    iter  0: killed after  14 ms, rec    342..   441, clean tail
    ...
    iter 19: killed after 107 ms, rec   4940..  5051, clean tail
    0/20 iterations needed tail truncation; RECOVERY commits present: yes
  ok   test_kill9_loop
```

**DOCUMENT ONLY, and the M4 rule** (commit `2ac095e`). Where they now live in
`docs/CONTRACT.md` (from `grep -n`):
```
158:- **Single-writer rule.** Only `gh_hub` opens the store for writing, and
259:| `fsync` failed (FAILED state), then close + reopen | the failed batch may be in the page cache but not on disk | **known limitation:** recovery reads it back through the page cache and covers it with a RECOVERY COMMIT, which may certify data that never reached disk (see Known limitations) |
271:### Known limitations
274:1. **Recovery after a failed fsync can over-certify.** On Linux, a failed
```
- The single-writer rule (M4) is in §5 "Files", under the `LOCK` bullet.
- H2 is in the §5 crash-consistency table, and is item 1 of "Known limitations".
- The M2 walk-back remainder is item 2, and gap 9 is item 3.

Final full-suite run after the last commit:
```
== make clean: rc=0
== make all: rc=0
== make test: rc=0
== build/tests/test_store
== build/tests/test_store_crash
== all 6 test binaries passed
== make asan: rc=0
== build/asan/tests/test_store (asan+ubsan)
== build/asan/tests/test_store_crash (asan+ubsan)
== all 6 asan test binaries passed
== make memcheck: rc=0
== valgrind build/tests/test_store
== valgrind build/tests/test_store_crash
== all 6 test binaries clean under valgrind
== SUITE OK
```
The test counts at that point were `test_store: 21/21 tests passed, 645/645 checks
passed` and `test_store_crash: 3/3 tests passed, 681/681 checks passed`.

### My judgment
The review found real holes that my own passing tests missed. The worst was M1: one
flipped byte made recovery throw away 1848 bytes of committed records and reuse
rec_nos. That's why a fresh-context review is worth it: the session that wrote the
code also wrote tests that matched its own assumptions.

I didn't accept every finding. I rejected M4 (the writer lock leaking into forked
children) because it can't happen in our design: only gh_hub opens the store, and
gh_hub never forks. The supervisor uses fork+exec and never opens the store. I put
that as a rule in CONTRACT.md so a later change can't quietly break it.

H2 is real: Linux can report an fsync failure once and then let a later reopen read
page-cache data that never reached disk (the PostgreSQL "fsyncgate" problem). A
proper fix needs a persistent "fsync failed" marker that survives reopen. In our
simulated build only the test hook can trigger it, so I documented it as a known
limitation and didn't spend finals-week time on it.

When auto mode blocked a Python regex rewrite of the store sources, I agreed with the
block. A bulk rewrite isn't reviewable, so I had the agent make each change with the
Edit tool instead.

### What changed
Twelve commits, `98c08db..2ac095e`, all on `main` and not pushed:

| Commit | Item |
|---|---|
| `98c08db` | L2, L5, L6: errno saved before logging; `log_errno` on recovery paths; clock failure logged once |
| `4530b39` | H1: `rotate()` fsyncs an unsynced segment first; recovery marks the inherited segment unsynced |
| `48e88cc` | M5: parent directory fsynced after `mkdir` |
| `40eddc4` | M3: `gh_store_append` returns -2 for accepted-then-FAILED |
| `151de67` | M1 + M6: resyncing `st_scan_buf`; recovery seals instead of truncating; reader WARN |
| `81cc4f2` | M2 (partial): `rec_no_out_of_order`; commit-only walk-back test |
| `61d8dfd` | L1: poll flushes the COMMIT-only buffer |
| `1d13d82` | L3: WARN on a non-head vanished segment |
| `2dd0a75` | L4: retention at open |
| `9ab0a39` | Nit: `t_to_ns == 0` is unbounded |
| `a23ca1e` | Test gaps 4, 5, 8 |
| `2ac095e` | CONTRACT: Known limitations (H2, M2 walk-back, gap 9), single-writer rule (M4) |

- **Rejected:** M4 (not reachable under the single-writer rule), and the nits about
  11-digit segment names, `pending_cap` wrap, and `seg_max × max_segments`. No code
  changed for any of them.
- **New public fields:** `gh_store_stats.recovery_corrupt_regions` and
  `gh_store_scan_stats.rec_no_out_of_order`.
- **Contract:** nine of these commits change CONTRACT.md §5. They need Abdullah's
  agreement under the CLAUDE.md contract rule. [NOT RECORDED: whether he has agreed.]
- The review findings and the plan are in the plan file under `~/.claude/plans/`,
  outside the repo. The raw session transcript is [NOT RECORDED] in `transcripts/`
  as of this entry.

---

## Episode 7 — Review of my partner's work (B2 sensor workers + B1.3 dataset generator)

### Context
M3. Abdullah's B2 work (simulated sensor workers, uplink/IPC, heartbeat, events file,
recovery; commit `f5b60d6`) and B1.3 work (simulated dataset generator with
independent ground truth; commit `0c29213`) were merged into `main` through PRs #2,
#3 and #4 (`1850c89`, `20d5d29`, `321fb22`). B2 also proposed contract text in
CONTRACT.md §1 (sender behavior), §2 (process health vs sensor health) and §3
(events.txt rules, sim.conf, sensor worker processes), all marked "pending Awwad".

### What I asked
Fresh-context, read-only review (plan mode) of Abdullah's B2 (f5b60d6) and B1.3
(0c29213), focused on what my hub and supervisor depend on: uplink.c, sensor.c
(heartbeat, exit codes, signals, getppid), simconf.c, evfile.c, CONTRACT §1-§3.
Source: the session before /clear (raw transcript in process/awwad/transcripts/).

### What the agent did
Ranked findings. HIGH: exit 0 means 'do not restart' even for a SIGTERM the
supervisor didn't send; speed=200 for 48 h ends exactly at the 400-day sim limit
(exit 3); event injection silently stops after SIM_MAX_EVENTS=16. MEDIUM: the hub
can't see heartbeats; transient sim.conf read errors give exit 2 (no restart);
SIGTERM blocked inside sensor_tick; the supervisor must close its write end to see
EOF; recreating events.txt by tmp+rename drops injected events on a restart; two
workers for one sensor can overlap, so seq must be per connection. LOW: an O_RDWR
heartbeat fd is accepted; a bad events.txt header only logs ERROR; a CONTRACT line
attributes the events format to me 'in a text message'.

**My triage.** Mine (hub/supervisor): restart any unrequested exit except 2/3, process
groups, close write ends after fork, create sim.conf + events.txt before forking and
never recreate them on --continue, speed x duration margin check, per-connection seq,
hub reports silence as staleness only. Asked Abdullah to fix: the 16-event cap
(free expired events or make rejection visible), unreadable sim.conf -> exit 1,
reject O_RDWR / fds 0-2 heartbeat fds, bad events header -> exit 2, CLI append
without O_CREAT, exit-code table cleanup, §2 heartbeat wording.

What the drafting session can show is what the hub took from B2, as stated in my hub
task prompt and in the committed code:
- **Per-connection seq.** My hub prompt said: "Key ALL seq state by connection
  (SO_PEERCRED pid), never by sensor_id: two connections for one sensor can briefly
  overlap during a worker restart (old worker draining, new one starting)." The hub
  keeps seq in `struct hub_conn` (`include/hub.h`). `test_overlapping_connections`
  (unit and process) checks it.
- **Heartbeat fd checks and exit codes.** My prompt said: "same rules and exit codes as
  the sensor workers in CONTRACT §3". `src/hub/hub.c` has its own copy of the checks
  (decimal, open, FIFO, opened for writing → else exit 2; EPIPE or parent change →
  exit 0), because `heartbeat_fd_from_env` is `static` in Abdullah's `sensor.c`.
- **Process health vs sensor health.** My prompt said: "A worker restart alone never
  sets OK." `test_restart_alone_never_sets_ok` checks it.
- **Events.** The process test `test_fault_via_events` uses Abdullah's
  `evfile_create` and `evfile_append` to inject an unplug, as the CLI will.
- **16-event cap.** `SIM_MAX_EVENTS` is 16 in `include/sim.h`. The hub does not depend
  on it. Asked Abdullah to free expired events or make rejections visible (see
  triage).

### Evidence (verbatim)
The contract markers as they stood before this session's commit `d19a8c1`:
```
-**Sender behavior (`src/sensors/uplink.c`).** *Proposed (B2), pending
-Awwad.*
+**Sender behavior (`src/sensors/uplink.c`).** *Accepted by Awwad
+(2026-12-14).*
```
```
-**Process health vs sensor health.** *Proposed (B2), pending Awwad. This
+**Process health vs sensor health.** *Accepted by Awwad (2026-12-14). This
```
The §3 markers were left as they were. `grep` after the edit:
```
201:and are *proposed, pending Awwad*.
218:Rules (*proposed by Abdullah, B2, pending Awwad*):
262:*Proposed (B2), pending Awwad*, including the optional `boot_id` key. Code:
319:*Proposed (B2), pending Awwad.* Code: `include/sensor.h`,
```
The review output is in transcript 4d093f1a...jsonl (grep confirms it).

### My judgment
Several of these findings would have hit my supervisor directly. If the supervisor
treated every exit 0 as "don't restart", one stray SIGTERM during the soak would
leave a sensor dead for the rest of the run. If events.txt were recreated on a
supervisor restart, injected faults would silently disappear, and the soak log would
claim faults that never happened. So I took the fixes that belong in my processes
(restart policy, closing write ends, creating sim.conf and events.txt once, the speed
margin) and sent the rest to Abdullah, because sensor.c and evfile.c are his. The
16-event cap matters most to me: the soak and the demo depend on fault injection, and
a rejection that only shows up as a worker WARN is invisible to whoever injected it.
I treated the "text message" line as mine to check, because the repo shouldn't state
something about me that I haven't confirmed.

### What changed
- §1 sender behavior and §2 process vs sensor health are marked "Accepted by Awwad
  (2026-12-14)" (commit `d19a8c1`). The §3 B2 sections are still "pending Awwad".
- The hub implements the per-connection seq, heartbeat and exit-code rules (Episode 8).
- Fix requests sent to Abdullah on 2026-12-14; not yet confirmed fixed.

---

## Episode 8 — Revised plan: the hub design before and after my changes

### Context
M3, `src/hub` (my area). The task asked for a plan first. The agent explored the code
and wrote a plan, and I rejected it with changes. Only the revised plan was
implemented (commits `3b384ba`, `98222d1`, `f67625c`, `41092d3`, `d19a8c1`).

While exploring, the agent found facts that shaped the plan:
- `simconf_read` (named in my prompt) does not exist; the function is `simconf_load`.
- The store fault hook exists only in the test library, so the hub became
  `hub_main()` in the library, which tests can fork.
- glibc 2.34 declares `accept4` and `struct ucred` only under `_GNU_SOURCE`, so that
  is defined in `src/hub/hub_net.c` alone.

### What I asked
The task prompt (excerpt):
> I own src/hub. Plan first; wait for my approval.
> ...
> No data for 3x period_ms (wall clock) -> DEGRADED with one WARN, RECOVERED line
> when data returns.
> ...
> Heartbeat: if GH_HEARTBEAT_FD is set, write one byte every loop (>= 1/s)

My feedback on the first plan, verbatim apart from line breaks and spacing (the reason given when I rejected it):
> Good plan. Change these before coding:
>
> 1. Staleness threshold = max(3 x period_ms, stale_min_ms), stale_min_ms default 10000, overridable by env GH_HUB_STALE_MIN_MS (tests set it low). Reason: the "missing" fault drops 30% of climate samples; with 3 x 1 s, three misses in a row (~2.7% per slot) would flap staleness and analysis health about every 40 s. Add a unit test: 30% random missing at 1 s period for 2 simulated hours -> 0 stale events with the default floor.
>
> 2. Heartbeat: write the byte once per 1 s tick, not every loop iteration (supervisor expects ~1 byte/s per the B2 review).
>
> 3. accept4 EMFILE/ENFILE: stop polling the listener for 1 s (re-enable on the next tick) so a full fd table cannot busy-loop; count it and rate-limit the WARN. Unit or process test that it does not spin (e.g. RLIMIT_NOFILE lowered in a forked hub_main, CPU time stays low).
>
> 4. Status file: no fsync (rename is atomic for readers; status is rewritten every second). Keep write-all + rename; document why in CONTRACT.
>
> Keep everything else. Wait for my approval of the revised plan.
>
> 5. In commit 5, change the "Proposed (B2), pending Awwad" markers in §1 and §2 to "Accepted by Awwad (2026-12-14)"; leave Abdullah's wording otherwise unchanged.

### What the agent did
It edited the plan file to address each point, then asked for approval again, which I
gave. It wrote no code before that approval.

### Evidence (verbatim)
The first plan's text for each point. These are the exact `old_string`s of the
agent's plan edits:

1. Staleness:
```
  `now - last_rx > 3 × period_ms` (wall clock, CLOCK_MONOTONIC). Before the first
  record, the reference is hub start, so a sensor that never sends also goes stale.
```
2. Heartbeat (one byte on every loop iteration):
```
to the next 1 s tick, at most 1000 ms. EINTR → continue. Each iteration:
- `loop_iterations++`
- heartbeat byte
- store poll / reopen check
- On each 1 s tick (CLOCK_MONOTONIC):
  - staleness check
```
3. EMFILE (logged, and the loop goes on, with the listener still polled):
```
EINTR, ECONNABORTED and EMFILE/ENFILE are logged and the loop goes on. The
connection table is capped at `HUB_MAX_CONNS` = 32; past that, accept + close +
count + rate-limited WARN.
```
4. Status file:
```
**Status file** (every second): `status.tmp` (O_CREAT|O_TRUNC|O_CLOEXEC), write-all,
fsync, rename.
```
5. Contract markers: the first plan said "I do **not** change Abdullah's 'pending Awwad'
   markers in §1/§2 ... unless you tell me to".

The flap test (`test_missing_fault_does_not_flap` in `tests/test_hub_unit.c`):
- Setup: a 1 s period, 30% of slots dropped by a fixed-seed xorshift, 7200 slots
  (2 h), and a hub check 500 ms after each slot.
- With the default 10 s floor it asserts 0 stale events.
- With floor 0 (pure 3 × period) it asserts more than 0.

First run:
```
  ok   test_health_staleness
  ok   test_restart_alone_never_sets_ok
    (control without floor: 124 stale events in 2 h)
  ok   test_missing_fault_does_not_flap
```
That is one stale event about every 58 s without the floor, and 0 with it.

**Summary of what the revised plan added** (all of it is in the approved plan text):
1. **Staleness.**
   - `stale_ms = max(3 × period_ms, stale_min_ms)`, with a default of 10000.
     `GH_HUB_STALE_MIN_MS` sets it (plain decimal, 0..3600000, else exit 2), and the
     startup line logs it.
   - The plan states the reason (the missing fault).
   - Unit tests: the 2 h flap test with its no-floor control, and `max()` checked
     on both sides of the floor.
   - The process tests set the floor to 500 ms, so the SIGSTOP staleness test runs
     in seconds.
2. **Heartbeat.** One byte per 1 s tick. The process test expects 4 to 7 bytes in 5 s.
3. **EMFILE.**
   - `accept_fd_exhausted` is counted, with a rate-limited WARN.
   - The listener is left out of `poll()` until the next tick.
   - New process test: a forked `hub_main` with `RLIMIT_NOFILE` lowered and 24
     clients; hub CPU must stay under 30% of wall time.
   - The plan named the valgrind risk in advance.
4. **Status file.** No fsync, and the reason is documented in CONTRACT §3.
5. **Contract.** The §1 and §2 markers change to "Accepted by Awwad (2026-12-14)",
   and nothing else in Abdullah's wording changes.

### My judgment
A staleness rule based only on the period assumes every sample arrives. Our own
"missing" fault breaks that assumption: with 30% loss, three misses in a row are
common, and the control run showed 124 false stale events in 2 hours. Each one would
also have flipped the sensor's health in the analysis. The 10 s floor fixes it, and
because the test has a control run without the floor, I know the test can actually
see flapping. I moved the heartbeat to the 1 s tick because the supervisor expects
about one byte a second, not one per loop. The EMFILE case was a real busy loop
waiting to happen. I removed the status-file fsync because rename() is already atomic
for readers, and a file rewritten every second doesn't need to survive a power cut.

### What changed
- Implemented as revised:
  - staleness: `hub_stale_ms()` and `hub_health_*` in `src/hub/hub_health.c`, and the
    env parsing in `src/hub/hub.c`;
  - heartbeat: in `tick()`;
  - EMFILE: in `accept_all()` and `tick()`;
  - status file: `hub_status_write()` in `src/hub/hub_status.c`;
  - contract: the "Hub process (gh_hub)" subsection in CONTRACT §3 (marked pending
    Abdullah) and the §1/§2 markers.
- Tests: `test_missing_fault_does_not_flap` and `test_stale_threshold`
  (`tests/test_hub_unit.c`); `test_staleness_sigstop`, `test_heartbeat` and
  `test_fd_exhaustion_no_spin` (`tests/test_hub.c`).

---

## Episode 9 — Tool-output debugging loop: a false-green gate

### Context
M3 hub, before commit 4 (`41092d3`, the process tests). Each commit has to pass
`make clean && make && make test && make asan && make memcheck`. The agent ran this
gate in the background. To keep the output short, it piped each make step through
`grep`.

### What I asked
Nothing specific to this episode. The task prompt required:
> make test / asan / memcheck, paste real output.

The approved plan said, about the fd-exhaustion test: "Risk: valgrind virtualizes the
fd limit. If the test misbehaves under memcheck, I'll stop and report rather than
weaken it."

### What the agent did
1. Ran the commit-4 gate as a single shell line:
   ```
   (make clean >/dev/null && make >/dev/null 2>&1 && echo "make: OK" && make test 2>&1 | grep -E "^== build/tests/test_hub|CPU|passed$|FAIL|^== all" && make asan 2>&1 | grep -E "test_hub|CPU|^== all|FAIL|compiler|passed$" && make memcheck 2>&1 | grep -E "test_hub|CPU|^== all|FAIL|ERROR SUMMARY|passed$") > .../gate4.txt 2>&1; echo "gate rc=$?" >> .../gate4.txt
   ```
   The status of `make memcheck | grep ...` is grep's status, not make's. grep matched
   lines, so the gate printed `gate rc=0` even though memcheck had failed.
2. Read the gate output instead of trusting the rc, found the `FAIL` lines, and told
   me the gate was a false green. It did not commit. It also checked the earlier
   gates: they had piped the same way, but each one showed make's own
   `== all N test binaries clean under valgrind` line. make prints that line only
   when every binary in its loop passed.
3. Diagnosed `stop(hub) == 99`. Exit 99 is the test's own `_exit(99)` when `setrlimit`
   fails in the forked hub child. Without valgrind it had passed. The agent concluded
   that valgrind refuses the call because it changed the hard limit (`{16, 16}`).
   This conclusion is inferred from the exit code and valgrind's documented behavior.
   No errno was printed. The fix passing under valgrind confirms it.
4. **Fix: lower only the soft limit.** The soft limit is what makes `accept4` fail
   with EMFILE, so the test checks the same thing as before. It was not weakened.
5. Under valgrind, a forked hub child repeated the parent's buffered stdout. The agent
   added `xfork()` (flush stdio before `fork()`) to `tests/test_hub.c`. It reported
   but did not touch the same effect in Abdullah's `tests/test_sensor.c`.
6. Re-ran the gate, first with `set -o pipefail`, then once more for the final commit
   with every make step run on its own and its rc printed.

Earlier in the same loop, before any gate, the first `test_hub` run had two failures.
Both were bugs in the tests:
- The test counted `"protocol error"` in hub.log and found 2 lines for one event:
  the WARN line, plus the close line's reason. The check now matches only the WARN
  line, `"protocol error: connection from pid"`.
- `cpu_s()` read `/proc/<pid>/stat` with `tmp_slurp`, which uses `fseek`/`ftell`.
  Those report size 0 for `/proc` files, so the read failed. `cpu_s()` now uses
  `read()` until EOF.

**Mutation check of the EMFILE fix.** The agent commented out
`h->listen_enabled = 0;` in `accept_all()`, ran `test_hub`, then restored the line.

### Evidence (verbatim)
The false-green gate (`gate4.txt`, memcheck part):
```
== valgrind build/tests/test_hub
  FAIL tests/test_hub.c:802: wait_hub_up()
  FAIL tests/test_hub.c:809: nf >= 10
  FAIL tests/test_hub.c:820: wait_log("not accepting connections until the next tick", 1000)
  FAIL tests/test_hub.c:824: wait_status_ge("accept_fd_exhausted", 1, 15000)
  FAIL tests/test_hub.c:825: wait_status_eq("conns_open", "0", 15000)
  FAIL tests/test_hub.c:826: stop(hub) == 99, want 0
    (hub CPU with a full fd table: 0.0% of wall time)
  FAIL test_fd_exhaustion_no_spin
  9/10 tests passed, 430/436 checks passed
gate rc=0
```
The soft-limit fix (`tests/test_hub.c`, `spawn_hub_inproc`). Before:
```
            struct rlimit rl = {16, 16};
            if (setrlimit(RLIMIT_NOFILE, &rl) != 0)
```
After:
```
            /* Lower only the soft limit (it is what makes accept4 fail
             * with EMFILE). Keeping the hard limit is also what valgrind
             * requires: it refuses any change to the hard limit. */
            struct rlimit rl;
            if (getrlimit(RLIMIT_NOFILE, &rl) != 0)
                _exit(99);
            rl.rlim_cur = 16;
            if (setrlimit(RLIMIT_NOFILE, &rl) != 0)
```
`test_hub` under valgrind after the fix:
```
    (hub CPU with a full fd table: 0.4% of wall time)
  ok   test_fd_exhaustion_no_spin
  10/10 tests passed, 433/433 checks passed
rc=0
```
The mutation check (listener disable removed):
```
  FAIL tests/test_hub.c:819: share < 0.30
    (hub CPU with a full fd table: 99.8% of wall time)
  FAIL test_fd_exhaustion_no_spin
  9/10 tests passed, 420/421 checks passed
```
With the fix, the same test reported `0.0%` (plain and asan), and `0.2%` and `0.4%`
under valgrind.

The final gate, with each make step run on its own and its rc printed (commit `d19a8c1`):
```
make clean rc=0
make rc=0
make test rc=0
make asan rc=0
make memcheck rc=0
```
```
== all 19 test binaries passed
== sanitizer compiler: clang
== all 19 asan test binaries passed
== valgrind build/tests/test_hub
  ...
    (hub CPU with a full fd table: 0.2% of wall time)
  ok   test_fd_exhaustion_no_spin
  10/10 tests passed, 424/424 checks passed
== all 19 test binaries clean under valgrind
```

### My judgment
"gate rc=0" came from grep, not from make, so the gate said green while valgrind had
actually failed. A summary line is not evidence; each step's own exit code is. The
gate now runs each make step separately and prints its rc, or uses pipefail. The
root cause was in the test, not the hub: valgrind refuses a change to the hard fd
limit, and lowering only the soft limit tests the same thing. The mutation check is
the same lesson from the other side: a passing test means nothing until you've seen
it fail on broken code. With the fix removed, the hub spun at 99.8% CPU and the test
caught it.

### What changed
- `tests/test_hub.c`, all in commit `41092d3`:
  - the soft-limit-only `setrlimit`;
  - `xfork()`;
  - the protocol-error log check;
  - `cpu_s()` reading with `read()`.
- No hub product code changed because of this loop. The mutation was reverted before
  the gate.
- How the agent gates from now on: run each make step separately and print its own
  rc, or use `set -o pipefail`. Never treat a grep pipeline's status as the result.
- Not changed: the repeated stdout lines from forked children in Abdullah's
  `tests/test_sensor.c` under valgrind (his area; harmless).
- The raw session transcript is copied to process/awwad/transcripts/ on 2026-12-14.

---

## Episode 10 — Revised plan + mutation check (supervisor)

### Context
M3, `src/supervisor` (my area, Mechanism E). The task asked for a plan first. The
agent read CLAUDE.md, CONTRACT.md, `src/hub/hub.c`, `src/hub/hub_net.c` and
`tests/test_hub.c`, and wrote a plan. I rejected it with two changes. Only the
revised plan was implemented (commits `7a8f610`, `9186a70`, `910ed83`, `cfbbbd6`).

### What I asked
The task prompt (excerpt):
> I own src/supervisor. Plan first: restart policy, backoff, restart-storm limit, fd
> hygiene, and what is logged at each decision. Wait for my approval.
> ...
> Include one mutation check (e.g. remove the parent-side
> write-end close and show the hung/EOF test fails), then revert.

My feedback on the first plan, verbatim apart from line breaks and spacing (the reason
given when I rejected it):
> Good plan. Two changes, then proceed:1. Add test 13, supervisor_crash: kill -9 the supervisor while all four children run. All children must exit on their own within ~3 s (heartbeat EPIPE or parent change; check kill(pid,0) -> ESRCH), leaving no orphans. Then start gh_supervisor --continue on the same dir: the lock is free, the hub removes the stale hub.sock, all four children come up, records keep flowing, sim.conf and events.txt inodes unchanged, store scan clean.2. Test 8: use 4 rounds of kill -9 (16 restarts, 4 deaths per child) instead of 5, so one extra timing death cannot hit the storm limit and fail the test for the wrong reason.Keep everything else. No need to show me the plan again; proceed in auto mode.

### What the agent did
1. Added test 13 and the 4-round change to the plan file, then implemented it in four
   commits. Each code commit ran the full gate first, every make step on its own with
   its rc printed. For commit 2, `tests/test_supervisor.c` was moved out of the tree
   during the gate, so the gate built exactly that commit.
2. Wrote the pure restart policy (`src/supervisor/sup_policy.c`) and its fake-clock
   unit tests first. The first run of the unit tests failed in `test_storm_edge`. A
   sixth death 1 ns past the 120 s window was still counted as a storm, because the
   check compared the window after rounding it down to milliseconds. The agent fixed
   the code (compare in nanoseconds). The test was not changed.
3. The first full run of `test_supervisor` had one failure, a bug in the test:
   `sup_count("hung") == 51, want 0`. The string `hung` also matches the heartbeat
   field `hung=0` and the policy line. The check now matches only
   `"hung: no heartbeat"`, plus a new check that every heartbeat line shows
   `deaths_total=0`.
4. **Mutation check.** It replaced the parent's `close(p[1])` in
   `src/supervisor/sup_spawn.c` with a comment, rebuilt and ran `test_supervisor`,
   then restored the line with Edit. It checked with `diff` that the file was
   byte-identical to the version before the mutation, and re-ran the tests (13/13).
5. Test 13 under the mutation: it still passed (see My judgment / Evidence). Also,
   the hub removes its own `hub.sock` when it stops on a broken heartbeat pipe, so the
   "stale hub.sock" path of test 13 is checked only if the socket is still there.

### Evidence (verbatim)
The first plan's text for the two points.

Test 8 (5 rounds):
```
8. `no_zombies_fd_stable`: count `/proc/<sup>/fd` after startup. Do 5 rounds of kill -9 on all 4 children (20 restarts, at most 5 deaths per child, so no storm; about 35 s). After each round, wait for the new pids and check that no child of the supervisor is in state `Z`. The fd count at the end equals the start.
```
Test 13 was not in the first plan: its list ended at
`12. second_supervisor_refused`.

The storm-window bug, first unit-test run:
```
  FAIL tests/test_supervisor_unit.c:140: d.state == SUP_ST_BACKOFF
  ...
  FAIL test_storm_edge
  ...
  8/9 tests passed, 139/140 checks passed
```
Before (`sup_policy.c`):
```
        record_death(p, now_ns, &d);
        int storm = d.window_deaths > SUP_STORM_DEATHS &&
                    d.window_ms * 1000000ull <= SUP_STORM_WINDOW_NS;
```
After:
```
        uint64_t span_ns = record_death(p, now_ns, &d);
        int storm = d.window_deaths > SUP_STORM_DEATHS && span_ns <= SUP_STORM_WINDOW_NS;
```
After the fix: `9/9 tests passed, 140/140 checks passed`.

The mutation (parent keeps the write end):
```
  ok   test_normal_start
  FAIL tests/test_supervisor.c:523: sup_count(pat) == 0, want 1
  FAIL tests/test_supervisor.c:523: sup_count(pat) == 0, want 1
  FAIL tests/test_supervisor.c:523: sup_count(pat) == 0, want 1
  FAIL tests/test_supervisor.c:523: sup_count(pat) == 0, want 1
  FAIL tests/test_supervisor.c:531: sup_count("shows no EOF") == 4, want 0
  FAIL test_kill9_each_child
  ...
  FAIL tests/test_supervisor.c:656: fd1 == 30, want 14
  FAIL tests/test_supervisor.c:658: sup_count("shows no EOF") == 16, want 0
    (supervisor fds: 14 before, 30 after 16 restarts)
  FAIL test_no_zombies_fd_stable
  ...
    (all four children gone 998 ms after the supervisor's SIGKILL)
    (hub.sock removed by the exiting hub)
  ok   test_supervisor_crash
  11/13 tests passed, 220/227 checks passed
```
Line 523 checks for `heartbeat EOF from <name> pid=<old>` after each kill -9.

Test 13 passes even with the leak. When the supervisor is killed, its own leaked copies
of the write ends die with it, so the pipes still break. The workers also exit when
their parent pid changes. So only the EOF and fd-count checks (tests 2 and 8) catch this
leak.

After the revert:
```
sup_spawn.c identical to pre-mutation draft
...
    (supervisor fds: 10 before, 10 after 16 restarts)
  ok   test_no_zombies_fd_stable
  ...
    (all four children gone 1000 ms after the supervisor's SIGKILL)
    (hub.sock removed by the exiting hub)
  ok   test_supervisor_crash
  13/13 tests passed, 227/227 checks passed
```
The final gate (tree of `910ed83`/`cfbbbd6`; `cfbbbd6` changes only CONTRACT.md):
```
clean rc=0
make rc=0
test rc=0
asan rc=0
memcheck rc=0
```
```
== all 21 test binaries passed
== sanitizer compiler: clang
== all 21 asan test binaries passed
== valgrind build/tests/test_supervisor
  ...
    (hung detected 5002 ms after SIGSTOP)
  ...
    (supervisor fds: 10 before, 10 after 16 restarts)
  ...
    (all four children gone 984 ms after the supervisor's SIGKILL)
  ok   test_supervisor_crash
== all 21 test binaries clean under valgrind
```

### My judgment
The first plan never answered "what happens if the supervisor itself dies?", and
that's the first thing an examiner will ask about a Mechanism E design. Test 13
shows the answer: all four children exit on their own within about a second, and
--continue brings the run back with the same sim.conf and events.txt. The mutation
check showed something I wouldn't have guessed: test 13 still passes with the fd
leak, because the workers have two independent ways to notice the supervisor is
gone (EPIPE and the parent-change check). That's good design, but it means only the
fd-count and EOF tests can catch the leak, which is why both exist. I cut test 8 to
4 rounds so a single timing death can't trip the storm limit and fail the test for
the wrong reason. A test should fail only when the code is wrong.

### What changed
- `7a8f610`: `include/supervisor.h`, `src/supervisor/sup_policy.c` (with the
  nanosecond storm-window fix), `tests/test_supervisor_unit.c`.
- `9186a70`: `src/supervisor/sup_spawn.c`, `sup_proc.c`, `supervisor.c`,
  `main_supervisor.c`, and the Makefile git hash (`-DGH_GIT_HASH`, supervisor.c only).
- `910ed83`: `tests/test_supervisor.c` with 13 tests. It includes test 13
  `test_supervisor_crash` and the 4-round `test_no_zombies_fd_stable`, both from my
  feedback. The mutation is not committed.
- `cfbbbd6`: CONTRACT §3 "Supervisor process (gh_supervisor)" and `supervisor.lock` in
  the run-dir layout, marked pending Abdullah.
- The raw session transcript is copied to process/awwad/transcripts/ on 2026-12-14.

## Episode 11 — Integrating B3 / a test that could not fail

### Context
M3, on Abdullah's branch `abdullah-b3` (PR #5). B3 changed `analysis_init` to take
`const struct gh_analysis_cfg *`, so the hub no longer compiled. B3 also changed what
`analysis_sensor_health(s, FAULT)` means: the sensor's *process* died, and the
analysis reports `<S> process down` (`src/analysis/inputs.c:148`) until the next
record. OK and DEGRADED calls are ignored. The hub was still forwarding its own
health state, so an unplug (FAULT records from a live worker) was also reported as
"process down". The work was done in my areas (`src/hub`, `src/supervisor`,
`src/common/log.c`) plus the Hub/Supervisor sections of CONTRACT. Session
transcript: `9d8d6540-…jsonl`. `e2574fb7-…jsonl` holds the same prompt and one
exploratory command from a start of the same task just before `/clear`; the
background-task output files of `9d8d6540` were written under its directory.

### What I asked
The task prompt (excerpt):
> First: git fetch && git switch abdullah-b3 (tracking origin/abdullah-b3), then
> make clean && make, and show me the compile error.
> ...
> 2. hub: health semantics. ... Call analysis_sensor_health(s, FAULT) only when the
>    last open connection for sensor s ends by peer EOF or a connection error. Not
>    when the hub itself closes a connection for a protocol error, not for FAULT
>    records (analysis sees those via analysis_feed), not for staleness (analysis has
>    its own). ...
>    Process test: an unplug through events.txt -> the SOIL analysis reason says
>    "reports FAULT", never "process down"; kill -9 the SOIL worker -> "process down"
>    until its new process sends a record. Update the Hub process section in CONTRACT.
> 3. supervisor: log_heartbeat per-child buffer 160 -> 320, and detect snprintf
>    truncation (count it, WARN once) instead of silently cutting the line. ...
> 4. Review only, no edits to Abdullah's sections ...

The plan was approved without changes. Mid-task, after the agent reported that the
new tests had been run against the old `hub.c`, I sent:
> The unplug test passes on the old hub, so it can't prove the bug. With 200 ms periods
> the wrong "process down" lasts at most one period before the next FAULT record clears
> it. In test_fault_via_events (or a new test), run SOIL with a long period (e.g.
> period_ms_soil=3000 in that test's sim.conf) and poll the reason every 50 ms through
> the unplug window. Show it FAILS against the old hub.c and passes against the new one,
> then restore. Do this before committing 2.

Last, a fourth commit marking the hub/supervisor sections "Accepted by Abdullah
(2026-12-14)" and B3 item 1 "Accepted by Awwad (2026-12-14)", then a rebase onto
Abdullah's `59ad255`.

### What the agent did
1. Reproduced the compile error (see Evidence), then commit 1: the hub fills
   `gh_analysis_cfg` from sim.conf (or the defaults). `struct hub_analysis_cfg` and the
   "kept for analysis_init(cfg)" startup wording are removed.
2. Commit 2: `health_changed` no longer calls the analysis. A new `peer_gone()` logs
   `<S>: last connection ended (<why>)` and calls `analysis_sensor_health(s, FAULT)`
   only if no other open connection is bound to that sensor. It added
   `test_kill9_sensor_process_down` and a "no report" check on the protocol-error close.
3. It ran the new tests once against the old `hub.c` and restored the new one. The new
   kill -9 test failed on the old hub, but `test_fault_via_events` (200 ms periods)
   passed on both. That is the test I said could not prove the bug.
4. After my message: a `write_conf_soil_ms()` helper; `test_fault_via_events` runs SOIL
   every 3000 ms, keeps the unplug open 10 wall s (~3 FAULT records), and polls the
   status file every 50 ms from the moment the event is appended until SOIL is OK
   again. It must see `SOIL reports FAULT` and never `process down`. Commit 3's
   unfinished files were put in a git stash (`commit3-wip`) so the gate covered only
   commit 2's files. It stopped a memcheck run that was testing the previous
   `test_hub.c`, and said that run's printed `exit code 0` did not count.
5. Commit 3: the per-child heartbeat field moved to a pure formatter
   (`src/supervisor/sup_hbline.c`, `SUP_HB_CHILD_MAX=320`, `SUP_HB_LINE_MAX=1536`) that
   returns how many pieces `snprintf` cut; `log_heartbeat` counts cuts
   (`hb_lines_cut`) and WARNs once. The plan also found that `src/common/log.c`'s
   1024-byte `LOG_LINE_MAX` would still cut a worst-case line silently, so it moved to
   `include/log.h` as 2048, with a `_Static_assert` that a full heartbeat line plus
   prefix fits. A unit test measured the worst case.
6. Commit 4, then the rebase. Item 1 had no marker of its own (the heading's "pending
   Awwad" covered items 1–5), so it marked item 1 accepted at its start and narrowed
   the heading to items 2–5, and said so as a change beyond my wording.
7. Wrote the 7-point review list for Abdullah (startup grace "Ask Awwad" line,
   grace start point, §2 `sensor_health` wording, the stale `analysis_init` note,
   additions 3–4, §3 events.txt points (a)–(c)).

### Evidence (verbatim)
The compile error on `abdullah-b3` before any change:
```
src/hub/hub.c:682:9: error: too few arguments to function ‘analysis_init’
include/analysis.h:70:5: note: declared here
make: *** [Makefile:80: build/obj/src/hub/hub.o] Error 1
make=2
```
First run of the new tests against the old `hub.c` (unplug test still at 200 ms):
```
  ok   test_raw_client_bad_packets
  ok   test_fault_via_events
  FAIL tests/test_hub.c:676: wait_log("SOIL: last connection ended (EOF)", 5000)
  no analysis reason contains "SOIL process down" (SENSOR_SUSPECT: SOIL no data for 10s)
  FAIL tests/test_hub.c:677: wait_reason("SOIL process down", 5000)
  FAIL tests/test_hub.c:679: reason_has("SOIL process down")
  FAIL tests/test_hub.c:680: log_count("last connection ended") == 0, want 1
  FAIL test_kill9_sensor_process_down
  ok   test_store_failure
  10/11 tests passed, 440/444 checks passed
```
After the 3000 ms SOIL change, new `hub.c`, then old `hub.c`, then restored:
```
make_new=0
--- NEW hub.c
  ok   test_fault_via_events
  11/11 tests passed, 454/454 checks passed
make_old=0
--- OLD hub.c (HEAD c1ab0f9)
  FAIL tests/test_hub.c:667: !said_down
  FAIL test_fault_via_events
  FAIL tests/test_hub.c:693: wait_log("SOIL: last connection ended (EOF)", 5000)
  no analysis reason contains "SOIL process down" (SENSOR_SUSPECT: SOIL no data for 10s)
  FAIL tests/test_hub.c:694: wait_reason("SOIL process down", 5000)
  FAIL tests/test_hub.c:696: reason_has("SOIL process down")
  FAIL tests/test_hub.c:697: log_count("last connection ended") == 0, want 1
  FAIL test_kill9_sensor_process_down
  9/11 tests passed, 436/441 checks passed
make_restored=0
```
(`c1ab0f9` was commit 1 before the rebase; it is `0fcab13` now.) Two more runs of
`test_hub` after the restore: `11/11 tests passed, 442/442 checks passed` and
`11/11 tests passed, 444/444 checks passed`. The agent said the counts vary because
some checks run in loops over a varying number of records.

The `log.c` limit, from the approved plan:
```
- **Also `src/common/log.c` `LOG_LINE_MAX` 1024 → 2048.** Worst case is
  ~220 B per child (u64 counters, FAILED-BACKOFF, code=-2147483648, long
  rss/cpu) × 4 + ~230 B totals + ~65 B log prefix ≈ 1180 B. That is more
  than 1024, so log.c would still cut the end silently.
```
Measured by the new unit test:
```
    (worst-case heartbeat message: 1152 bytes, limit 1536)
  ok   test_hb_line_worst_case_intact
  ok   test_hb_child_cut_detected
  ok   test_hb_line_exact
  12/12 tests passed, 157/157 checks passed
  ok   test_long_message_truncated_with_newline
  ok   test_1700_byte_message_intact
```
Each commit passed clean/make/test/asan/memcheck (each `=0`) before it was made. After
the rebase onto `59ad255`: `clean=0`, `make=0`, `test=0` (all 25 test binaries
passed); asan and memcheck were not rerun after the rebase (`59ad255` changes only
`docs/CONTRACT.md`).
```
2fefb57 M3: CONTRACT: record Abdullah's acceptance of hub/supervisor, accept B3 startup grace
46f986e M3: supervisor: 320-byte heartbeat fields, detect and count truncation
ed8f144 M3: hub: tell analysis only that a sensor's last connection ended
0fcab13 M3: hub: pass sim.conf backend/speed/periods to analysis_init(cfg)
59ad255 M3: CONTRACT: §2 epoch lead matches supervisor (3 s)
```

### My judgment
A passing test proves nothing until it fails on broken code. The unplug test passed on
the old hub because with 200 ms periods the wrong "process down" lasted less than one
poll before the next FAULT record cleared it. Rerunning it against the old code showed
that, and the 3000 ms period made it catch the bug (`!said_down` fails on the old hub).
It also made the meaning precise: "process down" really means "the sensor's last
connection ended", and the hub is the right place to decide that, because it is the
only process that sees the connections. The agent also found that raising the
heartbeat buffer to 320 alone would not be enough, since log.c cut every line at 1024
bytes, so the fix had to be in both places.

### What changed
- `0fcab13`: `include/hub.h`, `src/hub/hub.c` (`analysis_init(&cfg)` from sim.conf;
  `struct hub_analysis_cfg` removed).
- `ed8f144`: `src/hub/hub.c` (`peer_gone()`, no health forwarding),
  `tests/test_hub.c` (3000 ms SOIL unplug test with 50 ms polling,
  `test_kill9_sensor_process_down`), CONTRACT Hub process "Process down → analysis".
- `46f986e`: `src/supervisor/sup_hbline.c` (new), `supervisor.c`, `include/supervisor.h`,
  `include/log.h` / `src/common/log.c` (`LOG_LINE_MAX` 2048, public),
  `tests/test_supervisor_unit.c`, `tests/test_log.c`, CONTRACT Supervisor process.
- `2fefb57`: CONTRACT acceptance markers only.
- The review list for Abdullah was given in the session, not committed.
- The agent did not push; I said I would push after checking. I (Awwad) pushed the
  four commits to `abdullah-b3` on 2026-12-14 21:31, after rebasing on Abdullah's
  `59ad255` (`git push`). At 22:41 I fast-forwarded main to `929ba16`
  (`git switch main && git pull && git merge --ff-only a5-soak && git push`), which
  merged PR #5.
- Raw transcripts: `process/awwad/transcripts/9d8d6540-ddd4-48fd-8654-8b6d7bd1b283.jsonl`
  and `e2574fb7-0ad8-4a3c-9953-e4d77aa7d171.jsonl`.

## Episode 12 — Soak tooling and schedule decisions

### Context
M3, `scripts/soak` (mine) plus the `soakcheck` target in the Makefile. The goal was to
start a real speed-1 soak the same night. Python is allowed under `scripts/`. Session
transcript: `67e485cf-…jsonl`. The start of the real soak is not in any transcript;
the evidence for it is the run directory's `soak_meta.txt`, the supervisor's startup
line and the process list.

### What I asked
The task prompt (excerpt):
> 1. scripts/soak/run_soak.sh RUN_DIR HOURS: builds nothing (uses build/bin from a clean
>    committed tree; refuse if `git status --porcelain` is not empty, so the startup line
>    has a real hash). ...
> 2. scripts/soak/inject.py RUN_DIR: the fault schedule, written to
>    RUN_DIR/injections.log as ground truth ...
>    - +1 h: unplug SOIL 10 min ...
>    - +3 h: kill -9 the CLIMATE worker ...
>    - +5 h: heat event 2 h via events.txt (future start).
>    - +7 h: kill -9 gh_hub (store recovery in a real run).
>    ... Never retries an injection silently; every action and its result is logged.
> 3. scripts/soak/check_soak.py RUN_DIR: verifies startup line ... Exit 0 only if every
>    check passes. Never edits logs.
> 4. make soakcheck: a 5-minute miniature with compressed schedule in a temp run dir,
>    then check_soak.py, so we can prove the tooling works before the real run.

The agent asked two questions during planning. Its text and my answers (I chose the
recommended option both times):
> Your schedule puts the hub kill at +7 h, which is the moment the 5–7 h heat event
> ends. HEAT_STRESS only returns to OK about 1 h after the heat ends (a 30 min
> ramp-down, then 15+30 min of state-machine wait). A hub restart at +7 h resets the
> analysis to OK, which would look like a recovery that never happened. When should
> the hub kill happen?

Answer: `Move to +9 h (Recommended)`.
> The heat event starts at simulated 05:00, when the air is about 18.5 °C, because a
> speed-1 run starts at simulated midnight. With +10 °C the air reaches about 29 °C,
> which is below the 30 °C WATCH level, so the analysis would detect nothing. How
> strong should the injected heat be?

Answer: `+15 °C (Recommended)`.

My feedback when I approved the plan, verbatim apart from line breaks and spacing:
> Approved with two small additions:1. soak_meta.txt also records the filesystem type
> of RUN_DIR (stat -f -c %T) and the load average at start (/proc/loadavg); the report
> shows both.2. In the final "real run" instructions, use a local-disk run dir, e.g.
> /tmp/$USER-gh-soak-$(date +%F)/run, not ~ (home is likely NFS; flock/fsync behave
> differently). run_soak.sh prints a WARN if the RUN_DIR filesystem is nfs.Do not
> start the real soak; I'll start it after PR #5 and this branch are merged.Proceed in
> auto mode.

### What the agent did
1. Wrote `run_soak.sh`, `inject.py`, `check_soak.py` and `make soakcheck`
   (`SOAK_COMPRESS` divides the wall schedule; the simulated timeline is the same as
   the real run's). `greenhousectl` does not exist, so inject.py appends to events.txt
   by the CONTRACT rules and then requires all three workers to log `applied`. It
   installed matplotlib 3.9.4 with `pip --user` (dev time only).
2. **Dev miniature 1** (dirty tree, `SOAK_ALLOW_DIRTY=1`): inject.py crashed with a
   `TypeError` at the first event (format arguments in the wrong order). Because the
   supervisor never stops by itself, the schedule's final SIGTERM never came and the
   supervisor kept running; the agent stopped it by hand. Fix: every step runs in a
   try block that logs FAIL and goes on, so the final stop always runs; `make
   soakcheck` also SIGTERMs a supervisor still alive after its time limit.
3. **Dev miniature 2**: unplug and heat passed; both kills and the hub-down degradation
   did not match. (a) Log timestamps are truncated to milliseconds, so the
   supervisor's reap line could share, or appear to precede, the kill's millisecond.
   inject.py now records `kill_ns` just before `kill()`, and the checker searches
   from `kill_ns` minus 1 ms. (b) The new hub was back within about 1 s, so workers
   saw a failed send (`Broken pipe`, EPIPE) instead of `hub not reachable`; the
   checker accepts either, then requires `connected to hub (after …`.
4. **Negative tests** on copies of dev run 2: heartbeats removed, the `orderly
   shutdown` line removed, one store byte corrupted. Each failed the right check, and
   a checksum of logs, injections.log and store data was the same before and after
   checking. It fixed the bad-bytes location to report the start of the bad region.
5. Ran the full C gate (each step rc=0), committed `929ba16`, then ran `make
   soakcheck` on the clean committed tree: 8/8 PASS. It did not start the real soak.

### Evidence (verbatim)
Dev miniature 1, `inject.stdout`:
```
2026-12-15T04:50:24.013Z	1797310224013630196	17.523	budget	check	events	OK	builtin=0 events_txt_lines=0 planned=2 total=2 limit=16
Traceback (most recent call last):
  ...
  File "/s/bach/c/under/C836936906/Documents/cs370stuff/cs370-smart-greenhouse/scripts/soak/inject.py", line 247, in inject_event
    details = ("line_no=%d start_s=%d end_s=%d mag=%g expect_wall_start_ns=%d "
TypeError: %d format: a number is required, not str
```
and the Makefile loop at the end:
```
== soakcheck: 390 s: 2026-12-15T04:50:24.013Z	budget	OK
== soakcheck: supervisor 3965019 still running after 390 s
```
Dev miniature 2, the kill and the reap in the same millisecond (injections.log, then
supervisor.log):
```
2026-12-15T04:59:03.713Z	kill_climate	OK	pid=3966802 signal=9 status_key=sensor.CLIMATE.peer_pid status_age_ms=11
```
```
2026-12-15T04:59:03.713Z INFO  supervisor[3966794] [SIMULATED] heartbeat EOF from CLIMATE pid=3966802 (exited, or closed its pipe)
2026-12-15T04:59:03.713Z INFO  supervisor[3966794] [SIMULATED] CLIMATE pid=3966802 killed by signal 9 (SIGKILL) after 93020 ms (not requested)
```
The workers after the hub kill:
```
2026-12-15T05:02:04.685Z ERROR sensor-climate[3967181] [SIMULATED] send(/tmp/gh-soak.yDizYx/run/hub.sock) [connection up 180.0 s]: Broken pipe (errno=32)
2026-12-15T05:02:04.785Z INFO  sensor-climate[3967181] [SIMULATED] connected to hub (after 1 failed attempts, 0.1 s outage), 1 records queued
```
Negative tests (`startup` FAILs in all of them because the dev tree was dirty):
```
orig rc=1 logs unchanged: yes
== neg-hb
heartbeats    FAIL  27 heartbeats every 10 s; first after 10.0 s, max gap 40.0 s, last 3.0 s before shutdown (limit 25.0 s)
== neg-shut
event counts  FAIL  2 kills, 2 injected events, deaths=2 restarts=2
shutdown      FAIL  not orderly
== neg-store
store         FAIL  658 DATA in 1 segment(s), rec_no 0..658, 1 RECOVERY commit(s), 96 bad bytes
```
`make soakcheck` on the clean tree at `929ba16`:
```
startup       PASS  git=929ba16b3c7d backend=SIMULATED speed=120 heartbeat_sec=10
labeling      PASS  198 log lines, 0 without [SIMULATED], 0 not in the log format
heartbeats    PASS  30 heartbeats every 10 s; first after 10.0 s, max gap 10.0 s, last 3.0 s before shutdown (limit 25.0 s)
injections    PASS  unplug_soil PASS, kill_climate PASS, heat PASS, kill_hub PASS
rss           PASS  7 process segment(s), 0 flagged
event counts  PASS  2 kills, 2 injected events, deaths=2 restarts=2
store         PASS  662 DATA in 1 segment(s), rec_no 0..661, 1 RECOVERY commit(s), 0 bad bytes
shutdown      PASS  orderly
check_soak: PASS; report /tmp/gh-soak.pwqGY5/run/soak_report.md
== soakcheck: report /tmp/gh-soak.pwqGY5/run/soak_report.md (rc=0)
make soakcheck rc=0
```
The real soak, from `/tmp/C836936906-gh-soak-2026-12-14/run/soak_meta.txt` (excerpt;
`start_iso` 05:42:27Z is 2026-12-14 22:42 local):
```
git_hash=929ba16b3c7d
dirty=no
start_iso=2026-12-15T05:42:27Z
hours=15
compress=1
speed=1
hb_sec=60
fs_type=ext2/ext3
run_dir=/tmp/C836936906-gh-soak-2026-12-14/run
bin_dir=/tmp/C836936906-soak-src/build/bin
```
`/tmp/C836936906-soak-src` is a clone of this repo at
`929ba16 M3: soak: run_soak/inject/check_soak + make soakcheck miniature` with a clean
`git status`, on the local disk (`/dev/nvme0n1p3 ext4`). The supervisor's startup line:
```
2026-12-15T05:42:27.752Z INFO  supervisor[3975870] [SIMULATED] startup: gh_supervisor 0.3.0 (M3) git=929ba16b3c7d pid=3975870 run_dir=/tmp/C836936906-gh-soak-2026-12-14/run backend=SIMULATED scenario=normal seed=0 speed=1 hours=15 mode=new-run ...
```
I started it myself at 22:42 in my terminal:
```
git clone --branch main <repo> /tmp/$USER-soak-src
cd /tmp/$USER-soak-src
make -j8
git status --porcelain        # empty
scripts/soak/run_soak.sh /tmp/$USER-gh-soak-$(date +%F)/run 15
```
Then I checked `ps` and the supervisor log, and reconnected to confirm the run
survives logout (the same 6 pids).

### My judgment
Both schedule questions were about evidence, not code. A hub kill at +7 h would have
reset the analysis and logged a heat recovery that never happened, and +10 °C at
simulated 5 a.m. would have been a fault nobody detects. In both cases the soak log
would have shown something untrue. The dev runs found the worst bug before the real
soak: an inject.py crash would have left the supervisor running forever, with no
orderly end. Running the real soak from a separate clone means my own rebuilds during
the night can't break the supervisor's restarts. 15 hours is less than the spec's 48;
we report the real number with the raw logs instead of claiming more.

### What changed
- `929ba16`: `scripts/soak/run_soak.sh`, `inject.py`, `check_soak.py` (new),
  the Makefile `soakcheck` target, and a CONTRACT §3 entry for the soak files in the
  run directory (marked Proposed, pending Abdullah). Schedule: unplug +1 h,
  CLIMATE kill +3 h, heat +5 h at +15 °C, hub kill +9 h, stop at HOURS.
- Real soak running since 2026-12-14 22:42 local (supervisor pid 3975870, inject.py
  pid 3975883), 15 h, from the `929ba16` clone in `/tmp/C836936906-soak-src`. The
  clone is separate so the supervisor's restarts never use binaries I rebuild in my
  working tree. Its result is not in this episode.
- 15 h, not 48 h: the submission deadline had already passed; Abdullah and I agreed
  to run a real speed-1 soak for ~15 h and report the actual hours with the raw logs.
  The 48 h requirement is listed as a limitation in EVALUATION.md.
- Raw transcript: `process/awwad/transcripts/67e485cf-9386-463e-80eb-ae182f5b0629.jsonl`.
