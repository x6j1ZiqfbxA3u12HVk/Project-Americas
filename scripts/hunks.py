# Every difference of the round trip against the game, not only the first: the two programs'
# opcodes aligned (git's histogram diff, in C: difflib takes minutes on 30,000 instructions), each
# differing stretch a hunk. Ranks the hunks' classes by how many programs a fix of the class alone
# would make identical, so one batch of lifter fixes goes after several layers at once
# (docs/notes/decompile.md, "Working in batches"). A program's distance (the instructions in its
# hunks, the longer side of each) measures a change on programs it does not make identical:
# --base <an earlier hunks.tsv> counts the programs that came closer and went further.
#
#   python -I scripts\hunks.py [--stage cs | vs | ps] [--base <hunks.tsv>] [<lift dir>]
#
# A hunk's class: what the game has there | what we have (opcodes without encoding suffixes, the
# first four each side, with "+n" when longer). Stretches with the same opcodes and other operands
# are "operands: <opcode>" (register numbers left out); register numbers alone are not counted (the
# allocation follows the rest). Writes hunks.tsv (a program per line: its classes) and
# hunks\<class>.txt name lists beside roundtrip.tsv. Disassemblies come from classes.py's cache.
import collections
import subprocess
import tempfile
import os
import re
import sys
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import classes  # noqa: E402

SHOW = 4


def key_of(ops):
    s = " ".join(ops[:SHOW])
    return s + (f" +{len(ops) - SHOW}" if len(ops) > SHOW else "") if ops else "-"


HUNK = re.compile(r"^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@", re.M)


def align(oa, ob, name):
    # The differing stretches as (game from, to, ours from, to), 0-based, in order.
    with tempfile.TemporaryDirectory() as tmp:
        fa, fb = Path(tmp) / "a", Path(tmp) / "b"
        fa.write_text("".join(x + "\n" for x in oa))
        fb.write_text("".join(x + "\n" for x in ob))
        r = subprocess.run(["git", "diff", "--no-index", "--no-color", "-U0", "--diff-algorithm=histogram", str(fa), str(fb)],
                           capture_output=True, text=True)
    out = []
    for m in HUNK.finditer(r.stdout):
        sa, ca = int(m.group(1)), int(m.group(2) or 1)
        sb, cb = int(m.group(3)), int(m.group(4) or 1)
        i1 = sa - 1 if ca else sa  # an empty side names the line before
        j1 = sb - 1 if cb else sb
        out.append((i1, i1 + ca, j1, j1 + cb))
    return out


def one(job):
    d, name, stage = job
    rt = d / (f"{name}.rt.bin" if stage == "cs" else f"{name}.rt.{stage}.bin")
    try:
        a = classes.disassemble(classes.code((d / f"{name}.game.bin").read_bytes()))
        b = classes.disassemble(classes.code(rt.read_bytes()))
    except OSError:
        return None
    oa, ob = [classes.op(t) for t in a], [classes.op(t) for t in b]
    hunks = []
    i = j = 0
    for (i1, i2, j1, j2) in align(oa, ob, name) + [(len(oa), len(oa), len(ob), len(ob))]:
        for x, y in zip(range(i, i1), range(j, j1)):  # the equal stretch before the hunk
            # (Branch offsets follow the code between: not a difference of their own.)
            if classes.shape(a[x]) != classes.shape(b[y]) and "branch" not in oa[x]:
                hunks.append((f"operands: {oa[x]}", x, 1))
        if i2 > i1 or j2 > j1:
            hunks.append((f"{key_of(oa[i1:i2])} | {key_of(ob[j1:j2])}", i1, max(i2 - i1, j2 - j1)))
        i, j = i2, j2
    return name, len(a), hunks


