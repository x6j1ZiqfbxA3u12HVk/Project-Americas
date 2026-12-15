"""The shader dashboard: one console page for every shader the game uses, and its pipelines.

Every shader the game has is Xbox machine code. Three steps make it run on this PC:

  1 Lift     Xbox code turned back into PC shader code (DXIL), checked by DXC's validator
             (am-shaders lift; its table: <lift dir>\\lift.tsv)
  2 Install  the PC code put where the game loads it (am-shaders lift --install:
             <cache>\\shaders\\lifted\\<marker>.dxil)
  3 Compile  the graphics driver builds it into a pipeline (the runtime notes each in
             lifted\\compiled.tsv with the write time of the DXIL it compiled: a program counts as
             compiled only while that same file is installed; a re-lift makes it count again only
             once its new code is compiled)

The table counts the shaders that ship with the game (survey.json) and those the game makes while
it plays (<cache>\\shaders\\runtime\\*.dxbc, lifted into lift-install\\runtime). A stage being
lifted now shows that lift's progress in its row. Below: the game's pipelines in the running or
last game run, what works now (the lift in logs\\work.log, shader tools by process), why shaders
are not lifted yet, and the log's last lines.

Cheap by design: processes from the Windows API (no PowerShell), every log followed from where it
was last read (only new bytes), the lifted folder scanned every 30 s, the lift tables parsed only
when they change, and the console written only when the picture changed.

  powershell -NoProfile -ExecutionPolicy Bypass -File scripts\\shaders-dashboard.ps1
  python -I scripts\\shaders-dashboard.py --once      (one picture, no colours: for logs)
"""

import argparse
import concurrent.futures
import ctypes
import ctypes.wintypes as wt
import datetime
import glob
import json
import os
import re
import shutil
import sys
import time

ROWS = [
    ("Compute shaders", ["CS"]),
    ("Vertex shaders", ["VS"]),
    ("Pixel shaders", ["PS"]),
    ("Mesh shaders", ["MS"]),
    ("Geometry shaders", ["ES", "GS"]),
]
STAGES = ["CS", "VS", "PS", "MS", "ES", "GS"]
STAGE_NAME = {"CS": "compute", "VS": "vertex", "PS": "pixel", "MS": "mesh", "ES": "geometry", "GS": "geometry"}
STAGE_ARG = {"cs": "CS", "vs": "VS", "ps": "PS", "ms": "MS", "es": "ES", "gs": "GS"}

RESET, BOLD = "\x1b[0m", "\x1b[1m"
RED, GREEN, YELLOW, BLUE, CYAN, GREY, WHITE = "\x1b[31m", "\x1b[32m", "\x1b[33m", "\x1b[34m", "\x1b[36m", "\x1b[90m", "\x1b[97m"
ANSI = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]")
PROGRAM_LINE = re.compile(r"^lift (CS|VS|PS|MS|ES|GS)\s+(\S+)\s+(.+?)\s+([0-9.]+) s")
WATCHED = {"am-shaders.exe", "americas.exe", "xbox-roundtrip.exe", "python.exe"}


# --- Text ------------------------------------------------------------------------------------------

def visible(s):
    return len(ANSI.sub("", s))


def pad(s, width, right=False):
    gap = max(0, width - visible(s))
    return (" " * gap + s) if right else (s + " " * gap)


def cut(s, width):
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
    """Whole percent, rounded down: 100 % only when nothing is missing (user, 2026-12-08)."""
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


def duration(seconds):
    seconds = int(seconds)
    if seconds < 90:
        return f"{seconds} s"
    if seconds < 5400:
        return f"{seconds // 60} min"
    return f"{seconds // 3600} h {seconds % 3600 // 60:02d} min"


# --- Files, read from where they were last read ----------------------------------------------------

