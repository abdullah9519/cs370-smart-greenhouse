#!/usr/bin/env python3
"""inject.py RUN_DIR - the soak fault schedule. Owner: Awwad.

Started by run_soak.sh. Reads soak_meta.txt and sim.conf, then at fixed
points of the SIMULATED timeline (sim t = epoch; wall time = sim time /
speed, so SOAK_COMPRESS shrinks wall time but not the simulated timeline):

  sim +1 h   unplug SOIL for 10 min (events.txt line, start in the future)
  sim +3 h   kill -9 the CLIMATE worker
  sim +5 h   heat +15 C for 2 h (events.txt line, start in the future)
             (the hub kill is at +9 h, not +7 h: HEAT_STRESS needs ~1 h after the
             heat ends to reach OK, and a hub restart would reset the analysis)
  sim +9 h   kill -9 gh_hub (store recovery in the restarted hub)
  sim +HOURS SIGTERM the supervisor (orderly end of the run)

Steps that fall at or after the end are not planned (logged as omitted).
Every action and its result go to RUN_DIR/injections.log (tab-separated, one
fsynced line each): the ground truth for check_soak.py. Nothing is ever
retried: a failed step is logged FAIL and the schedule goes on.

The events.txt append follows docs/CONTRACT.md section 3 (evfile_append):
O_APPEND without O_CREAT, flock(LOCK_EX), the torn-line marker if the file
does not end in a newline, the whole line written, fsync. Python cannot run
sim_event_check, so every append is verified afterwards: all three workers
must log "events.txt line N applied" within 10 s.
"""
import fcntl
import math
import os
import re
import signal
import sys
import time

SIM_MAX_EVENTS = 16
FAULT_MIN_WALL_S = 30  # unplug spans >= 6 SOIL samples (5 s period) at any speed
HEAT_MAG_C = 15  # sim 05:00 is ~18.5 C; +15 reaches WATCH/ALERT (see CONTRACT)
SENSORS = ("SOIL", "CLIMATE", "LIGHT")
SENSOR_LOG = {s: "sensor-%s.log" % s.lower() for s in SENSORS}

# (sim offset s, step name, action, target, sim duration s)
SCHEDULE = [
    (1 * 3600, "unplug_soil", "unplug", "SOIL", 600),
    (3 * 3600, "kill_climate", "kill", "CLIMATE", 0),
    (5 * 3600, "heat", "heat", "none", 7200),
    (9 * 3600, "kill_hub", "kill", "hub", 0),
]


def now_ns():
    return time.time_ns()


