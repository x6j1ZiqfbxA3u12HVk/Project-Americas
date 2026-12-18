"""Turns a game-run log into a short report: threads, queues, the queue timeline, pipelines,
device loss, render targets. Every section says "none" when the log has no data for it.

usage: python -I scripts\\analyze-run.py <log> [<log> ...] [--map <americas_rt.map; default: <log>.map, else bin's>]
           [--sections threads,queues,timeline,pipelines,device,targets] [--from-frame N] [--top N] [--full]

<log>: C:\\Project Americas\\logs\\run-*.txt or logs\\run.log (a run still going is read as far as written).
What feeds each section:
  threads    sample: lines (AMERICAS_SAMPLE=10); frames named through the map (scripts\\symbolize.py),
             the wait's kind read from the call instruction before the frame in americas_rt.dll
  queues     "not met, let go", "held its queue ... let go" (with the held-queue dump), "a present ran"
  timeline   trace: lines (AMERICAS_TRACE_FRAMES=<frame> or auto)
  pipelines  "draws skipped ... (reason)", "a dispatch waits", gpu timing: (AMERICAS_GPU_TIMING=1)
  device     the device-lost line and its DRED summary
  targets    targets: target-... lines (AMERICAS_DUMP_TARGETS=1 or a traced world frame)
The sections run side by side in a process pool over all cores (one task per log and section).
"""
import argparse
import collections
import concurrent.futures
import ctypes
import os
import re
import struct
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # python -I leaves the script's folder out
sys.dont_write_bytecode = True  # no __pycache__ in scripts\
import symbolize  # noqa: E402

DEFAULT_MAP = r'C:\Project Americas\build\release\bin\americas_rt.map'
SECTIONS = ('threads', 'queues', 'timeline', 'pipelines', 'device', 'targets')
TITLES = {
    'threads': '1. Threads (sample:)',
    'queues': '2. Queues (waits let go)',
    'timeline': '3. The queue timeline (trace:)',
    'pipelines': '4. Pipelines',
    'device': '5. Device loss',
    'targets': '6. Targets',
}
QUEUE_TYPES = {0: 'direct', 1: 'bundle', 2: 'compute', 3: 'copy'}


# ---------------------------------------------------------------- reading the log

def read_lines(path, from_frame):
    """(the log's lines without newlines, how many were skipped); with from_frame, from the first "frame N:" line with N >= it."""
    with open(path, encoding='utf-8', errors='replace') as f:
        lines = f.read().split('\n')
    if from_frame is not None:
        rx = re.compile(r'^frame (\d+):')
        for i, line in enumerate(lines):
            m = rx.match(line)
            if m and int(m.group(1)) >= from_frame:
                return lines[i:], i
        return [], len(lines)
    return lines, 0


def qtype(t):
    return '%s (type %d)' % (QUEUE_TYPES.get(t, '?'), t) if t is not None else 'type ?'


def qid(text):
    """A queue or list pointer as the dumps print it (lowercase hex without leading zeros)."""
    return '%x' % int(text, 16)


def clip(items, top, full, what='more'):
    if full or len(items) <= top:
        return items
    return items[:top] + ['  ... %d %s (--full shows all)' % (len(items) - top, what)]


# ---------------------------------------------------------------- 1. threads

class Image:
    """americas_rt.dll's sections and imports: which function a call instruction calls."""

    def __init__(self, path):
        with open(path, 'rb') as f:
            self.data = data = f.read()
        pe = struct.unpack_from('<I', data, 0x3C)[0]
        count = struct.unpack_from('<H', data, pe + 6)[0]
        optional_size = struct.unpack_from('<H', data, pe + 20)[0]
        optional = pe + 24
        import_rva = struct.unpack_from('<I', data, optional + 112 + 8)[0]
        table = optional + optional_size
        self.sections = []
        for i in range(count):
            vsize, va, raw_size, raw = struct.unpack_from('<IIII', data, table + 40 * i + 8)
            self.sections.append((va, max(vsize, raw_size), raw, raw_size))
        self.imports = {}
        at = self.offset(import_rva)
        while at is not None:
            lookup, _, _, name_rva, first = struct.unpack_from('<IIIII', data, at)
            if not first:
                break
            dll = self.text(name_rva)
            thunks = lookup or first
            for i in range(65536):
                o = self.offset(thunks + 8 * i)
                v = struct.unpack_from('<Q', data, o)[0] if o is not None else 0
                if not v:
                    break
                self.imports[first + 8 * i] = ('%s#%d' % (dll, v & 0xFFFF)) if v >> 63 else self.text((v & 0x7FFFFFFF) + 2)
            at += 20

    def offset(self, rva):
        for va, size, raw, raw_size in self.sections:
            if va <= rva < va + size:
                return raw + rva - va if rva - va < raw_size else None
        return None

    def text(self, rva):
        o = self.offset(rva)
        if o is None:
            return '?'
        return self.data[o:self.data.index(b'\0', o)].decode('ascii', 'replace')

    def read(self, rva, n):
        o = self.offset(rva)
        return self.data[o:o + n] if o is not None else b''

    def call_before(self, ret):
        """What the call ending at return address `ret` calls: ('import', name), ('direct', rva), ('indirect', None),
        or ('none', None) when no call instruction ends there (the DLL is not the build that ran)."""
        b = self.read(ret - 8, 8)
        if len(b) < 8:
            return 'none', None
        if b[2] == 0xFF and b[3] == 0x15:  # call [rip+disp32]: an import, or the control-flow guard's pointer
            slot = ret + int.from_bytes(b[4:8], 'little', signed=True)
            return ('import', self.imports[slot]) if slot in self.imports else ('indirect', None)
        if b[3] == 0xE8:
            return 'direct', ret + int.from_bytes(b[4:8], 'little', signed=True)
        for length in (2, 3, 4, 6, 7):  # FF /2: call through a register or memory (a REX prefix before it changes nothing here)
            start = 8 - length
            if b[start] != 0xFF:
                continue
            m = b[start + 1]
            mod, reg, rm = m >> 6, (m >> 3) & 7, m & 7
            if reg != 2:
                continue
            size = 2 + (1 if rm == 4 and mod != 3 else 0) + {0: 4 if rm == 5 else 0, 1: 1, 2: 4, 3: 0}[mod]
            if size == length:
                return 'indirect', None
        return 'none', None


_undecorate = None


