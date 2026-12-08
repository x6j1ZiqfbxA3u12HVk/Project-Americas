"""The shader dashboard: a console page that shows how far the game's GPU programs are along.

Every program the game ships is console machine code. It goes through three steps before the
PC runs it:

  lift     console code back to DXIL, the PC's shader form, checked by DXC's validator
           (am-shaders lift; its table: <lift dir>\\lift.tsv)
  install  the checked DXIL put where the runtime loads it (am-shaders lift --install:
           <cache>\\shaders\\lifted\\<marker>.dxil)
  compile  the GPU driver turns the DXIL into this PC's machine code, when the game first uses
           the program (its pipeline: the runtime notes it in lifted\\compiled.tsv)

The page shows those steps for each kind of program, what runs now (lifts in logs\\work.log, with
speed and time left; other shader tools and the game by process), why programs are not lifted
yet, and the log's last lines. It redraws every two seconds; it only reads files.

  start "Shaders" python -I scripts\\shaders-dashboard.py [--root "C:\\Project Americas"]
  python -I scripts\\shaders-dashboard.py --once      (one picture, no colours: for logs)
"""

import argparse
import concurrent.futures
import ctypes
import datetime
import json
import os
import re
import shutil
import subprocess
import sys
import threading
import time

# The console's kinds of programs (survey.json's stage names), in the order the page lists them.
STAGES = [
    ("CS", "Compute"),
    ("VS", "Vertex"),
    ("PS", "Pixel"),
    ("MS", "Mesh (primitive)"),
    ("ES", "Geometry, vertex part"),
    ("GS", "Geometry"),
]
STAGE_ARG = {"cs": "CS", "vs": "VS", "ps": "PS", "ms": "MS", "es": "ES", "gs": "GS"}

RESET, BOLD, DIM = "\x1b[0m", "\x1b[1m", "\x1b[2m"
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


