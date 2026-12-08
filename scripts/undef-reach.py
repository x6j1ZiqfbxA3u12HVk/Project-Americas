# Where an `undef` of a lifted program's PC form can reach (task of 2026-12-08: page faults at
# addresses no allocation owns in runs 18 and 19). The lift writes undef where a path had no value
# in a register (docs/notes/decompile.md: "undef where paths meet"); harmless where no path reads
# it, a wrong index or address where one does. This follows every undef (a literal operand or a
# phi's incoming value) forward through the program's values and reports which sinks it reaches:
#   heap     the index of dx.op.createHandleFromHeap (a descriptor taken from the heap)
#   address  the index / offset / coordinates of a buffer or texture load, store or atomic
#   branch   a conditional branch (a loop count or a way taken)
#   output   an output store
# and, apart (heap const, address const), where a large constant reaches a heap index or an address.
# The PC form is disassembled with the GDK's dxc (-dumpbin); a value is followed through phis,
# selects and arithmetic, not through memory.
#
#   python -I scripts\undef-reach.py [--stage cs | vs | ps | ms] [<lift dir>] [--only <names.txt>]
#
# Writes undef-reach.tsv beside lift.tsv (program, the sinks reached and how many of each, the
# first heap or address use) and prints the counts.
import os
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

DXC = r"C:\Project Americas\tools\gdkx-tools\Microsoft GDK\bin\Scarlett\pixsc\dxc.exe"
DIRS = {"cs": "lift", "vs": "lift-vs", "ps": "lift-ps", "ms": "lift-ms"}
DEF = re.compile(r"^\s+%(\d+) = (.*)$")
VAL = re.compile(r"%(\d+)\b")
# Buffer accesses (operands 2 and 3: index and offset) and atomics (3 to 5: coordinates) fault
# out of range; textures and constant rows read 0 there.
BUFFER = ("rawBufferLoad", "rawBufferStore", "bufferLoad", "bufferStore")
ATOMIC = ("atomicBinOp", "atomicCompareExchange")
OUTPUT = ("storeOutput", "storeVertexOutput", "storePrimitiveOutput", "emitIndices")


def operands(call):
    # The operands of a dx.op call after the opcode: their text, in order.
    inside = call[call.index("(") + 1:call.rindex(")")]
    out, depth, cur = [], 0, ""
    for ch in inside:
        if ch == "," and depth == 0:
            out.append(cur.strip())
            cur = ""
            continue
        depth += ch in "({[<"
        depth -= ch in ")}]>"
        cur += ch
    out.append(cur.strip())
    return out


def follow(lines, users, seeds):
    # The sinks the seeds' values reach, through every value that uses them.
    sinks, first = {}, ""
    todo = list(seeds)
    seen = set(seeds)
    while todo:
        v = todo.pop()
        for i in users.get(v, []):
            l = lines[i]
            m = DEF.match(l)
            rhs = m.group(2) if m else l.strip()
            kind = None
            if "createHandleFromHeap" in rhs:
                ops = operands(rhs)
                if len(ops) > 1 and re.search(rf"%{v}\b", ops[1]):
                    kind = "heap"
            elif rhs.startswith("br i1"):
                kind = "branch"
            elif "@dx.op." in rhs and any(f"@dx.op.{k}" in rhs for k in OUTPUT):
                kind = "output"
            elif "@dx.op." in rhs and any(f"@dx.op.{k}." in rhs or f"@dx.op.{k}(" in rhs for k in BUFFER + ATOMIC):
                ops = operands(rhs)
                at = [k for k, o in enumerate(ops) if re.search(rf"%{v}\b", o)]
                places = (3, 4, 5) if any(f"@dx.op.{k}" in rhs for k in ATOMIC) else (2, 3)
                if any(k in places for k in at):
                    kind = "address"
            if kind:
                sinks[kind] = sinks.get(kind, 0) + 1
                if kind in ("heap", "address") and not first:
                    first = f"{kind}: {rhs[:160]}"
            if m and m.group(1) not in seen and kind is None:
                seen.add(m.group(1))
                todo.append(m.group(1))
    return sinks, first