def readable(mangled):
    """A map symbol as a short C++ name (Windows' own UnDecorateSymbolName, name only)."""
    global _undecorate
    if _undecorate is None:
        try:
            f = ctypes.WinDLL('dbghelp').UnDecorateSymbolName
            f.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_uint32, ctypes.c_uint32]
            f.restype = ctypes.c_uint32
            _undecorate = f
        except (OSError, AttributeError):
            _undecorate = False
    s = mangled
    if _undecorate and mangled.startswith('?'):
        buf = ctypes.create_string_buffer(4096)
        if _undecorate(mangled.encode('ascii', 'replace'), buf, 4096, 0x1000):  # UNDNAME_NAME_ONLY
            s = buf.value.decode('ascii', 'replace')
    s = s.replace("`anonymous namespace'::", '').replace('am::rt::', '')
    s = re.sub(r"`\d+'::", '', s)
    s = s.replace('`', '').replace("'", '')
    while len(s) > 90:  # template arguments, innermost first (lambdas stay)
        t = re.sub(r'<(?!lambda_)[^<>\x01]*>', '\x01', s, count=1)
        if t == s:
            break
        s = t
    return s.replace('\x01', '<..>')


# The system call a wait ends in, by the import our frame called.
WAIT_KINDS = [
    (('_Mtx_lock', '_Mtx_trylock'), 'std::mutex'),
    (('_Cnd_wait', '_Cnd_timedwait'), 'std::condition_variable'),
    (('SleepConditionVariableSRW', 'SleepConditionVariableCS'), 'condition variable'),
    (('AcquireSRWLockExclusive', 'AcquireSRWLockShared'), 'SRWLock'),
    (('EnterCriticalSection',), 'critical section'),
    (('WaitForSingleObject', 'WaitForSingleObjectEx'), 'WaitForSingleObject'),
    (('WaitForMultipleObjects', 'WaitForMultipleObjectsEx'), 'WaitForMultipleObjects'),
    (('WaitOnAddress',), 'WaitOnAddress'),
    (('GetQueuedCompletionStatus', 'GetQueuedCompletionStatusEx'), 'I/O completion port'),
    (('Sleep', 'SleepEx', '_Thrd_sleep', '_Thrd_sleep_for', '_Thrd_yield', 'SwitchToThread'), 'sleep'),
    (('_Thrd_join',), 'thread join'),
]
FAULT_HANDLERS = ('on_access_violation', 'commit_on_fault')
_FRAME = re.compile(r'americas_rt\.dll\+0x([0-9a-f]+)')


class Namer:
    def __init__(self, map_path):
        self.names = symbolize.MapNames(map_path)
        dll = os.path.splitext(map_path)[0] + '.dll'
        try:
            self.image = Image(dll)
        except (OSError, struct.error, ValueError):
            self.image = None
        self.cache = {}

    def frame(self, rva):
        if rva not in self.cache:
            found = self.names.lookup(rva)
            self.cache[rva] = (readable(found[0]), found[1]) if found else ('?', rva)
        return self.cache[rva]

    def place(self, text):
        """A sample place with our frames named."""
        waiting, frames = parse_place(text)
        parts = []
        for k, (where, rva) in enumerate(frames):
            if where != 'rt':
                parts.append(where)
                continue
            fn, off = self.frame(rva)
            s = ('%s+0x%x' % (fn, off)).replace('>::operator()+', '>+')
            if self.image and (waiting or k) and self.image.call_before(rva)[0] == 'none':
                s += ' (?)'  # a return address that follows no call: this DLL is not the build that ran
            parts.append(s)
        kept = [p for p in parts if not p.startswith(('std::invoke<', 'std::thread::_Invoke<'))]
        return (text.split(' ', 1)[0] + ' ' if waiting else '') + ' < '.join(kept or parts)

    def check(self, places):
        """(return addresses of ours that follow a call instruction, all of them): is this DLL the build that ran?"""
        if not self.image:
            return None
        ok = total = 0
        seen = set()
        for text in places:
            waiting, frames = parse_place(text)
            for k, (where, rva) in enumerate(frames):
                if where != 'rt' or (k == 0 and not waiting) or rva in seen:  # a running thread's leaf is no return address
                    continue
                seen.add(rva)
                total += 1
                ok += self.image.call_before(rva)[0] != 'none'
        return ok, total

    def wait_kind(self, frames):
        """What a wait place waits on: from the call before its first frame and the frames' names."""
        kind = None
        if frames and frames[0][0] == 'rt' and self.image:
            how, what = self.image.call_before(frames[0][1])
            if how == 'import' and what:
                kind = next((k + ' (' + what + ')' for names, k in WAIT_KINDS if what in names), 'a system call (' + what + ')')
            elif how == 'direct':
                fn = self.frame(what)[0]
                low = fn.lower()
                kind = ('std::condition_variable (' + fn + ')' if 'condition_variable' in low else
                        'std::mutex (' + fn + ')' if 'mutex' in low else 'calls ' + fn)
            elif how == 'indirect':
                kind = 'an indirect call (a function pointer or virtual call)'
            else:
                kind = '? (no call instruction before this frame: not the build that ran)'
        names = [self.frame(rva)[0] for where, rva in frames if where == 'rt']
        handler = next((n for n in names if any(h in n for h in FAULT_HANDLERS)), None)
        if handler:
            kind = (kind + ', ' if kind else '') + 'in our page-fault handler (' + handler + ')'
        return kind


def parse_place(text):
    """(waiting, frames): frames as ('rt', rva) for ours, (module text, None) for others."""
    waiting = text.startswith('ntdll.dll ') or text.startswith('win32u.dll ') or text in ('ntdll.dll', 'win32u.dll')
    body = text.split(' ', 1)[1] if waiting and ' ' in text else ('' if waiting else text)
    frames = []
    for part in [p.strip() for p in body.split(' < ') if p.strip()]:
        m = _FRAME.fullmatch(part)
        frames.append(('rt', int(m.group(1), 16)) if m else (part, None))
    return waiting, frames