class Follow:
    """A growing text file's new whole lines at each call. A file that shrank or was made anew
    (a new run's run.log) starts over: `fresh` says so. The first read starts `start_tail` bytes
    before the end (0: the whole file)."""

    def __init__(self, path, start_tail=0):
        self.path, self.start_tail = path, start_tail
        self.offset, self.key, self.rest = None, None, b""

    def new_lines(self):
        try:
            st = os.stat(self.path)
        except OSError:
            self.offset, self.key, self.rest = None, None, b""
            return [], True
        key = st.st_ctime_ns
        fresh = False
        if self.offset is None or key != self.key or st.st_size < self.offset:
            fresh = True
            self.key, self.rest = key, b""
            self.offset = max(0, st.st_size - self.start_tail) if self.start_tail else 0
        if st.st_size == self.offset:
            return [], fresh
        try:
            with open(self.path, "rb") as f:
                f.seek(self.offset)
                data = f.read(st.st_size - self.offset)
        except OSError:
            return [], fresh
        self.offset += len(data)
        data = self.rest + data
        cut_at = data.rfind(b"\n")
        if cut_at < 0:
            self.rest = data
            return [], fresh
        self.rest = data[cut_at + 1:]
        text = data[:cut_at].decode("utf-8", errors="replace")
        return text.split("\n"), fresh


# --- Processes, from the Windows API ---------------------------------------------------------------

class PROCESSENTRY32W(ctypes.Structure):
    _fields_ = [("dwSize", wt.DWORD), ("cntUsage", wt.DWORD), ("th32ProcessID", wt.DWORD), ("th32DefaultHeapID", ctypes.c_void_p),
                ("th32ModuleID", wt.DWORD), ("cntThreads", wt.DWORD), ("th32ParentProcessID", wt.DWORD), ("pcPriClassBase", ctypes.c_long),
                ("dwFlags", wt.DWORD), ("szExeFile", ctypes.c_wchar * 260)]


