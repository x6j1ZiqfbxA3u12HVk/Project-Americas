"""The shader dashboard: one console page for every shader the game uses, and its pipelines.

Every shader the game has is Xbox machine code. Three steps make it run on this PC:

  1 Lift     Xbox code turned back into PC shader code (DXIL), checked by DXC's validator
             (am-shaders lift; its table: <lift dir>\\lift.tsv)
  2 Install  the PC code put where the game loads it (am-shaders lift --install:
             <cache>\\shaders\\lifted\\<marker>.dxil)
  3 Compile  the graphics driver builds it into a pipeline, the first time the game uses it
             (the runtime notes each in lifted\\compiled.tsv)

The table counts the shaders that ship with the game (survey.json) and those the game makes while
it plays (<cache>\\shaders\\runtime\\*.dxbc, lifted into lift-install\\runtime). Below it: the
game's pipelines in the running or last game run (logs\\run.log, else the newest run log), what
works now (lifts in logs\\work.log, other shader tools by process), why shaders are not lifted
yet, and the log's last lines. It draws on a screen of its own every two seconds, cut to the
window's height; it only reads files.

  powershell -NoProfile -ExecutionPolicy Bypass -File scripts\\shaders-dashboard.ps1
  python -I scripts\\shaders-dashboard.py --once      (one picture, no colours: for logs)
"""

import argparse
import concurrent.futures
import ctypes
import datetime
import glob
import json
import os
import re
import shutil
import subprocess
import sys
import threading
import time

# The kinds of shaders (survey.json's stage names): the table's rows. A geometry shader is two
# programs on this GPU (its vertex part, ES, and the geometry part, GS): one row for both.
ROWS = [
    ("Compute shaders", ["CS"]),
    ("Vertex shaders", ["VS"]),
    ("Pixel shaders", ["PS"]),
    ("Mesh shaders", ["MS"]),
    ("Geometry shaders", ["ES", "GS"]),
]
STAGE_NAME = {"CS": "compute", "VS": "vertex", "PS": "pixel", "MS": "mesh", "ES": "geometry", "GS": "geometry"}
STAGE_ARG = {"cs": "CS", "vs": "VS", "ps": "PS", "ms": "MS", "es": "ES", "gs": "GS"}

RESET, BOLD = "\x1b[0m", "\x1b[1m"
RED, GREEN, YELLOW, BLUE, CYAN, GREY, WHITE = "\x1b[31m", "\x1b[32m", "\x1b[33m", "\x1b[34m", "\x1b[36m", "\x1b[90m", "\x1b[97m"
ANSI = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]")
PROGRAM_LINE = re.compile(r"^lift (CS|VS|PS|MS|ES|GS)\s+(\S+)\s+(.+?)\s+([0-9.]+) s")


def visible(s):
    return len(ANSI.sub("", s))


def pad(s, width, right=False):
    gap = max(0, width - visible(s))
    return (" " * gap + s) if right else (s + " " * gap)


def cut(s, width):
    """`s` (no colours) cut to `width` characters."""
    return s if len(s) <= width else s[: max(0, width - 1)] + "…"


def clip(s, width):
    """`s` (with colours) cut to `width` visible characters, so no line wraps."""
    if visible(s) <= width:
        return s
    out, n, i = [], 0, 0
    while i < len(s) and n < width:
        m = ANSI.match(s, i)
        if m:
            out.append(m.group(0))
            i = m.end()
            continue
        out.append(s[i])
        n += 1
        i += 1
    return "".join(out) + RESET


def bar(fraction, width, colour):
    fraction = max(0.0, min(1.0, fraction))
    full = int(fraction * width)  # down: a bar is full only when all is done
    return colour + "█" * full + GREY + "░" * (width - full) + RESET


def percent(fraction, width):
    """A share as whole percent, rounded down: 100 % only when nothing is missing (user, 2026-12-08:
    12,054 of 12,056 showed 100 %)."""
    return f"{int(max(0.0, min(1.0, fraction)) * 100):{width}d}%"