def section_threads(lines, opt):
    window = re.compile(r'^sample: the last (\d+) s, threads by samples')
    thread = re.compile(r'^sample: (\S.*): (\d+) of (\d+) running(?:;.*)?$')
    place = re.compile(r'^sample:\s+([\d.]+)% (.*)$')
    running_head = re.compile(r'^sample-running: the last \d+ s: (\d+) running samples of (\d+)')
    running_line = re.compile(r'^sample-running: (\d+) (.*)$')
    windows, seconds = 0, 0
    groups = collections.OrderedDict()  # label -> stats
    current, seen = None, collections.Counter()
    running = collections.Counter()  # function (and caller) -> running samples, all threads
    running_total = rounds = 0       # rounds: samples of the thread sampled most in each window
    window_rounds = 0
    for line in lines:
        if line.startswith('sample-running:'):
            m = running_head.match(line)
            if m:
                running_total += int(m.group(1))
                rounds += window_rounds
                continue
            m = running_line.match(line)
            if m:
                running[m.group(2).strip()] += int(m.group(1))
            continue
        if not line.startswith('sample:'):
            continue
        m = window.match(line)
        if m:
            windows += 1
            seconds += int(m.group(1))
            seen = collections.Counter()
            current = None
            window_rounds = 0
            continue
        m = place.match(line)
        if m and current is not None:
            count = float(m.group(1)) * current['last_samples'] / 100.0
            current['places'][m.group(2).strip()] += count
            continue
        m = thread.match(line)
        if m:
            label = m.group(1)
            seen[label] += 1
            g = groups.setdefault(label, {'samples': 0, 'running': 0, 'places': collections.Counter(), 'instances': 0})
            g['samples'] += int(m.group(3))
            g['running'] += int(m.group(2))
            g['last_samples'] = int(m.group(3))
            g['instances'] = max(g['instances'], seen[label])
            window_rounds = max(window_rounds, int(m.group(3)))
            current = g
    if not groups:
        return ['none']
    namer = Namer(opt['map'])
    out = ['%d sampler windows (%d s); %d thread labels. Threads sharing a label are counted together (xN: how many).'
           % (windows, seconds, len(groups))]
    map_time = os.path.getmtime(opt['map'])
    checked = namer.check(p for g in groups.values() for p in g['places'])
    built = '%s, %s' % (opt['map'], time.strftime('%m-%d %H:%M', time.localtime(map_time)))
    if checked and checked[1]:
        ok, total = checked
        if ok * 10 >= total * 9:
            out.append('Build check: %d of %d return addresses of ours follow a call in americas_rt.dll (built %s): names match this run.'
                       % (ok, total, built))
        else:
            out.append('WARNING: only %d of %d return addresses of ours follow a call in americas_rt.dll (built %s): '
                       'that DLL and map are not the build this run used. Frames marked (?) and their wait kinds are wrong '
                       '(about 2%% of wrong ones pass by chance); unmarked ones lie in code that did not move. '
                       'Give --map the map of the build that ran.' % (ok, total, built))
    elif map_time > opt['log_time']:
        out.append('warning: the map was built after this log ended (%s): names may be off.' % built)

    def label_of(label, g):
        return label + (' x%d' % g['instances'] if g['instances'] > 1 else '')

    # Busiest threads.
    out.append('')
    out.append('Busiest threads (running = samples not in a system call):')
    order = sorted(groups.items(), key=lambda kv: -kv[1]['running'])
    rows = []
    for label, g in order:
        run = 100.0 * g['running'] / g['samples'] if g['samples'] else 0
        rows.append('  %-30s running %5.1f%%  waiting %5.1f%%  (%d samples)' % (label_of(label, g), run, 100 - run, g['samples']))
        for text, n in g['places'].most_common(3):
            rows.append('      %5.1f%% %s' % (100.0 * n / g['samples'], namer.place(text)))
    out += clip(rows, opt['top'] * 4, opt['full'], 'lines')

    # The CPU's time: running samples of all threads by the function they ran in (builds from
    # 2026-12-14 on: "sample-running:" lines). Cores: samples over the windows' sampling rounds.
    if running_total and rounds:
        def fn_name(part):
            m = _FRAME.fullmatch(part.strip())
            if not m:
                return part.strip()
            fn, off = namer.frame(int(m.group(1), 16))
            return fn if off == 0 else '%s+0x%x' % (fn, off)
        named = collections.Counter()
        for key, n in running.items():
            named[' < '.join(fn_name(p) for p in key.split(' < '))] += n
        out.append('')
        out.append('Where the CPU runs (all threads, by function; %.2f cores busy on average, %d running samples in %d rounds):'
                   % (running_total / rounds, running_total, rounds))
        rows = ['  %5.1f%%  %.3f cores  %s' % (100.0 * n / running_total, n / rounds, key) for key, n in named.most_common()]
        out += clip(rows, opt['top'] * 4, opt['full'], 'functions')

    # Waits grouped by place: the first frame outside the system (where the thread called the wait).
    waits = collections.OrderedDict()
    for label, g in groups.items():
        for text, n in g['places'].items():
            waiting, frames = parse_place(text)
            if not waiting:
                continue
            if frames and frames[0][0] == 'rt':
                key = namer.place('ntdll.dll americas_rt.dll+0x%x' % frames[0][1]).split(' ', 1)[1]
            elif frames:
                key = frames[0][0]
            else:
                key = '(system code only)'
            w = waits.setdefault(key, {'samples': 0.0, 'threads': collections.Counter(), 'stacks': collections.Counter(),
                                       'frames': frames, 'ours': any(f[0] == 'rt' for f in frames)})
            w['samples'] += n
            w['threads'][label_of(label, g)] += n
            w['stacks'][text] += n
    out.append('')
    out.append('Where threads wait (grouped by the frame that called the system; ours first):')
    rows = []
    for key, w in sorted(waits.items(), key=lambda kv: (not kv[1]['ours'], -kv[1]['samples'])):
        kind = namer.wait_kind(w['frames'])
        threads = ', '.join('%s %d' % (t, round(n)) for t, n in w['threads'].most_common(6))
        more = len(w['threads']) - 6
        rows.append('  %s  [%d samples, %d threads]%s' % (key, round(w['samples']), len(w['threads']), ('  waits on: ' + kind) if kind else ''))
        rows.append('      threads: %s%s' % (threads, ' +%d' % more if more > 0 else ''))
        for text, _ in w['stacks'].most_common(2):
            rows.append('      stack: %s' % namer.place(text))
    out += clip(rows, opt['top'] * 4, opt['full'], 'lines')
    return out


# ---------------------------------------------------------------- 2. queues

HELD = re.compile(r"^d3d12x: a list's wait held its queue (\d+) ms: let go \(list ([0-9a-f]+)(?: \(open\))? part (\d+) of (\d+)"
                  r"(?: waits at 0x([0-9a-f]+) \(comparison (\d+), reference (\d+), now (\d+)\))?\)")
DUMP = re.compile(r'^\s+queue ([0-9a-f]+) \(type (\d+)\):(.*)$')
DUMP_OP = re.compile(r'\[(?:execute (\d+) lists(?:: list ([0-9a-f]+)(?: \(open\))? part (\d+) of (\d+)'
                     r'(?: waits at 0x([0-9a-f]+) \(comparison \d+, reference (\d+), now (\d+)\))?)?'
                     r'|signal (\d+)|wait fence for (\d+), issued (\d+))\]')
UNMET = re.compile(r'^gpu: a list waits for the value at 0x([0-9a-f]+) \(comparison (\d+), reference (\d+), now (\d+); ([^)]*)\): not met, let go(.*)$')
WRITER = re.compile(r'value (\d+) recorded (never|\d+ ms ago) in list ([0-9a-f]+)(?:( \(reset since\))|: closed (never|\d+ ms ago), '
                    r'executed (never|\d+ ms ago)(?: \(held, (never|\d+ ms ago)\))?, submitted (never|\d+ ms ago) \((\d+) parts\))')
PRESENT_RAN = re.compile(r'^d3d12x: a present ran what its queues held: (\d+) waits passed unmet \((\d+) so far\)')
FENCE_WAIT = re.compile(r'^d3d12x: a queue waits for fence value (\d+) \(issued (\d+)\): not met in 10 s, let go')
FRAME_TOTALS = re.compile(r'^frame (\d+): .*list waits let go (\d+);.*taken by held queues (\d+)')


