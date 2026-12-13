# Pair lifts of mesh programs (docs/notes/decompile.md, "Mesh outputs past 32 KiB"). Where a mesh
# program's outputs pass D3D12's 32 KiB, its shared lift leaves out outputs no pixel program it can
# pair with reads (scripts/ms-unread.py). A pixel program that reads one of them does not link with
# it (the driver: E_INVALIDARG). For such a pair this makes a lift of the mesh program that leaves
# out only what that pixel program does not read, installed as
# <cache>\shaders\lifted\<mesh marker>.<pixel marker>.dxil (and .rs where the lift has one), which
# the runtime takes for that pipeline before the shared <mesh marker>.dxil.
#
#   python -I scripts\ms-pair.py <pairs file> [--install]
#
# The pairs file: lines with two 48-hex markers in either order (the runtime's "host pipeline for a
# mesh pipeline: FAILED ... programs A B" lines, or their markers with a count before them); lines
# with one marker are left out (no pixel program). Each pair: whether the shared lift links (the
# pixel program's input semantics among the mesh lift's outputs), and where it does not, the pair
# lift and whether it links. --install copies the pair lifts that link, never while americas.exe
# runs.
import concurrent.futures as cf
import importlib.util
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = "C:/Project Americas"
LIFTED = ROOT + "/cache/shaders/lifted/"
EXE = ROOT + "/build/release/bin/am-shaders.exe"  # the lifter the shared lifts come from (main's)
DXC = ROOT + "/tools/rdts/RadeonDeveloperToolSuite-2026-10-02-1872/utils/dx12/dxc/v1.8.2505.1/dxc.exe"
HERE = os.path.dirname(os.path.abspath(__file__))
_spec = importlib.util.spec_from_file_location("ms_unread", os.path.join(HERE, "ms-unread.py"))
ms_unread = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(ms_unread)

# The system values a pixel program's inputs have that no mesh output gives (the rasterizer's).
RASTER = {"SV_ISFRONTFACE", "SV_SAMPLEINDEX", "SV_COVERAGE", "SV_INNERCOVERAGE", "SV_BARYCENTRICS", "SV_SHADINGRATE"}


def containers():
    """Marker -> (container, hardware stage), from the dump's summary."""
    out = {}
    with open(ROOT + "/cache/shaders/xdump/summary.tsv", encoding="utf-8") as f:
        next(f)
        for line in f:
            c = line.split("\t")
            out[c[2]] = (c[0], c[4])
    return out


def signature(path, which, rows=False):
    """The (name, index) pairs of a DXIL file's `which` signature ("Input" or "Output"; a mesh
    program's vertex outputs are its first Output one); with `rows`, the registers of its
    elements that are not the rasterizer's."""
    r = subprocess.run([DXC, "-dumpbin", path], capture_output=True, text=True, errors="replace")
    if r.returncode != 0:
        return None
    lines = r.stdout.splitlines()
    for k, line in enumerate(lines):
        if line.strip() == f"; {which} signature:":
            out = set()
            for row in lines[k + 4 :]:
                m = re.match(r";\s+(\w+)\s+(\d+)\s+[xyzw ]+\s+(\d+)\s", row)
                if not m:
                    break
                if rows:
                    if m.group(1).upper() not in RASTER:
                        out.add(int(m.group(3)))
                else:
                    out.add((m.group(1).upper(), int(m.group(2))))
            return out
    return None


def missing(mesh_dxil, pixel_dxil):
    """The pixel program's input semantics the mesh lift does not output (None: unreadable)."""
    outs, ins = signature(mesh_dxil, "Output"), signature(pixel_dxil, "Input")
    if outs is None or ins is None:
        return None
    return sorted(e for e in ins if e[0] not in RASTER and e not in outs)


