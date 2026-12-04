# The decompile's lab (docs/notes/decompile.md): HLSL guesses at a game program, compiled by the
# GDK's dxc (front end) and the console back end (xbox-roundtrip), compared with the game's code.
# What a guess that comes out identical says about the source (a loop, single stores, operand
# order, ...) becomes a rule of the lifter.
#
#   python -I scripts\hlsl-guess.py <lift dir>\<name>.game.bin <guess.hlsl> [<guess.hlsl> ...]
#
# Each guess needs a [RootSignature(...)] attribute (dxc precompiles only with one); the round
# trip uses <name>.rs beside the game's program when there is one (the lift's: the game's root
# layout). Per guess: identical, or the first differing dword and both listings side by side
# (llvm-mc, gfx1030). Writes <guess>.dxbc, .ll (DXC's DXIL as text) and .rt.bin beside it.
import subprocess
import sys
from pathlib import Path

DXC = r"C:\Project Americas\tools\gdkx-tools\Microsoft GDK\bin\Scarlett\pixsc\dxc.exe"
RT = r"C:\Project Americas\build\release\bin\xbox-roundtrip.exe"
MC = r"C:\Project Americas\tools\llvm-amdgpu-23.1.6\bin\llvm-mc.exe"


def listing(path, limit):
    # The code after its 24-byte hash, up to `limit`, without the s_code_end padding.
    b = Path(path).read_bytes()[24:limit]
    while b.endswith(bytes.fromhex("00009fbf")):
        b = b[:-4]
    text = " ".join(f"0x{x:02x}" for x in b)
    r = subprocess.run([MC, "--disassemble", "-triple=amdgcn", "-mcpu=gfx1030"], input=text, capture_output=True, text=True)
    return [l.split("//")[0].strip() for l in r.stdout.splitlines() if l.strip() and not l.strip().startswith(".text")]


def main():
    game = Path(sys.argv[1])
    a = game.read_bytes()
    rs = game.with_name(game.name.replace(".game.bin", ".rs"))
    for h in map(Path, sys.argv[2:]):
        dxbc, ll, out = h.with_suffix(".dxbc"), h.with_suffix(".ll"), h.with_suffix(".rt.bin")
        r = subprocess.run([DXC, "-T", "cs_6_6", "-E", "main", "-Fo", str(dxbc), "-Fc", str(ll), str(h)], capture_output=True, text=True)
        if r.returncode:
            print(f"{h.name}: dxc failed: {(r.stderr or r.stdout)[:400]}")
            continue
        r = subprocess.run([RT, "compute", str(dxbc), str(out)] + ([str(rs)] if rs.exists() else []), capture_output=True, text=True)
        if r.returncode:
            print(f"{h.name}: round trip failed: {(r.stderr or r.stdout)[:400]}")
            continue
        b = out.read_bytes()
        if len(b) >= len(a) and a[24:] == b[24:len(a)]:
            print(f"{h.name}: identical")
            continue
        first = next((i for i in range(24, min(len(a), len(b))) if a[i] != b[i]), min(len(a), len(b)))
        print(f"{h.name}: different from dword {first // 4} of {len(a) // 4} (game | guess)")
        ga, gb = listing(game, len(a)), listing(out, len(a))
        for k in range(max(len(ga), len(gb))):
            x = ga[k] if k < len(ga) else ""
            y = gb[k] if k < len(gb) else ""
            print(f"  {'  ' if x == y else '!='} {x:<56} {y}")


if __name__ == "__main__":
    main()
