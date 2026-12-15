#!/usr/bin/env python3
"""check_soak.py RUN_DIR - verify a soak run. Owner: Awwad.

Reads (never edits) soak_meta.txt, injections.log, logs/*.log and data/, and
writes RUN_DIR/soak_report.md, RUN_DIR/heartbeats.csv and, if matplotlib
imports, RUN_DIR/rss.png and RUN_DIR/records.png. Exit 0 only if every check
passes, 1 if any fails, 2 on usage errors.

Checks: startup, labeling, heartbeats, injections (detection -> degradation
-> recovery, with time to recover), RSS trend, event counts, store, orderly
shutdown. All data in the run is SIMULATED.
"""
import csv
import datetime as dt
import glob
import os
import re
import struct
import sys
import zlib

LINE_RX = re.compile(r"^(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d{3})Z (DEBUG|INFO|WARN|ERROR)\s+"
                     r"(\S+?)\[(\d+)\] (?:\[([A-Z]+)\] )?(.*)$")
CHILDREN = ("hub", "SOIL", "CLIMATE", "LIGHT")
SENSORS = ("SOIL", "CLIMATE", "LIGHT")
LOGS = {"supervisor": "supervisor.log", "hub": "hub.log", "SOIL": "sensor-soil.log",
        "CLIMATE": "sensor-climate.log", "LIGHT": "sensor-light.log"}
RSS_MIN_SAMPLES = 10
RSS_GROWTH_KB = 256
RSS_GROWTH_FRAC = 0.05
MSG_MAGIC = 0x47484D31


def ts_ns(s):
    d = dt.datetime.strptime(s, "%Y-%m-%dT%H:%M:%S.%f").replace(tzinfo=dt.timezone.utc)
    return int(d.timestamp()) * 1_000_000_000 + d.microsecond * 1000


def fmt_s(ns):
    return "%.1f s" % (ns / 1e9)


def read_kv(path):
    out = {}
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.rstrip("\n")
            if line and not line.startswith("#") and "=" in line:
                k, v = line.split("=", 1)
                out[k] = v
    return out


class Line:
    __slots__ = ("file", "no", "t", "level", "comp", "pid", "label", "msg", "raw")

    def __str__(self):
        return "%s:%d `%s`" % (self.file, self.no, self.raw if len(self.raw) < 400
                               else self.raw[:400] + "...")


class Logs:
    def __init__(self, run_dir):
        self.by = {}
        self.unlabeled = []
        self.unparsed = []
        self.total = 0
        for path in sorted(glob.glob(os.path.join(run_dir, "logs", "*.log"))):
            name = os.path.basename(path)
            lines = []
            with open(path, encoding="utf-8", errors="replace") as f:
                for no, raw in enumerate(f, 1):
                    raw = raw.rstrip("\n")
                    self.total += 1
                    m = LINE_RX.match(raw)
                    if not m:
                        self.unparsed.append("logs/%s:%d `%s`" % (name, no, raw[:200]))
                        continue
                    ln = Line()
                    ln.file, ln.no, ln.raw = "logs/" + name, no, raw
                    ln.t = ts_ns(m.group(1))
                    ln.level, ln.comp, ln.pid = m.group(2), m.group(3), int(m.group(4))
                    ln.label, ln.msg = m.group(5), m.group(6)
                    if ln.label != "SIMULATED":
                        self.unlabeled.append(ln)
                    lines.append(ln)
            self.by[name] = lines

    def of(self, who):
        return self.by.get(LOGS.get(who, who), [])

    def find(self, who, rx, after=0, before=None, pid=None):
        """First line of `who` matching rx with t >= after (and < before)."""
        r = re.compile(rx)
        for ln in self.of(who):
            if ln.t < after or (before is not None and ln.t >= before):
                continue
            if pid is not None and ln.pid != pid:
                continue
            m = r.search(ln.msg)
            if m:
                return ln, m
        return None, None

    def find_all(self, who, rx, after=0, before=None):
        r = re.compile(rx)
        return [ln for ln in self.of(who) if ln.t >= after
                and (before is None or ln.t < before) and r.search(ln.msg)]


class Check:
    def __init__(self, name):
        self.name = name
        self.ok = True
        self.lines = []
        self.summary = ""

    def fail(self, text):
        self.ok = False
        self.lines.append("- **FAIL**: " + text)

    def note(self, text):
        self.lines.append("- " + text)

    def ev(self, label, ln):
        if ln is None:
            self.fail("%s: no matching line" % label)
        else:
            self.lines.append("- %s: %s" % (label, ln))


def kvs(text):
    return dict(re.findall(r"(\w+)=(\S+)", text))


# ------------------------------------------------------------------ checks