def ms_ago(text):
    return None if text in (None, 'never') else int(text.split()[0])


def writer_state(w):
    if w is None:
        return 'no list of ours recorded that value', 'none recorded'
    if w['reset']:
        return 'list %s was reset since (its value never landed?)' % w['list'], 'reset since'
    if w['executed'] is None:
        return 'list %s (closed %s) not executed by the game yet' % (w['list'], 'never' if w['closed'] is None else '%d ms ago' % w['closed']), \
            'not executed by the game yet'
    if w['held'] is not None:
        sub = 'submitted %d parts' % w['parts'] if w['submitted'] is not None else 'none of it submitted'
        return 'list %s executed %d ms ago, held by us since %d ms ago (%s)' % (w['list'], w['executed'], w['held'], sub), 'held in our queue'
    if w['submitted'] is None:
        return 'list %s executed %d ms ago, not submitted' % (w['list'], w['executed']), 'executed, not submitted'
    return 'list %s executed %d ms ago, submitted %d ms ago (%d held parts sent): given to the GPU, value not landed' % (
        w['list'], w['executed'], w['submitted'], w['parts']), 'submitted, not landed'


def section_queues(lines, opt):
    snapshot, snapshot_at = {}, -10**9  # queue -> {'type', 'busy', 'ops'}
    events = []  # unmet waits
    held_lines = []
    presents, present_total, fence_waits, totals = 0, None, [], None
    pending_held = None  # the last "held its queue" line, for the unmet line after it
    i = 0
    while i < len(lines):
        line = lines[i]
        m = HELD.match(line)
        if m:
            h = {'line': i + 1, 'ms': int(m.group(1)), 'list': m.group(2), 'part': int(m.group(3)), 'parts': int(m.group(4)),
                 'address': m.group(5), 'reference': int(m.group(7)) if m.group(7) else None, 'now': int(m.group(8)) if m.group(8) else None}
            snap = {}
            j = i + 1
            while j < len(lines):
                d = DUMP.match(lines[j])
                if not d:
                    break
                q = {'type': int(d.group(2)), 'busy': d.group(3).strip() == 'busy', 'ops': []}
                for o in DUMP_OP.finditer(d.group(3)):
                    if o.group(1):
                        q['ops'].append({'kind': 'execute', 'lists': int(o.group(1)), 'list': o.group(2),
                                         'part': o.group(3), 'parts': o.group(4), 'address': o.group(5),
                                         'reference': int(o.group(6)) if o.group(6) else None})
                    elif o.group(8):
                        q['ops'].append({'kind': 'signal', 'value': int(o.group(8))})
                    else:
                        q['ops'].append({'kind': 'wait', 'value': int(o.group(9)), 'issued': int(o.group(10))})
                snap[d.group(1)] = q
                j += 1
            if snap:
                snapshot, snapshot_at = snap, i
            h['queue'] = next((qn for qn, q in snap.items() if q['ops'] and q['ops'][0].get('list') == h['list']), None)
            h['queue_type'] = snap[h['queue']]['type'] if h['queue'] else None
            held_lines.append(h)
            pending_held = h
            i = j
            continue
        m = UNMET.match(line)
        if m:
            e = {'line': i + 1, 'address': m.group(1), 'comparison': int(m.group(2)), 'reference': int(m.group(3)),
                 'now': int(m.group(4)), 'note': m.group(5), 'writers': []}
            for w in WRITER.finditer(m.group(6)):
                e['writers'].append({'value': int(w.group(1)), 'recorded': ms_ago(w.group(2)), 'list': w.group(3),
                                     'reset': bool(w.group(4)), 'closed': ms_ago(w.group(5)), 'executed': ms_ago(w.group(6)),
                                     'held': ms_ago(w.group(7)), 'submitted': ms_ago(w.group(8)),
                                     'parts': int(w.group(9)) if w.group(9) else 0})
            if pending_held and pending_held['address'] == e['address'] and i - pending_held['line'] < 12:
                e['cause'] = 'held %d ms, let go by the timer (AMERICAS_LIST_WAIT_MS)' % pending_held['ms']
                e['held_ms'] = pending_held['ms']
                e['queue'], e['queue_type'] = pending_held['queue'], pending_held['queue_type']
                pending_held = None
            else:
                e['cause'] = 'passed at a present (the present runs what the queues hold)'
                e['held_ms'] = None
                e['queue'], e['queue_type'] = None, None
                if i - snapshot_at < 40:  # the last dump may show which queue's head waits there
                    for qn, q in snapshot.items():
                        if q['ops'] and q['ops'][0].get('address') == e['address']:
                            e['queue'], e['queue_type'] = qn, q['type']
            e['snapshot'] = snapshot if i - snapshot_at < 40 else {}
            events.append(e)
            i += 1
            continue
        m = PRESENT_RAN.match(line)
        if m:
            presents += 1
            present_total = int(m.group(2))
        m = FENCE_WAIT.match(line)
        if m:
            fence_waits.append((i + 1, int(m.group(1)), int(m.group(2))))
        m = FRAME_TOTALS.match(line)
        if m:
            totals = (int(m.group(1)), int(m.group(2)), int(m.group(3)))
        i += 1
    if not events and not held_lines and not presents and not fence_waits and not (totals and totals[1]):
        return ['none'] + (['(frame %d: list waits let go 0)' % totals[0]] if totals else [])
    out = []
    if totals:
        out.append('The last frame summary (frame %d; every 300 frames) says: list waits let go %d, lists taken by held queues %d.' % totals)
    out.append('"a present ran what its queues held": %d lines logged (the log stops at 8), %s waits passed unmet in all.'
               % (presents, present_total if present_total is not None else 0))
    out.append('"held its queue ... let go" (timer): %d lines (the log stops at 16)%s.' % (
        len(held_lines), ('; held %d-%d ms' % (min(h['ms'] for h in held_lines), max(h['ms'] for h in held_lines))) if held_lines else ''))
    if fence_waits:
        out.append('fence waits not met in 10 s: %d (%s)' % (len(fence_waits), ', '.join('value %d issued %d' % (v, s) for _, v, s in fence_waits[:4])))
    if not events:
        out.append('Unmet waits ("not met, let go"): none')
        return out

    # Each unmet wait: who waits, the writer list of the value it waits for, the chain behind it.
    def writer_of(e):
        return next((w for w in e['writers'] if w['value'] >= e['reference']), None)

    def queue_holding(snap, lst):
        for qn, q in snap.items():
            for k, op in enumerate(q['ops']):
                if op.get('list') == lst:
                    return qn, q, k
        return None, None, None

    def chain(e, depth=0, seen=None):
        seen = seen or set()
        w = writer_of(e)
        text, state = writer_state(w)
        links = [text]
        if w and state == 'held in our queue':
            qn, q, k = queue_holding(e['snapshot'], w['list'])
            if qn:
                head = q['ops'][0]
                if k == 0 and head.get('address'):
                    links.append('held in %s queue %s at its own wait 0x%s >= %s' % (QUEUE_TYPES.get(q['type'], '?'), qn, head['address'], head['reference']))
                elif head.get('address'):
                    links.append('held in %s queue %s behind op %d: its head waits at 0x%s >= %s' % (
                        QUEUE_TYPES.get(q['type'], '?'), qn, k, head['address'], head['reference']))
                    nxt = next((x for x in events if x['address'] == head['address'] and x['reference'] == head['reference']), None)
                    if nxt and depth < 4 and (head['address'], head['reference']) not in seen:
                        seen.add((head['address'], head['reference']))
                        links += chain(nxt, depth + 1, seen)[1:]
                else:
                    links.append('held in %s queue %s (op %d)' % (QUEUE_TYPES.get(q['type'], '?'), qn, k))
            else:
                busy = [qn for qn, q in e['snapshot'].items() if q['busy']]
                if busy:
                    links.append('held in a queue the dump could not read (busy: %s)' % ', '.join(
                        '%s %s' % (QUEUE_TYPES.get(e['snapshot'][b]['type'], '?'), b) for b in busy))
                else:
                    links.append('held in a queue not in a nearby dump')
        return links

    states = collections.Counter()
    by_queue = collections.Counter()
    by_cause = collections.Counter()
    patterns = collections.Counter()
    rows = []
    for e in events:
        w = writer_of(e)
        state = writer_state(w)[1]
        states[state] += 1
        waiter = ('%s queue %s' % (QUEUE_TYPES.get(e['queue_type'], '?'), e['queue'])) if e['queue'] else 'queue ? (no dump names it)'
        by_queue[waiter] += 1
        by_cause['timer' if e['held_ms'] is not None else 'present'] += 1
        links = chain(e)
        patterns[' <- '.join([QUEUE_TYPES.get(e['queue_type'], '?') + ' queue waits'] +
                             [re.sub(r'\b[0-9a-f]{8,}\b|\d+', '#', link) for link in links[1:]] + [state])] += 1
        rows.append('  line %d: %s waits at 0x%s >= %d (now %d); %s' % (e['line'] + opt['base'], waiter, e['address'], e['reference'], e['now'], e['cause']))
        for link in links:
            rows.append('      <- ' + link)
    out.append('Unmet waits let go: %d logged (the log stops at 24); by timer %d, at a present %d.'
               % (len(events), by_cause['timer'], by_cause['present']))
    out.append('Writer of the awaited value, by state: ' + ', '.join('%s %d' % kv for kv in states.most_common()))
    out.append('Waiting queues: ' + ', '.join('%s %d' % kv for kv in by_queue.most_common()))
    addresses = sorted({int(e['address'], 16) for e in events})
    out.append('Addresses: %d distinct, 0x%x..0x%x' % (len(addresses), addresses[0], addresses[-1]))
    out.append('Dependency chains (waiter <- writer ..., counted):')
    for p, n in patterns.most_common(8):
        out.append('  %3d x %s' % (n, p))
    out.append('Each wait:')
    out += clip(rows, opt['top'] * 3, opt['full'], 'lines')
    return out