def bar(fraction, width, colour):
    fraction = max(0.0, min(1.0, fraction))
    full = int(round(fraction * width))
    return colour + "█" * full + GREY + "░" * (width - full) + RESET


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
                    st = stages.setdefault(stage, {"status": {}, "reasons": {}, "lifted": []})
                    st["status"][status] = st["status"].get(status, 0) + 1
                    if status == "lifted":
                        st["lifted"].append(name)
                    else:
                        message = parts[3] if len(parts) > 3 else ""
                        reason = re.sub(r"\(dword \d+\)|\b0x[0-9a-f]+\b|\b\d+\b", "#", message).strip() or status
                        reason = status + ": " + reason
                        st["reasons"][reason] = st["reasons"].get(reason, 0) + 1
        except OSError:
            return None
        installed = os.path.basename(os.path.dirname(path)) == "lift-install" or os.path.basename(
            os.path.dirname(os.path.dirname(path))) == "lift-install"
        markers = {}
        if installed:
            folder = os.path.dirname(path)
            names = [(stage, n) for stage, st in stages.items() for n in st["lifted"]]
            files = [os.path.join(folder, n + ".game.bin") for _, n in names]
            chunk = max(1, len(files) // (4 * (os.cpu_count() or 1)) + 1)
            groups = [files[i:i + chunk] for i in range(0, len(files), chunk)]
            found = []
            for part in self.pool.map(read_markers, groups):
                found.extend(part)
            for (stage, _), m in zip(names, found):
                if m:
                    markers.setdefault(stage, []).append(m)  # one a program (programs in several containers share one)
        return {"stages": stages, "markers": markers, "mtime": os.path.getmtime(path), "installed": installed}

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


class Processes:
    """Shader tools and the game running now, asked of Windows every few seconds (a thread)."""

    def __init__(self):
        self.lock = threading.Lock()
        self.rows = []
        self.at = 0.0
        threading.Thread(target=self.loop, daemon=True).start()

    def loop(self):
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

    def get(self):
        with self.lock:
            return list(self.rows), self.at


class LogJob:
    """The newest lift in logs\\work.log: its start line and the program lines after it."""

    def __init__(self, path):
        self.path = path
        self.samples = []  # (time, programs done) for the speed
        self.start_key = None

    def read_tail(self, size=4 << 20):
        try:
            with open(self.path, "rb") as f:
                f.seek(0, os.SEEK_END)
                end = f.tell()
                f.seek(max(0, end - size))
                data = f.read()
            return data.decode("utf-8", errors="replace").splitlines(), os.path.getmtime(self.path)
        except OSError:
            return [], 0

    def state(self):
        lines, mtime = self.read_tail()
        start = None
        for i in range(len(lines) - 1, -1, -1):
            if lines[i].startswith("lift start "):
                start = i
                break
        job = None
        if start is not None:
            after = lines[start + 1:]
            done = sum(1 for l in after if PROGRAM_LINE.match(l))
            by_status = {}
            last = ""
            for l in after:
                m = PROGRAM_LINE.match(l)
                if m:
                    by_status[m.group(3)] = by_status.get(m.group(3), 0) + 1
                    last = l
            finished = any(re.match(r"^\d+ programs:", l) for l in after)
            head = lines[start][len("lift start "):]
            wanted = head.split(":", 1)[0].strip()
            key = (head, start - len(lines))
            if key != self.start_key:
                self.start_key = key
                self.samples = []
            now = time.time()
            self.samples.append((now, done))
            self.samples = [s for s in self.samples if now - s[0] <= 120]
            job = {"head": head, "wanted": wanted, "done": done, "by_status": by_status, "last": last, "finished": finished,
                   "speed": self.speed(), "mtime": mtime}
        recent = [l for l in lines[-200:] if l.strip()][-6:]
        return job, recent

    def speed(self):
        if len(self.samples) < 2:
            return 0.0
        (t0, n0), (t1, n1) = self.samples[0], self.samples[-1]
        return (n1 - n0) / (t1 - t0) if t1 > t0 else 0.0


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


def picture(root, tables, processes, logjob, width, plain):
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
    # Each kind's programs as its newest install table lists them (their markers, one a program).
    stage_programs = {}
    for t in sorted(found.values(), key=lambda t: t["mtime"]):
        stage_programs.update(t["markers"])

    out = []
    now = datetime.datetime.now()
    title = f"{BOLD}{WHITE} PROJECT AMERICAS · GPU PROGRAMS{RESET}"
    clock = f"{GREY}{now:%Y-%m-%d %H:%M:%S}{RESET} "
    out.append(pad(title, width - visible(clock)) + clock)
    out.append(f" {GREY}console code{RESET} ─▶ {CYAN}LIFT{RESET} {GREY}to DXIL, checked by DXC{RESET} ─▶ {CYAN}INSTALL{RESET} "
               f"{GREY}where the game loads it{RESET} ─▶ {CYAN}COMPILE{RESET} {GREY}by the GPU driver, at first use{RESET}")
    out.append("")
    cols = [28, 9, 22, 22, 22]
    head = (pad(f"{BOLD} Kind", cols[0]) + pad("Programs", cols[1], True) + "   " + pad("Lifted", cols[2]) + pad("Installed", cols[3]) +
            pad("Compiled", cols[4]) + "Overall" + RESET)
    out.append(head)
    out.append(GREY + " " + "─" * (width - 2) + RESET)
    sums = {"total": 0, "lifted": 0, "installed": 0, "compiled": 0}
    reasons = {}
    sources = []
    for stage, label in STAGES:
        total = int(totals.get(stage, 0))
        # The newest full lift of this kind (a table holding at least 90 % of its programs).
        best = None
        for path, t in found.items():
            st = t["stages"].get(stage)
            if not st:
                continue
            rows = sum(st["status"].values())
            if total and rows < 0.9 * total:
                continue
            if best is None or t["mtime"] > best[1]["mtime"]:
                best = (path, t)
        lifted = best[1]["stages"][stage]["status"].get("lifted", 0) if best else 0
        if best:
            for r, n in best[1]["stages"][stage]["reasons"].items():
                reasons[(stage, r)] = n
            sources.append(f"{stage} {os.path.basename(os.path.dirname(best[0]))} "
                           f"{datetime.datetime.fromtimestamp(best[1]['mtime']):%m-%d %H:%M}")
        programs = stage_programs.get(stage, [])
        installed = sum(1 for m in programs if m in installed_files)
        done = sum(1 for m in programs if m in compiled)
        overall = (share(lifted, total) + share(installed, total) + share(done, total)) / 3

        def cell(n):
            f = share(n, total)
            c = colour_for(f)
            return pad(f"{c}{number(n):>7}{RESET} {f * 100:5.1f}% {bar(f, 6, c)}", 22)

        name = f" {label} {GREY}{stage}{RESET}"
        out.append(pad(name, cols[0]) + pad(number(total), cols[1], True) + "   " + cell(lifted) + cell(installed) + cell(done) +
                   bar(overall, 10, colour_for(overall)) + f" {overall * 100:3.0f}%")
        sums["total"] += total
        sums["lifted"] += lifted
        sums["installed"] += installed
        sums["compiled"] += done
    out.append(GREY + " " + "─" * (width - 2) + RESET)
    total = sums["total"]
    overall = (share(sums["lifted"], total) + share(sums["installed"], total) + share(sums["compiled"], total)) / 3

    def total_cell(n):
        f = share(n, total)
        return pad(f"{BOLD}{number(n):>7}{RESET} {f * 100:5.1f}% {bar(f, 6, colour_for(f))}", 22)

    out.append(pad(f"{BOLD} Total{RESET}", cols[0]) + pad(f"{BOLD}{number(total)}{RESET}", cols[1], True) + "   " + total_cell(sums["lifted"]) +
               total_cell(sums["installed"]) + total_cell(sums["compiled"]) + bar(overall, 10, colour_for(overall)) + f" {overall * 100:3.0f}%")
    out.append(f" {GREY}from: {', '.join(sources) if sources else 'no lift tables yet'}; installed files: {number(len(installed_files))}; "
               f"compiled noted: {number(len(compiled))}{RESET}")
    out.append("")

    # What runs now.
    out.append(f"{BOLD} RUNNING NOW{RESET}")
    job, recent = logjob.state()
    rows, asked_at = processes.get()
    lifts = [(pid, made, cmd) for pid, made, cmd in rows if "am-shaders" in cmd.lower()]
    shown = False
    if job and not job["finished"]:
        alive = any("lift" in cmd for _, _, cmd in lifts) or (time.time() - job["mtime"] < 60)
        stage = STAGE_ARG.get(job["wanted"].lower())
        total_job = int(totals.get(stage, 0)) if stage else 0
        speed = job["speed"]
        left = (total_job - job["done"]) / speed if speed > 0 and total_job else 0
        state = f"{GREEN}▶{RESET}" if alive else f"{RED}■ stopped{RESET}"
        if total_job:
            f = share(job["done"], total_job)
            progress = f"{number(job['done'])} / {number(total_job)}  {f * 100:4.1f}% {bar(f, 20, CYAN)}"
        else:
            progress = f"{number(job['done'])} programs"
        speed_text = f"{speed * 60:6.1f} a min" if speed > 0 else "  measuring"
        eta = f"  about {duration(left)} left" if left else ""
        lifted_n = job["by_status"].get("lifted", 0)
        out.append(f"  {state} {BOLD}lift {job['wanted']}{RESET} {GREY}(work.log){RESET}  {progress}  {GREY}{speed_text}{eta}{RESET}")
        out.append(f"      {GREEN}{number(lifted_n)} lifted{RESET}, {RED}{number(job['done'] - lifted_n)} not{RESET}   "
                   f"{GREY}{cut(job['last'], width - 30)}{RESET}")
        shown = True
    for pid, made, cmd in rows:
        name, args = describe_process(cmd)
        low = cmd.lower()
        if name == "python" and ("shaders-dashboard" in low or "scripts" not in low):
            continue
        if job and not job["finished"] and name == "am-shaders" and "lift" in args and "lift-child" not in low and "lift-install" in low:
            continue  # the lift above
        who = "child worker" if ("lift-child" in low or "orca\\workspaces" in low or "orca/workspaces" in low) else ""
        if name == "americas":
            who = "the game"
        started = made.replace("T", " ")[-8:] if made else ""
        tag = f"{YELLOW}{who}{RESET} " if who else ""
        out.append(f"  {BLUE}●{RESET} {tag}{BOLD}{name}{RESET} {cut(args, width - 40 - len(who))} {GREY}pid {pid}, since {started}{RESET}")
        shown = True
    if not shown:
        out.append(f"  {GREY}nothing{RESET}")
    if not asked_at:
        out.append(f"  {GREY}(asking Windows for processes…){RESET}")
    out.append("")

    # Why programs are not lifted yet.
    out.append(f"{BOLD} NOT LIFTED YET, MOST COMMON REASONS{RESET}")
    top = sorted(reasons.items(), key=lambda kv: -kv[1])[:6]
    if not top:
        out.append(f"  {GREY}none{RESET}")
    for (stage, reason), n in top:
        out.append(f"  {number(n):>6}  {GREY}{stage}{RESET}  {cut(reason, width - 18)}")
    out.append("")

    out.append(f"{BOLD} LOG{RESET} {GREY}(logs\\work.log){RESET}")
    for l in recent:
        out.append(f"  {line_colour(l)}{cut(l, width - 4)}{RESET}")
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
    ap = argparse.ArgumentParser(description="The shader dashboard (lift, install, compile).")
    ap.add_argument("--root", default=r"C:\Project Americas")
    ap.add_argument("--once", action="store_true", help="one picture without colours, then exit")
    ap.add_argument("--every", type=float, default=2.0, help="seconds between pictures")
    args = ap.parse_args()
    try:
        sys.stdout.reconfigure(encoding="utf-8")
    except (AttributeError, ValueError):
        pass
    pool = concurrent.futures.ProcessPoolExecutor(max_workers=os.cpu_count() or 1)
    tables = Tables(os.path.join(args.root, "cache", "shaders"), pool)
    processes = Processes()
    logjob = LogJob(os.path.join(args.root, "logs", "work.log"))
    if args.once:
        for _ in range(100):  # the process list once
            if processes.get()[1]:
                break
            time.sleep(0.1)
        width = 140
        print("\n".join(picture(args.root, tables, processes, logjob, width, True)))
        pool.shutdown()
        return
    enable_vt()
    if os.name == "nt":
        os.system("title Project Americas: GPU programs")
    sys.stdout.write("\x1b[?25l\x1b[2J")
    try:
        while True:
            width = max(100, shutil.get_terminal_size((140, 40)).columns)
            lines = picture(args.root, tables, processes, logjob, width, False)
            sys.stdout.write("\x1b[H" + "\n".join(l + "\x1b[K" for l in lines) + "\x1b[J")
            sys.stdout.flush()
            time.sleep(args.every)
    except KeyboardInterrupt:
        pass
    finally:
        sys.stdout.write(RESET + "\x1b[?25h\n")
        pool.shutdown()


if __name__ == "__main__":
    main()