def iso(ns):
    t = time.gmtime(ns // 1_000_000_000)
    return time.strftime("%Y-%m-%dT%H:%M:%S", t) + ".%03dZ" % ((ns // 1_000_000) % 1000)


def read_kv(path):
    out = {}
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.rstrip("\n")
            if not line or line.startswith("#") or "=" not in line:
                continue
            k, v = line.split("=", 1)
            out[k] = v
    return out


class Truth:
    """RUN_DIR/injections.log: append-only, one fsynced line per action."""

    def __init__(self, path):
        self.fd = os.open(path, os.O_WRONLY | os.O_APPEND | os.O_CREAT | os.O_CLOEXEC, 0o644)
        if os.fstat(self.fd).st_size == 0:
            self._write("# soak injections v1 (SIMULATED run): wall_iso\twall_ns\tsim_s\t"
                        "step\taction\ttarget\tresult\tdetails\n")

    def _write(self, text):
        data = text.encode()
        while data:
            n = os.write(self.fd, data)
            data = data[n:]
        os.fsync(self.fd)

    def log(self, sim_s, step, action, target, result, details=""):
        t = now_ns()
        line = "\t".join([iso(t), str(t), "%.3f" % sim_s, step, action, target, result,
                          details.replace("\t", " ").replace("\n", " ")])
        self._write(line + "\n")
        print(line, flush=True)


class Run:
    def __init__(self, run_dir):
        self.dir = run_dir
        self.meta = read_kv(os.path.join(run_dir, "soak_meta.txt"))
        self.conf = read_kv(os.path.join(run_dir, "sim.conf"))
        if self.conf.get("backend") != "SIMULATED":
            raise SystemExit("inject: sim.conf backend is not SIMULATED")
        self.speed = int(self.conf["speed"])
        self.epoch_real = int(self.conf["epoch_real_ns"])
        self.epoch_mono = int(self.conf["epoch_mono_ns"])
        self.hours = int(self.meta["hours"])
        self.sup_pid = int(self.meta["supervisor_pid"])
        self.bin_dir = self.meta["bin_dir"]
        self.periods = [int(self.conf.get("period_ms_%s" % s.lower(), d))
                        for s, d in zip(SENSORS, (5000, 1000, 1000))]
        self.events = os.path.join(run_dir, "events.txt")
        self.truth = Truth(os.path.join(run_dir, "injections.log"))

    def sim_now(self):
        return (time.monotonic_ns() - self.epoch_mono) / 1e9 * self.speed

    def sleep_until_sim(self, sim_s):
        """CLOCK_MONOTONIC (shared with every process of the run) to sim_s."""
        target = self.epoch_mono + int(sim_s / self.speed * 1e9)
        while True:
            left = target - time.monotonic_ns()
            if left <= 0:
                return
            time.sleep(min(left / 1e9, 30.0))

    def log(self, step, action, target, result, details=""):
        self.truth.log(self.sim_now(), step, action, target, result, details)

    # ---------------------------------------------------------- processes
    @staticmethod
    def proc_info(pid):
        """(argv list, ppid, state) or None if the process is gone."""
        try:
            with open("/proc/%d/cmdline" % pid, "rb") as f:
                argv = [a.decode(errors="replace") for a in f.read().split(b"\0") if a]
            with open("/proc/%d/stat" % pid, encoding="utf-8") as f:
                rest = f.read().rsplit(")", 1)[1].split()
            return argv, int(rest[1]), rest[0]
        except (OSError, IndexError, ValueError):
            return None

    def supervisor_alive(self):
        info = self.proc_info(self.sup_pid)
        return (info is not None and info[2] != "Z" and info[0]
                and os.path.basename(info[0][0]) == "gh_supervisor")

    def status(self):
        return read_kv(os.path.join(self.dir, "status"))

    # ------------------------------------------------------------- events
    def soil_startup_counts(self, timeout_s=60):
        """(events in effect, events.txt applied) from the first SOIL startup line."""
        path = os.path.join(self.dir, "logs", SENSOR_LOG["SOIL"])
        rx = re.compile(r"startup: sensor=SOIL .*events in effect: (\d+) "
                        r"\(events\.txt: (\d+) applied")
        end = time.monotonic() + timeout_s
        while time.monotonic() < end:
            try:
                with open(path, encoding="utf-8", errors="replace") as f:
                    for line in f:
                        m = rx.search(line)
                        if m:
                            return int(m.group(1)), int(m.group(2))
            except FileNotFoundError:
                pass
            time.sleep(1)
        return None

    def event_lines(self):
        with open(self.events, encoding="utf-8", errors="replace") as f:
            return [ln for ln in f.read().split("\n")
                    if ln.strip() and not ln.lstrip().startswith("#")]

    def append_event(self, line):
        """CONTRACT evfile_append rules. Returns the 1-based line number."""
        fd = os.open(self.events, os.O_WRONLY | os.O_APPEND | os.O_CLOEXEC)  # no O_CREAT
        try:
            fcntl.flock(fd, fcntl.LOCK_EX)
            size = os.fstat(fd).st_size
            data = b""
            with open(self.events, "rb") as r:
                content = r.read(size)
            if size > 0 and not content.endswith(b"\n"):
                data += b" !torn-append\n"
                content += b" !torn-append\n"
            data += line.encode() + b"\n"
            while data:
                n = os.write(fd, data)
                data = data[n:]
            os.fsync(fd)
            return content.count(b"\n") + 1
        finally:
            os.close(fd)  # releases the flock

    def log_sizes(self):
        out = {}
        for s in SENSORS:
            try:
                out[s] = os.path.getsize(os.path.join(self.dir, "logs", SENSOR_LOG[s]))
            except OSError:
                out[s] = 0
        return out

    def verify_applied(self, line_no, offsets, timeout_s=10):
        """{sensor: 'applied' | 'rejected: ...' | 'invalid: ...' | 'no answer'}."""
        rx = re.compile(r"events\.txt line %d (applied|rejected|invalid)(.*)" % line_no)
        res = {}
        end = time.monotonic() + timeout_s
        while time.monotonic() < end and len(res) < len(SENSORS):
            for s in SENSORS:
                if s in res:
                    continue
                try:
                    with open(os.path.join(self.dir, "logs", SENSOR_LOG[s]), "rb") as f:
                        f.seek(offsets[s])
                        text = f.read().decode(errors="replace")
                except OSError:
                    continue
                m = rx.search(text)
                if m:
                    res[s] = m.group(1) if m.group(1) == "applied" else (m.group(1) + m.group(2))
            time.sleep(0.5)
        for s in SENSORS:
            res.setdefault(s, "no answer")
        return res

    def inject_event(self, step, typ, target, sim_dur, mag):
        margin = self.speed * (2 + 3 * max(self.periods) / 1000.0)
        start = int(math.ceil(self.sim_now() + margin))
        dur = max(sim_dur, FAULT_MIN_WALL_S * self.speed)
        end = start + dur
        line = "%s %s %d %d %g 0" % (typ, target, start, end, mag)
        # greenhousectl (src/cli) does not exist yet and its `inject` syntax is
        # not in CONTRACT, so this script does not guess it: it writes by the
        # CONTRACT rules and says so. Wire the CLI in once its syntax is agreed.
        ctl = os.path.join(self.bin_dir, "greenhousectl")
        writer = "python-evfile-rules"
        if os.access(ctl, os.X_OK):
            writer += "(greenhousectl_present_but_syntax_unagreed)"
        offsets = self.log_sizes()
        try:
            line_no = self.append_event(line)
        except OSError as e:
            self.log(step, typ, target, "FAIL", "append failed: %s; line=%r" % (e, line))
            return
        ver = self.verify_applied(line_no, offsets)
        ok = all(v == "applied" for v in ver.values())
        details = ("line_no=%d start_s=%d end_s=%d mag=%g expect_wall_start_ns=%d "
                   "expect_wall_end_ns=%d writer=%s verify=%s"
                   % (line_no, start, end, mag,
                      self.epoch_real + int(start / self.speed * 1e9),
                      self.epoch_real + int(end / self.speed * 1e9), writer,
                      ",".join("%s:%s" % (s, ver[s].replace(" ", "_")) for s in SENSORS)))
        self.log(step, typ, target, "OK" if ok else "FAIL", details)

    # -------------------------------------------------------------- kills
    def kill_child(self, step, target):
        try:
            st = self.status()
        except OSError as e:
            self.log(step, "kill", target, "FAIL", "cannot read status: %s" % e)
            return
        key = "pid" if target == "hub" else "sensor.%s.peer_pid" % target
        try:
            pid = int(st.get(key, "0"))
        except ValueError:
            pid = 0
        age_ms = (now_ns() - int(st.get("timestamp_ns", "0"))) // 1_000_000
        info = self.proc_info(pid) if pid > 0 else None
        want = ["gh_hub"] if target == "hub" else ["gh_sensor", target]
        why = None
        if info is None:
            why = "status %s=%d: no such process (status age %d ms)" % (key, pid, age_ms)
        else:
            argv, ppid, _ = info
            got = [os.path.basename(argv[0])] + argv[1:] if argv else []
            if got != want:
                why = "pid %d cmdline %r is not %r" % (pid, got, want)
            elif ppid != self.sup_pid:
                why = "pid %d parent %d is not the supervisor %d" % (pid, ppid, self.sup_pid)
        if why:
            self.log(step, "kill", target, "FAIL", why + "; not killed, not retried")
            return
        kill_ns = now_ns()  # before kill(): the supervisor's reap line comes after it
        try:
            os.kill(pid, signal.SIGKILL)
        except OSError as e:
            self.log(step, "kill", target, "FAIL", "kill(%d, SIGKILL): %s" % (pid, e))
            return
        self.log(step, "kill", target, "OK", "pid=%d signal=9 kill_ns=%d status_key=%s "
                 "status_age_ms=%d" % (pid, kill_ns, key, age_ms))

    def stop_supervisor(self):
        if not self.supervisor_alive():
            self.log("stop", "stop", "supervisor", "FAIL",
                     "supervisor pid %d already gone before the end" % self.sup_pid)
            return False
        t0 = time.monotonic()
        os.kill(self.sup_pid, signal.SIGTERM)
        while time.monotonic() - t0 < 60:
            if not self.supervisor_alive():
                self.log("stop", "stop", "supervisor", "OK", "pid=%d signal=15 exited=yes "
                         "wait_ms=%d" % (self.sup_pid, (time.monotonic() - t0) * 1000))
                return True
            time.sleep(0.2)
        self.log("stop", "stop", "supervisor", "FAIL",
                 "pid=%d still alive 60 s after SIGTERM" % self.sup_pid)
        return False


def main():
    if len(sys.argv) != 2:
        print("usage: inject.py RUN_DIR", file=sys.stderr)
        return 2
    run = Run(os.path.abspath(sys.argv[1]))
    end_sim = run.hours * 3600
    plan = [s for s in SCHEDULE if s[0] < end_sim]
    run.log("start", "schedule", "-", "INFO",
            "speed=%d hours=%d end_sim_s=%d end_wall_s=%.0f supervisor_pid=%d heat_mag=%d "
            "fault_min_wall_s=%d" % (run.speed, run.hours, end_sim, end_sim / run.speed,
                                     run.sup_pid, HEAT_MAG_C, FAULT_MIN_WALL_S))
    for off, step, action, target, dur in SCHEDULE:
        if (off, step, action, target, dur) in plan:
            run.log(step, action, target, "PLANNED", "at_sim_s=%d at_wall_ns=%d sim_dur_s=%d"
                    % (off, run.epoch_real + int(off / run.speed * 1e9), dur))
        else:
            run.log(step, action, target, "INFO", "omitted: at sim %d s, at or after the end"
                    % off)
    run.log("stop", "stop", "supervisor", "PLANNED", "at_sim_s=%d at_wall_ns=%d"
            % (end_sim, run.epoch_real + int(end_sim / run.speed * 1e9)))

    counts = run.soil_startup_counts()
    if counts is None:
        run.log("budget", "check", "events", "FAIL", "no SOIL startup line within 60 s; "
                "event budget unknown, no event is injected")
        builtin = None
    else:
        builtin = counts[0] - counts[1]
        existing = len(run.event_lines())
        planned = sum(1 for p in plan if p[2] in ("unplug", "heat"))
        total = builtin + existing + planned
        ok = total <= SIM_MAX_EVENTS
        run.log("budget", "check", "events", "OK" if ok else "FAIL",
                "builtin=%d events_txt_lines=%d planned=%d total=%d limit=%d"
                % (builtin, existing, planned, total, SIM_MAX_EVENTS))
        if not ok:
            builtin = None

    failed = False
    for off, step, action, target, dur in plan:
        run.sleep_until_sim(off)
        if not run.supervisor_alive():
            run.log(step, action, target, "SKIPPED", "supervisor gone")
            failed = True
            continue
        # A bug in one step must not stop the schedule: the run would then
        # never end (the supervisor does not stop by itself). Log it, go on.
        try:
            if action in ("unplug", "heat"):
                if builtin is None:
                    run.log(step, action, target, "SKIPPED", "event budget check failed")
                    failed = True
                    continue
                run.inject_event(step, action, target, dur,
                                 HEAT_MAG_C if action == "heat" else 0)
            else:
                run.kill_child(step, target)
        except Exception as e:  # noqa: BLE001 - logged as FAIL, never swallowed
            run.log(step, action, target, "FAIL", "inject.py error: %s: %s"
                    % (type(e).__name__, e))
            failed = True
    run.sleep_until_sim(end_sim)
    try:
        if not run.stop_supervisor():
            failed = True
    except Exception as e:  # noqa: BLE001
        run.log("stop", "stop", "supervisor", "FAIL", "inject.py error: %s: %s"
                % (type(e).__name__, e))
        failed = True
    run.log("end", "done", "-", "INFO", "schedule finished%s" % (" with failures" if failed
                                                                 else ""))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
