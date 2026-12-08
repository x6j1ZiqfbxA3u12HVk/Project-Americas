# Memory gate for the decompile's long jobs (roundtrip.py, check.py, full lifts by hand): while the game runs
# (americas.exe without --compile), a job starts only when the free physical memory the system
# reports covers that job's measured peak (HANDOFF rule 4: sized by what the system reports, no
# fixed cap). Peaks are measured from each finished child process (its peak working set) and kept
# in <cache>\shaders\roundtrip\peaks.tsv by kind and name, so the next run knows them.
#
# A job with no measured peak takes the largest peak of its kind; with none at all it starts only
# when nothing else of ours is running (and is measured then).
import ctypes
import ctypes.wintypes as wt
import os
import subprocess
import sys
import time
from pathlib import Path

BELOW_NORMAL = 0x00004000
PEAKS = Path(r"C:\Project Americas\cache\shaders\roundtrip\peaks.tsv")

k32 = ctypes.WinDLL("kernel32", use_last_error=True)


class MEMORYSTATUSEX(ctypes.Structure):
    _fields_ = [("dwLength", wt.DWORD), ("dwMemoryLoad", wt.DWORD), ("ullTotalPhys", ctypes.c_uint64),
                ("ullAvailPhys", ctypes.c_uint64), ("ullTotalPageFile", ctypes.c_uint64),
                ("ullAvailPageFile", ctypes.c_uint64), ("ullTotalVirtual", ctypes.c_uint64),
                ("ullAvailVirtual", ctypes.c_uint64), ("ullAvailExtendedVirtual", ctypes.c_uint64)]


class PROCESS_MEMORY_COUNTERS(ctypes.Structure):
    _fields_ = [("cb", wt.DWORD), ("PageFaultCount", wt.DWORD), ("PeakWorkingSetSize", ctypes.c_size_t),
                ("WorkingSetSize", ctypes.c_size_t), ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
                ("QuotaPagedPoolUsage", ctypes.c_size_t), ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
                ("QuotaNonPagedPoolUsage", ctypes.c_size_t), ("PagefileUsage", ctypes.c_size_t),
                ("PeakPagefileUsage", ctypes.c_size_t)]


class PROCESSENTRY32W(ctypes.Structure):
    _fields_ = [("dwSize", wt.DWORD), ("cntUsage", wt.DWORD), ("th32ProcessID", wt.DWORD),
                ("th32DefaultHeapID", ctypes.c_size_t), ("th32ModuleID", wt.DWORD), ("cntThreads", wt.DWORD),
                ("th32ParentProcessID", wt.DWORD), ("pcPriClassBase", ctypes.c_long), ("dwFlags", wt.DWORD),
                ("szExeFile", ctypes.c_wchar * 260)]


k32.K32GetProcessMemoryInfo.argtypes = [wt.HANDLE, ctypes.POINTER(PROCESS_MEMORY_COUNTERS), wt.DWORD]
k32.CreateToolhelp32Snapshot.restype = wt.HANDLE
k32.Process32FirstW.argtypes = [wt.HANDLE, ctypes.POINTER(PROCESSENTRY32W)]
k32.Process32NextW.argtypes = [wt.HANDLE, ctypes.POINTER(PROCESSENTRY32W)]
k32.CloseHandle.argtypes = [wt.HANDLE]


def free_physical():
    m = MEMORYSTATUSEX()
    m.dwLength = ctypes.sizeof(m)
    k32.GlobalMemoryStatusEx(ctypes.byref(m))
    return m.ullAvailPhys


def process_memory(popen):
    # (working set, peak working set) of a child we started; (0, 0) when it cannot be read.
    c = PROCESS_MEMORY_COUNTERS()
    c.cb = ctypes.sizeof(c)
    if not k32.K32GetProcessMemoryInfo(wt.HANDLE(int(popen._handle)), ctypes.byref(c), c.cb):
        return 0, 0
    return c.WorkingSetSize, c.PeakWorkingSetSize


def _pids(exe):
    snap = k32.CreateToolhelp32Snapshot(2, 0)  # TH32CS_SNAPPROCESS
    out, e = [], PROCESSENTRY32W()
    e.dwSize = ctypes.sizeof(e)
    ok = k32.Process32FirstW(snap, ctypes.byref(e))
    while ok:
        if e.szExeFile.lower() == exe:
            out.append(e.th32ProcessID)
        ok = k32.Process32NextW(snap, ctypes.byref(e))
    k32.CloseHandle(snap)
    return out