# ---------------------------------------------------------------- 3. timeline

TRACE = re.compile(r'^trace:\s+([\d.]+) \[\s*(\d+)\] (.*)$')
T_OP = re.compile(r'^queue ([0-9A-Fa-f]+) \(type (\d+)\): (?:execute (\d+) lists|signal (\d+)|wait for fence value (\d+)): '
                  r'(done now|held behind (\d+) ops|held \(not ready\))')
T_SENT = re.compile(r'^queue ([0-9A-Fa-f]+): (\d+) held parts sent; now list ([0-9a-f]+)(?: \(open\))? part (\d+) of (\d+)'
                    r'(?: waits at 0x([0-9a-f]+) \(comparison \d+, reference (\d+), now (\d+)\))?')
T_LETGO = re.compile(r'^queue ([0-9A-Fa-f]+): wait let go \(list ([0-9a-f]+)(?: \(open\))? part (\d+) of (\d+)'
                     r'(?: waits at 0x([0-9a-f]+) \(comparison \d+, reference (\d+), now (\d+)\))?')
T_LOCK = re.compile(r'^queue ([0-9A-Fa-f]+)(?: \(type \d+\))?: (the title waits for its lock|lock taken)')
T_SUBMIT = re.compile(r'^submission (\d+): (\d+) host lists; waited ([\d.]+) ms for the order lock, upkeep ([\d.]+) ms, submit ([\d.]+) ms; writes(.*)$')
T_LANDED = re.compile(r'^values landed after ([\d.]+) ms waiting for host fence (\d+):(.*)$')
T_PRESENT = re.compile(r'^present (\d+) begins')
WRITE = re.compile(r'0x([0-9a-f]+)=(\d+)')