def number(n):
    return f"{n:,}"


def share(part, whole):
    return part / whole if whole else 0.0


def colour_for(fraction):
    if fraction <= 0:
        return GREY
    if fraction >= 0.95:
        return GREEN
    return YELLOW


def read_marker(path):
    try:
        with open(path, "rb") as f:
            head = f.read(24)
        return head.hex() if len(head) == 24 else ""
    except OSError:
        return ""


def read_markers(paths):
    return [read_marker(p) for p in paths]


def read_tail(path, size=4 << 20):
    try:
        with open(path, "rb") as f:
            f.seek(0, os.SEEK_END)
            end = f.tell()
            f.seek(max(0, end - size))
            data = f.read()
        return data.decode("utf-8", errors="replace").splitlines(), os.path.getmtime(path)
    except OSError:
        return [], 0


class Tables:
    """The lifts' tables (lift.tsv), read again only when one changes."""

    def __init__(self, shaders, pool):
        self.shaders = shaders
        self.pool = pool
        self.seen = {}  # path -> (mtime, size, parsed)

    def paths(self):
        out = []
        try:
            for name in os.listdir(self.shaders):
                if not name.startswith("lift"):
                    continue
                d = os.path.join(self.shaders, name)
                if os.path.isfile(os.path.join(d, "lift.tsv")):
                    out.append(os.path.join(d, "lift.tsv"))
                if name == "lift-install" and os.path.isdir(d):
                    for sub in os.listdir(d):
                        t = os.path.join(d, sub, "lift.tsv")
                        if os.path.isfile(t):
                            out.append(t)
        except OSError:
            pass
        return out

    def parse(self, path):
        stages = {}  # stage -> {"status": {status: n}, "reasons": {reason: n}, "lifted": [names]}
        try:
            with open(path, encoding="utf-8", errors="replace") as f:
                next(f, None)
                for line in f:
                    parts = line.rstrip("\n").split("\t")
                    if len(parts) < 3:
                        continue
                    name, stage, status = parts[0], parts[1], parts[2]
                    st = stages.setdefault(stage, {"status": {}, "reasons": {}, "lifted": [], "rows": {}})
                    st["status"][status] = st["status"].get(status, 0) + 1
                    reason = ""
                    if status == "lifted":
                        st["lifted"].append(name)
                    else:
                        message = parts[3] if len(parts) > 3 else ""
                        reason = re.sub(r"\(dword \d+\)|\b0x[0-9a-f]+\b|\b\d+\b", "#", message).strip() or status
                        reason = re.sub(r"^dword #:\s*", "", reason)
                        st["reasons"][reason] = st["reasons"].get(reason, 0) + 1
                    st["rows"][name] = (status, reason)
        except OSError:
            return None
        folder = os.path.dirname(path)
        installed = os.path.basename(folder) == "lift-install" or os.path.basename(os.path.dirname(folder)) == "lift-install"
        runtime = installed and os.path.basename(folder) == "runtime"
        markers = {}
        if installed:
            names = [(stage, n) for stage, st in stages.items() for n in st["lifted"]]
            files = [os.path.join(folder, n + ".game.bin") for _, n in names]
            chunk = max(1, len(files) // (4 * (os.cpu_count() or 1)) + 1)
            groups = [files[i:i + chunk] for i in range(0, len(files), chunk)]
            found = []
            for part in self.pool.map(read_markers, groups):
                found.extend(part)
            for (stage, n), m in zip(names, found):
                if m:
                    markers.setdefault(stage, {})[n] = m  # one a program (programs in several containers share one)
        rows = sum(sum(st["status"].values()) for st in stages.values())
        return {"stages": stages, "markers": markers, "mtime": os.path.getmtime(path), "installed": installed, "runtime": runtime,
                "rows": rows}

    def all(self):
        out = {}
        for p in self.paths():
            try:
                st = os.stat(p)
            except OSError:
                continue
            known = self.seen.get(p)
            if not known or known[0] != st.st_mtime or known[1] != st.st_size:
                parsed = self.parse(p)
                if parsed is None:
                    continue
                self.seen[p] = (st.st_mtime, st.st_size, parsed)
            out[p] = self.seen[p][2]
        return out


class Background:
    """What is slow to ask, asked on a thread: processes every 5 s, the game-made shaders every minute."""

    def __init__(self, shaders):
        self.shaders = shaders
        self.lock = threading.Lock()
        self.rows = []
        self.at = 0.0
        self.runtime_count = None
        threading.Thread(target=self.processes, daemon=True).start()
        threading.Thread(target=self.runtime, daemon=True).start()

    def processes(self):
        query = ("Get-CimInstance Win32_Process -Filter \"Name='am-shaders.exe' or Name='americas.exe' or "
                 "Name='xbox-roundtrip.exe' or Name='python.exe'\" | ForEach-Object { \"$($_.ProcessId)`t$($_.CreationDate.ToString('s'))`t$($_.CommandLine)\" }")
        while True:
            rows = []
            try:
                out = subprocess.run(["powershell", "-NoProfile", "-NonInteractive", "-Command", query], capture_output=True, text=True,
                                     timeout=30, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)).stdout
                for line in out.splitlines():
                    parts = line.split("\t", 2)
                    if len(parts) == 3 and parts[2].strip():
                        rows.append((int(parts[0]), parts[1], parts[2].strip()))
            except (OSError, subprocess.SubprocessError, ValueError):
                pass
            with self.lock:
                self.rows = rows
                self.at = time.time()
            time.sleep(5)

    def runtime(self):
        # The containers the game made while playing (the runtime saves each one it creates).
        folder = os.path.join(self.shaders, "runtime")
        while True:
            n = 0
            try:
                with os.scandir(folder) as it:
                    for e in it:
                        if e.name.endswith(".dxbc"):
                            n += 1
            except OSError:
                n = 0
            with self.lock:
                self.runtime_count = n
            time.sleep(60)

    def get(self):
        with self.lock:
            return list(self.rows), self.at, self.runtime_count


