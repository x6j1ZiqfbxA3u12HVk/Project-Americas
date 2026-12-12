r"""Finds lifted programs with a loop that can spin forever (the 5c6210ac GPU hang of 2026-12-09).

Usage: python -I scripts\spin-loops.py <out.tsv> <dir> [<dir> ...]
A directory named "lifted" (the installed cache\shaders\lifted) is read as *.dxil, any other
(a lift's --raw directory) as *.pc.dxil. Writes one line per program with such a loop.
"""
import re, subprocess, sys
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

# A loop that can spin: header phi H = phi [init, pre], [L, latch]; L = phi at the latch with H
# itself from some block P (the counter unchanged on P's way in), and the latch's back edge taken
# on an i1 phi that is constant true from that same P. 5c6210ac's hang before the fix.
DXC = r"C:\Project Americas\tools\gdkx-tools\Microsoft GDK\bin\Scarlett\pixsc\dxc.exe"
LABEL = re.compile(r"^; <label>:(\d+)")
PHI = re.compile(r"\s*(%\d+) = phi (\w+) (.*)")
INC = re.compile(r"\[ ([^,]+), %(\d+) \]")
BR = re.compile(r"\s*br i1 (%\d+), label %(\d+), label %(\d+)")
BRU = re.compile(r"\s*br label %(\d+)")


def scan(path):
    text = subprocess.run([DXC, "-dumpbin", str(path)], capture_output=True, text=True).stdout
    block = "0"
    phis = {}  # name -> (block, type, [(value, from)])
    term = {}  # block -> (cond, t, f) or (None, target)
    for line in text.splitlines():
        m = LABEL.match(line)
        if m:
            block = m.group(1)
            continue
        m = PHI.match(line)
        if m:
            phis[m.group(1)] = (block, m.group(2), [(v.strip(), b) for v, b in INC.findall(m.group(3))])
            continue
        m = BR.match(line)
        if m:
            term[block] = (m.group(1), m.group(2), m.group(3))
            continue
        m = BRU.match(line)
        if m:
            term[block] = (None, m.group(1))
    hits = []
    for h, (hb, ht, hin) in phis.items():
        for l, latch in hin:
            if l not in phis or phis[l][0] != latch:
                continue
            t = term.get(latch)
            if not t or t[0] is None or hb not in (t[1], t[2]):
                continue
            cont = t[0]
            if cont not in phis or phis[cont][0] != latch:
                continue
            want_true = t[1] == hb
            for v, p in phis[l][2]:
                if v != h:
                    continue
                for cv, cp in phis[cont][2]:
                    if cp == p and cv == ("true" if want_true else "false"):
                        hits.append(f"{h}@{hb} latch {latch} via {p}")
    return path.name, hits


if __name__ == "__main__":
    files = [p for d in sys.argv[2:] for p in sorted(Path(d).glob("*.dxil" if Path(d).name == "lifted" else "*.pc.dxil"))]
    with ProcessPoolExecutor() as ex:
        res = list(ex.map(scan, files, chunksize=16))
    bad = [(n, h) for n, h in res if h]
    Path(sys.argv[1]).write_text("".join(f"{n}\t{'; '.join(h)}\n" for n, h in bad))
    print(len(files), "programs,", len(bad), "with a loop that can spin")
    for n, h in bad[:20]:
        print(" ", n, h[:3])
