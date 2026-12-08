# The decompile's proof (docs/notes/decompile.md): every program `am-shaders lift` wrote goes
# through the console's own compiler (xbox-roundtrip) and is compared with the game's program.
#
#   python -I scripts\roundtrip.py [--tool <xbox-roundtrip.exe>] [--stage cs | vs | ps | ms] [--fresh] [<lift dir>]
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
#
# The console compiler's output depends only on what it is given, so it is kept by that: CACHE
# holds each compiled program (and its .meta) under the hash of the tool's binary, the stage and
# every input (the DXIL, root signature, partner VS, render target formats). A program whose
# inputs were compiled before (by any run, any lift folder, any worker) is not compiled again:
# a run compiles only the programs a lifter change touched. Failures are not kept. --fresh
# compiles everything again (and refreshes the cache).
import hashlib
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import memgate  # noqa: E402

TOOL = Path(r"C:\Project Americas\build\release\bin\xbox-roundtrip.exe")
CACHE = Path(r"C:\Project Americas\cache\shaders\roundtrip")
BELOW_NORMAL = 0x00004000


def keep(src, dst):
    # Copied beside, then renamed: a reader (another run) never sees half a file.
    tmp = dst.with_name(f"{dst.name}.{os.getpid()}.tmp")
    shutil.copyfile(src, tmp)
    # Two programs with the same inputs, kept at the same moment by two workers: Windows refuses
    # the second rename while the first is in progress. The other copy is the same.
    for _ in range(100):
        try:
            os.replace(tmp, dst)
            return
        except PermissionError:
            if dst.exists():
                os.unlink(tmp)
                return
            time.sleep(0.05)
    os.replace(tmp, dst)


def prepare(dxil, tool, tool_id, stage, fresh):
    # What to run for one program and where its result goes: (name, cmd | None, out, kept, game,
    # failure). cmd None: from the cache (or a failure, given).
    dxil = Path(dxil)
    name = dxil.stem
    rs, game, out = dxil.with_suffix(".rs"), dxil.with_suffix(".game.bin"), dxil.with_suffix(".rt.bin")
    inputs = [stage.encode(), dxil.read_bytes(), rs.read_bytes() if rs.exists() else b""]
    if stage == "cs":
        cmd = [tool, "compute", str(dxil), str(out), str(rs)]
    else:
        prefix = dxil.with_suffix(".rt")
        out = Path(f"{prefix}.{stage}.bin")
        partner = dxil.with_suffix(".partner.dxil")
        if stage == "vs":
            cmd = [tool, "graphics", str(dxil), "-", str(prefix), str(rs)]
        elif stage == "ms":
            # A mesh pipeline (xbox-roundtrip mesh): the mesh program, a pixel partner reading its
            # outputs where there is one (docs/notes/decompile-ms.md).
            cmd = [tool, "mesh", str(dxil), str(partner) if partner.exists() else "-", str(prefix), str(rs)]
            if partner.exists():
                inputs.append(partner.read_bytes())
        elif partner.exists():
            cmd = [tool, "graphics", str(partner), str(dxil), str(prefix), str(rs)]
            inputs.append(partner.read_bytes())
            # The render targets' formats the game's export patches show (am-shaders lift).
            rtv = dxil.with_suffix(".rtv")
            if rtv.exists():
                cmd += ["--rtv", rtv.read_text().strip()]
                inputs.append(rtv.read_text().strip().encode())
        else:
            return name, None, out, None, game, "no partner VS (<name>.partner.dxil)"
    h = hashlib.sha256(tool_id.encode())
    for part in inputs:
        h.update(len(part).to_bytes(8, "little"))
        h.update(part)
    kept = CACHE / f"{h.hexdigest()}.bin"
    if not fresh and kept.exists():
        return name, None, out, kept, game, None
    return name, cmd, out, kept, game, None


def compare(name, out, game, cached):
    a, b = game.read_bytes(), out.read_bytes()
    if len(b) < len(a):
        return name, "different", f"ours {len(b)} bytes, the game's {len(a)}", cached
    if a[24:] == b[24:len(a)]:
        return name, "identical", "", cached
    first = next(i for i in range(24, len(a)) if a[i] != b[i])
    return name, "different", f"from dword {first // 4} of {len(a) // 4}", cached


def from_cache(name, out, kept, game):
    keep(kept, out)
    if Path(f"{kept}.meta").exists():
        keep(Path(f"{kept}.meta"), Path(f"{out}.meta"))
    return compare(name, out, game, True)