class LogJob:
    """The newest lift in logs\\work.log: its start line and the program lines after it."""

    def __init__(self, path):
        self.path = path
        self.samples = []  # (time, programs done) for the speed
        self.start_key = None

    def state(self):
        lines, mtime = read_tail(self.path)
        start = None
        for i in range(len(lines) - 1, -1, -1):
            if lines[i].startswith("lift start "):
                start = i
                break
        job = None
        if start is not None:
            after = lines[start + 1:]
            done = 0
            by_status = {}
            last = ""
            for l in after:
                m = PROGRAM_LINE.match(l)
                if m:
                    done += 1
                    by_status[m.group(3)] = by_status.get(m.group(3), 0) + 1
                    last = l
            finished = any(re.match(r"^\d+ programs:", l) for l in after)
            head = lines[start][len("lift start "):]
            wanted = head.split(":", 1)[0].strip()
            m = re.search(r": (\d+) containers", head)
            containers = int(m.group(1)) if m else 0
            key = (head, start - len(lines))
            if key != self.start_key:
                self.start_key = key
                self.samples = []
            now = time.time()
            self.samples.append((now, done))
            self.samples = [s for s in self.samples if now - s[0] <= 120]
            job = {"head": head, "wanted": wanted, "done": done, "by_status": by_status, "last": last, "finished": finished,
                   "speed": self.speed(), "mtime": mtime, "containers": containers, "into": head}
        recent = [l for l in lines[-200:] if l.strip()][-6:]
        return job, recent

    def speed(self):
        if len(self.samples) < 2:
            return 0.0
        (t0, n0), (t1, n1) = self.samples[0], self.samples[-1]
        return (n1 - n0) / (t1 - t0) if t1 > t0 else 0.0