class Processes:
    """The watched processes (pid, start, command line): names from a Toolhelp snapshot, each
    process's command line and start asked once (they never change)."""

    def __init__(self):
        self.known = {}  # pid -> (name, start text, command line)
        self.ok = os.name == "nt"
        if self.ok:
            self.k32 = ctypes.WinDLL("kernel32", use_last_error=True)
            self.ntdll = ctypes.WinDLL("ntdll")
            self.k32.CreateToolhelp32Snapshot.restype = wt.HANDLE
            self.k32.OpenProcess.restype = wt.HANDLE

    def details(self, pid):
        h = self.k32.OpenProcess(0x1000, False, pid)  # PROCESS_QUERY_LIMITED_INFORMATION
        if not h:
            return "", ""
        try:
            cmd = ""
            size = wt.ULONG(0)
            buf = ctypes.create_string_buffer(65536)
            # ProcessCommandLineInformation (60): a UNICODE_STRING, its text after it.
            if self.ntdll.NtQueryInformationProcess(wt.HANDLE(h), 60, buf, len(buf), ctypes.byref(size)) == 0:
                length = ctypes.c_ushort.from_buffer(buf, 0).value
                address = ctypes.c_void_p.from_buffer(buf, 8 if ctypes.sizeof(ctypes.c_void_p) == 8 else 4).value
                if address and length:
                    cmd = ctypes.wstring_at(address, length // 2)
            times = [wt.FILETIME() for _ in range(4)]
            start = ""
            if self.k32.GetProcessTimes(wt.HANDLE(h), *[ctypes.byref(t) for t in times]):
                ticks = (times[0].dwHighDateTime << 32) | times[0].dwLowDateTime
                start = datetime.datetime.fromtimestamp(ticks / 1e7 - 11644473600).strftime("%H:%M:%S")
            return start, cmd
        finally:
            self.k32.CloseHandle(wt.HANDLE(h))

    def list(self):
        if not self.ok:
            return []
        snap = self.k32.CreateToolhelp32Snapshot(2, 0)  # TH32CS_SNAPPROCESS
        if not snap or snap == wt.HANDLE(-1).value:
            return []
        alive = {}
        try:
            e = PROCESSENTRY32W()
            e.dwSize = ctypes.sizeof(e)
            more = self.k32.Process32FirstW(wt.HANDLE(snap), ctypes.byref(e))
            while more:
                name = e.szExeFile.lower()
                if name in WATCHED:
                    alive[e.th32ProcessID] = name
                more = self.k32.Process32NextW(wt.HANDLE(snap), ctypes.byref(e))
        finally:
            self.k32.CloseHandle(wt.HANDLE(snap))
        self.known = {pid: v for pid, v in self.known.items() if pid in alive and v[0] == alive[pid]}
        for pid, name in alive.items():
            if pid not in self.known:
                start, cmd = self.details(pid)
                self.known[pid] = (name, start, cmd)
        return [(pid, start, cmd) for pid, (_, start, cmd) in sorted(self.known.items()) if cmd]


# --- Lift tables, installed and compiled programs --------------------------------------------------

def read_marker(path):
    try:
        with open(path, "rb") as f:
            head = f.read(24)
        return head.hex() if len(head) == 24 else ""
    except OSError:
        return ""


class Tables:
    """The lifts' tables (lift.tsv), parsed again only when one changes. A program's marker (the
    first 24 bytes of its .game.bin) is read once for the dashboard's life."""

    def __init__(self, shaders):
        self.shaders = shaders
        self.seen = {}  # path -> (mtime, size, parsed)
        self.markers = {}  # .game.bin path -> marker
        self.pool = concurrent.futures.ThreadPoolExecutor(max_workers=8)
        self.paths_at, self.paths_cache = 0.0, []

    def paths(self):
        """The lift tables: looked for every 2 minutes (a new lift folder is rare; a table's own
        changes are seen at every look by its stat)."""
        if time.time() - self.paths_at < 120 and self.paths_at:
            return self.paths_cache
        out = []
        try:
            with os.scandir(self.shaders) as it:
                for e in it:
                    if not e.name.startswith("lift") or not e.is_dir():
                        continue
                    t = os.path.join(e.path, "lift.tsv")
                    if os.path.exists(t):
                        out.append(t)
                    if e.name == "lift-install":
                        with os.scandir(e.path) as sub:
                            for s2 in sub:
                                t2 = os.path.join(s2.path, "lift.tsv")
                                if s2.is_dir() and os.path.exists(t2):
                                    out.append(t2)
        except OSError:
            pass
        self.paths_at, self.paths_cache = time.time(), out
        return out

    def parse(self, path):
        stages = {}
        try:
            with open(path, encoding="utf-8", errors="replace") as f:
                next(f, None)
                for line in f:
                    parts = line.rstrip("\n").split("\t")
                    if len(parts) < 3:
                        continue
                    name, stage, status = parts[0], parts[1], parts[2]
                    st = stages.setdefault(stage, {"status": {}, "rows": {}})
                    st["status"][status] = st["status"].get(status, 0) + 1
                    reason = ""
                    if status != "lifted":
                        message = parts[3] if len(parts) > 3 else ""
                        reason = re.sub(r"\(dword \d+\)|\b0x[0-9a-f]+\b|\b\d+\b", "#", message).strip() or status
                        reason = re.sub(r"^dword #:\s*", "", reason)
                    st["rows"][name] = (status, reason)
        except OSError:
            return None
        folder = os.path.dirname(path)
        installed = os.path.basename(folder) == "lift-install" or os.path.basename(os.path.dirname(folder)) == "lift-install"
        runtime = installed and os.path.basename(folder) == "runtime"
        markers = {}
        if installed:
            names = [(stage, n) for stage, st in stages.items() for n, (status, _) in st["rows"].items() if status == "lifted"]
            files = [os.path.join(folder, n + ".game.bin") for _, n in names]
            missing = [f for f in files if f not in self.markers]
            for f, m in zip(missing, self.pool.map(read_marker, missing)):
                self.markers[f] = m
            for (stage, n), f in zip(names, files):
                if self.markers.get(f):
                    markers.setdefault(stage, {})[n] = self.markers[f]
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
            if not known or known[0] != st.st_mtime_ns or known[1] != st.st_size:
                parsed = self.parse(p)
                if parsed is None:
                    continue
                self.seen[p] = (st.st_mtime_ns, st.st_size, parsed)
            out[p] = self.seen[p][2]
        return out


class Lifted:
    """The installed programs (<marker>.dxil -> its last write, ns) every 30 s, and the compiled
    ones (compiled.tsv, followed): marker -> the write time of the DXIL compiled (0: not known,
    a line from before the runtime wrote it)."""

    def __init__(self, folder):
        self.folder = folder
        self.files, self.at = {}, 0.0
        self.compiled = {}
        self.read_once = False
        self.version = 0  # counts changes of `files` or `compiled`: the counts made again only then
        self.follow = Follow(os.path.join(folder, "compiled.tsv"))

    def update(self):
        if time.time() - self.at >= 30 or not self.at:
            files = {}
            try:
                with os.scandir(self.folder) as it:
                    for e in it:
                        if e.name.endswith(".dxil"):
                            files[e.name[:-5]] = e.stat().st_mtime_ns
            except OSError:
                pass
            if files != self.files:
                self.version += 1
            self.files, self.at = files, time.time()
        lines, fresh = self.follow.new_lines()
        live = self.read_once and not fresh  # lines written since the last look
        if fresh:
            self.compiled = {}
        for l in lines:
            parts = l.rstrip("\r").split("\t")
            if not parts or not parts[0]:
                continue
            stamp = int(parts[2]) if len(parts) > 2 and parts[2].isdigit() else 0
            if not stamp and live:
                # A line of a runtime from before the stamps, written just now: the DXIL there now
                # is the one it compiled.
                try:
                    stamp = os.stat(os.path.join(self.folder, parts[0] + ".dxil")).st_mtime_ns
                except OSError:
                    stamp = 0
            self.compiled[parts[0]] = stamp
        if lines or fresh:
            self.version += 1
        self.read_once = True

    def is_compiled(self, marker):
        stamp = self.compiled.get(marker)
        return stamp is not None and stamp != 0 and stamp == self.files.get(marker)


# --- The lift in work.log --------------------------------------------------------------------------

class LogJob:
    """The newest lift in logs\\work.log (followed): its start, the programs done, its speed."""

    def __init__(self, path):
        self.follow = Follow(path, 4 << 20)
        self.job = None
        self.recent = []
        self.samples = []

    def update(self):
        lines, fresh = self.follow.new_lines()
        if fresh:
            self.job, self.recent = None, []
        for l in lines:
            l = l.rstrip("\r")
            if l.strip():
                self.recent.append(l)
            if l.startswith("lift start "):
                head = l[len("lift start "):]
                m = re.search(r": (\d+) containers", head)
                self.job = {"head": head, "wanted": head.split(":", 1)[0].strip(), "done": 0, "lifted": 0, "finished": False,
                            "containers": int(m.group(1)) if m else 0, "at": time.time()}
                self.samples = []
                continue
            if not self.job:
                continue
            m = PROGRAM_LINE.match(l)
            if m:
                self.job["done"] += 1
                if m.group(3) == "lifted":
                    self.job["lifted"] += 1
            elif re.match(r"^\d+ programs:", l):
                self.job["finished"] = True
        self.recent = self.recent[-6:]
        if self.job:
            now = time.time()
            self.samples.append((now, self.job["done"]))
            self.samples = [s for s in self.samples if now - s[0] <= 120]
            self.job["mtime"] = os.path.getmtime(self.follow.path) if os.path.exists(self.follow.path) else 0
        return self.job, self.recent

    def speed(self):
        if len(self.samples) < 2:
            return 0.0
        (t0, n0), (t1, n1) = self.samples[0], self.samples[-1]
        return (n1 - n0) / (t1 - t0) if t1 > t0 else 0.0


# --- The game's run log ----------------------------------------------------------------------------

def new_game():
    return {"frame": 0, "storage": 0, "compute": None, "graphics": None, "skips": {}, "crash": "", "made_lines": [0, 0], "made": None,
            "now": ""}


def take_game_line(s, l):
    if l.startswith("pipelines being made: "):
        made = {}
        # "N not made: device lost": creations after the device was lost (every one fails then), no refusal.
        for kind, done, asked, lib, now_, failed, lost in re.findall(
                r"(compute|graphics|mesh) pipelines (\d+) of (\d+) \((\d+) from the library, (\d+) compiled now, (\d+) failed"
                r"(?:, (\d+) not made: device lost)?\)", l):
            made[kind] = tuple(int(x or 0) for x in (done, asked, lib, now_, failed, lost))
        if made:
            s["made"] = made
            m = re.search(r"; now: (.*)$", l)
            s["now"] = m.group(1).strip() if m else ""
        return
    if l.startswith("frame "):
        m = re.match(r"frame (\d+): ", l)
        if m:
            s["frame"] = max(s["frame"], int(m.group(1)))
        m = re.match(r"frame \d+: compute pipelines (\d+) made, (\d+) not precompiled, (\d+) refused, of (\d+) queued", l)
        if m:
            s["compute"] = tuple(int(x) for x in m.groups())
            return
        m = re.match(r"frame \d+: lifted pipelines: graphics (\d+) made, (\d+) refused; programs not lifted (\d+)", l)
        if m:
            s["graphics"] = tuple(int(x) for x in m.groups())
            return
        m = re.match(r"frame \d+: skipped so far: (.*)", l)
        if m:
            skips = {}
            for item in m.group(1).split("; "):
                mm = re.match(r"(.*) (\d+)$", item.strip())
                if mm:
                    skips[mm.group(1)] = int(mm.group(2))
            s["skips"] = skips
        return
    if l.startswith("gpu: lifted pipeline for "):
        s["made_lines"][0 if ": made" in l else 1] += 1
    elif l.startswith("dstorage: "):
        m = re.match(r"dstorage: (\d+) requests so far", l)
        if m:
            s["storage"] = int(m.group(1))
    elif l.startswith("crash: exception"):
        s["crash"] = l


class Game:
    """The running run's log followed (logs\\run.log), else the newest kept run log parsed once."""

    def __init__(self, logs):
        self.logs = logs
        self.live = Follow(os.path.join(logs, "run.log"))
        self.live_state = new_game()
        self.kept_key, self.kept_state, self.kept_name = None, None, ""
        self.newest, self.listed_at = None, 0.0

    def state(self, running):
        if running:
            lines, fresh = self.live.new_lines()
            if fresh:
                self.live_state = new_game()
            for l in lines:
                take_game_line(self.live_state, l.rstrip("\r"))
            return "running now", self.live_state
        if time.time() - self.listed_at >= 10 or not self.newest:
            kept = glob.glob(os.path.join(self.logs, "run-*.txt"))
            self.newest = max(kept, key=os.path.getmtime) if kept else None
            self.listed_at = time.time()
        if not self.newest:
            return "no game run yet", None
        path = self.newest
        key = (path, os.path.getmtime(path))
        if key != self.kept_key:
            s = new_game()
            follow = Follow(path, 8 << 20)
            for l in follow.new_lines()[0]:
                take_game_line(s, l.rstrip("\r"))
            stem = os.path.basename(path)[4:-4]
            self.kept_key, self.kept_state = key, s
            self.kept_name = f"last run: {stem[10:] or stem}, ended {datetime.datetime.fromtimestamp(key[1]):%m-%d %H:%M}"
        return self.kept_name, self.kept_state


# --- The picture -----------------------------------------------------------------------------------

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
    m = re.match(r'\s*"([^"]+)"\s*(.*)|\s*(\S+)\s*(.*)', cmd)
    exe, args = (m.group(1), m.group(2)) if m and m.group(1) else ((m.group(3), m.group(4)) if m else (cmd, ""))
    name = os.path.basename(exe)
    if name.lower() == "python.exe":
        args = re.sub(r"^-I\s+", "", args)
    return name.lower().replace(".exe", ""), args


def what_lift(wanted):
    stage = STAGE_ARG.get(wanted.lower())
    if stage:
        return f"Lifting {STAGE_NAME[stage]} shaders"
    if wanted.startswith("@"):
        return "Lifting a list of shaders"
    return f"Lifting {wanted}"


class Dashboard:
    def __init__(self, root):
        self.root = root
        self.shaders = os.path.join(root, "cache", "shaders")
        self.tables = Tables(self.shaders)
        self.lifted = Lifted(os.path.join(self.shaders, "lifted"))
        self.logjob = LogJob(os.path.join(root, "logs", "work.log"))
        self.game = Game(os.path.join(root, "logs"))
        self.processes = Processes()
        self.totals, self.totals_key = {}, None
        self.runtime_count, self.runtime_at = 0, 0.0
        self.counts_key, self.counts = None, None

    def survey(self):
        path = os.path.join(self.shaders, "survey.json")
        try:
            key = os.path.getmtime(path)
        except OSError:
            return {}
        if key != self.totals_key:
            try:
                with open(path, encoding="utf-8") as f:
                    self.totals = json.load(f).get("stages", {})
            except (OSError, ValueError):
                self.totals = {}
            self.totals_key = key
        return self.totals

    def game_made(self):
        if time.time() - self.runtime_at >= 60 or not self.runtime_at:
            n = 0
            try:
                with os.scandir(os.path.join(self.shaders, "runtime")) as it:
                    n = sum(1 for e in it if e.name.endswith(".dxbc"))
            except OSError:
                pass
            self.runtime_count, self.runtime_at = n, time.time()
        return self.runtime_count

    def picture(self, width, plain):
        totals = self.survey()
        found = self.tables.all()
        self.lifted.update()
        files, is_compiled = self.lifted.files, self.lifted.is_compiled
        procs = self.processes.list()
        job, recent = self.logjob.update()
        lifting = job if job and not job["finished"] else None
        lifting_stage = STAGE_ARG.get(lifting["wanted"].lower()) if lifting else None

        key = (tuple(sorted((p, v[0], v[1]) for p, v in self.tables.seen.items())), self.lifted.version, self.game_made(),
               tuple(sorted(totals.items())))
        if key != self.counts_key:
            self.counts_key, self.counts = key, self.count(found, totals, files, is_compiled)
        per, reasons, rt_total, rt_lifted, rt_installed, rt_compiled = self.counts
        return self.draw(width, plain, totals, per, reasons, rt_total, rt_lifted, rt_installed, rt_compiled, procs, job, recent, lifting,
                         lifting_stage, files)

    def count(self, found, totals, files, is_compiled):
        # Per stage: lifted from the newest table holding at least 90 % of its shaders, with later
        # (smaller) lifts of that stage over it; installed and compiled over every install table.
        per, reasons = {}, {}
        for stage in STAGES:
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
            markers = {}
            for t in tables_of:
                if t["installed"]:
                    markers.update(t["markers"].get(stage, {}))
            per[stage] = (total, lifted, sum(1 for m in markers.values() if m in files), sum(1 for m in markers.values() if is_compiled(m)))
        rt_tables = [t for t in found.values() if t["runtime"]]
        rt = max(rt_tables, key=lambda t: t["mtime"]) if rt_tables else None
        rt_markers = [m for ms in rt["markers"].values() for m in ms.values()] if rt else []
        rt_lifted = sum(st["status"].get("lifted", 0) for st in rt["stages"].values()) if rt else 0
        rt_total = max(self.game_made(), rt["rows"] if rt else 0)
        if rt:
            for stage, st in rt["stages"].items():
                for status, r in st["rows"].values():
                    if status != "lifted":
                        reasons[(stage, r)] = reasons.get((stage, r), 0) + 1
        return (per, reasons, rt_total, rt_lifted, sum(1 for m in rt_markers if m in files), sum(1 for m in rt_markers if is_compiled(m)))

    def draw(self, width, plain, totals, per, reasons, rt_total, rt_lifted, rt_installed, rt_compiled, procs, job, recent, lifting,
             lifting_stage, files):
        out = []
        now = datetime.datetime.now()
        title = f"{BOLD}{WHITE} PROJECT AMERICAS · SHADERS{RESET}"
        clock = f"{GREY}{now:%Y-%m-%d %H:%M}{RESET} "
        out.append(pad(title, width - visible(clock)) + clock)
        out.append(f" {CYAN}1 Lifted{RESET} {GREY}= Xbox code turned into PC code{RESET}   {CYAN}2 Installed{RESET} {GREY}= where the game loads it"
                   f"{RESET}   {CYAN}3 Compiled{RESET} {GREY}= the installed code built by your graphics driver{RESET}")
        out.append("")
        cols = [26, 9, 17, 17, 17]
        out.append(pad(f"{BOLD} Shaders", cols[0]) + pad("Total", cols[1], True) + "   " + pad("1 Lifted", cols[2]) + pad("2 Installed", cols[3]) +
                   pad("3 Compiled", cols[4]) + "Progress" + RESET)
        out.append(GREY + " " + "─" * (width - 2) + RESET)

        def cell(n, total):
            f = share(n, total)
            return pad(f"{colour_for(f)}{number(n):>7}{RESET} {GREY}{percent(f, 4)}{RESET}", cols[2])

        def row(label, total, lifted, installed, done, stages=(), bold=False):
            name = f"{BOLD} {label}{RESET}" if bold else f" {label}"
            tot = f"{BOLD}{number(total)}{RESET}" if bold else number(total)
            line = pad(name, cols[0]) + pad(tot, cols[1], True) + "   " + cell(lifted, total) + cell(installed, total) + cell(done, total)
            if lifting_stage and lifting_stage in stages:
                f = share(lifting["done"], total)
                return line + f"{CYAN}lifting now{RESET} " + bar(f, 12, CYAN) + f" {number(lifting['done'])} of {number(total)}"
            overall = (share(lifted, total) + share(installed, total) + share(done, total)) / 3
            return line + bar(overall, 16, colour_for(overall)) + f" {percent(overall, 3)}"

        sums = [0, 0, 0, 0]
        for label, stages in ROWS:
            v = [sum(per[s][k] for s in stages) for k in range(4)]
            out.append(row(label, *v, stages=stages))
            sums = [a + b for a, b in zip(sums, v)]
        rv = [rt_total, rt_lifted, rt_installed, rt_compiled]
        out.append(row("Made while playing", *rv))
        sums = [a + b for a, b in zip(sums, rv)]
        out.append(GREY + " " + "─" * (width - 2) + RESET)
        out.append(row("All shaders", *sums, bold=True))
        out.append("")

        described = [(pid, start, cmd, *describe_process(cmd)) for pid, start, cmd in procs]
        running = any(name == "americas" and "--compile" not in args for _, _, _, name, args in described)
        gname, g = self.game.state(running)
        out.append(f"{BOLD} IN THE GAME{RESET}  {GREY}{gname}{RESET}")
        if g:
            crash = f"   {RED}crashed{RESET}" if g["crash"] else ""
            out.append(f"   frame {number(g['frame'])}, {number(g['storage'])} files loaded{crash}")
            red = lambda n: f"{RED if n else GREY}{number(n)}{RESET}"
            if g["made"]:
                parts, comp, fail, lost_ = [], [], [], []
                for kind in ("compute", "graphics", "mesh"):
                    if kind not in g["made"]:
                        continue
                    done, asked, lib, now_, failed, lost = g["made"][kind]
                    parts.append(f"{GREEN}{number(done)}{RESET} of {number(asked)} {kind}")
                    comp.append(f"{number(now_)} {kind}")
                    fail.append(f"{red(failed)} {kind}")
                    if lost:
                        lost_.append(f"{number(lost)} {kind}")
                libs = sum(v[2] for v in g["made"].values())
                out.append("   Pipelines made:            " + ", ".join(parts))
                out.append("   Compiled by the driver:    " + ", ".join(comp) + f"   {GREY}(this run; {number(libs)} came from the library){RESET}")
                if g["now"] and running:
                    out.append(f"   Compiling now:             {YELLOW}{g['now'][:110]}{RESET}")
                out.append("   Refused by the driver:     " + ", ".join(fail))
                if lost_:
                    out.append(f"   Not made, device lost:     {YELLOW}" + ", ".join(lost_) + f"{RESET}")
            else:
                made_g = g["graphics"][0] if g["graphics"] else g["made_lines"][0]
                refused_g = g["graphics"][1] if g["graphics"] else g["made_lines"][1]
                made_c = g["compute"][0] if g["compute"] else 0
                refused_c = g["compute"][2] if g["compute"] else 0
                out.append(f"   Pipelines compiled:        {GREEN}{number(made_g)}{RESET} graphics, {GREEN}{number(made_c)}{RESET} compute")
                out.append(f"   Refused by the driver:     {red(refused_g)} graphics, {red(refused_c)} compute")
            missing = g["graphics"][2] if g["graphics"] else None
            waiting_c = g["compute"][1] if g["compute"] else 0
            need = f"{red(missing)} shaders" if missing is not None else "—"
            out.append(f"   Missing a lifted shader:   {need}, {red(waiting_c)} compute pipelines waiting for one")
            sk = g["skips"]
            draws = sum(n for k, n in sk.items() if k.startswith("draw:") or k.startswith("lifted draw:"))
            mesh = sum(n for k, n in sk.items() if k.startswith("mesh draw:"))
            disp = sum(n for k, n in sk.items() if (k.startswith("dispatch:") or k.startswith("lifted dispatch:")) and "ray-tracing" not in k)
            out.append(f"   Skipped (no pipeline):     {red(draws)} draws, {red(mesh)} mesh draws, {red(disp)} dispatches")
        out.append("")

        out.append(f"{BOLD} WORKING NOW{RESET}")
        shown = False
        if lifting:
            alive = any(name == "am-shaders" and " lift " in f" {args} " for _, _, _, name, args in described) or time.time() - lifting["mtime"] < 60
            stage = lifting_stage
            total_job = int(totals.get(stage, 0)) if stage else lifting["containers"]
            speed = self.logjob.speed()
            left = (total_job - lifting["done"]) / speed if speed > 0 and total_job else 0
            state = f"{GREEN}▶{RESET}" if alive else f"{RED}■ stopped{RESET}"
            if total_job:
                f = share(lifting["done"], total_job)
                progress = f"{number(lifting['done'])} of {number(total_job)}  {bar(f, 20, CYAN)} {percent(f, 3)}"
            else:
                progress = f"{number(lifting['done'])} shaders"
            speed_text = f"{speed * 60:.0f} a minute" if speed > 0 else "measuring speed"
            eta = f", about {duration(left)} left" if left else ""
            out.append(f"   {state} {BOLD}{what_lift(lifting['wanted'])}{RESET}  {progress}  {GREY}{speed_text}{eta}{RESET}")
            out.append(f"       {GREEN}{number(lifting['lifted'])} lifted{RESET}, {RED}{number(lifting['done'] - lifting['lifted'])} not{RESET}")
            shown = True
        compiles = [args for _, _, _, name, args in described if name == "americas" and "--compile" in args]
        if compiles:
            out.append(f"   {BLUE}●{RESET} {BOLD}Compiling shaders for the driver (prebuild){RESET}  {GREY}{len(compiles)} process(es){RESET}")
            shown = True
        for pid, start, cmd, name, args in described:
            low = cmd.lower()
            if name == "americas":
                continue
            if name == "python" and ("shaders-dashboard" in low or "scripts" not in low):
                continue
            if lifting and name == "am-shaders" and " lift " in f" {args} ":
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
            elif name == "python":
                doing = "Python: " + os.path.basename(args.split()[0]) if args.split() else "Python"
            who = f"{YELLOW}Child worker:{RESET} " if child else ""
            out.append(f"   {BLUE}●{RESET} {who}{BOLD}{doing}{RESET}  {GREY}since {start}, pid {pid}{RESET}")
            shown = True
        if not shown:
            out.append(f"   {GREY}nothing{RESET}")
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
    ap.add_argument("--every", type=float, default=2.0, help="seconds between looks")
    args = ap.parse_args()
    try:
        sys.stdout.reconfigure(encoding="utf-8")
    except (AttributeError, ValueError):
        pass
    board = Dashboard(args.root)
    if args.once:
        print("\n".join(board.picture(140, True)))
        return
    enable_vt()
    if os.name == "nt":
        os.system("title Project Americas: shaders")
    sys.stdout.write("\x1b[?1049h\x1b[?25l\x1b[2J")
    last = None
    try:
        while True:
            size = shutil.get_terminal_size((140, 40))
            width = max(100, size.columns)
            lines = board.picture(width, False)
            lines = [clip(l, size.columns - 1) for l in lines[: max(1, size.lines - 1)]]
            picture = (size.columns, size.lines, lines)
            if picture != last:  # the console written only when something changed
                sys.stdout.write("\x1b[H" + "\n".join(l + "\x1b[K" for l in lines) + "\x1b[J")
                sys.stdout.flush()
                last = picture
            time.sleep(args.every)
    except KeyboardInterrupt:
        pass
    finally:
        sys.stdout.write(RESET + "\x1b[?25h\x1b[?1049l")
        sys.stdout.flush()


if __name__ == "__main__":
    main()