def one(job):
    path, = job
    with tempfile.TemporaryDirectory() as tmp:
        ll = Path(tmp) / "p.ll"
        r = subprocess.run([DXC, "-dumpbin", str(path), "-Fc", str(ll)], capture_output=True, text=True)
        if not ll.exists():
            return path.name.replace(".pc.dxil", ""), "no listing", {}, ""
        lines = ll.read_text(errors="replace").splitlines()
    users = {}
    tainted = set()
    defs = {}
    for i, l in enumerate(lines):
        m = DEF.match(l)
        rhs = m.group(2) if m else l.strip()
        if m:
            defs[m.group(1)] = i
            # A phi's undef incoming value, or undef as an operand of arithmetic and selects (not a
            # call's placeholder operand, not the empty vector an insertelement starts from).
            if "undef" in rhs and not rhs.startswith(("call", "insertelement", "shufflevector")):
                tainted.add(m.group(1))
        for u in set(VAL.findall(rhs)):
            users.setdefault(u, []).append(i)
    # Large constants (a phi's or select's literal of 2^20 or more, past the title's ~1,000,000
    # descriptors): another variable's value in the register on that path (a descriptor word, a
    # packed colour). Followed the same way; their heap and address sinks are counted apart.
    big = set()
    for v, i in defs.items():
        rhs = DEF.match(lines[i]).group(2)
        if rhs.startswith(("phi i32", "select")):
            for k in re.findall(r"(?<![%\w.])(-?\d+)", rhs.split(",", 1)[1] if rhs.startswith("select") else rhs[7:]):
                if abs(int(k)) >= 1 << 20:
                    big.add(v)
                    break
    sinks, first = follow(lines, users, tainted)
    big_sinks, big_first = follow(lines, users, big)
    for k in ("heap", "address"):
        if big_sinks.get(k):
            sinks[k + " const"] = big_sinks[k]
    if not first and big_first:
        first = "const " + big_first
    return path.name.replace(".pc.dxil", ""), "ok", sinks, first


def main():
    args, stage, only = sys.argv[1:], "ps", None
    while args and args[0].startswith("--"):
        opt = args.pop(0)
        if opt == "--stage":
            stage = args.pop(0).lower()
        elif opt == "--only":
            only = {l.strip() for l in Path(args.pop(0)).read_text().splitlines() if l.strip()}
        else:
            sys.exit(f"unknown option {opt}")
    d = Path(args[0] if args else Path(r"C:\Project Americas\cache\shaders") / DIRS[stage])
    rows = [l.split("\t") for l in (d / "lift.tsv").read_text().splitlines()[1:] if l]
    names = [r[0] for r in rows if len(r) > 2 and r[2] == "lifted" and (only is None or r[0] in only)]
    files = [d / f"{n}.pc.dxil" for n in names]
    res = []
    with ProcessPoolExecutor(max_workers=os.cpu_count()) as pool:
        for k, r in enumerate(pool.map(one, [(f,) for f in files], chunksize=4), 1):
            res.append(r)
            if k % 500 == 0:
                print(f"undef reach {stage} {k}/{len(files)}", file=sys.stderr, flush=True)
    res.sort()
    with open(d / "undef-reach.tsv", "w") as f:
        f.write("program\tstatus\theap\taddress\tbranch\toutput\theap const\taddress const\tfirst\n")
        for n, st, s, first in res:
            f.write(f"{n}\t{st}\t{s.get('heap', 0)}\t{s.get('address', 0)}\t{s.get('branch', 0)}\t{s.get('output', 0)}\t"
                    f"{s.get('heap const', 0)}\t{s.get('address const', 0)}\t{first}\n")
    for k in ("heap", "address", "branch", "output", "heap const", "address const"):
        print(f"{k}: {sum(1 for r in res if r[2].get(k))} programs")
    print(f"{len(res)} programs, {sum(1 for r in res if r[1] != 'ok')} without a listing")


if __name__ == "__main__":
    main()