def game_state(logs, running):
    """The game's pipelines and skips, from the running run's log or the last one's."""
    path = os.path.join(logs, "run.log")
    name = "running now" if running else ""
    if not running:
        kept = sorted(glob.glob(os.path.join(logs, "run-*.txt")), key=os.path.getmtime)
        if kept:
            path = kept[-1]
            stem = os.path.basename(path)[4:-4]
            name = f"last run: {stem[10:] or stem}, ended {datetime.datetime.fromtimestamp(os.path.getmtime(path)):%m-%d %H:%M}"
    lines, _ = read_tail(path, 8 << 20)
    if not lines:
        return None
    s = {"name": name, "frame": 0, "storage": 0, "compute": None, "graphics": None, "skips": {}, "crash": "", "made_lines": [0, 0],
         "made": None, "now": ""}
    for l in lines:
        # The pipeline maker's own count (every pipeline the game asked for, by kind: made of asked,
        # from the library, compiled by the driver in this run, failed; then what it compiles now).
        # The frame lines' "compute pipelines N made" and "lifted pipelines: graphics N made" count
        # other things (run 26: 8 and 30 while the game had 682 compute and 142 graphics).
        if l.startswith("pipelines being made: "):
            made = {}
            for kind, done, asked, lib, now_, failed in re.findall(
                    r"(compute|graphics|mesh) pipelines (\d+) of (\d+) \((\d+) from the library, (\d+) compiled now, (\d+) failed\)", l):
                made[kind] = tuple(int(x) for x in (done, asked, lib, now_, failed))
            if made:
                s["made"] = made
                m = re.search(r"; now: (.*)$", l)
                s["now"] = m.group(1).strip() if m else ""
            continue
        m = re.match(r"frame (\d+): ", l)
        if m:
            s["frame"] = max(s["frame"], int(m.group(1)))
        m = re.match(r"frame \d+: compute pipelines (\d+) made, (\d+) not precompiled, (\d+) refused, of (\d+) queued", l)
        if m:
            s["compute"] = tuple(int(x) for x in m.groups())
            continue
        m = re.match(r"frame \d+: lifted pipelines: graphics (\d+) made, (\d+) refused; programs not lifted (\d+)", l)
        if m:
            s["graphics"] = tuple(int(x) for x in m.groups())
            continue
        if l.startswith("gpu: lifted pipeline for "):
            s["made_lines"][0 if ": made" in l else 1] += 1
            continue
        m = re.match(r"frame \d+: skipped so far: (.*)", l)
        if m:
            skips = {}
            for item in m.group(1).split("; "):
                mm = re.match(r"(.*) (\d+)$", item.strip())
                if mm:
                    skips[mm.group(1)] = int(mm.group(2))
            s["skips"] = skips
            continue
        m = re.match(r"dstorage: (\d+) requests so far", l)
        if m:
            s["storage"] = int(m.group(1))
            continue
        if l.startswith("crash: exception"):
            s["crash"] = l
    return s


def duration(seconds):
    seconds = int(seconds)
    if seconds < 90:
        return f"{seconds} s"
    if seconds < 5400:
        return f"{seconds // 60} min"
    return f"{seconds // 3600} h {seconds % 3600 // 60:02d} min"


def line_colour(line):
    if re.search(r"^=====|programs:|^time:|^lift start", line):
        return CYAN
    if re.search(r"LOST|Traceback|[Ee]rror|failed|refused|unreadable", line):
        return RED
    if re.search(r"different|pc invalid", line):
        return YELLOW
    if re.search(r"\bidentical\b|\blifted\b", line):
        return GREEN
    return GREY