def check_startup(logs, meta):
    c = Check("startup")
    ln, m = logs.find("supervisor", r"^startup: gh_supervisor ")
    c.ev("supervisor startup", ln)
    if ln:
        kv = kvs(ln.msg)
        git = kv.get("git", "?")
        if meta.get("dirty") != "no":
            c.fail("soak_meta says dirty=%s: a run from a dirty tree never passes"
                   % meta.get("dirty"))
        if git != meta.get("git_hash") or git.endswith("-dirty") or git == "unknown":
            c.fail("git=%s, soak_meta git_hash=%s" % (git, meta.get("git_hash")))
        if kv.get("backend") != "SIMULATED":
            c.fail("backend=%s, not SIMULATED" % kv.get("backend"))
        if kv.get("mode") != "new-run":
            c.fail("mode=%s, expected new-run" % kv.get("mode"))
        c.summary = "git=%s backend=%s speed=%s heartbeat_sec=%s" % (
            git, kv.get("backend"), kv.get("speed"), kv.get("heartbeat_sec"))
    for who, rx in (("hub", r"^startup: gh_hub "), ("SOIL", r"^startup: sensor=SOIL "),
                    ("CLIMATE", r"^startup: sensor=CLIMATE "),
                    ("LIGHT", r"^startup: sensor=LIGHT ")):
        all_ = logs.find_all(who, rx)
        if not all_:
            c.fail("no %s startup line" % who)
            continue
        bad = [x for x in all_ if "backend=SIMULATED" not in x.msg]
        c.note("%s: %d startup line(s), first %s" % (who, len(all_), all_[0]))
        for x in bad:
            c.fail("%s startup without backend=SIMULATED: %s" % (who, x))
    return c, (ln.t if ln else None), (kvs(ln.msg) if ln else {})


def check_labeling(logs):
    c = Check("labeling")
    c.summary = "%d log lines, %d without [SIMULATED], %d not in the log format" % (
        logs.total, len(logs.unlabeled), len(logs.unparsed))
    for ln in logs.unlabeled[:10]:
        c.fail("not labeled SIMULATED: %s" % ln)
    for raw in logs.unparsed[:10]:
        c.fail("not in the log line format: %s" % raw)
    if len(logs.unlabeled) > 10 or len(logs.unparsed) > 10:
        c.fail("... and more (%d + %d in total)" % (len(logs.unlabeled), len(logs.unparsed)))
    return c


def parse_heartbeats(logs):
    rows = []
    for ln in logs.of("supervisor"):
        if ln.msg.startswith("heartbeat: uptime_s="):
            parts = ln.msg[len("heartbeat: "):].split(" | ")
            tot = kvs(parts[0])
            row = {"t_ns": ln.t, "iso": ln.raw[:24], "uptime_s": int(tot.get("uptime_s", -1)),
                   "sup_pid": tot.get("sup_pid"), "sup_rss_kb": tot.get("sup_rss_kb"),
                   "deaths_total": tot.get("deaths_total"),
                   "restarts_total": tot.get("restarts_total"),
                   "hung_total": tot.get("hung_total"),
                   "sigkills_total": tot.get("sigkills_total"), "line": ln}
            for p in parts[1:]:
                name = p.split(" ", 1)[0]
                kv = kvs(p)
                for k in ("pid", "alive", "state", "restarts", "deaths", "hung", "rss_kb",
                          "cpu_ticks"):
                    row["%s_%s" % (name, k)] = kv.get(k)
            rows.append(row)
        elif ln.msg.startswith("heartbeat: hub_status") and rows:
            row = rows[-1]
            if "hub_status=missing" in ln.msg:
                row["hub_status"] = "missing"
                continue
            row["hub_status"] = "ok"
            parts = ln.msg[len("heartbeat: hub_status "):].split(" | ")
            row["hub_status_age_ms"] = kvs(parts[0]).get("age_ms")
            for p in parts:
                kv = kvs(p)
                for s in SENSORS:
                    if s in kv:
                        row["%s_state" % s] = kv[s]
                        row["%s_records" % s] = kv.get("records")
                        row["%s_stale" % s] = kv.get("stale")
                if "store" in kv:
                    row["store_state"] = kv["store"]
                    row["store_appended"] = kv.get("appended")
                    row["store_dropped_down"] = kv.get("dropped_store_down")
                    row["store_degraded_events"] = kv.get("degraded_events")
    return rows


CSV_COLS = (["iso", "t_ns", "uptime_s", "sup_pid", "sup_rss_kb", "deaths_total",
             "restarts_total", "hung_total", "sigkills_total"]
            + ["%s_%s" % (c, k) for c in CHILDREN
               for k in ("pid", "alive", "state", "restarts", "deaths", "hung", "rss_kb",
                         "cpu_ticks")]
            + ["hub_status", "hub_status_age_ms"]
            + ["%s_%s" % (s, k) for s in SENSORS for k in ("state", "records", "stale")]
            + ["store_state", "store_appended", "store_dropped_down", "store_degraded_events"])


