# The round trip's differing programs sorted into classes, largest first, so that each batch of
# lifter fixes goes after the most programs (docs/notes/decompile.md, "Working in batches").
#
#   python -I scripts\classes.py [--stage cs | vs | ps] [<lift dir>]
#   (defaults: compute, C:\Project Americas\cache\shaders\lift; vs: lift-vs, ps: lift-ps)
#
# Per differing program (roundtrip.tsv), the game's program and the round trip's, disassembled
# (llvm-mc, gfx1030) with register numbers left out:
#   kind   registers (same instructions, other registers: allocation), operands (same opcodes in
#          the same order, other operands: operand order, constants, modifiers), order (the same
#          opcodes in another order: scheduling, placement), instructions (other opcodes)
#   first  the first instruction that differs other than in register numbers, `game's | ours`
#          (opcodes with their encoding; the operands where the opcodes are the same)
#   fewer  the opcodes the round trip has fewer of than the game, the largest gaps first
#   more   the opcodes it has more of
# Writes classes.tsv (one line a program) and classes\<class>.txt name lists beside roundtrip.tsv:
# a list goes to `am-shaders lift @<list>` and scripts\check.py. The tables on stdout rank the
# classes by programs. Disassemblies are kept gzipped by their bytes' hash in <cache>\shaders\disasm
# (the game's programs never change; a round trip's only when its DXIL does).
import collections
import gzip
import hashlib
import os
import re
import subprocess
import sys
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

MC = r"C:\Project Americas\tools\llvm-amdgpu-23.1.6\bin\llvm-mc.exe"
DISASM = Path(r"C:\Project Americas\cache\shaders\disasm")
DIRS = {"cs": "lift", "vs": "lift-vs", "ps": "lift-ps"}
ENC = re.compile(r"encoding: \[([^\]]*)\]")
WARN = re.compile(r"<stdin>:(\d+):(\d+): warning")
REG = re.compile(r"\b([sv])\d+\b|\b([sv])\[\d+:\d+\]")
SUFFIX = re.compile(r"_e(32|64)$|_sdwa$|_dpp$")


def code(b):
    # The program after the blob's 24-byte header, up to the s_code_end padding.
    b = b[24:]
    for i in range(0, len(b) - 3, 4):
        if b[i:i + 4] == b"\x00\x00\x9f\xbf":
            return b[:i]
    return b


def disassemble(b):
    key = DISASM / (hashlib.sha256(b).hexdigest() + ".s.gz")
    if key.exists():
        return gzip.decompress(key.read_bytes()).decode().splitlines()
    text = "\n".join(" ".join(f"0x{x:02x}" for x in b[i:i + 4]) for i in range(0, len(b), 4))
    r = subprocess.run([MC, "--disassemble", "-triple=amdgcn", "-mcpu=gfx1030", "-show-encoding"], input=text,
                       capture_output=True, text=True)
    skipped = {(int(m.group(1)) - 1) * 4 for m in WARN.finditer(r.stderr)}
    out, at = [], 0
    for line in r.stdout.splitlines():
        m = ENC.search(line)
        if not m:
            continue
        while at in skipped:
            out.append(".skip")
            at += 4
        out.append(line.split(";")[0].strip())
        at += len(m.group(1).split(","))
    tmp = key.with_name(f"{key.name}.{os.getpid()}.tmp")
    tmp.write_bytes(gzip.compress(("\n".join(out) + "\n").encode(), 6))
    os.replace(tmp, key)
    return out


def op(t):
    return SUFFIX.sub("", t.split()[0]) if t else ""


def shape(t):
    return REG.sub(lambda m: (m.group(1) or m.group(2)) + "#", t)