def describe_process(cmd):
    """A process's command line, short: the program's name and its arguments."""
    m = re.match(r'\s*"([^"]+)"\s*(.*)|\s*(\S+)\s*(.*)', cmd)
    exe, args = (m.group(1), m.group(2)) if m and m.group(1) else ((m.group(3), m.group(4)) if m else (cmd, ""))
    name = os.path.basename(exe)
    if name.lower() == "python.exe":
        args = re.sub(r"^-I\s+", "", args)
    return name.replace(".exe", ""), args


def what_lift(wanted):
    stage = STAGE_ARG.get(wanted.lower())
    if stage:
        return f"Lifting {STAGE_NAME[stage]} shaders"
    if wanted.startswith("@"):
        return "Lifting a list of shaders"
    return f"Lifting {wanted}"


def picture(root, tables, background, logjob, width, plain):
    shaders = os.path.join(root, "cache", "shaders")
    lifted_dir = os.path.join(shaders, "lifted")
    try:
        with open(os.path.join(shaders, "survey.json"), encoding="utf-8") as f:
            totals = json.load(f).get("stages", {})
    except (OSError, ValueError):
        totals = {}
    found = tables.all()
    try:
        installed_files = {n[:-5] for n in os.listdir(lifted_dir) if n.endswith(".dxil")}
    except OSError:
        installed_files = set()
    compiled = set()
    try:
        with open(os.path.join(lifted_dir, "compiled.tsv"), encoding="utf-8", errors="replace") as f:
            for line in f:
                m = line.split("\t", 1)[0].strip()
                if m:
                    compiled.add(m)
    except OSError:
        pass
    procs, asked_at, runtime_count = background.get()

    # Per stage: lifted from the newest table holding at least 90 % of its shaders, with the later
    # (smaller) lifts of that stage over it, program by program; installed and compiled from every
    # install table of it (a small install of a few programs, lift-install\rest-cs, made the newest
    # table alone show 8 of 2,610 installed, 2026-12-08).
    per = {}
    reasons = {}
    for stage in ["CS", "VS", "PS", "MS", "ES", "GS"]:
        total = int(totals.get(stage, 0))
        tables_of = sorted((t for t in found.values() if t["stages"].get(stage) and not t["runtime"]), key=lambda t: t["mtime"])
        best = None
        for t in tables_of:
            if not total or sum(t["stages"][stage]["status"].values()) >= 0.9 * total:
                best = t
        rows = {}
        if best:
            rows = dict(best["stages"][stage]["rows"])
            for t in tables_of:
                if t["mtime"] > best["mtime"]:
                    rows.update(t["stages"][stage]["rows"])
        lifted = sum(1 for status, _ in rows.values() if status == "lifted")
        for status, r in rows.values():
            if status != "lifted":
                reasons[(stage, r)] = reasons.get((stage, r), 0) + 1
        markers = {}  # program -> marker, over every install table of the stage
        for t in tables_of:
            if t["installed"]:
                markers.update(t["markers"].get(stage, {}))
        per[stage] = (total, lifted, sum(1 for m in markers.values() if m in installed_files), sum(1 for m in markers.values() if m in compiled))
    # The shaders the game makes while it plays.
    rt_tables = [t for t in found.values() if t["runtime"]]
    rt = max(rt_tables, key=lambda t: t["mtime"]) if rt_tables else None
    rt_markers = [m for ms in rt["markers"].values() for m in ms.values()] if rt else []
    rt_lifted = sum(st["status"].get("lifted", 0) for st in rt["stages"].values()) if rt else 0
    rt_total = max(runtime_count or 0, rt["rows"] if rt else 0)
    if rt:
        for stage, st in rt["stages"].items():
            for r, n in st["reasons"].items():
                reasons[(stage, r)] = reasons.get((stage, r), 0) + n

    out = []
    now = datetime.datetime.now()
    title = f"{BOLD}{WHITE} PROJECT AMERICAS · SHADERS{RESET}"
    clock = f"{GREY}{now:%Y-%m-%d %H:%M:%S}{RESET} "
    out.append(pad(title, width - visible(clock)) + clock)
    out.append(f" {CYAN}1 Lifted{RESET} {GREY}= Xbox code turned into PC code{RESET}   {CYAN}2 Installed{RESET} {GREY}= where the game loads it"
               f"{RESET}   {CYAN}3 Compiled{RESET} {GREY}= built by your graphics driver, in the game{RESET}")
    out.append("")
    cols = [34, 9, 17, 17, 17]
    out.append(pad(f"{BOLD} Shaders", cols[0]) + pad("Total", cols[1], True) + "   " + pad("1 Lifted", cols[2]) + pad("2 Installed", cols[3]) +
               pad("3 Compiled", cols[4]) + "Progress" + RESET)
    out.append(GREY + " " + "─" * (width - 2) + RESET)

    def cell(n, total):
        f = share(n, total)
        c = colour_for(f)
        return pad(f"{c}{number(n):>7}{RESET} {GREY}{percent(f, 4)}{RESET}", cols[2])

    def row(label, total, lifted, installed, done, bold=False):
        overall = (share(lifted, total) + share(installed, total) + share(done, total)) / 3
        name = f"{BOLD} {label}{RESET}" if bold else f" {label}"
        tot = f"{BOLD}{number(total)}{RESET}" if bold else number(total)
        return (pad(name, cols[0]) + pad(tot, cols[1], True) + "   " + cell(lifted, total) + cell(installed, total) + cell(done, total) +
                bar(overall, 16, colour_for(overall)) + f" {percent(overall, 3)}")

    sums = [0, 0, 0, 0]
    for label, stages in ROWS:
        v = [sum(per[s][k] for s in stages) for k in range(4)]
        out.append(row(label, *v))
        sums = [a + b for a, b in zip(sums, v)]
    rv = [rt_total, rt_lifted, sum(1 for m in rt_markers if m in installed_files), sum(1 for m in rt_markers if m in compiled)]
    out.append(row(f"Made by the game while playing", *rv))
    sums = [a + b for a, b in zip(sums, rv)]
    out.append(GREY + " " + "─" * (width - 2) + RESET)
    out.append(row("All shaders", *sums, bold=True))
    out.append("")

    # The game's pipelines.
    # A game run, not the prebuild (the same program with --compile).
    running = any(name == "americas" and "--compile" not in args for name, args in (describe_process(cmd) for _, _, cmd in procs))
    g = game_state(os.path.join(root, "logs"), running)
    out.append(f"{BOLD} IN THE GAME{RESET}  {GREY}{g['name'] if g else 'no game run yet'}{RESET}")
    if g:
        crash = f"   {RED}crashed{RESET}" if g["crash"] else ""
        out.append(f"   frame {number(g['frame'])}, {number(g['storage'])} files loaded{crash}")
        made_c = g["compute"][0] if g["compute"] else 0
        refused_c = g["compute"][2] if g["compute"] else 0
        waiting_c = g["compute"][1] if g["compute"] else 0
        if g["graphics"]:
            made_g, refused_g, missing = g["graphics"]
        else:
            made_g, refused_g, missing = g["made_lines"][0], g["made_lines"][1], None
        red = lambda n: f"{RED if n else GREY}{number(n)}{RESET}"
        if g["made"]:
            parts, comp, fail = [], [], []
            for kind in ("compute", "graphics", "mesh"):
                if kind not in g["made"]:
                    continue
                done, asked, lib, now_, failed = g["made"][kind]
                parts.append(f"{GREEN}{number(done)}{RESET} of {number(asked)} {kind}")
                comp.append(f"{number(now_)} {kind}")
                fail.append(f"{red(failed)} {kind}")
            libs = sum(v[2] for v in g["made"].values())
            out.append("   Pipelines made:            " + ", ".join(parts))
            out.append("   Compiled by the driver:    " + ", ".join(comp) + f"   {GREY}(this run; {number(libs)} came from the library){RESET}")
            if g["now"]:
                out.append(f"   Compiling now:             {YELLOW}{g['now'][:110]}{RESET}")
            out.append("   Refused by the driver:     " + ", ".join(fail))
        else:
            out.append(f"   Pipelines compiled:        {GREEN}{number(made_g)}{RESET} graphics, {GREEN}{number(made_c)}{RESET} compute")
            out.append(f"   Refused by the driver:     {red(refused_g)} graphics, {red(refused_c)} compute")
        need = f"{red(missing)} shaders" if missing is not None else "—"
        out.append(f"   Missing a lifted shader:   {need}, {red(waiting_c)} compute pipelines waiting for one")
        sk = g["skips"]
        draws = sum(n for k, n in sk.items() if k.startswith("draw:") or k.startswith("lifted draw:"))
        mesh = sum(n for k, n in sk.items() if k.startswith("mesh draw:"))
        disp = sum(n for k, n in sk.items() if k.startswith("dispatch:") and "ray-tracing" not in k)
        rtx = sum(n for k, n in sk.items() if "ray-tracing" in k)
        out.append(f"   Skipped (no pipeline):     {red(draws)} draws, {red(mesh)} mesh draws, {red(disp)} dispatches"
                   f"   {GREY}(ray tracing off: {number(rtx)} skipped on purpose){RESET}")
    out.append("")

    # What works now.
    out.append(f"{BOLD} WORKING NOW{RESET}")
    job, recent = logjob.state()
    lifts = [cmd for _, _, cmd in procs if "am-shaders" in cmd.lower() and " lift " in f" {cmd} "]
    shown = False
    if job and not job["finished"]:
        alive = bool(lifts) or (time.time() - job["mtime"] < 60)
        stage = STAGE_ARG.get(job["wanted"].lower())
        total_job = int(totals.get(stage, 0)) if stage else job["containers"]
        speed = job["speed"]
        left = (total_job - job["done"]) / speed if speed > 0 and total_job else 0
        state = f"{GREEN}▶{RESET}" if alive else f"{RED}■ stopped{RESET}"
        if total_job:
            f = share(job["done"], total_job)
            progress = f"{number(job['done'])} of {number(total_job)}  {bar(f, 20, CYAN)} {percent(f, 3)}"
        else:
            progress = f"{number(job['done'])} shaders"
        speed_text = f"{speed * 60:.0f} a minute" if speed > 0 else "measuring speed"
        eta = f", about {duration(left)} left" if left else ""
        lifted_n = job["by_status"].get("lifted", 0)
        out.append(f"   {state} {BOLD}{what_lift(job['wanted'])}{RESET}  {progress}  {GREY}{speed_text}{eta}{RESET}")
        out.append(f"       {GREEN}{number(lifted_n)} lifted{RESET}, {RED}{number(job['done'] - lifted_n)} not{RESET}")
        shown = True
    for pid, made, cmd in procs:
        name, args = describe_process(cmd)
        low = cmd.lower()
        if name == "americas":
            continue  # IN THE GAME
        if name == "python" and ("shaders-dashboard" in low or "scripts" not in low):
            continue
        if job and not job["finished"] and name == "am-shaders" and " lift " in f" {args} " and "lift-install" in low and "lift-child" not in low:
            continue  # the lift above
        child = "lift-child" in low or "orca\\workspaces" in low or "orca/workspaces" in low
        m = re.match(r'(\w+)\s*"?([^"\s]*)', args)
        doing = name
        if name == "am-shaders" and m:
            verb, target = m.group(1), m.group(2)
            st = STAGE_ARG.get(target.lower())
            what = f"{STAGE_NAME[st]} shaders" if st else "a list of shaders" if target.startswith("@") else target
            doing = f"{'Lifting' if verb == 'lift' else verb.capitalize()} {what}".strip()
        elif name == "xbox-roundtrip":
            doing = "Checking lifted shaders (round trip)"
        who = f"{YELLOW}Child worker:{RESET} " if child else ""
        started = made.replace("T", " ")[-8:] if made else ""
        out.append(f"   {BLUE}●{RESET} {who}{BOLD}{doing}{RESET}  {GREY}since {started}, pid {pid}{RESET}")
        shown = True
    if not shown:
        out.append(f"   {GREY}nothing{RESET}")
    if not asked_at:
        out.append(f"   {GREY}(asking Windows what runs…){RESET}")
    out.append("")

    out.append(f"{BOLD} WHY SOME SHADERS ARE NOT LIFTED YET{RESET}  {GREY}(most common reasons){RESET}")
    top = sorted(reasons.items(), key=lambda kv: -kv[1])[:5]
    if not top:
        out.append(f"   {GREY}none{RESET}")
    for (stage, reason), n in top:
        out.append(f"   {number(n):>6}  {pad(STAGE_NAME.get(stage, stage), 9)} {GREY}{cut(reason, width - 24)}{RESET}")
    out.append("")

    out.append(f"{BOLD} LOG{RESET} {GREY}(logs\\work.log){RESET}")
    for l in recent:
        out.append(f"   {line_colour(l)}{cut(l, width - 4)}{RESET}")
    if plain:
        out = [ANSI.sub("", l) for l in out]
    return out