def section_timeline(lines, opt):
    traced = []
    for line in lines:
        if line.startswith('trace:'):
            m = TRACE.match(line)
            if m:
                traced.append((float(m.group(1)), m.group(2), m.group(3)))
    if not traced:
        return ['none']
    queues = collections.OrderedDict()  # queue -> state

    def queue(name, t=None):
        q = queues.setdefault(qid(name), {'type': None, 'now': collections.Counter(), 'held': collections.Counter(), 'events': [],
                                          'holding': None, 'last_sent': None, 'intervals': [], 'waits': collections.Counter(),
                                          'letgo': 0, 'lock_waits': [], 'lock_from': None, 'writes': set(), 'submissions': []})
        if t is not None and q['type'] is None:
            q['type'] = t
        return q

    pending_submit = {}  # tid -> submission number, for the queue line after it
    submissions = {}  # number -> {'t', 'lists', 'writes', 'queue', 'landed'}
    presents = []
    upkeep = 0.0
    for t, tid, text in traced:
        m = T_SUBMIT.match(text)
        if m:
            n = int(m.group(1))
            submissions[n] = {'t': t, 'lists': int(m.group(2)), 'lock': float(m.group(3)), 'upkeep': float(m.group(4)),
                              'writes': {(a, int(v)) for a, v in WRITE.findall(m.group(6))}, 'queue': None, 'landed': None}
            pending_submit[tid] = n
            upkeep += float(m.group(4))
            continue
        m = T_LANDED.match(text)
        if m:
            n = int(m.group(2))
            s = submissions.get(n)
            if s is not None:
                s['writes'] |= {(a, int(v)) for a, v in WRITE.findall(m.group(3))}
                if s['landed'] is None:
                    s['landed'] = t
            continue
        m = T_OP.match(text)
        if m:
            q = queue(m.group(1), int(m.group(2)))
            kind = 'execute %s lists' % m.group(3) if m.group(3) else 'signal %s' % m.group(4) if m.group(4) else 'wait fence %s' % m.group(5)
            what = m.group(6)
            short = kind.split()[0]
            if what == 'done now':
                q['now'][short] += 1
                if q['holding'] is not None:
                    q['intervals'].append((q['holding'], q['last_sent'] or t))
                    q['holding'] = None
            else:
                q['held'][short] += 1
                if q['holding'] is None:
                    q['holding'] = t
            n = pending_submit.pop(tid, None)
            note = ''
            if n is not None and n in submissions:
                submissions[n]['queue'] = qid(m.group(1))
                q['submissions'].append(n)
                note = ' (submission %d)' % n
            q['events'].append('%10.3f %s: %s%s' % (t, kind, what, note))
            continue
        m = T_SENT.match(text)
        if m:
            q = queue(m.group(1))
            q['last_sent'] = t
            n = pending_submit.pop(tid, None)
            if n is not None and n in submissions:
                submissions[n]['queue'] = qid(m.group(1))
                q['submissions'].append(n)
            if m.group(6):
                q['waits'][(m.group(6), int(m.group(7)))] += 1
            q['events'].append('%10.3f %s held parts sent: list %s part %s of %s%s' % (
                t, m.group(2), m.group(3), m.group(4), m.group(5), (' waits at 0x%s >= %s' % (m.group(6), m.group(7))) if m.group(6) else ''))
            continue
        m = T_LETGO.match(text)
        if m:
            q = queue(m.group(1))
            q['letgo'] += 1
            q['last_sent'] = t
            if m.group(5):
                q['waits'][(m.group(5), int(m.group(6)))] += 1
            q['events'].append('%10.3f wait let go: list %s%s' % (t, m.group(2), (' at 0x%s >= %s' % (m.group(5), m.group(6))) if m.group(5) else ''))
            continue
        m = T_LOCK.match(text)
        if m:
            q = queue(m.group(1))
            if m.group(2).startswith('the title'):
                q['lock_from'] = t
            elif q['lock_from'] is not None:
                q['lock_waits'].append(t - q['lock_from'])
                q['events'].append("%10.3f the title waited %.3f ms for this queue's lock" % (t, t - q['lock_from']))
                q['lock_from'] = None
            continue
        m = T_PRESENT.match(text)
        if m:
            presents.append((t, int(m.group(1))))
    end = traced[-1][0]
    out = ['%d trace lines over %.1f ms; %d presents (%s); %d submissions (upkeep %.1f ms in all).' % (
        len(traced), end - traced[0][0], len(presents), ', '.join('%d at %.1f' % (n, t) for t, n in presents[:6]) or 'none',
        len(submissions), upkeep)]
    gaps = [b[0] - a[0] for a, b in zip(presents, presents[1:])]
    if gaps:
        out.append('Present to present: ' + ', '.join('%.1f ms' % g for g in gaps[:8]))
    if not queues:
        out.append('Console queues: none (this trace has only fence and value lines)')
        return out

    # Who writes which address: the queue whose submission carried the write.
    writers = collections.defaultdict(set)
    for n, s in submissions.items():
        if s['queue']:
            for a, v in s['writes']:
                writers[a].add(s['queue'])
                queues[s['queue']]['writes'].add(a)
    out.append('')
    out.append('Per console queue (held: ops the queue kept behind an unmet wait; intervals from the first held op '
               'to the last part sent before the queue ran ops at once again):')
    for name, q in queues.items():
        if q['holding'] is not None:
            q['intervals'].append((q['holding'], None))
        lat = [submissions[n]['landed'] - submissions[n]['t'] for n in q['submissions'] if submissions[n]['landed'] is not None]
        out.append('  queue %s, %s: at once %s; held %s; let go %d%s' % (
            name, qtype(q['type']), ', '.join('%d %s' % (n, k) for k, n in q['now'].items()) or 'nothing',
            ', '.join('%d %s' % (n, k) for k, n in q['held'].items()) or 'nothing', q['letgo'],
            ('; title waited for its lock %d times, longest %.1f ms' % (len(q['lock_waits']), max(q['lock_waits']))) if q['lock_waits'] else ''))
        if lat:
            out.append('      submissions %d, submit to values landed: mean %.1f ms, longest %.1f ms' % (len(lat), sum(lat) / len(lat), max(lat)))
        for a, b in q['intervals'][:6]:
            out.append('      held %.3f .. %s' % (a, ('%.3f (%.1f ms)' % (b, b - a)) if b is not None else 'trace end (%.1f ms and more)' % (end - a)))
        for (a, ref), n in q['waits'].most_common(6):
            who = writers.get(a)
            out.append('      waits at 0x%s >= %d (%dx); written by %s' % (
                a, ref, n, ', '.join('%s queue %s' % (QUEUE_TYPES.get(queues[w]['type'], '?'), w) for w in sorted(who)) if who else
                'no traced submission (written by a list not in this trace, or not yet run)'))
        out += ['      ' + e for e in clip(q['events'], opt['top'] * 2, opt['full'], 'events')]

    # For the queue rewrite (several host queues): what compute work is free, and which waits tie it to graphics.
    out.append('')
    out.append('For several host queues (queue.cpp rewrite):')
    compute = [(n, q) for n, q in queues.items() if q['type'] == 2]
    graphics = {n for n, q in queues.items() if q['type'] == 0}
    if not compute:
        out.append('  no compute-queue work in this trace')
    for name, q in compute:
        free = q['now']['execute']
        ties = [(a, ref, n) for (a, ref), n in q['waits'].items()]
        cross = [(a, ref, n) for a, ref, n in ties if writers.get(a, set()) & graphics]
        own = [(a, ref, n) for a, ref, n in ties if writers.get(a) and not writers[a] & graphics]
        unknown = [(a, ref, n) for a, ref, n in ties if not writers.get(a)]
        out.append('  compute queue %s: %d executes ran at once (no unmet wait: free to run beside graphics on a host compute queue); '
                   '%d held.' % (name, free, q['held']['execute']))
        for a, ref, n in cross:
            out.append('      waits at 0x%s >= %d, written by graphics (%s): a host-queue Wait on that queue\'s fence ties them'
                       % (a, ref, ', '.join(sorted(writers[a] & graphics))))
        for a, ref, n in own:
            out.append('      waits at 0x%s >= %d, written by non-graphics queue(s) %s' % (a, ref, ', '.join(sorted(writers[a]))))
        for a, ref, n in unknown:
            out.append('      waits at 0x%s >= %d: its writer did not submit in this trace (not executed by the game yet, or held)' % (a, ref))
    graphics_waits = [(n, a, ref) for n in graphics for (a, ref) in queues[n]['waits']]
    for n, a, ref in graphics_waits:
        who = writers.get(a, set()) - {n}
        out.append('  direct queue %s waits at 0x%s >= %d%s' % (n, a, ref, (', written by ' + ', '.join(sorted(who))) if who else ''))
    return out


# ---------------------------------------------------------------- 4. pipelines

