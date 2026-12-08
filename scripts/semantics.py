# Which round-trip differences can change results (task of 2026-12-08: the lifted runtime lost the
# GPU on page faults; an index, loop count or offset computed differently would do that). The
# round trip proves equal code only where it is identical; for every other program this compares,
# order and register numbers left out, the parts of the game's code and the round trip's that carry
# results, by category, in the order they matter for a fault:
#   heap     descriptor loads at a register offset (heap or table indexed by a value: s_load_dwordx4/x8
#            sN), the shifts that make an index a byte offset (s_lshl / v_lshl* by 4 or 5),
#            v_readfirstlane (descriptor waterfalls)
#   loop     backward branches (loops), and every compare's constants (bounds, counts)
#   offset   memory instructions' immediate offsets (s_load, s_buffer_load, buffer_*, global_*,
#            ds_*), integer multiply constants (strides), integer add constants
#   mask     EXEC writes by opcode, lane counts and reads (v_mbcnt, s_bcnt1, s_ff1, v_readlane /
#            v_writelane lanes), DPP and swizzle patterns, v_cmpx
#   memory   how many stores, atomics, samples and exports of each opcode (loads: the back end
#            merges, splits and makes them scalar or vector)
#   uniform  v_readfirstlane: a value the game keeps in SGPRs and the round trip in VGPRs (the
#            same value when every lane holds it: last, as it changes no result by itself)
# Same multisets in every category: "same" (order or registers only, as far as these features see:
# not a proof). Else the categories that differ, each with the items only the game has | only ours.
#
#   python -I scripts\semantics.py [--stage cs | vs | ps | ms] [<lift dir>]
#
# Writes semantics.tsv beside roundtrip.tsv (program, verdict, categories, the first category's
# items) and prints the counts. Disassemblies come from classes.py's cache.
import collections
import os
import re
import sys
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import classes  # noqa: E402

DIRS = {"cs": "lift", "vs": "lift-vs", "ps": "lift-ps", "ms": "lift-ms"}
ORDER = ["heap", "loop", "offset", "mask", "memory", "uniform"]
NUM = re.compile(r"(?<![\w.])(-?0x[0-9a-fA-F]+|-?\d+)(?![\w.\]:])")
OFFSET = re.compile(r"offset:(-?(?:0x[0-9a-fA-F]+|\d+))")
SREG = re.compile(r"^s\d+$|^s\[\d+:\d+\]$|^null$")
MEM = ("s_load", "s_buffer_load", "s_store", "buffer_", "global_", "ds_", "image_", "exp", "scratch_", "flat_")


def num(t):
    try:
        return int(t, 0)
    except ValueError:
        return None


def operands(t):
    parts = t.split(None, 1)
    return [x.strip() for x in parts[1].split(",")] if len(parts) > 1 else []