def compiled(name, p, out, kept, game):
    # A finished compile: kept in the cache and compared (failures are not kept).
    err = p.stderr.read() if p.stderr else ""
    if p.returncode != 0 or not out.exists():
        return name, "compile failed", " ".join(err.split())[:300], False
    meta = Path(f"{out}.meta")
    if meta.exists():
        keep(meta, Path(f"{kept}.meta"))
    keep(out, kept)
    return compare(name, out, game, False)


def main():
    args, tool, stage, fresh = sys.argv[1:], str(TOOL), "cs", False
    while args and args[0].startswith("--"):
        opt = args.pop(0)
        if opt == "--tool":
            tool = args.pop(0)
        elif opt == "--stage":
            stage = args.pop(0).lower()
        elif opt == "--fresh":
            fresh = True
        else:
            sys.exit(f"unknown option {opt}")
    lift = Path(args[0] if args else r"C:\Project Americas\cache\shaders\lift")
    CACHE.mkdir(parents=True, exist_ok=True)
    tool_id = hashlib.sha256(Path(tool).read_bytes()).hexdigest()
    # What the last `am-shaders lift` lifted (files of earlier lifts may remain beside them).
    lines = (lift / "lift.tsv").read_text().splitlines()[1:]
    files = [lift / (l.split("\t")[0] + ".dxil") for l in lines if l.split("\t")[2] in ("lifted", "pc invalid")]
    # The largest programs first: the long compiles start at once and no worker is left alone
    # with one at the end. The results are written by name. One compile a core, each started only
    # when the memory gate allows (memgate.py: while the game runs, the free physical memory must
    # cover the job's measured peak).
    files.sort(key=lambda f: -f.stat().st_size)
    gate = memgate.Gate(f"roundtrip-{stage}")
    # A line a program as it finishes, on stderr (a progress console follows it; stdout keeps the
    # summary for scripts).
    results = []

    def done(res):
        results.append(res)
        name, result, detail, cached = res
        print(f"round trip {stage} {len(results)}/{len(files)}  {name}  {result}{' ' + detail if detail else ''}"
              f"  ({'cache' if cached else 'compiled'})", file=sys.stderr, flush=True)

    pending = []
    for f in files:
        name, cmd, out, kept, game, failure = prepare(f, tool, tool_id, stage, fresh)
        if failure:
            done((name, "compile failed", failure, False))
        elif cmd is None:
            done(from_cache(name, out, kept, game))
        else:
            pending.append((name, cmd, out, kept, game))
    pending.reverse()  # popped from the end: largest first
    running = []  # (name, popen, out, kept, game, stderr file)
    workers = os.cpu_count()
    last_save = time.monotonic()
    while pending or running:
        still = []
        for job in running:
            name, p, out, kept, game, errf = job
            if p.poll() is None:
                still.append(job)
                continue
            gate.measured(name, p)
            errf.seek(0)
            p.stderr = errf
            done(compiled(name, p, out, kept, game))
            errf.close()
        running = still
        started = False
        while pending and len(running) < workers and gate.may_start(pending[-1][0], [(r[0], r[1]) for r in running]):
            name, cmd, out, kept, game = pending.pop()
            if out.exists():
                out.unlink()
            errf = tempfile.TemporaryFile("w+", encoding="utf-8", errors="replace")
            p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=errf, text=True, creationflags=BELOW_NORMAL)
            running.append((name, p, out, kept, game, errf))
            started = True
        if time.monotonic() - last_save > 30:
            gate.save()
            last_save = time.monotonic()
        if not started:
            time.sleep(0.05 if running else 1)
    gate.save()
    results.sort(key=lambda r: r[0])
    with open(lift / "roundtrip.tsv", "w") as f:
        f.write("program\tresult\tdetail\n")
        for name, result, detail, _ in results:
            f.write(f"{name}\t{result}\t{detail}\n")
    counts = {}
    for _, result, _, _ in results:
        counts[result] = counts.get(result, 0) + 1
    cached = sum(1 for r in results if r[3])
    print(f"{len(results)} programs: " + ", ".join(f"{k} {v}" for k, v in sorted(counts.items())) +
          f" ({len(results) - cached} compiled, {cached} from the cache)")
    for name, result, detail, _ in results:
        if result != "identical":
            print(f"  {name}: {result} {detail}")


if __name__ == "__main__":
    main()
