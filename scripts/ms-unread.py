# A mesh program's outputs no pixel program it can pair with reads, for the lifter's PC form
# (docs/notes/decompile.md, "Mesh outputs past 32 KiB"). D3D12 caps a mesh shader's outputs at
# 32 KiB (DXC's validator: element rows x columns x 4 bytes x align32(max vertices)); the console's
# limit is larger and 71 of the game's mesh programs pass D3D12's. A pixel program can pair with a
# mesh program when every GENERIC input semantic it has (the GDK dump's input_semantic usage_idx,
# the hardware's link id) is among the mesh program's outputs; an output none of those reads is
# left out of the PC form where it does not fit (lift.cpp, LiftVsIo::unread). The runtime, which
# knows the pipeline's pixel program, can narrow this further.
#
#   python -I scripts\ms-unread.py <pixel lift.tsv> <mesh lift.tsv>
#
# The lift.tsv files name the programs (any full `am-shaders lift ps|ms` run's). Writes
# C:\Project Americas\cache\shaders\lift-ms-unread.tsv (game data, outside the repository): name,
# tab, the unread output registers by commas; mesh programs with none are left out.
import gzip
import os
import re
import sys
from concurrent.futures import ProcessPoolExecutor

XDUMP = "C:/Project Americas/cache/shaders/xdump/"
OUT = "C:/Project Americas/cache/shaders/lift-ms-unread.tsv"
BLOCK = re.compile(r";\s+(input|output)_semantic\[\d+\] \{(.*?)\}", re.S)


def semantics(name):
    """The GENERIC input and output link ids of a program's container dump, each with its
    fp16_mode (a 16-bit parameter pairs with a 16-bit one only)."""
    try:
        with gzip.open(XDUMP + name.split("_")[0] + ".txt.gz", "rt", errors="replace") as f:
            text = f.read()
    except OSError:
        return name, (None, None), None
    sets = {"input": set(), "output": set()}
    packed = set()  # a pixel program's packed inputs (their first ids)
    for kind, body in BLOCK.findall(text):
        if not re.search(r"usage: GENERIC\b", body):
            continue
        idx = int(re.search(r"usage_idx: (\d+)", body).group(1))
        half = bool(re.search(r"fp16_mode: 1", body))
        sets[kind].add((idx, half))
        # A packed parameter (fp16_pack2) carries both halves in one parameter, linked by its first
        # id: a pixel program's usage_idx2 names its second half, which a mesh program's dump does
        # not (it repeats usage_idx); its second register is the next one (the lifter pairs it the
        # same way: vs_declare). So a pixel program pairs by the first id alone (0edbe308, link 13
        # with usage_idx2 19, pairs with 183d967e's packed 13), and reading it reads both
        # registers.
        if re.search(r"fp16_pack2: 1", body):
            if kind == "output":
                sets[kind].add((idx + 1, half))
            else:
                packed.add(idx)
    return name, (frozenset(sets["input"]), frozenset(packed)), frozenset(sets["output"])


def names(tsv):
    with open(tsv, encoding="utf-8") as f:
        return [line.split("\t")[0] for line in f if line.strip() and not line.startswith("stage") and "\t" in line]


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__ or "usage: ms-unread.py <pixel lift.tsv> <mesh lift.tsv>")
    ps, ms = names(sys.argv[1]), names(sys.argv[2])
    with ProcessPoolExecutor(os.cpu_count()) as pool:
        pixel = list(pool.map(semantics, ps, chunksize=64))
        mesh = list(pool.map(semantics, ms, chunksize=64))
    inputs = {i for _, i, _ in pixel if i[0] is not None}  # distinct (input, packed) sets
    lines = []
    for name, _, out in mesh:
        if not out:
            continue
        read = set()
        for i, packed in inputs:
            if i <= out:
                read |= {k for k, _ in i} | {k + 1 for k in packed}
        unread = sorted({k for k, _ in out} - read)
        if unread:
            lines.append(name + "\t" + ",".join(map(str, unread)) + "\n")
    with open(OUT, "w", encoding="utf-8", newline="\n") as f:
        f.write("# scripts/ms-unread.py: mesh program, its output registers no pixel program it can pair with reads\n")
        f.writelines(lines)
    print(f"{len(mesh)} mesh programs, {len(set(inputs))} distinct pixel input sets: {len(lines)} with unread outputs -> {OUT}")


if __name__ == "__main__":
    main()