def enable_vt():
    if os.name != "nt":
        return
    try:
        k = ctypes.windll.kernel32
        h = k.GetStdHandle(-11)
        mode = ctypes.c_uint32()
        if k.GetConsoleMode(h, ctypes.byref(mode)):
            k.SetConsoleMode(h, mode.value | 0x0004)
    except (AttributeError, OSError):
        pass


def main():
    ap = argparse.ArgumentParser(description="The shader dashboard (lift, install, compile; the game's pipelines).")
    ap.add_argument("--root", default=r"C:\Project Americas")
    ap.add_argument("--once", action="store_true", help="one picture without colours, then exit")
    ap.add_argument("--every", type=float, default=2.0, help="seconds between pictures")
    args = ap.parse_args()
    try:
        sys.stdout.reconfigure(encoding="utf-8")
    except (AttributeError, ValueError):
        pass
    pool = concurrent.futures.ProcessPoolExecutor(max_workers=os.cpu_count() or 1)
    shaders = os.path.join(args.root, "cache", "shaders")
    tables = Tables(shaders, pool)
    background = Background(shaders)
    logjob = LogJob(os.path.join(args.root, "logs", "work.log"))
    if args.once:
        for _ in range(150):  # the process list and the game-made count once
            rows, at, rt = background.get()
            if at and rt is not None:
                break
            time.sleep(0.1)
        print("\n".join(picture(args.root, tables, background, logjob, 140, True)))
        pool.shutdown()
        return
    enable_vt()
    if os.name == "nt":
        os.system("title Project Americas: shaders")
    # A screen of its own (no scrollback: each picture replaces the last), cursor hidden.
    sys.stdout.write("\x1b[?1049h\x1b[?25l\x1b[2J")
    try:
        while True:
            size = shutil.get_terminal_size((140, 40))
            width = max(100, size.columns)
            lines = picture(args.root, tables, background, logjob, width, False)
            # Never wider or taller than the window (it would wrap or scroll).
            lines = [clip(l, size.columns - 1) for l in lines[: max(1, size.lines - 1)]]
            sys.stdout.write("\x1b[H" + "\n".join(l + "\x1b[K" for l in lines) + "\x1b[J")
            sys.stdout.flush()
            time.sleep(args.every)
    except KeyboardInterrupt:
        pass
    finally:
        sys.stdout.write(RESET + "\x1b[?25h\x1b[?1049l")
        sys.stdout.flush()
        pool.shutdown()


if __name__ == "__main__":
    main()