def one(job):
    d, name, stage = job
    rt = d / (f"{name}.rt.bin" if stage == "cs" else f"{name}.rt.{stage}.bin")
    try:
        a = disassemble(code((d / f"{name}.game.bin").read_bytes()))
        b = disassemble(code(rt.read_bytes()))
    except OSError:
        return None
    oa, ob = [op(t) for t in a], [op(t) for t in b]
    ca, cb = collections.Counter(oa), collections.Counter(ob)
    fewer = sorted(((ca[k] - cb[k], k) for k in ca if ca[k] > cb[k]), reverse=True)
    more = sorted(((cb[k] - ca[k], k) for k in cb if cb[k] > ca[k]), reverse=True)
    if oa == ob:
        sa, sb = [shape(t) for t in a], [shape(t) for t in b]
        if sa == sb:
            return name, len(a), len(b), "registers", "", fewer, more
        k = next(i for i in range(len(sa)) if sa[i] != sb[i])
        return name, len(a), len(b), "operands", f"{sa[k]} | {sb[k]}", fewer, more
    # The first instruction that differs other than in register numbers: its opcode with the
    # encoding (`v_cmp_eq_u32_e32` against `_e64`: a result kept in VCC or not), or with the same
    # opcode its operands (14d14b74, classed by opcodes alone under a later difference).
    sa, sb = [shape(t) for t in a], [shape(t) for t in b]
    k = next((i for i in range(min(len(sa), len(sb))) if sa[i] != sb[i]), min(len(sa), len(sb)))
    x, y = (a[k] if k < len(a) else ""), (b[k] if k < len(b) else "")
    fx, fy = (x.split()[0] if x else "(end)"), (y.split()[0] if y else "(end)")
    first = f"{fx} | {fy}" if fx != fy else f"{shape(x)} | {shape(y)}"
    return name, len(a), len(b), "order" if ca == cb else "instructions", first, fewer, more


def slug(text):
    return re.sub(r"[^A-Za-z0-9_.-]+", "-", text).strip("-")[:80]


def main():
    args, stage = sys.argv[1:], "cs"
    while args and args[0].startswith("--"):
        opt = args.pop(0)
        if opt == "--stage":
            stage = args.pop(0).lower()
        else:
            sys.exit(f"unknown option {opt}")
    d = Path(args[0] if args else Path(r"C:\Project Americas\cache\shaders") / DIRS[stage])
    DISASM.mkdir(parents=True, exist_ok=True)
    rows = [l.split("\t") for l in (d / "roundtrip.tsv").read_text().splitlines()[1:]]
    names = [r[0] for r in rows if r[1] == "different"]
    identical = sum(1 for r in rows if r[1] == "identical")
    with ProcessPoolExecutor() as ex:
        res = sorted(x for x in ex.map(one, [(d, n, stage) for n in names], chunksize=2) if x)

    lists = d / "classes"
    lists.mkdir(exist_ok=True)
    for old in lists.glob("*.txt"):
        old.unlink()
    with open(d / "classes.tsv", "w") as f:
        f.write("program\tkind\tfirst\tfewer\tmore\tgame_instructions\tours\n")
        for n, la, lb, kind, first, fewer, more in res:
            fw = " ".join(f"{k}:{c}" for c, k in fewer[:4])
            mo = " ".join(f"{k}:{c}" for c, k in more[:4])
            f.write(f"{n}\t{kind}\t{first}\t{fw}\t{mo}\t{la}\t{lb}\n")

    print(f"{len(rows)} round trips: {identical} identical, {len(names)} different ({len(res)} read)")
    print("\nkind (classes\\kind-<kind>.txt):")
    for kind, c in collections.Counter(r[3] for r in res).most_common():
        print(f"  {c:6d}  {kind}")
        (lists / f"kind-{kind}.txt").write_text("".join(r[0] + "\n" for r in res if r[3] == kind))

    def table(title, prefix, keyed, top=25):
        groups = collections.defaultdict(list)
        for r in res:
            for key, weight in keyed(r):
                groups[key].append((r[0], weight))
        ranked = sorted(groups.items(), key=lambda kv: (-len(kv[1]), kv[0]))
        print(f"\n{title} (classes\\{prefix}-<class>.txt):")
        print(f"  {'programs':>8s}  {'gap':>8s}  class")
        for key, members in ranked[:top]:
            gap = sum(w for _, w in members)
            print(f"  {len(members):8d}  {gap:8d}  {key}")
            (lists / f"{prefix}-{slug(key)}.txt").write_text("".join(n + "\n" for n, _ in sorted(members)))

    table("first difference, game's | ours", "first", lambda r: [(r[4], 1)] if r[4] else [])
    table("instructions the round trip has fewer of (gap: how many in all)", "fewer", lambda r: [(k, c) for c, k in r[5]])
    table("instructions the round trip has more of", "more", lambda r: [(k, c) for c, k in r[6]])
    print(f"\nwrote {d / 'classes.tsv'} and {lists}")


if __name__ == "__main__":
    main()