def check_heartbeats(rows, start_t, end_t, hb_sec):
    c = Check("heartbeats")
    limit = min(2 * hb_sec + 5, 3600) * 1_000_000_000
    if not rows:
        c.fail("no heartbeat lines")
        return c
    ts = [r["t_ns"] for r in rows]
    gaps = [b - a for a, b in zip(ts, ts[1:])]
    first = ts[0] - start_t if start_t else None
    last = (end_t - ts[-1]) if end_t else None
    worst = max(gaps) if gaps else 0
    c.summary = ("%d heartbeats every %d s; first after %s, max gap %s, last %s before shutdown "
                 "(limit %s)" % (len(rows), hb_sec, fmt_s(first or 0), fmt_s(worst),
                                 fmt_s(last or 0), fmt_s(limit)))
    if first is None or first > limit:
        c.fail("first heartbeat too late after startup (%s)" % fmt_s(first or 0))
    for i, g in enumerate(gaps):
        if g > limit:
            c.fail("gap of %s between %s and %s" % (fmt_s(g), rows[i]["line"],
                                                    rows[i + 1]["line"]))
    if last is None or last > limit:
        c.fail("last heartbeat %s before shutdown (or no shutdown line)" % fmt_s(last or 0))
    missing = [r for r in rows if r.get("hub_status") != "ok"]
    if missing:
        c.note("%d heartbeat(s) without the hub status (e.g. while the hub restarted): %s"
               % (len(missing), ", ".join(r["iso"] for r in missing[:5])))
    down = [r for r in rows if any(r.get("%s_alive" % k) != "1" for k in CHILDREN)]
    c.note("liveness: %d of %d heartbeats show all 4 children alive" % (len(rows) - len(down),
                                                                        len(rows)))
    for r in down[:10]:
        c.note("not all alive at %s: %s" % (r["iso"], ", ".join(
            "%s alive=%s state=%s" % (k, r.get("%s_alive" % k), r.get("%s_state" % k))
            for k in CHILDREN if r.get("%s_alive" % k) != "1")))
    c.note("first: %s" % rows[0]["line"])
    c.note("last: %s" % rows[-1]["line"])
    return c


def parse_injections(path):
    out = []
    with open(path, encoding="utf-8") as f:
        for line in f:
            if line.startswith("#") or not line.strip():
                continue
            p = line.rstrip("\n").split("\t")
            if len(p) < 8:
                continue
            out.append({"iso": p[0], "t": int(p[1]), "sim": float(p[2]), "step": p[3],
                        "action": p[4], "target": p[5], "result": p[6], "details": p[7],
                        "kv": kvs(p[7])})
    return out