def main():
    args, stage, base = sys.argv[1:], "cs", None
    if "--show" in args:  # --show <program>: each hunk with 3 instructions around it, both sides
        k = args.index("--show")
        name = args[k + 1]
        args = args[:k] + args[k + 2:]
        if args[:1] == ["--stage"]:
            stage, args = args[1], args[2:]
        d = Path(args[0]) if args else Path(r"C:\Project Americas\cache\shaders") / classes.DIRS[stage]
        rt = d / (f"{name}.rt.bin" if stage == "cs" else f"{name}.rt.{stage}.bin")
        a = classes.disassemble(classes.code((d / f"{name}.game.bin").read_bytes()))
        b = classes.disassemble(classes.code(rt.read_bytes()))
        oa, ob = [classes.op(t) for t in a], [classes.op(t) for t in b]
        i = j = 0
        for (i1, i2, j1, j2) in align(oa, ob, name) + [(len(oa), len(oa), len(ob), len(ob))]:
            for x, y in zip(range(i, i1), range(j, j1)):
                if classes.shape(a[x]) != classes.shape(b[y]) and "branch" not in oa[x]:
                    print(f"--- operands at game {x}, ours {y}\n  game {a[x]}\n  ours {b[y]}")
            if i2 > i1 or j2 > j1:
                print(f"--- game {i1}..{i2}, ours {j1}..{j2}")
                for t in a[max(0, i1 - 3):i1]:
                    print(f"       {t}")
                for t in a[i1:i2]:
                    print(f"  game {t}")
                for t in b[j1:j2]:
                    print(f"  ours {t}")
                for t in a[i2:i2 + 3]:
                    print(f"       {t}")
            i, j = i2, j2
        return
    while args[:1] in (["--stage"], ["--base"]):
        if args[0] == "--stage":
            stage = args[1]
        else:
            base = Path(args[1])
        args = args[2:]
    d = Path(args[0]) if args else Path(r"C:\Project Americas\cache\shaders") / classes.DIRS[stage]
    names = []
    for line in (d / "roundtrip.tsv").read_text().splitlines()[1:]:
        f = line.split("\t")
        if len(f) > 1 and f[1] == "different":
            names.append(f[0])
    with ProcessPoolExecutor(os.cpu_count()) as pool:
        res = [r for r in pool.map(one, [(d, n, stage) for n in names], chunksize=4) if r]
    present, solo, total = collections.Counter(), collections.Counter(), collections.Counter()
    members = collections.defaultdict(set)
    near = collections.Counter()
    out = ["program\tinstructions\tdistance\thunks\tclasses"]
    dist = {}
    for name, n, hunks in res:
        dist[name] = sum(s for _, _, s in hunks)
        ks = collections.Counter(k for k, _, _ in hunks)
        for k, c in ks.items():
            present[k] += 1
            total[k] += c
            members[k].add(name)
        if len(ks) == 1:
            solo[next(iter(ks))] += 1
        near[min(len(ks), 6)] += 1
        out.append(f"{name}\t{n}\t{dist[name]}\t{len(hunks)}\t" + " ;; ".join(f"{k} x{c}" for k, c in ks.most_common()))
    if base is not None:
        # Against an earlier hunks.tsv: closer, further, the same (a gradient, not only identical).
        old = {}
        for line in base.read_text().splitlines()[1:]:
            f = line.split("\t")
            old[f[0]] = int(f[2])
        for line in (d / "roundtrip.tsv").read_text().splitlines()[1:]:
            f = line.split("\t")
            if len(f) > 1 and f[1] == "identical":
                dist[f[0]] = 0
        both = [n for n in dist if n in old]
        closer = [n for n in both if dist[n] < old[n]]
        further = [n for n in both if dist[n] > old[n]]
        print(f"against {base}: {len(both)} programs in both; closer {len(closer)}, further {len(further)}, "
              f"same {len(both) - len(closer) - len(further)}; distance {sum(old[n] for n in both)} -> "
              f"{sum(dist[n] for n in both)}")
        for n in sorted(further, key=lambda n: old[n] - dist[n])[:10]:
            print(f"  further: {n} {old[n]} -> {dist[n]}")
    (d / "hunks.tsv").write_text("\n".join(out) + "\n")
    hd = d / "hunks"
    hd.mkdir(exist_ok=True)
    for f in hd.glob("*.txt"):
        f.unlink()
    print(f"{len(res)} differing programs; by number of hunk classes: " +
          ", ".join(f"{k if k < 6 else '6+'}: {near[k]}" for k in sorted(near)))
    print("\nclasses a fix alone would make identical (solo), then programs having them:")
    print("    solo  programs    hunks  class")
    order = sorted(present, key=lambda k: (-solo[k], -present[k]))
    for k in order[:60]:
        print(f"  {solo[k]:6d}  {present[k]:8d} {total[k]:8d}  {k[:150]}")
    for k in order[:200]:
        (hd / (classes.slug(k)[:120] + ".txt")).write_text("\n".join(sorted(members[k])) + "\n")
    print("\nthe most common classes:")
    for k, c in present.most_common(40):
        print(f"  {solo[k]:6d}  {c:8d} {total[k]:8d}  {k[:150]}")


if __name__ == "__main__":
    main()
