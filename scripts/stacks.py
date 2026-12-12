# Usage: python -I scripts/stacks.py <pid> "C:/Project Americas/build/release/bin/americas_rt.map" [--all]
# (the PID from tasklist). Prints each thread: where it waits | the runtime functions on its stack.
# Heuristic stacks of a stuck americas.exe: for each thread, its RIP and the return addresses
# found on its stack that fall in americas_rt.dll, named from the linker map. --all: those in every
# module (Windows' and the driver's DLLs too, by module and offset), for waits inside them.
import ctypes, ctypes.wintypes as wt, sys, bisect, re

pid = int(sys.argv[1])
mapfile = sys.argv[2]
every_module = '--all' in sys.argv[3:]
k32 = ctypes.WinDLL('kernel32', use_last_error=True)
psapi = ctypes.WinDLL('psapi', use_last_error=True)

# map: Rva+Base -> name
syms = []
for line in open(mapfile, encoding='latin1'):
    m = re.match(r'\s+\d{4}:[0-9a-f]{8}\s+(\S+)\s+([0-9a-f]{16})\s', line)
    if m:
        syms.append((int(m.group(2), 16), m.group(1)))
syms.sort()
addrs = [a for a, _ in syms]
PREFERRED = 0x180000000

PROCESS_ALL = 0x1F0FFF
hp = k32.OpenProcess(PROCESS_ALL, False, pid)
# module base of americas_rt.dll
hmods = (wt.HMODULE * 1024)()
needed = wt.DWORD()
psapi.EnumProcessModulesEx(hp, hmods, ctypes.sizeof(hmods), ctypes.byref(needed), 3)
base = None
size = 0
class MODINFO(ctypes.Structure):
    _fields_ = [('base', ctypes.c_void_p), ('size', wt.DWORD), ('entry', ctypes.c_void_p)]
mods = []
for i in range(needed.value // ctypes.sizeof(wt.HMODULE)):
    name = ctypes.create_unicode_buffer(260)
    psapi.GetModuleBaseNameW(hp, ctypes.c_void_p(hmods[i]), name, 260)
    mi = MODINFO()
    psapi.GetModuleInformation(hp, ctypes.c_void_p(hmods[i]), ctypes.byref(mi), ctypes.sizeof(mi))
    mods.append((mi.base or 0, mi.size, name.value))
    if name.value.lower() == 'americas_rt.dll':
        base, size = mi.base, mi.size

def where(a):
    if base and base <= a < base + size:
        r = a - base + PREFERRED
        i = bisect.bisect_right(addrs, r) - 1
        if i >= 0:
            return '%s+0x%x' % (syms[i][1], r - addrs[i])
    for b, s, n in mods:
        if b <= a < b + s:
            return '%s+0x%x' % (n, a - b)
    return None

# threads
TH32CS_SNAPTHREAD = 4
class THREADENTRY32(ctypes.Structure):
    _fields_ = [('dwSize', wt.DWORD), ('cntUsage', wt.DWORD), ('th32ThreadID', wt.DWORD), ('th32OwnerProcessID', wt.DWORD),
                ('tpBasePri', wt.LONG), ('tpDeltaPri', wt.LONG), ('dwFlags', wt.DWORD)]
snap = k32.CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0)
te = THREADENTRY32(); te.dwSize = ctypes.sizeof(te)
tids = []
ok = k32.Thread32First(snap, ctypes.byref(te))
while ok:
    if te.th32OwnerProcessID == pid:
        tids.append(te.th32ThreadID)
    ok = k32.Thread32Next(snap, ctypes.byref(te))

class CONTEXT(ctypes.Structure):
    _pack_ = 16
    _fields_ = [('P1Home', ctypes.c_uint64)] * 6 + [('ContextFlags', wt.DWORD), ('MxCsr', wt.DWORD)] + \
               [('Seg', wt.WORD)] * 6 + [('EFlags', wt.DWORD)] + [('Dr', ctypes.c_uint64)] * 6 + \
               [('Rax', ctypes.c_uint64), ('Rcx', ctypes.c_uint64), ('Rdx', ctypes.c_uint64), ('Rbx', ctypes.c_uint64),
                ('Rsp', ctypes.c_uint64), ('Rbp', ctypes.c_uint64), ('Rsi', ctypes.c_uint64), ('Rdi', ctypes.c_uint64)] + \
               [('R', ctypes.c_uint64)] * 8 + [('Rip', ctypes.c_uint64)] + [('rest', ctypes.c_byte * 1024)]
# field names repeat above; build offsets by hand instead
ctx_buf = (ctypes.c_byte * 1232)()
CONTEXT_FULL = 0x10000B
for tid in tids:
    ht = k32.OpenThread(0x1FFFFF, False, tid)
    if not ht:
        continue
    k32.SuspendThread(ht)
    buf = ctypes.create_string_buffer(1232 + 16)
    addr = (ctypes.addressof(buf) + 15) & ~15
    ctypes.memmove(addr + 0x30, ctypes.byref(wt.DWORD(CONTEXT_FULL)), 4)
    if k32.GetThreadContext(ht, ctypes.c_void_p(addr)):
        rsp = ctypes.c_uint64.from_address(addr + 0x98).value
        rip = ctypes.c_uint64.from_address(addr + 0xF8).value
        stack = (ctypes.c_uint64 * 4096)()
        got = ctypes.c_size_t()
        k32.ReadProcessMemory(hp, ctypes.c_void_p(rsp), stack, ctypes.sizeof(stack), ctypes.byref(got))
        frames = []
        for v in list(stack)[: got.value // 8]:
            w = where(v)
            if w and 'americas_rt' not in w and not w.startswith('ntdll') and not w.startswith('KERNEL'):
                frames.append(w)
            elif w and ('americas_rt' in w):
                frames.append(w)
        top = where(rip) or hex(rip)
        if every_module:
            seen = [where(v) for v in list(stack)[: got.value // 8]]
            rt = [f for i, f in enumerate(seen) if f and (i == 0 or f != seen[i - 1])]
            print('thread %d: %s | %s' % (tid, top, ' < '.join(rt[:24])))
        else:
            rt = [f for f in frames if '+' in f and not f.split('+')[0].endswith('.dll') and not f.split('+')[0].endswith('.DLL')]
            print('thread %d: %s | %s' % (tid, top, ' < '.join(rt[:10])))
    k32.ResumeThread(ht)
    k32.CloseHandle(ht)