_cmdlines = {}
_game = (0.0, False)


def game_running():
    # americas.exe without --compile (a prebuild is not the game). Checked at most every 5 s.
    global _game
    now = time.monotonic()
    if now - _game[0] < 5:
        return _game[1]
    running = False
    for pid in _pids("americas.exe"):
        if pid not in _cmdlines:
            r = subprocess.run(["powershell", "-NoProfile", "-Command",
                                f"(Get-CimInstance Win32_Process -Filter 'ProcessId={pid}').CommandLine"],
                               capture_output=True, text=True)
            _cmdlines[pid] = r.stdout
        if "--compile" not in _cmdlines[pid]:
            running = True
    _game = (now, running)
    return running


class Gate:
    """Decides when the next job may start, from the jobs of ours that run and the measured peaks."""

    def __init__(self, kind):
        self.kind = kind
        self.peaks = {}
        if PEAKS.exists():
            for line in PEAKS.read_text().splitlines():
                p = line.split("\t")
                if len(p) == 3 and p[0] == kind:
                    self.peaks[p[1]] = int(p[2])
        self.new = {}
        self.waiting_since = None

    def estimate(self, name):
        if name in self.peaks:
            return self.peaks[name]
        return max(self.peaks.values()) if self.peaks else None

    def may_start(self, name, running):
        # running: [(name, popen)] of our jobs in flight. Without the game: always.
        if not game_running():
            self.waiting_since = None
            return True
        est = self.estimate(name)
        if est is None:
            ok = not running
        else:
            # The jobs in flight that have not reached their peak yet still take that much.
            owed = 0
            for n, p in running:
                e = self.estimate(n) or 0
                owed += max(0, e - process_memory(p)[0])
            ok = free_physical() - owed >= est
        if not ok and self.waiting_since is None:
            self.waiting_since = time.monotonic()
            print(f"memory gate: the game runs; {name} waits for {(est or 0) / 2**30:.2f} GiB free "
                  f"(free {free_physical() / 2**30:.2f} GiB)", file=sys.stderr, flush=True)
        if ok:
            self.waiting_since = None
        return ok

    def measured(self, name, popen):
        peak = process_memory(popen)[1]
        if peak:
            self.peaks[name] = peak
            self.new[name] = peak

    def save(self):
        if not self.new:
            return
        rows = {}
        if PEAKS.exists():
            for line in PEAKS.read_text().splitlines():
                p = line.split("\t")
                if len(p) == 3:
                    rows[(p[0], p[1])] = p[2]
        for n, v in self.new.items():
            rows[(self.kind, n)] = str(v)
        PEAKS.parent.mkdir(parents=True, exist_ok=True)
        tmp = PEAKS.with_name(f"peaks.{os.getpid()}.tmp")
        tmp.write_text("".join(f"{k}\t{n}\t{v}\n" for (k, n), v in sorted(rows.items())))
        os.replace(tmp, PEAKS)
        self.new = {}


def run_gated(gate, name, cmd, **kw):
    # One child, started when the gate allows, its peak measured. Returns the CompletedProcess.
    while not gate.may_start(name, []):
        time.sleep(2)
    p = subprocess.Popen(cmd, **kw)
    out, err = p.communicate()
    gate.measured(name, p)
    gate.save()
    return subprocess.CompletedProcess(cmd, p.returncode, out, err)


if __name__ == "__main__":
    # python -I scripts\memgate.py <kind> <name> -- <command ...>: the command runs (below normal
    # priority, its output where ours goes) when the gate allows; its peak is measured and kept.
    argv = sys.argv[1:]
    if len(argv) < 4 or argv[2] != "--":
        sys.exit("usage: memgate.py <kind> <name> -- <command ...>")
    r = run_gated(Gate(argv[0]), argv[1], argv[3:], creationflags=BELOW_NORMAL)
    print(f"memgate: {argv[1]} exit {r.returncode}, peak {Gate(argv[0]).estimate(argv[1]) / 2**30:.2f} GiB", file=sys.stderr)
    sys.exit(r.returncode)
