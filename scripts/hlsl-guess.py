# The decompile's lab (docs/notes/decompile.md): HLSL guesses at a game program, compiled by the
# GDK's dxc (front end) and the console back end (xbox-roundtrip), compared with the game's code.
# What a guess that comes out identical says about the source (a loop, single stores, operand
# order, ...) becomes a rule of the lifter.
#
#   python -I scripts\hlsl-guess.py [options] <lift dir>\<name>.game.bin <guess.hlsl> [<guess.hlsl> ...]
#   python -I scripts\hlsl-guess.py [options] precompile <guess.hlsl> [...]
#
# Options:
#   --tool <xbox-roundtrip.exe>  the round trip to use (default: build\release's)
#   --stage cs | vs | ps         the stage compared (default cs). For vs and ps a guess holds two
#                                entries, `vsmain` and `psmain` (the PS may be left out for a VS
#                                guess: the pipeline then has none); both go through one graphics
#                                pipeline (xbox-roundtrip graphics) and the stage named is compared.
#   --rt "<options>"             graphics options for xbox-roundtrip (--input, --rtv, --dsv,
#                                --topology, --ngg, --blend, --so: see its main.cpp)
#   -D NAME[=V]                  a define for dxc (repeatable)
#   --dxc "<options>"            more dxc options (e.g. -enable-16bit-types: the game's native
#                                halves, whose 16-bit outputs pack in pairs)
#
# `precompile` in place of the game's program compares with dxc's own precompiled program of the
# same stage (the GDK's dxc precompiles as the game's build did; -dumpbin shows it): which
# pipeline settings give the code the precompile gives (docs/notes/decompile-vs.md).
#
# Each guess needs a [RootSignature(...)] attribute (dxc precompiles only with one); the round
# trip uses <name>.rs beside the game's program when there is one (the lift's: the game's root
# layout). Per guess: identical, or the first differing dword and both listings side by side
# (llvm-mc, gfx1030). Writes <guess>.dxbc (<guess>.vs.dxbc, .ps.dxbc), .ll (DXC's DXIL as text)
# and .rt.bin (graphics: <guess>.rt.<stage>.bin for every stage made) beside it.
import re
import shlex
import subprocess
import sys
from pathlib import Path

DXC = r"C:\Project Americas\tools\gdkx-tools\Microsoft GDK\bin\Scarlett\pixsc\dxc.exe"
RT = r"C:\Project Americas\build\release\bin\xbox-roundtrip.exe"
MC = r"C:\Project Americas\tools\llvm-amdgpu-23.1.6\bin\llvm-mc.exe"


def listing(path_or_bytes, limit):
    # The code after its 24-byte hash, up to `limit`, without the s_code_end padding.
    b = path_or_bytes if isinstance(path_or_bytes, bytes) else Path(path_or_bytes).read_bytes()
    b = b[24:limit]
    while b.endswith(bytes.fromhex("00009fbf")):
        b = b[:-4]
    text = " ".join(f"0x{x:02x}" for x in b)
    r = subprocess.run([MC, "--disassemble", "-triple=amdgcn", "-mcpu=gfx1030"], input=text, capture_output=True, text=True)
    return [l.split("//")[0].strip() for l in r.stdout.splitlines() if l.strip() and not l.strip().startswith(".text")]


def precompiled(container, stage):
    # dxc's own precompiled program of a hardware stage (VS, PS, CS), from its -dumpbin listing:
    # the code words in each line's comment.
    r = subprocess.run([DXC, "-dumpbin", str(container)], capture_output=True, text=True, errors="replace")
    m = re.search(r"; %s \{(.*?); end" % stage.upper(), r.stdout, re.S)
    if not m:
        return None
    words = []
    for line in m.group(1).splitlines():
        mm = re.search(r"// [0-9A-F]{12}: ((?:[0-9A-F]{8} ?)+)", line)
        if mm:
            words += mm.group(1).split()
    return b"".join(int(w, 16).to_bytes(4, "little") for w in words)