def check_injections(logs, inj, end_t):
    c = Check("injections")
    planned = [x["step"] for x in inj if x["result"] == "PLANNED"]
    done = {x["step"]: x for x in inj if x["result"] not in ("PLANNED", "INFO")}
    budget = done.get("budget")
    if budget is None or budget["result"] != "OK":
        c.fail("event budget check: %s" % (budget["details"] if budget else "missing"))
    else:
        c.note("event budget: %s" % budget["details"])
    rows = []
    hub_starts = logs.find_all("hub", r"^startup: gh_hub ")
    step_ts = sorted(x["t"] for x in done.values() if x["step"] not in ("budget", "end"))
    for step in planned:
        x = done.get(step)
        if x is None:
            c.fail("%s was planned but has no result line" % step)
            rows.append((step, "missing", "-", "-", "-"))
            continue
        if x["result"] != "OK":
            c.fail("%s: %s %s" % (step, x["result"], x["details"]))
            rows.append((step, x["result"], "-", "-", "-"))
            continue
        if step == "stop":
            continue
        c.lines.append("")
        c.lines.append("**%s** (%s %s at %s, sim t=%.0f s): %s" % (
            step, x["action"], x["target"], x["iso"], x["sim"], x["details"]))
        # Log lines carry ms (truncated); a kill's reap line can share the
        # kill's millisecond, so search from kill_ns minus 1 ms.
        t0 = int(x["kv"].get("kill_ns", x["t"])) - 1_000_000
        n_before = len([y for y in c.lines if y.startswith("- **FAIL**")])
        det = deg = rec = None
        if x["action"] == "unplug":
            ws, we = int(x["kv"]["expect_wall_start_ns"]), int(x["kv"]["expect_wall_end_ns"])
            det, _ = logs.find("SOIL", r"^injected fault window begins: unplug on SOIL", t0)
            c.ev("detection (worker)", det)
            f, _ = logs.find("SOIL", r"^SOIL reports FAULT", det.t if det else t0)
            c.ev("detection (FAULT record)", f)
            deg, _ = logs.find("hub", r"^SOIL health \S+ -> FAULT", t0)
            c.ev("degradation (hub health)", deg)
            for ln in logs.find_all("hub", r"^analysis: (diag SENSOR_SUSPECT|sensor SOIL)",
                                    t0, min([t for t in step_ts if t > x["t"]] or [None])):
                c.note("analysis: %s" % ln)
            e, _ = logs.find("SOIL", r"^injected fault window ends: unplug on SOIL",
                             det.t if det else t0)
            c.ev("fault window ends (worker)", e)
            rec, _ = logs.find("hub", r"^SOIL health FAULT -> OK", deg.t if deg else t0)
            c.ev("recovery (hub health OK)", rec)
            if det and det.t < ws - 2 * 10**9:
                c.fail("fault began %s before the planned start" % fmt_s(ws - det.t))
            ttr = (rec.t - we) if rec else None
            ttr_from = "planned window end"
        elif x["action"] == "kill" and x["target"] == "CLIMATE":
            pid = int(x["kv"]["pid"])
            det, _ = logs.find("supervisor", r"^CLIMATE pid=%d killed by signal 9 " % pid, t0)
            c.ev("detection (supervisor reaps)", det)
            deg, _ = logs.find("hub", r"^CLIMATE: last connection ended", t0)
            c.ev("degradation (hub: process down to analysis)", deg)
            sp, m = logs.find("supervisor", r"^spawned CLIMATE pid=(\d+)", t0)
            c.ev("restart (supervisor)", sp)
            rec = None
            if m:
                rec, _ = logs.find("hub", r"^CLIMATE: pid %s on a new connection, first seq 0 "
                                   r"\(new worker process\)" % m.group(1), t0)
            c.ev("recovery (new worker's records reach the hub)", rec)
            ttr = (rec.t - t0) if rec else None
            ttr_from = "kill"
        elif x["action"] == "heat":
            ws, we = int(x["kv"]["expect_wall_start_ns"]), int(x["kv"]["expect_wall_end_ns"])
            det, _ = logs.find("hub", r"^analysis: diag HEAT_STRESS OK -> (WATCH|ALERT)", t0)
            c.ev("detection (analysis leaves OK)", det)
            rec, _ = logs.find("hub", r"^analysis: diag HEAT_STRESS \S+ -> OK", max(we, t0))
            alert = None
            if det:
                alert, _ = logs.find("hub", r"^analysis: diag HEAT_STRESS \S+ -> ALERT", det.t,
                                     rec.t if rec else None)
            deg = alert or det
            if alert:
                c.ev("response (ALERT)", alert)
            else:
                c.note("response: WATCH only, no ALERT")
            c.ev("recovery (analysis back to OK after the heat)", rec)
            if det and rec:
                for hs in hub_starts:
                    if det.t <= hs.t <= rec.t:
                        c.fail("a hub restart (%s) lies between detection and recovery: the "
                               "analysis was reset, so this OK proves nothing" % hs)
            ttr = (rec.t - we) if rec else None
            ttr_from = "planned heat end"
        elif x["action"] == "kill" and x["target"] == "hub":
            pid = int(x["kv"]["pid"])
            det, _ = logs.find("supervisor", r"^hub pid=%d killed by signal 9 " % pid, t0)
            c.ev("detection (supervisor reaps)", det)
            deg = None
            # A worker sees the dead hub as a failed send (EPIPE) or, if the
            # new hub is not up yet, a failed connect; it queues meanwhile.
            for s in SENSORS:
                d, _ = logs.find(s, r"^(send\(\S*hub\.sock\).*Broken pipe|hub not reachable)",
                                 t0)
                c.ev("degradation (%s loses the hub, queues records)" % s, d)
                deg = deg or d
                r_, _ = logs.find(s, r"^connected to hub \(after ", d.t if d else t0)
                c.ev("%s uplink back" % s, r_)
            sp, m = logs.find("supervisor", r"^spawned hub pid=(\d+)", t0)
            c.ev("restart (supervisor)", sp)
            rec = None
            if m:
                npid = int(m.group(1))
                st, _ = logs.find("hub", r"^startup: gh_hub ", t0, pid=npid)
                c.ev("new hub startup", st)
                so, _ = logs.find("hub", r"^store (open|recovery):", t0, pid=npid)
                c.ev("store reopened (recovery)", so)
                for ln in logs.find_all("hub", r"^store (open|recovery)", t0,
                                        (st.t + 10**10) if st else None):
                    if ln.pid == npid and ln is not so:
                        c.note("store: %s" % ln)
                last = None
                for s in SENSORS:
                    r_, _ = logs.find("hub", r"^%s: pid \d+ on a new connection" % s, t0,
                                      pid=npid)
                    c.ev("recovery (%s reconnected)" % s, r_)
                    if r_ is None:
                        last = None
                        break
                    last = r_ if last is None or r_.t > last.t else last
                rec = last
            ttr = (rec.t - t0) if rec else None
            ttr_from = "kill"
        else:
            c.fail("unknown step %s" % step)
            continue
        if rec and end_t and rec.t > end_t:
            c.fail("%s recovered only after shutdown began" % step)
        n_fail = len([y for y in c.lines if y.startswith("- **FAIL**")]) - n_before
        c.note("time to recover: %s (from %s)" % (fmt_s(ttr) if ttr is not None else "n/a",
                                                  ttr_from))
        rows.append((step, "PASS" if n_fail == 0 else "FAIL",
                     fmt_s(det.t - t0) if det else "-",
                     "yes" if deg else "no",
                     fmt_s(ttr) if ttr is not None else "-"))
    c.table = rows
    c.summary = ", ".join("%s %s" % (r[0], r[1]) for r in rows) or "nothing planned"
    if not [s for s in planned if s != "stop"]:
        c.fail("no injection was planned")
    return c


def fit(points):
    n = len(points)
    mx = sum(p[0] for p in points) / n
    my = sum(p[1] for p in points) / n
    sxx = sum((p[0] - mx) ** 2 for p in points)
    if sxx == 0:
        return 0.0, my
    slope = sum((p[0] - mx) * (p[1] - my) for p in points) / sxx
    return slope, my - slope * mx


def rss_segments(rows):
    """{(process, pid): [(t_h, rss_kb), ...]} from the heartbeat rows."""
    seg = {}
    t0 = rows[0]["t_ns"] if rows else 0
    for r in rows:
        th = (r["t_ns"] - t0) / 3.6e12
        for k in CHILDREN:
            pid, rss = r.get("%s_pid" % k), r.get("%s_rss_kb" % k)
            if pid not in (None, "-") and rss not in (None, "-") and int(rss) >= 0:
                seg.setdefault((k, pid), []).append((th, int(rss)))
        if r.get("sup_rss_kb") not in (None, "-") and int(r["sup_rss_kb"]) >= 0:
            seg.setdefault(("supervisor", r["sup_pid"]), []).append((th, int(r["sup_rss_kb"])))
    return seg