SKIP = re.compile(r'^gpu: (mesh draws|draws) skipped, no host pipeline: (.*)$')
DISPATCH_WAIT = re.compile(r'^gpu: a dispatch waits: (.*)$')
BUILDER = re.compile(r"^gpu: a dispatch of the structure builder's \S+ skipped")
SKIPPED_SO_FAR = re.compile(r'^frame (\d+): skipped so far: (.*)$')
REFUSED = re.compile(r'^gpu: (compute |graphics |mesh )?pipeline for (\S+) .*refused')
TIMING_HEAD = re.compile(r'^gpu timing: (\d+) ms of GPU time in (\d+) calls over the last ([\d.]+) s')
TIMING_ROW = re.compile(r'^gpu timing:\s+([\d.]+) ms in\s+(\d+) calls \(longest ([\d.]+) ms\): (.*)$')
TIMING_SLOW = re.compile(r'^gpu timing: (.*) took (\d+) ms on the GPU')


def split_reason(text):
    """'<pipeline> (<reason>)' -> (pipeline, reason); the reason is the last balanced parenthesis."""
    if not text.endswith(')'):
        return text, '(no reason given)'
    depth = 0
    for k in range(len(text) - 1, -1, -1):
        depth += text[k] == ')'
        depth -= text[k] == '('
        if depth == 0:
            return text[:k].rstrip(), text[k + 1:-1]
    return text, '(no reason given)'


def section_pipelines(lines, opt):
    reasons = collections.OrderedDict()
    dispatch_waits = collections.Counter()
    builder = 0
    last_skipped = None
    refused = collections.Counter()
    timing = collections.defaultdict(lambda: [0.0, 0, 0.0])
    gpu_ms, wall_s, blocks = 0.0, 0.0, 0
    slow = []
    for line in lines:
        if line.startswith('gpu timing:'):
            m = TIMING_ROW.match(line)
            if m:
                t = timing[m.group(4)]
                t[0] += float(m.group(1))
                t[1] += int(m.group(2))
                t[2] = max(t[2], float(m.group(3)))
                continue
            m = TIMING_HEAD.match(line)
            if m:
                gpu_ms += int(m.group(1))
                wall_s += float(m.group(3))
                blocks += 1
                continue
            m = TIMING_SLOW.match(line)
            if m:
                slow.append((m.group(1), int(m.group(2))))
            continue
        m = SKIP.match(line)
        if m:
            pipeline, reason = split_reason(m.group(2))
            r = reasons.setdefault(re.sub(r'\d+', 'N', reason), {'lines': 0, 'pipelines': collections.Counter()})
            r['lines'] += 1
            r['pipelines'][m.group(1) + ': ' + pipeline] += 1
            continue
        m = DISPATCH_WAIT.match(line)
        if m:
            pipeline, reason = split_reason(m.group(1))
            dispatch_waits[re.sub(r'\d+', 'N', reason)] += 1
            continue
        if BUILDER.match(line):
            builder += 1
            continue
        m = SKIPPED_SO_FAR.match(line)
        if m:
            last_skipped = (int(m.group(1)), m.group(2))
            continue
        m = REFUSED.match(line)
        if m:
            refused[(m.group(1) or '').strip() or 'pipeline'] += 1
    out = []
    if last_skipped:
        out.append('Skipped so far at frame %d: %s' % last_skipped)
    if reasons:
        out.append('"draws skipped" by reason (log lines; each pipeline is logged once per reason):')
        for reason, r in sorted(reasons.items(), key=lambda kv: -kv[1]['lines']):
            out.append('  %4d  %s  (%d pipelines)' % (r['lines'], reason, len(r['pipelines'])))
            for p, _ in r['pipelines'].most_common(3 if not opt['full'] else 10**6):
                out.append('          ' + p)
    else:
        out.append('"draws skipped": none')
    if dispatch_waits:
        out.append('"a dispatch waits" by reason: ' + ', '.join('%s %d' % kv for kv in dispatch_waits.most_common()))
    if builder:
        out.append('structure-builder dispatches skipped (logged): %d' % builder)
    if refused:
        out.append('pipelines refused by the driver (logged): ' + ', '.join('%s %d' % kv for kv in refused.items()))
    if timing:
        out.append('gpu timing: %d reports, %.0f ms of GPU time over %.1f s (GPU busy ~%.1f%% of the time timed); top programs:'
                   % (blocks, gpu_ms, wall_s, 100.0 * gpu_ms / (1000.0 * wall_s) if wall_s else 0))
        for name, (ms, calls, longest) in sorted(timing.items(), key=lambda kv: -kv[1][0])[:opt['top'] if not opt['full'] else None]:
            out.append('  %9.1f ms in %6d calls (longest %.1f ms): %s' % (ms, calls, longest, name))
    else:
        out.append('gpu timing: none')
    if slow:
        out.append('calls over 250 ms on the GPU: ' + '; '.join('%s %d ms' % s for s in slow[:8]))
    if not (last_skipped or reasons or dispatch_waits or builder or refused or timing or slow):
        return ['none']
    return out


# ---------------------------------------------------------------- 5. device loss

def section_device(lines, opt):
    lost = None
    stopped = []
    current = None
    faults = []
    other = []
    for i, line in enumerate(lines):
        if line.startswith('gpu: the device was lost') or line.startswith('present: Present failed'):
            if lost is None:
                lost = 'line %d: %s' % (opt['base'] + i + 1, line)
            continue
        if not line.startswith('gpu: DRED: '):
            continue
        body = line[len('gpu: DRED: '):]
        m = re.match(r'list (\S+) \((.*?)\) stopped after (\d+) of (\d+) operations', body)
        if m:
            current = {'list': m.group(1), 'name': m.group(2), 'done': int(m.group(3)), 'all': int(m.group(4)), 'at': None, 'context': []}
            stopped.append(current)
            continue
        m = re.match(r'\s+-> (\d+) (.*)$', body)
        if m and current is not None:
            current['at'] = '%s %s' % (m.group(1), m.group(2))
            continue
        m = re.match(r'\s+context at (\d+): (.*)$', body)
        if m and current is not None:
            current['context'].append(m.group(2))
            continue
        if body.startswith('page fault at'):
            faults.append(body)
            current = None
            continue
        if re.match(r'\s+\S.* allocation: ', body):
            faults.append('  ' + body.strip())
            continue
        if re.match(r'\d+ lists looked at', body):
            other.append(body)
    if lost is None and not stopped and not faults:
        return ['none']
    out = [lost or 'no device-lost line (DRED lines only)']
    out += other
    started = [s for s in stopped if s['done'] > 0]
    out.append('Lists stopped: %d; with work begun (the likely culprit first): %d' % (len(stopped), len(started)))
    for s in started + [s for s in stopped if s['done'] == 0][:3 if not opt['full'] else None]:
        out.append('  %s (%s): stopped after %d of %d; at %s%s' % (s['name'], s['list'], s['done'], s['all'], s['at'] or '?',
                                                                    ('; context ' + ' / '.join(s['context'][-2:])) if s['context'] else ''))
    out += faults or ['page fault: none reported']
    return out