def compare(name, a, out):
    # a: the program compared against (bytes); out: the round trip's program (path).
    b = Path(out).read_bytes()
    if len(b) >= len(a) and a[24:] == b[24:len(a)]:
        print(f"{name}: identical")
        return
    first = next((i for i in range(24, min(len(a), len(b))) if a[i] != b[i]), min(len(a), len(b)))
    print(f"{name}: different from dword {first // 4} of {len(a) // 4} (game | guess)")
    ga, gb = listing(a, len(a)), listing(b, len(a))
    for k in range(max(len(ga), len(gb))):
        x = ga[k] if k < len(ga) else ""
        y = gb[k] if k < len(gb) else ""
        print(f"  {'  ' if x == y else '!='} {x:<56} {y}")


def dxc(args):
    r = subprocess.run([DXC] + args, capture_output=True, text=True)
    return None if r.returncode == 0 else (r.stderr or r.stdout)[:400]


def main():
    args = sys.argv[1:]
    tool, stage, rt_opts, defines = RT, "cs", [], []
    while args and args[0].startswith("-") and args[0] != "-":
        opt = args.pop(0)
        if opt == "--tool":
            tool = args.pop(0)
        elif opt == "--stage":
            stage = args.pop(0).lower()
        elif opt == "--rt":
            rt_opts = shlex.split(args.pop(0), posix=False)
        elif opt == "-D":
            defines += ["-D", args.pop(0)]
        elif opt == "--dxc":
            defines += shlex.split(args.pop(0), posix=False)
        else:
            sys.exit(f"unknown option {opt}")
    target = args[0]
    game = None if target == "precompile" else Path(target)
    a = game.read_bytes() if game else None
    rs = game.with_name(game.name.replace(".game.bin", ".rs")) if game else None
    rs_args = [str(rs)] if rs and rs.exists() else []
    for h in map(Path, args[1:]):
        ll = h.with_suffix(".ll")
        if stage == "cs":
            dxbc, out = h.with_suffix(".dxbc"), h.with_suffix(".rt.bin")
            err = dxc(["-T", "cs_6_6", "-E", "main", "-Fo", str(dxbc), "-Fc", str(ll), str(h)] + defines)
            if err:
                print(f"{h.name}: dxc failed: {err}")
                continue
            r = subprocess.run([tool, "compute", str(dxbc), str(out)] + rs_args, capture_output=True, text=True)
            if r.returncode:
                print(f"{h.name}: round trip failed: {(r.stderr or r.stdout)[:400]}")
                continue
            compare(h.name, a if a is not None else precompiled(dxbc, "CS"), out)
            continue
        text = h.read_text()
        vs, ps = h.with_suffix(".vs.dxbc"), h.with_suffix(".ps.dxbc")
        err = dxc(["-T", "vs_6_6", "-E", "vsmain", "-Fo", str(vs), "-Fc", str(h.with_suffix(".vs.ll")), str(h)] + defines)
        if not err and ("psmain" in text or stage == "ps"):
            err = dxc(["-T", "ps_6_6", "-E", "psmain", "-Fo", str(ps), "-Fc", str(h.with_suffix(".ps.ll")), str(h)] + defines)
        elif not err:
            ps = None
        if err:
            print(f"{h.name}: dxc failed: {err}")
            continue
        prefix = h.with_suffix(".rt")
        r = subprocess.run([tool, "graphics", str(vs), str(ps) if ps else "-", str(prefix)] + (rs_args or ["-"]) + rt_opts,
                           capture_output=True, text=True)
        if r.returncode:
            print(f"{h.name}: round trip failed: {(r.stderr or r.stdout)[:400]}")
            continue
        out = Path(f"{prefix}.{stage}.bin")
        if not out.exists():
            print(f"{h.name}: the pipeline made no {stage.upper()} ({r.stdout.strip()})")
            continue
        want = a if a is not None else precompiled(vs if stage == "vs" else ps, stage)
        if want is None:
            print(f"{h.name}: dxc precompiled no {stage.upper()}")
            continue
        compare(h.name, want, out)


if __name__ == "__main__":
    main()