def check_rss(rows):
    c = Check("rss")
    c.table = []
    flagged = 0
    for (name, pid), pts in sorted(rss_segments(rows).items(), key=lambda kv: kv[1][0][0]):
        skip = max(1, len(pts) // 10) if len(pts) >= 2 else 0
        use = pts[skip:]
        lo, hi = min(p[1] for p in pts), max(p[1] for p in pts)
        if len(use) < RSS_MIN_SAMPLES:
            c.table.append((name, pid, len(pts), pts[0][1], pts[-1][1], lo, hi, "-", "-",
                            "not judged (< %d samples)" % RSS_MIN_SAMPLES))
            continue
        slope, _ = fit(use)
        span = use[-1][0] - use[0][0]
        growth = slope * span
        allowed = max(RSS_GROWTH_KB, RSS_GROWTH_FRAC * use[0][1])
        verdict = "ok"
        if growth > allowed:
            verdict = "FLAG: growth %.0f kB > %.0f kB" % (growth, allowed)
            flagged += 1
            c.fail("%s pid %s: RSS grows %.1f kB/h (%.0f kB over %.2f h)"
                   % (name, pid, slope, growth, span))
        c.table.append((name, pid, len(pts), pts[0][1], pts[-1][1], lo, hi, "%.1f" % slope,
                        "%.0f" % growth, verdict))
    if not c.table:
        c.fail("no RSS samples")
    c.summary = "%d process segment(s), %d flagged" % (len(c.table), flagged)
    return c


def check_counts(logs, rows, inj):
    c = Check("event counts")
    kills = len([x for x in inj if x["action"] == "kill" and x["result"] == "OK"])
    events = len([x for x in inj if x["action"] in ("unplug", "heat") and x["result"] == "OK"])
    if not rows:
        c.fail("no heartbeat")
        return c
    last = rows[-1]
    c.note("last heartbeat totals: deaths=%s restarts=%s hung=%s sigkills=%s" % (
        last["deaths_total"], last["restarts_total"], last["hung_total"],
        last["sigkills_total"]))
    sd, _ = logs.find("supervisor", r"^orderly shutdown")
    if sd:
        kv = kvs(sd.msg)
        c.note("orderly shutdown totals: spawns=%s restarts=%s deaths=%s hung_kills=%s "
               "sigkills=%s unknown_reaped=%s hb_lines_cut=%s" % tuple(
                   kv.get(k) for k in ("spawns", "restarts", "deaths", "hung_kills",
                                       "sigkills", "unknown_reaped", "hb_lines_cut")))
        if kv.get("deaths") != str(kills):
            c.fail("supervisor counted %s deaths, injections.log has %d kills"
                   % (kv.get("deaths"), kills))
        if kv.get("restarts") != str(kills):
            c.fail("supervisor counted %s restarts, expected %d" % (kv.get("restarts"), kills))
        for k in ("hung_kills", "sigkills", "unknown_reaped", "hb_lines_cut"):
            if kv.get(k) != "0":
                c.fail("%s=%s, expected 0" % (k, kv.get(k)))
    else:
        c.fail("no orderly shutdown line (totals unknown)")
    for s in SENSORS:
        fin = logs.find_all(s, r"^shutdown \(\S+\): stats: ")
        if not fin:
            c.fail("%s: no final stats line" % s)
            continue
        kv = kvs(fin[-1].msg)
        c.note("%s final: %s" % (s, fin[-1]))
        if kv.get("events_applied") != str(events):
            c.fail("%s applied %s events, injections.log has %d"
                   % (s, kv.get("events_applied"), events))
        for k in ("events_invalid", "events_rejected", "rebuilds"):
            if kv.get(k) != "0":
                c.fail("%s %s=%s" % (s, k, kv.get(k)))
    hub = logs.find_all("hub", r"^shutdown \(\S+\): stats: ")
    if hub:
        c.note("hub final: %s" % hub[-1])
    else:
        c.fail("hub: no final stats line")
    c.summary = "%d kills, %d injected events, deaths=%s restarts=%s" % (
        kills, events, last["deaths_total"], last["restarts_total"])
    return c


def read_store(data_dir):
    st = {"segments": 0, "data": 0, "commits": 0, "recovery_commits": 0, "bad_bytes": 0,
          "bad_where": [], "rec_first": None, "rec_last": None, "rec_breaks": [],
          "not_sim": 0, "msg_bad": 0, "per_sensor": [0, 0, 0], "uncommitted": 0}
    prev = None
    committed_upto = -1
    for path in sorted(glob.glob(os.path.join(data_dir, "seg-*.log"))):
        st["segments"] += 1
        with open(path, "rb") as f:
            b = f.read()
        off = 0
        while off < len(b):
            ok = False
            if len(b) - off >= 8:
                ln, crc = struct.unpack_from("<II", b, off)
                if ln in (88, 32) and off + 8 + ln <= len(b):
                    pay = b[off + 8:off + 8 + ln]
                    kind = pay[0]
                    if (zlib.crc32(pay, zlib.crc32(b[off:off + 4])) == crc
                            and ((ln == 88 and kind == 1 and pay[1:8] == bytes(7))
                                 or (ln == 32 and kind == 2 and pay[2:8] == bytes(6)))):
                        ok = True
            if not ok:
                w = st["bad_where"]  # [segment, first bad offset, bad bytes]
                if w and w[-1][0] == os.path.basename(path) and w[-1][1] + w[-1][2] == off:
                    w[-1][2] += 1
                else:
                    w.append([os.path.basename(path), off, 1])
                st["bad_bytes"] += 1
                off += 1
                continue
            if ln == 88:
                rec_no = struct.unpack_from("<Q", pay, 8)[0]
                msg = pay[24:88]
                magic = struct.unpack_from("<I", msg, 0)[0]
                if magic != MSG_MAGIC or zlib.crc32(msg[:60]) != struct.unpack_from("<I", msg,
                                                                                     60)[0]:
                    st["msg_bad"] += 1
                if msg[8] != 0:
                    st["not_sim"] += 1
                if msg[6] < 3:
                    st["per_sensor"][msg[6]] += 1
                st["data"] += 1
                if st["rec_first"] is None:
                    st["rec_first"] = rec_no
                if prev is not None and rec_no != prev + 1:
                    st["rec_breaks"].append((prev, rec_no))
                prev = rec_no
                st["rec_last"] = rec_no
            else:
                st["commits"] += 1
                if pay[1] == 1:
                    st["recovery_commits"] += 1
                committed_upto = max(committed_upto, struct.unpack_from("<Q", pay, 16)[0])
            off += 8 + ln
    if prev is not None:
        st["uncommitted"] = prev - committed_upto
    return st


def check_store(run_dir, logs, rows):
    c = Check("store")
    st = read_store(os.path.join(run_dir, "data"))
    c.table = [("segments", st["segments"]), ("DATA records", st["data"]),
               ("per sensor SOIL/CLIMATE/LIGHT", "/".join(map(str, st["per_sensor"]))),
               ("rec_no range", "%s..%s" % (st["rec_first"], st["rec_last"])),
               ("COMMIT records", st["commits"]), ("RECOVERY commits", st["recovery_commits"]),
               ("DATA after the last COMMIT", st["uncommitted"]),
               ("bad/corrupt bytes", st["bad_bytes"]), ("records not SIM", st["not_sim"]),
               ("embedded gh_msg bad", st["msg_bad"])]
    if st["data"] == 0:
        c.fail("no DATA records in data/")
    if st["bad_bytes"]:
        c.fail("%d bad bytes after an orderly close: %s" % (st["bad_bytes"], ", ".join(
            "%s offset %d (%d bytes)" % tuple(w) for w in st["bad_where"][:5])))
    if st["rec_breaks"]:
        c.fail("rec_no not contiguous: %s" % st["rec_breaks"][:5])
    if st["rec_first"] not in (None, 0) and os.path.exists(
            os.path.join(run_dir, "data", "seg-0000000000.log")):
        c.fail("rec_no starts at %s but seg 0 still exists (no retention)" % st["rec_first"])
    if st["not_sim"] or st["msg_bad"]:
        c.fail("%d record(s) not labeled SIM, %d with a bad embedded message"
               % (st["not_sim"], st["msg_bad"]))
    if st["uncommitted"]:
        c.fail("%d DATA record(s) without a COMMIT after the orderly close" % st["uncommitted"])
    # Counters per hub process (they restart with each hub).
    per_hub = []
    for ln in logs.find_all("hub", r"stats: "):
        kv = kvs(ln.msg)
        if per_hub and per_hub[-1][0] == ln.pid:
            per_hub[-1] = (ln.pid, kv, ln)
        else:
            per_hub.append((ln.pid, kv, ln))
    for pid, kv, ln in per_hub:
        c.note("hub pid %d last stats: appended=%s committed=%s dropped_down=%s refused=%s "
               "uncertain=%s reopens=%s (%s)" % (pid, kv.get("appended"), kv.get("committed"),
                                                 kv.get("dropped_down"), kv.get("refused"),
                                                 kv.get("uncertain"), kv.get("reopens"),
                                                 ln.file + ":%d" % ln.no))
    hb_app = {}
    for r in rows:
        if r.get("store_appended") not in (None, "-"):
            hb_app.setdefault(r.get("hub_pid"), []).append(int(r["store_appended"]))
    c.note("heartbeat store.records_appended, max per hub pid: %s" % (
        ", ".join("%s=%d" % (k, max(v)) for k, v in hb_app.items()) or "none"))
    final = logs.find_all("hub", r"^shutdown \(\S+\): stats: ")
    if final:
        kv = kvs(final[-1].msg)
        for k in ("dropped_down", "refused"):
            if kv.get(k) not in ("0", None):
                c.note("last hub dropped %s=%s records" % (k, kv.get(k)))
        if kv.get("store") != "CLOSED":
            c.fail("last hub's store state at shutdown is %s, not CLOSED" % kv.get("store"))
    for ln in logs.find_all("hub", r"^(STORE DEGRADED|STORE RECOVERED|store recovery)"):
        c.note("store event: %s" % ln)
    c.summary = "%d DATA in %d segment(s), rec_no %s..%s, %d RECOVERY commit(s), %d bad bytes" % (
        st["data"], st["segments"], st["rec_first"], st["rec_last"], st["recovery_commits"],
        st["bad_bytes"])
    return c


def check_shutdown(logs, inj, meta):
    c = Check("shutdown")
    stop = [x for x in inj if x["step"] == "stop" and x["result"] != "PLANNED"]
    if not stop or stop[-1]["result"] != "OK":
        c.fail("injections.log: stop %s" % (stop[-1]["details"] if stop else "missing"))
    else:
        c.note("injections.log stop: %s %s" % (stop[-1]["iso"], stop[-1]["details"]))
    sup = logs.of("supervisor")
    lastl = sup[-1] if sup else None
    if not lastl or not lastl.msg.startswith("orderly shutdown (SIGTERM)"):
        c.fail("last supervisor line is not `orderly shutdown (SIGTERM)`: %s" % lastl)
    else:
        c.ev("supervisor", lastl)
    hubs = logs.find_all("hub", r"^startup: gh_hub ")
    lp = hubs[-1].pid if hubs else None
    for rx, what in ((r"^stopping: ", "hub stopping"), (r"^store close: ", "store close"),
                     (r"^shutdown \(\S+\): stats: ", "hub final stats")):
        ln, _ = logs.find("hub", rx, pid=lp)
        c.ev(what, ln)
    for s in SENSORS:
        ln = logs.find_all(s, r"^shutdown \(\S+\): stats: ")
        c.ev("%s final stats" % s, ln[-1] if ln else None)
    pids = {int(meta.get("supervisor_pid", 0))}
    for ln in logs.find_all("supervisor", r"^spawned \S+ pid=\d+"):
        pids.add(int(re.search(r"pid=(\d+)", ln.msg).group(1)))
    alive = []
    bin_dir = meta.get("bin_dir", "")
    for pid in sorted(pids):
        try:
            with open("/proc/%d/cmdline" % pid, "rb") as f:
                a0 = f.read().split(b"\0")[0].decode(errors="replace")
            if a0.startswith(bin_dir + "/gh_"):
                alive.append("%d (%s)" % (pid, a0))
        except OSError:
            pass
    if alive:
        c.fail("run processes still alive: %s" % ", ".join(alive))
    else:
        c.note("none of the %d run pids is alive" % len(pids))
    c.summary = "orderly" if c.ok else "not orderly"
    return c


# ---------------------------------------------------------------- outputs

def write_csv(path, rows):
    with open(path, "w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(["backend"] + CSV_COLS)
        for r in rows:
            w.writerow(["SIMULATED"] + [r.get(k, "") if r.get(k) is not None else ""
                                        for k in CSV_COLS])


SERIES = ["#257de0", "#f47230", "#00b894", "#f2a600", "#ee7fac"]  # validated slots 1-5
TEXT, TEXT2, GRID = "#191919", "#666666", "#e6e6e6"


def plots(run_dir, rows):
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except ImportError as e:
        return "plots skipped: matplotlib not available (%s); heartbeats.csv has the data" % e
    if not rows:
        return "plots skipped: no heartbeats"
    plt.rcParams.update({"font.size": 9, "text.color": TEXT, "axes.labelcolor": TEXT2,
                         "xtick.color": TEXT2, "ytick.color": TEXT2,
                         "axes.edgecolor": GRID, "axes.grid": True, "grid.color": GRID,
                         "grid.linewidth": 0.6, "axes.spines.top": False,
                         "axes.spines.right": False})
    seg = rss_segments(rows)
    procs = ["supervisor"] + list(CHILDREN)
    fig, axes = plt.subplots(len(procs), 1, figsize=(8, 1.6 * len(procs) + 0.6), sharex=True)
    for ax, name in zip(axes, procs):
        parts = sorted([(pid, pts) for (n, pid), pts in seg.items() if n == name],
                       key=lambda kv: kv[1][0][0])
        for i, (pid, pts) in enumerate(parts):
            ax.plot([p[0] for p in pts], [p[1] / 1024 for p in pts], color=SERIES[0], lw=2)
            if i > 0:
                ax.axvline(pts[0][0], color=TEXT2, lw=1, ls="--")
                ax.annotate("restart", (pts[0][0], 0.95), xycoords=("data", "axes fraction"),
                            fontsize=8, color=TEXT2, ha="left", va="top", xytext=(3, 0),
                            textcoords="offset points")
        ax.set_title("%s RSS (MiB)" % name, loc="left", fontsize=9, color=TEXT)
        top = max([p[1] for _, pts in parts for p in pts] or [1]) / 1024
        ax.set_ylim(0, top * 1.25)  # from 0: a few kB must not look like growth
    axes[-1].set_xlabel("hours since first heartbeat")
    fig.suptitle("SIMULATED soak run: RSS per process (dashed = new pid)", x=0.01, ha="left",
                 fontsize=10)
    fig.tight_layout()
    fig.savefig(os.path.join(run_dir, "rss.png"), dpi=110)
    plt.close(fig)

    t0 = rows[0]["t_ns"]
    fig, ax = plt.subplots(figsize=(8, 3.4))
    hub_pids = []
    for r in rows:
        if r.get("hub_pid") not in (None, "-") and (not hub_pids or hub_pids[-1][0] !=
                                                     r["hub_pid"]):
            hub_pids.append((r["hub_pid"], (r["t_ns"] - t0) / 3.6e12))
    for _, th in hub_pids[1:]:
        ax.axvline(th, color=TEXT2, lw=1, ls="--")
        ax.annotate("hub restart", (th, 0.97), xycoords=("data", "axes fraction"), fontsize=8,
                    color=TEXT2, ha="left", va="top", xytext=(3, 0), textcoords="offset points")
    for i, s in enumerate(SENSORS):
        for j, (hp, _) in enumerate(hub_pids):  # one line per hub process: no fake drop
            pts = [((r["t_ns"] - t0) / 3.6e12, int(r["%s_records" % s])) for r in rows
                   if r.get("hub_pid") == hp and r.get("%s_records" % s) not in (None, "-")]
            if pts:
                ax.plot([p[0] for p in pts], [p[1] for p in pts], color=SERIES[i], lw=2,
                        label=s if j == 0 else None)
    ax.legend(frameon=False, loc="upper left")
    ax.set_title("SIMULATED soak run: records per sensor at the hub (resets when the hub "
                 "restarts)", loc="left", fontsize=10)
    ax.set_xlabel("hours since first heartbeat")
    ax.set_ylabel("records (this hub process)")
    fig.tight_layout()
    fig.savefig(os.path.join(run_dir, "records.png"), dpi=110)
    plt.close(fig)
    return "plots: rss.png, records.png"


def md_table(head, rows):
    out = ["| " + " | ".join(head) + " |", "|" + "---|" * len(head)]
    for r in rows:
        out.append("| " + " | ".join(str(x).replace("|", "\\|") for x in r) + " |")
    return out


def main():
    if len(sys.argv) != 2:
        print("usage: check_soak.py RUN_DIR", file=sys.stderr)
        return 2
    run_dir = os.path.abspath(sys.argv[1])
    try:
        meta = read_kv(os.path.join(run_dir, "soak_meta.txt"))
    except OSError as e:
        print("check_soak: cannot read soak_meta.txt: %s" % e, file=sys.stderr)
        return 2
    logs = Logs(run_dir)
    try:
        inj = parse_injections(os.path.join(run_dir, "injections.log"))
    except OSError:
        inj = []
    c_start, start_t, sup_kv = check_startup(logs, meta)
    sd, _ = logs.find("supervisor", r"^orderly shutdown")
    stopping, _ = logs.find("supervisor", r"^stopping \(")
    end_t = (stopping or sd).t if (stopping or sd) else None
    hb_sec = int(sup_kv.get("heartbeat_sec", meta.get("hb_sec", "60")))
    rows = parse_heartbeats(logs)
    checks = [c_start, check_labeling(logs), check_heartbeats(rows, start_t, end_t, hb_sec)]
    c_inj = check_injections(logs, inj, end_t) if inj else Check("injections")
    if not inj:
        c_inj.fail("injections.log missing or empty")
        c_inj.table = []
    checks += [c_inj, check_rss(rows), check_counts(logs, rows, inj),
               check_store(run_dir, logs, rows), check_shutdown(logs, inj, meta)]
    write_csv(os.path.join(run_dir, "heartbeats.csv"), rows)
    plot_note = plots(run_dir, rows)
    ok = all(c.ok for c in checks)

    dur = (end_t - start_t) / 3.6e12 if (start_t and end_t) else 0
    out = ["# Soak report: SIMULATED run", "",
           "> All sensor data in this run is **SIMULATED** (backend SIM). Nothing here is a "
           "real measurement.", "",
           "**Result: %s** (%d of %d checks passed)" % ("PASS" if ok else "FAIL",
                                                        sum(c.ok for c in checks), len(checks)),
           ""]
    out += md_table(["run", "value"], [
        ("run dir", run_dir), ("git", meta.get("git_hash")), ("dirty", meta.get("dirty")),
        ("host", meta.get("host")), ("uname", meta.get("uname")),
        ("start", meta.get("start_iso")),
        ("planned", "%s simulated h at speed %s (compress %s)" % (
            meta.get("hours"), meta.get("speed"), meta.get("compress"))),
        ("ran", "%.3f wall h (startup to shutdown)" % dur),
        ("run dir filesystem", meta.get("fs_type")),
        ("load average at start", meta.get("loadavg_start")),
        ("heartbeat interval", "%d s" % hb_sec), ("plots", plot_note)])
    out += ["", "## Summary", ""]
    out += md_table(["check", "result", "summary"],
                    [(c.name, "PASS" if c.ok else "**FAIL**", c.summary) for c in checks])
    out += ["", "## Injections", ""]
    out += md_table(["step", "result", "detected after", "degraded", "time to recover"],
                    getattr(c_inj, "table", []))
    out += ["", "## RSS per process segment", ""]
    out += md_table(["process", "pid", "samples", "first kB", "last kB", "min", "max",
                     "slope kB/h", "fitted growth kB", "verdict"],
                    getattr(checks[4], "table", []))
    out += ["", "## Store (read back from data/)", ""]
    out += md_table(["item", "value"], getattr(checks[6], "table", []))
    out += ["", "## Evidence", ""]
    for c in checks:
        out += ["### %s: %s" % (c.name, "PASS" if c.ok else "FAIL"), ""] + c.lines + [""]
    with open(os.path.join(run_dir, "soak_report.md"), "w", encoding="utf-8") as f:
        f.write("\n".join(out) + "\n")
    for c in checks:
        print("%-13s %s  %s" % (c.name, "PASS" if c.ok else "FAIL", c.summary))
    print("check_soak: %s; report %s" % ("PASS" if ok else "FAIL",
                                          os.path.join(run_dir, "soak_report.md")))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
