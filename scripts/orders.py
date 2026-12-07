# Which order of its DXIL instructions DXC made a program in (docs/notes/decompile.md, the
# value-order family): the program lifted with each single move of one instruction to another
# place in its block, or a commutative instruction's operands swapped (am-shaders' lab switch
# AM_MOVE=<block>:<from>:<to> or <block>:<i>:x, refused where the move
# would cross a dependency or a memory effect), every distinct variant through the console's
# compiler, the identical ones and the closest ones listed. Moves may be fixed first (--then),
# to look for a second one.
#
#   python -I scripts\orders.py <program> [--span <n>] [--then <b:f:t>[,<b:f:t>...]] [--lab <dir>]
#
# --span: how far an instruction may move (default 8). The lab folder (default
# cache\shaders\orders\<program>) holds each variant as <program>__<b>_<f>_<t>; roundtrip.py's
# cache keeps them.
import hashlib
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import hunks  # noqa: E402

BIN = Path(r"C:\Project Americas\build\release\bin")
DXC = Path(r"C:\Project Americas\tools\gdkx-tools\Microsoft GDK\bin\Scarlett\pixsc\dxc.exe")
LIFT = Path(r"C:\Project Americas\cache\shaders\lift")


def lift(job):
    name, moves, out = job
    env = dict(os.environ)
    env.pop("AM_MOVE", None)
    if moves:
        env["AM_MOVE"] = ";".join(moves)
    out.mkdir(parents=True, exist_ok=True)
    lst = out / "list.txt"
    lst.write_text(name + "\n")
    subprocess.run([str(BIN / "am-shaders.exe"), "lift", f"@{lst}", "--raw", str(out)], env=env, capture_output=True, cwd=BIN)
    d = out / f"{name}.dxil"
    return d.read_bytes() if d.exists() else None


def score(job):
    # The opcode distance (hunks.py), then the instructions that differ in anything (registers
    # too) where the opcodes line up.
    lab, v = job
    r = hunks.one((lab, v, "cs"))
    if not r:
        return None
    a = hunks.classes.disassemble(hunks.classes.code((lab / f"{v}.game.bin").read_bytes()))
    b = hunks.classes.disassemble(hunks.classes.code((lab / f"{v}.rt.bin").read_bytes()))
    return (sum(s for _, _, s in r[2]), sum(x.split() != y.split() for x, y in zip(a, b)) + abs(len(a) - len(b)))


def shape(dxil_path, tmp):
    # Instructions per block, as written (the dump's lines between labels).
    subprocess.run([str(DXC), "-dumpbin", str(dxil_path), "-Fc", str(tmp)], capture_output=True)
    text = tmp.read_text(errors="replace")
    body = text[text.index("define void @main"):]
    body = body[:body.index("\n}")]
    blocks, n = [], 0
    for line in body.splitlines()[1:]:
        if line.startswith("; <label>"):
            blocks.append(n)
            n = 0
        elif line.startswith("  ") and not line.strip().startswith(";"):
            n += 1
    blocks.append(n)
    return blocks


def main():
    args = sys.argv[1:]
    name, span, then, lab = args[0], 8, [], None
    k = 1
    while k < len(args):
        if args[k] == "--span":
            span = int(args[k + 1])
        elif args[k] == "--then":
            then = args[k + 1].split(",")
        elif args[k] == "--lab":
            lab = Path(args[k + 1])
        elif args[k] == "--bin":
            global BIN
            BIN = Path(args[k + 1])
        k += 2
    lab = lab or Path(r"C:\Project Americas\cache\shaders\orders") / name
    work = lab / "work"
    if lab.exists():
        shutil.rmtree(lab)
    work.mkdir(parents=True)
    base = lift((name, then, work / "base"))
    if base is None:
        sys.exit(f"{name}: not lifted")
    blocks = shape(work / "base" / f"{name}.dxil", work / "base.txt")
    print(f"{name}: blocks {blocks}, span {span}" + (f", after {then}" if then else ""))
    # The instruction lists hold a few the writer leaves out (dead values): a little past the dump.
    jobs = []
    for b, n in enumerate(blocks):
        for f in range(n):
            for t in [*range(max(0, f - span), min(n, f + span + 1)), "x"]:  # x: commutative operands swapped
                if t != f:
                    m = f"{b}:{f}:{t}"
                    jobs.append((name, then + [m], work / m.replace(":", "_")))
    # One lift writes every variant (AM_MOVES_FILE: the console form finished once per line).
    (work / "moves.txt").write_text("".join(";".join(moves) + "\n" for _, moves, _ in jobs))
    every = work / "every"
    every.mkdir()
    (every / "list.txt").write_text(name + "\n")
    env = dict(os.environ, AM_MOVES_FILE=str(work / "moves.txt"))
    env.pop("AM_MOVE", None)
    subprocess.run([str(BIN / "am-shaders.exe"), "lift", f"@{every / 'list.txt'}", "--raw", str(every)], env=env,
                   capture_output=True, cwd=BIN)
    seen = {hashlib.sha256(base).hexdigest()}
    variants = {}
    src = work / "base"
    for _, moves, _ in jobs:
        tag = ";".join(moves).replace(":", "_").replace(";", "+")
        f = every / f"{name}__{tag}.dxil"
        if not f.exists():
            continue
        dx = f.read_bytes()
        h = hashlib.sha256(dx).hexdigest()
        if h in seen:
            continue
        seen.add(h)
        v = f"{name}__{moves[-1].replace(':', '_')}"
        variants[v] = moves[-1]
        (lab / f"{v}.dxil").write_bytes(dx)
        for ext in ("rs", "game.bin"):
            shutil.copyfile(src / f"{name}.{ext}", lab / f"{v}.{ext}")
    for ext in ("dxil", "rs", "game.bin"):
        shutil.copyfile(src / f"{name}.{ext}", lab / f"{name}.{ext}")
    (lab / "lift.tsv").write_text("program\tstage\tstatus\tmessage\n" +
                                  "".join(f"{v}\tCS\tlifted\t\n" for v in [name, *variants]))
    print(f"{len(jobs)} moves tried, {len(variants)} distinct variants")
    shutil.rmtree(work, ignore_errors=True)
    subprocess.run([sys.executable, "-I", str(Path(__file__).parent / "roundtrip.py"), "--stage", "cs", str(lab)],
                   capture_output=True)
    ident, different = [], []
    for line in (lab / "roundtrip.tsv").read_text().splitlines()[1:]:
        f = line.split("\t")
        if len(f) > 1 and f[1] == "identical":
            ident.append(f[0])
        elif len(f) > 1 and f[1] == "different":
            different.append(f[0])
    with ProcessPoolExecutor(os.cpu_count()) as pool:
        dist = {v: d for v, d in zip(different, pool.map(score, [(lab, v) for v in different], chunksize=4)) if d}
    print(f"base distance {dist.get(name, (0, 0) if name in ident else '?')}")
    for v in ident:
        print(f"  IDENTICAL: {variants.get(v, 'base')}")
    for v in sorted(dist, key=dist.get)[:12]:
        print(f"  {dist[v][0]:6d} {dist[v][1]:5d}  {variants.get(v, 'base')}")


if __name__ == "__main__":
    main()