# ---------------------------------------------------------------- 6. targets

TARGET = re.compile(r'^targets: (target-(\d+)-\S+\.bmp) \(((?:depth |UAV )?)(\d+)x(\d+) f(\d+)(?: #([0-9a-f]+))?(?: at 0x([0-9a-f]+))?\): '
                    r'([\d.]+)% of pixels not black; means (\S+) (\S+) (\S+) (\S+), peaks (\S+) (\S+) (\S+) (\S+)')
DUMP_START = re.compile(r'^targets: reading back the (\d+) render targets of the (.*)$')


def section_targets(lines, opt):
    dumps = []
    frame = None
    for i, line in enumerate(lines):
        m = re.match(r'^frame (\d+):', line)
        if m:
            frame = int(m.group(1))
            continue
        if not line.startswith('targets:'):
            continue
        m = DUMP_START.match(line)
        if m:
            dumps.append({'line': i + 1, 'count': int(m.group(1)), 'what': m.group(2), 'frame': frame, 'targets': []})
            continue
        m = TARGET.match(line)
        if m:
            if not dumps:
                dumps.append({'line': i + 1, 'count': None, 'what': 'targets', 'frame': frame, 'targets': []})
            dumps[-1]['targets'].append({
                'file': m.group(1), 'kind': m.group(3).strip() or 'color', 'w': int(m.group(4)), 'h': int(m.group(5)),
                'format': int(m.group(6)), 'address': m.group(8), 'lit': float(m.group(9)),
                'means': [float(x) for x in m.group(10, 11, 12, 13)], 'peaks': [float(x) for x in m.group(14, 15, 16, 17)]})
    if not dumps:
        return ['none']
    out = []
    for n, d in enumerate(dumps, 1):
        ts = d['targets']
        out.append('Dump %d (line %d, %s, after frame %s): %s targets read back, %d described' % (
            n, d['line'] + opt['base'], d['what'], d['frame'] if d['frame'] is not None else '?', d['count'], len(ts)))
        if not ts:
            out.append('  none')
            continue
        widest = max(t['w'] for t in ts)
        full = [t for t in ts if t['kind'] != 'UAV' and t['w'] * 2 >= widest and abs(t['w'] * 9 - t['h'] * 16) <= t['w'] // 50]
        sizes = collections.Counter((t['w'], t['h']) for t in full)
        if not full:
            out.append('  no full-size (16:9, at least half the widest) targets')
            continue
        (sw, sh), _ = sizes.most_common(1)[0]

        def zero(t):
            return t['lit'] == 0.0 and max(abs(p) for p in t['peaks'][:3]) == 0.0

        for t in full:
            flag = '  ALL ZERO' if zero(t) else ''
            out.append('  %-34s %-6s f%-3d at 0x%-11s %5.1f%% lit  means %s  peaks %s%s' % (
                t['file'], t['kind'], t['format'], t['address'] or '?', t['lit'],
                ' '.join('%.4g' % x for x in t['means']), ' '.join('%.4g' % x for x in t['peaks']), flag))
        depth = [t for t in full if t['kind'] == 'depth' and (t['w'], t['h']) == (sw, sh)]
        color = [t for t in full if t['kind'] == 'color' and (t['w'], t['h']) == (sw, sh)]
        gbuffer = color[:6]
        depth_zero = bool(depth) and all(zero(t) for t in depth)
        gbuffer_zero = bool(gbuffer) and all(zero(t) for t in gbuffer)
        out.append('  render size %dx%d: %d colour targets (%d all zero), %d depth (%d all zero); G-buffer (its first %d colour targets): %s'
                   % (sw, sh, len(color), sum(zero(t) for t in color), len(depth), sum(zero(t) for t in depth), len(gbuffer),
                      'ALL ZERO' if gbuffer_zero else 'written'))
        if depth_zero and (gbuffer_zero or len(color) < 3):
            out.append('  VERDICT: a frame without the world (depth all zero, %s)' % (
                'G-buffer all zero' if gbuffer_zero else 'only %d colour targets at %dx%d' % (len(color), sw, sh)))
        elif depth_zero or gbuffer_zero:
            out.append('  FLAG: %s all zero' % ('depth' if depth_zero else 'G-buffer'))
        else:
            out.append('  the world is in this frame (G-buffer and depth written)')
    return out


# ---------------------------------------------------------------- driver

FUNCTIONS = {
    'threads': section_threads,
    'queues': section_queues,
    'timeline': section_timeline,
    'pipelines': section_pipelines,
    'device': section_device,
    'targets': section_targets,
}


def run_section(name, path, opt):
    try:
        lines, opt['base'] = read_lines(path, opt['from_frame'])
        return FUNCTIONS[name](lines, opt)
    except Exception as e:  # a section that fails says so; the others still report
        import traceback
        return ['failed: %r' % e] + traceback.format_exc().rstrip().split('\n')[-3:]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('logs', nargs='+')
    ap.add_argument('--map', default=None, help='default: <log>.map beside the log if there is one, else ' + DEFAULT_MAP)
    ap.add_argument('--sections', default=','.join(SECTIONS))
    ap.add_argument('--from-frame', type=int, default=None, help='read from the first "frame N:" line with N at least this')
    ap.add_argument('--top', type=int, default=12, help='rows per list (default 12)')
    ap.add_argument('--full', action='store_true', help='no lists cut short')
    args = ap.parse_args()
    sections = [s.strip() for s in args.sections.split(',') if s.strip()]
    for s in sections:
        if s not in FUNCTIONS:
            ap.error('unknown section %s (have: %s)' % (s, ', '.join(SECTIONS)))
    jobs = {}
    with concurrent.futures.ProcessPoolExecutor(max_workers=os.cpu_count()) as pool:
        for path in args.logs:
            # a copy of the run's own map next to its log wins (run-game.ps1 keeps it as <log>.map)
            beside = next((m for m in (path + '.map', os.path.splitext(path)[0] + '.map') if os.path.exists(m)), '')
            opt = {'map': args.map or (beside if os.path.exists(beside) else DEFAULT_MAP), 'from_frame': args.from_frame,
                   'top': args.top, 'full': args.full, 'log_time': os.path.getmtime(path)}
            for s in sections:
                jobs[(path, s)] = pool.submit(run_section, s, path, opt)
        for path in args.logs:
            size = os.path.getsize(path)
            print('=' * 100)
            print('%s  (%.1f MiB, last written %s)%s' % (path, size / 1048576.0, time.strftime('%m-%d %H:%M', time.localtime(os.path.getmtime(path))),
                                                         ('  from frame %d' % args.from_frame) if args.from_frame is not None else ''))
            for s in sections:
                print()
                print('## ' + TITLES[s])
                for line in jobs[(path, s)].result():
                    print(line)
            print()


if __name__ == '__main__':
    main()
