# The decompile's proof (docs/notes/decompile.md): every program `am-shaders lift` wrote goes
# through the console's own compiler (xbox-roundtrip) and is compared with the game's program.
#
#   python -I scripts\roundtrip.py [--tool <xbox-roundtrip.exe>] [--stage cs | vs | ps] [<lift dir>]
#   (defaults: C:\Project Americas\cache\shaders\lift, build\release's tool, compute)
#
# Each <name>.dxil (the console form, with <name>.rs, its root signature) compiles to
# <name>.rt.bin; the game's program is <name>.game.bin (<name>.pc.dxil is the PC form). Identical: every byte after the first 24 (the DXIL's hash, which
# differs by nature) up to the game's program's end (the console compiler's serialized blob has a
# trailer after it). Results in roundtrip.tsv beside them; a summary on stdout.
#
# Vertex programs (--stage vs) go through a graphics pipeline with no PS (lab: the VS's code is
# the same with or without one) and the input layout the VS's signature gives (xbox-roundtrip
# graphics; docs/notes/decompile-vs.md); <name>.rt.vs.bin is compared. Pixel programs (--stage
# ps) need a VS whose outputs match their inputs: <name>.partner.dxil beside them, and take their
# render targets' formats from <name>.rtv where there is one (docs/notes/decompile-ps.md).
import os
import subprocess
import sys
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

TOOL = Path(r"C:\Project Americas\build\release\bin\xbox-roundtrip.exe")
BELOW_NORMAL = 0x00004000


def check(job):
    dxil, tool, stage = job
    dxil = Path(dxil)
    name = dxil.stem
    rs, game, out = dxil.with_suffix(".rs"), dxil.with_suffix(".game.bin"), dxil.with_suffix(".rt.bin")
    if stage == "cs":
        cmd = [tool, "compute", str(dxil), str(out), str(rs)]
    else:
        prefix = dxil.with_suffix(".rt")
        out = Path(f"{prefix}.{stage}.bin")
        partner = dxil.with_suffix(".partner.dxil")
        if stage == "vs":
            cmd = [tool, "graphics", str(dxil), "-", str(prefix), str(rs)]
        elif partner.exists():
            cmd = [tool, "graphics", str(partner), str(dxil), str(prefix), str(rs)]
            # The render targets' formats the game's export patches show (am-shaders lift).
            rtv = dxil.with_suffix(".rtv")
            if rtv.exists():
                cmd += ["--rtv", rtv.read_text().strip()]
        else:
            return name, "compile failed", "no partner VS (<name>.partner.dxil)"
    r = subprocess.run(cmd, capture_output=True, text=True, creationflags=BELOW_NORMAL)
    if r.returncode != 0 or not out.exists():
        return name, "compile failed", (r.stderr or r.stdout).strip().replace("\t", " ").replace("\n", " ")[:300]
    a, b = game.read_bytes(), out.read_bytes()
    if len(b) < len(a):
        return name, "different", f"ours {len(b)} bytes, the game's {len(a)}"
    if a[24:] == b[24:len(a)]:
        return name, "identical", ""
    first = next(i for i in range(24, len(a)) if a[i] != b[i])
    return name, "different", f"from dword {first // 4} of {len(a) // 4}"


def main():
    args, tool, stage = sys.argv[1:], str(TOOL), "cs"
    while args and args[0].startswith("--"):
        opt = args.pop(0)
        if opt == "--tool":
            tool = args.pop(0)
        elif opt == "--stage":
            stage = args.pop(0).lower()
        else:
            sys.exit(f"unknown option {opt}")
    lift = Path(args[0] if args else r"C:\Project Americas\cache\shaders\lift")
    # What the last `am-shaders lift` lifted (files of earlier lifts may remain beside them).
    lines = (lift / "lift.tsv").read_text().splitlines()[1:]
    files = [lift / (l.split("\t")[0] + ".dxil") for l in lines if l.split("\t")[2] in ("lifted", "pc invalid")]
    results = []
    with ProcessPoolExecutor(max_workers=os.cpu_count()) as pool:
        for res in pool.map(check, [(f, tool, stage) for f in files], chunksize=4):
            results.append(res)
    with open(lift / "roundtrip.tsv", "w") as f:
        f.write("program\tresult\tdetail\n")
        for name, result, detail in results:
            f.write(f"{name}\t{result}\t{detail}\n")
    counts = {}
    for _, result, _ in results:
        counts[result] = counts.get(result, 0) + 1
    print(f"{len(results)} programs: " + ", ".join(f"{k} {v}" for k, v in sorted(counts.items())))
    for name, result, detail in results:
        if result != "identical":
            print(f"  {name}: {result} {detail}")


if __name__ == "__main__":
    main()