def pair(job):
    mesh, pixel, mc, pc = job
    shared = LIFTED + mesh + ".dxil"
    pixel_dxil = LIFTED + pixel + ".dxil"
    if not os.path.exists(shared) or not os.path.exists(pixel_dxil):
        return mesh, pixel, "not installed", None
    gap = missing(shared, pixel_dxil)
    if gap is None:
        return mesh, pixel, "unreadable", None
    if not gap:
        return mesh, pixel, "links", None
    # The pair's unread outputs: the mesh program's output registers (OSG1's rows; a packed
    # parameter's second half has a row the dump's link ids do not name) that are not rows of the
    # pixel lift's inputs (which leaves out the inputs it never reads).
    read = signature(pixel_dxil, "Input", rows=True)
    if read is None:
        return mesh, pixel, "unreadable", None
    unread = sorted(set(range(32)) - read)
    work = tempfile.mkdtemp(prefix="ms-pair-", dir=ROOT + "/work")
    table = os.path.join(work, "unread.tsv")
    with open(table, "w", encoding="utf-8", newline="\n") as f:
        f.write(mc + "_0\t" + ",".join(map(str, unread)) + "\n")
    env = dict(os.environ, AMERICAS_LIFT_MS_UNREAD=table)
    subprocess.run([EXE, "lift", mc, "--raw", work], capture_output=True, env=env)
    lifted = os.path.join(work, mc + "_0.pc.dxil")
    if not os.path.exists(lifted):
        status = open(os.path.join(work, "lift.tsv"), encoding="utf-8", errors="replace").read().splitlines()[-1] if os.path.exists(os.path.join(work, "lift.tsv")) else "no lift.tsv"
        return mesh, pixel, "pair lift refused: " + status.split("\t")[-1], gap
    still = missing(lifted, pixel_dxil)
    if still:
        return mesh, pixel, "pair lift still lacks " + " ".join(f"{n}{i}" for n, i in still), gap
    return mesh, pixel, "pair lift links:" + work, gap


def running():
    r = subprocess.run(["tasklist", "/FI", "IMAGENAME eq americas.exe"], capture_output=True, text=True)
    return "americas.exe" in r.stdout.lower()


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    if len(args) != 1:
        sys.exit("usage: ms-pair.py <pairs file> [--install]")
    install = "--install" in sys.argv
    by_marker = containers()
    jobs, seen = [], set()
    for line in open(args[0], encoding="utf-8"):
        markers = re.findall(r"\b[0-9a-f]{48}\b", line)
        if len(markers) != 2:
            continue
        a, b = (by_marker.get(m) for m in markers)
        if not a or not b:
            continue
        mesh, pixel = (markers[0], markers[1]) if a[1] == "PRS" else (markers[1], markers[0])
        if (mesh, pixel) in seen:
            continue
        seen.add((mesh, pixel))
        jobs.append((mesh, pixel, by_marker[mesh][0], by_marker[pixel][0]))
    with cf.ProcessPoolExecutor(os.cpu_count()) as ex:
        results = list(ex.map(pair, jobs))
    made = []
    for mesh, pixel, status, gap in results:
        lacks = " (shared lift lacks " + " ".join(f"{n}{i}" for n, i in gap) + ")" if gap else ""
        print(f"{mesh[:8]} + {pixel[:8]}: {status.split(':')[0] if status.startswith('pair lift links') else status}{lacks}")
        if status.startswith("pair lift links:"):
            made.append((mesh, pixel, status.split(":", 1)[1]))
    if install and made:
        if running():
            sys.exit("americas.exe is running: nothing installed")
        for mesh, pixel, work in made:
            mc = by_marker[mesh][0]
            shutil.copyfile(os.path.join(work, mc + "_0.pc.dxil"), LIFTED + mesh + "." + pixel + ".dxil")
            rs = os.path.join(work, mc + "_0.rs")
            if os.path.exists(rs) and os.path.exists(LIFTED + mesh + ".rs"):
                shutil.copyfile(rs, LIFTED + mesh + "." + pixel + ".rs")
        print(f"installed {len(made)} pair lifts")
    for _, _, work in made:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    main()
