# The decompile's proof (docs/notes/decompile.md): every program `am-shaders lift` wrote goes
# through the console's own compiler (xbox-roundtrip) and is compared with the game's program.
#
#   python -I scripts\roundtrip.py [<lift dir>]   (default C:\Project Americas\cache\shaders\lift)
#
# Each <name>.dxil (the console form, with <name>.rs, its root signature) compiles to
# <name>.rt.bin; the game's program is <name>.game.bin (<name>.pc.dxil is the PC form). Identical: every byte after the first 24 (the DXIL's hash, which
# differs by nature) up to the game's program's end (the console compiler's serialized blob has a
# trailer after it). Results in roundtrip.tsv beside them; a summary on stdout.
import os
import subprocess
import sys
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

TOOL = Path(r"C:\Project Americas\build\release\bin\xbox-roundtrip.exe")
BELOW_NORMAL = 0x00004000


def check(dxil):
    dxil = Path(dxil)
    name = dxil.stem
    rs, game, out = dxil.with_suffix(".rs"), dxil.with_suffix(".game.bin"), dxil.with_suffix(".rt.bin")
    r = subprocess.run([str(TOOL), "compute", str(dxil), str(out), str(rs)], capture_output=True, text=True,
                       creationflags=BELOW_NORMAL)
    if r.returncode != 0:
        return name, "compile failed", (r.stderr or r.stdout).strip().replace("\t", " ").replace("\n", " ")[:300]
    a, b = game.read_bytes(), out.read_bytes()
    if len(b) < len(a):
        return name, "different", f"ours {len(b)} bytes, the game's {len(a)}"
    if a[24:] == b[24:len(a)]:
        return name, "identical", ""
    first = next(i for i in range(24, len(a)) if a[i] != b[i])
    return name, "different", f"from dword {first // 4} of {len(a) // 4}"


def main():
    lift = Path(sys.argv[1] if len(sys.argv) > 1 else r"C:\Project Americas\cache\shaders\lift")
    # What the last `am-shaders lift` lifted (files of earlier lifts may remain beside them).
    lines = (lift / "lift.tsv").read_text().splitlines()[1:]
    files = [lift / (l.split("\t")[0] + ".dxil") for l in lines if l.split("\t")[2] in ("lifted", "pc invalid")]
    results = []
    with ProcessPoolExecutor(max_workers=os.cpu_count()) as pool:
        for res in pool.map(check, files, chunksize=4):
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