def features(lines):
    f = {k: collections.Counter() for k in ORDER}
    for t in lines:
        if not t or t == ".skip":
            continue
        o = classes.op(t)
        ops = operands(t.split(" offset:")[0] if " offset:" in t else t)
        # heap
        if o.startswith("s_load_dwordx") and len(ops) >= 3:
            last = ops[2].split()[0]
            if SREG.match(last) and last != "null":
                f["heap"][f"{o} at a register"] += 1
        if o in ("s_lshl_b32", "v_lshlrev_b32", "v_lshl_add_u32", "v_lshl_or_b32", "s_lshl_b64"):
            # Scalar or vector: the same shift (a value the round trip keeps in VGPRs is "uniform").
            amounts = [num(x) for x in ops[1:] if num(x) is not None]
            for a in amounts:
                if a in (4, 5):
                    f["heap"][f"shift by {a}"] += 1
        if o == "v_readfirstlane_b32":
            f["uniform"][o] += 1
        # loop
        if o.startswith("s_cbranch") or o == "s_branch":
            target = num(ops[0]) if ops else None
            if target is not None and (target & 0xFFFF) >= 0x8000:
                f["loop"][f"{o} backward"] += 1
        if o.startswith(("s_cmp", "v_cmp", "v_cmpx", "s_bitcmp")):
            for x in ops:
                v = num(x)
                if v is not None:
                    # The constant alone: v_cmpx / v_cmp + s_and exec and either operand order are
                    # forms of one compare.
                    f["loop"][f"compare {v}"] += 1
        # offset
        if o.startswith(MEM):
            m = OFFSET.search(t)
            if m:
                f["offset"][f"{o} offset:{int(m.group(1), 0)}"] += 1
            if o.startswith(("s_load", "s_buffer_load")) and len(ops) >= 3:
                v = num(ops[2].split()[0])
                if v is not None:
                    f["offset"][f"{o} +{v}"] += 1
        if o in ("s_mul_i32", "v_mul_lo_u32", "v_mul_u32_u24", "v_mad_u32_u24", "s_mulk_i32", "v_mad_u64_u32"):
            for x in ops[1:]:
                v = num(x)
                if v is not None and v not in (0, 1):
                    f["offset"][f"multiply {v}"] += 1
        if o in ("s_add_i32", "s_add_u32", "v_add_nc_u32", "v_add_co_u32", "s_addk_i32", "s_sub_i32", "v_sub_nc_u32",
                 "s_or_b32", "v_or_b32"):
            for x in ops[1:]:
                v = num(x)
                if v is not None and v != 0:
                    f["offset"][f"add/or {v}"] += 1
        # mask
        if "exec" in ops[:1] or (ops and ops[0].startswith("exec")) or "saveexec" in o:
            f["mask"][f"{o} writes exec"] += 1
        if o.startswith(("v_cmpx",)):
            f["mask"]["v_cmpx"] += 1
        if o.startswith(("v_mbcnt", "s_bcnt1", "s_ff1", "s_flbit")):
            f["mask"][o] += 1
        if o in ("v_readlane_b32", "v_writelane_b32") and len(ops) >= 3:
            f["mask"][f"{o} lane {ops[2]}" if num(ops[2]) is not None else f"{o} lane in a register"] += 1
        for pat in ("quad_perm:", "row_shr:", "row_shl:", "row_ror:", "row_mirror", "row_half_mirror", "row_share:",
                    "row_xmask:", "dpp8:", "swizzle("):
            if pat in t:
                at = t.index(pat)
                f["mask"][f"{o} {t[at:at + 24].split()[0]}"] += 1
        if o == "ds_swizzle_b32":
            m = OFFSET.search(t)
            f["mask"][f"ds_swizzle {m.group(1) if m else ''}"] += 1
        # memory: stores, atomics, samples, image reads and exports by kind (loads are merged,
        # split and made scalar or vector by the back end: not counted)
        kind = o[2:] if o.startswith("s_") else o
        if o.startswith(MEM) and "load" not in o:
            f["memory"][kind] += 1
    return f


def one(job):
    d, name, stage = job
    rt = d / (f"{name}.rt.bin" if stage == "cs" else f"{name}.rt.{stage}.bin")
    try:
        a = classes.disassemble(classes.code((d / f"{name}.game.bin").read_bytes()))
        b = classes.disassemble(classes.code(rt.read_bytes()))
    except OSError:
        return name, "no code", [], ""
    fa, fb = features(a), features(b)
    differ, first = [], ""
    for k in ORDER:
        if fa[k] != fb[k]:
            differ.append(k)
            if not first:
                only_a = sorted((fa[k] - fb[k]).items())[:6]
                only_b = sorted((fb[k] - fa[k]).items())[:6]
                fmt = lambda items: ", ".join(f"{x} x{c}" if c > 1 else x for x, c in items) or "-"
                first = f"{k}: game {fmt(only_a)} | ours {fmt(only_b)}"
    return name, "same" if not differ else "differs", differ, first


def main():
    args, stage = sys.argv[1:], "cs"
    while args and args[0].startswith("--"):
        opt = args.pop(0)
        if opt == "--stage":
            stage = args.pop(0).lower()
        else:
            sys.exit(f"unknown option {opt}")
    d = Path(args[0] if args else Path(r"C:\Project Americas\cache\shaders") / DIRS[stage])
    rows = [l.split("\t") for l in (d / "roundtrip.tsv").read_text().splitlines()[1:] if l]
    names = [r[0] for r in rows if r[1] == "different"]
    with ProcessPoolExecutor(max_workers=os.cpu_count()) as pool:
        res = list(pool.map(one, [(d, n, stage) for n in names], chunksize=16))
    res.sort()
    with open(d / "semantics.tsv", "w") as f:
        f.write("program\tverdict\tcategories\tfirst\n")
        for n, v, cats, first in res:
            f.write(f"{n}\t{v}\t{','.join(cats)}\t{first}\n")
    verdicts = collections.Counter(r[1] for r in res)
    print(f"{len(res)} differing programs: " + ", ".join(f"{k} {v}" for k, v in verdicts.most_common()))
    first_cat = collections.Counter(r[2][0] for r in res if r[2])
    print("first category that differs: " + ", ".join(f"{k} {first_cat[k]}" for k in ORDER if first_cat[k]))
    any_cat = collections.Counter(c for r in res for c in r[2])
    print("programs where a category differs: " + ", ".join(f"{k} {any_cat[k]}" for k in ORDER if any_cat[k]))


if __name__ == "__main__":
    main()
