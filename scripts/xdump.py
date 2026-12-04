# Every console container disassembled by the GDK's own tool (dxc -dumpbin -Fc), over all cores at
# low priority, and one summary row per precompiled shader:
#   container, shader index, marker (first 24 code bytes), dx stage, hw stage, compiler, pipeline,
#   entry name, wave size, vgprs, sgprs, lds, scratch, code bytes, VAlu, SAlu, VMem, SMem, LDS,
#   UncondBranch, CondBranch
import gzip
import os
import re
import subprocess
import sys
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

DXC = r"C:\Project Americas\tools\gdkx-tools\Microsoft GDK\bin\Scarlett\pixsc\dxc.exe"
PACK = Path(r"C:\Project Americas\cache\shaders\pack")
OUT = Path(r"C:\Project Americas\cache\shaders\xdump")
BELOW_NORMAL = 0x00004000


def dump(name):
    # Kept gzip-compressed (<container>.txt.gz): the listings are ~10x smaller that way.
    src = PACK / name
    dst = OUT / (src.stem + ".txt.gz")
    if not dst.exists():
        tmp = OUT / (src.stem + ".txt")
        if not tmp.exists():
            subprocess.run([DXC, "-dumpbin", str(src), "-Fc", str(tmp)], capture_output=True, creationflags=BELOW_NORMAL, cwd=Path(DXC).parent)
        if not tmp.exists():
            return [f"{src.stem}\t-\tno dump"]
        with open(tmp, "rb") as i, gzip.open(dst, "wb", compresslevel=6) as o:
            o.write(i.read())
        tmp.unlink()
    text = gzip.decompress(dst.read_bytes()).decode(errors="replace")
    rows = []
    for i, part in enumerate(re.split(r"^; Shader #\d+\s*$", text, flags=re.M)[1:]):
        def f(key, default="-"):
            m = re.search(r"^;\s+" + key + r":\s*(.*?)\s*$", part, re.M)
            return m.group(1) if m else default
        name_m = re.search(r"name_offset_bytes: \d+ \((.*?)\)", part)
        code = re.findall(r"// [0-9A-F]{12}: ((?:[0-9A-F]{8} ?)+)", part)
        words = " ".join(code).split()[:6]
        marker = "".join(bytes.fromhex(w)[::-1].hex() for w in words)
        stats = re.search(r"VAlu:(\d+),SAlu:(\d+),VMem:(\d+),SMem:(\d+),LDS:(\d+),WaitCntOnVMem:\d+,UncondBranch:(\d+),CondBranch:(\d+)", part)
        summary = re.search(r"NumVGPR=(\d+),NumSGPR=(\d+),LDS=(\d+),Scratch=(\d+),WaveSize=(\d+)", part)
        rows.append("\t".join([
            src.stem, str(i), marker, f("dx_shader_stage"), f("hw_shader_stage"), f("compiler"), f("pipeline"),
            name_m.group(1) if name_m else "-",
            summary.group(5) if summary else "-", summary.group(1) if summary else "-", summary.group(2) if summary else "-",
            summary.group(3) if summary else "-", summary.group(4) if summary else "-", f("code_size_in_bytes"),
            *(stats.groups() if stats else ["-"] * 7)]))
    return rows or [f"{src.stem}\t-\tno shaders"]


def main():
    OUT.mkdir(exist_ok=True)
    names = sorted(p.name for p in PACK.glob("*.dxbc"))
    head = "container\tindex\tmarker\tdx\thw\tcompiler\tpipeline\tentry\twave\tvgpr\tsgpr\tlds\tscratch\tbytes\tvalu\tsalu\tvmem\tsmem\tldsops\tubr\tcbr"
    with ProcessPoolExecutor(max_workers=os.cpu_count()) as pool, open(OUT / "summary.tsv", "w") as out:
        out.write(head + "\n")
        done = 0
        for rows in pool.map(dump, names, chunksize=16):
            for r in rows:
                out.write(r + "\n")
            done += 1
            if done % 2000 == 0:
                print(done, "of", len(names), flush=True)
    print("done", len(names))


if __name__ == "__main__":
    main()
