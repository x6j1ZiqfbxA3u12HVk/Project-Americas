"""Pixel-program variants for the frame lab (scripts\\lab.ps1): translate a program, change its HLSL,
compile it with the Windows SDK's dxc, install it over the cache's DXIL (the original kept), and
restore it. After `install`, send the lab `reload <first 8 digits>` and `frame` twice (the first
replay compiles the pipeline), then `shot`. Always `restore` (and `reload`) before the run ends.

usage: python -I scripts\\lab-variant.py <48-digit marker> <how>
  list                  the program's image reads (sites, numbered in file order)
  scale <f>             its first output's colour times f
  const <v>             its first output's colour = v
  misses <a-b> [skip]   image reads (sites a..b, but not those in skip, e.g. 3-7,12) of images or
                        samplers the binding table lacks read 1 instead of 0
  zero <k>              site k's image read as one the table lacks (reads 0)
  set <a-b> <v>         image reads at sites a..b return v in every channel (bisect a term)
  clamp <max>           its first output's colour: NaN, infinite and negative to 0, at most max
  restore               the original back in the cache

Variants live in C:\\Project Americas\\logs\\lab\\variants\\<marker>\\ (the original: original.dxil).
Found with it (run 1202-0642): the light PS's stencil read read 0 (bindings.cpp view_format_code).
"""
import glob, os, re, shutil, subprocess, sys

ROOT = r"C:\Project Americas"
CACHE = os.path.join(ROOT, r"cache\shaders\dxil\rt6")
TOOL = os.path.join(ROOT, r"build\release\bin\am-shaders.exe")
OUT0 = ('if (AM_ACT != 0u) { am_o.o0.x = f16tof32(v[2]); am_o.o0.y = f16tof32(v[2] >> 16); '
        'am_o.o0.z = f16tof32(v[3]); am_o.o0.w = f16tof32(v[3] >> 16); }')
SITE = r"\{ AmImage im = am_im_\d+;"


def dxc():
    found = sorted(glob.glob(r"C:\Program Files (x86)\Windows Kits\10\bin\10.*\x64\dxc.exe"))
    if not found:
        sys.exit("no dxc.exe in the Windows SDK")
    return found[-1]


def ranges(text):
    out = set()
    for part in filter(None, (text or "").split(",")):
        a, _, b = part.partition("-")
        out.update(range(int(a), int(b or a) + 1))
    return out


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    marker, how, args = sys.argv[1].lower(), sys.argv[2], sys.argv[3:]
    work = os.path.join(ROOT, r"logs\lab\variants", marker)
    os.makedirs(work, exist_ok=True)
    cached = os.path.join(CACHE, marker + ".dxil")
    original = os.path.join(work, "original.dxil")
    if not os.path.exists(original):
        shutil.copyfile(cached, original)
    if how == "restore":
        shutil.copyfile(original, cached)
        print("restored", marker)
        return
    hlsl = os.path.join(work, marker + ".hlsl")
    if not os.path.exists(hlsl):
        subprocess.run([TOOL, "translate", marker, "--raw", work], check=True)
    src = open(hlsl).read()
    sites = list(re.finditer(SITE, src))
    if how == "list":
        for k, m in enumerate(sites):
            line = src.count("\n", 0, m.start()) + 1
            print(k, line, src[m.start():].split("\n")[1].strip()[:100])
        return
    if how in ("scale", "const"):
        if src.count(OUT0) != 1:
            sys.exit("its first output is not written in the expected form")
        tail = " am_o.o0.xyz *= %s; }" if how == "scale" else " am_o.o0.xyz = float3(%s, %s, %s); }"
        src = src.replace(OUT0, OUT0[:-1] + (tail % args[0] if how == "scale" else tail % ((args[0],) * 3)))
    elif how in ("misses", "zero"):
        if how == "misses":
            lo, _, hi = args[0].partition("-")
            chosen = set(range(int(lo), int(hi or lo) + 1)) - ranges(args[1] if len(args) > 1 else "")
            mark = " im.flags |= 0x20000000u;"
        else:
            chosen = {int(args[0])}
            mark = " im.flags = 0u;"
        pieces, prev = [], 0
        for k, m in enumerate(sites):
            pieces.append(src[prev:m.end()])
            if k in chosen:
                pieces.append(mark)
            prev = m.end()
        src = "".join(pieces) + src[prev:]
        if how == "misses":
            src = src.replace("if (!AM_SAMPLED(im, sm)) return 0.0f;",
                              "if (!AM_SAMPLED(im, sm)) return ((im.flags & 0x20000000u) != 0u) ? 1.0f : 0.0f;")
            src = src.replace("if ((im.flags & AM_VALID) == 0u) return AM_NONE;",
                              "if ((im.flags & AM_VALID) == 0u) return ((im.flags & 0x20000000u) != 0u) ? "
                              "uint4(0x3F800000u, 0x3F800000u, 0x3F800000u, 0x3F800000u) : AM_NONE;")
    elif how == "set":
        # Each chosen site's result (its `uint4 r = ...;`) replaced by the value in every channel.
        lo, _, hi = args[0].partition("-")
        chosen = set(range(int(lo), int(hi or lo) + 1))
        value = "asuint(float4(%s, %s, %s, %s))" % ((args[1],) * 4)
        pieces, prev = [], 0
        for k, m in enumerate(sites):
            if k not in chosen:
                continue
            at = src.index("uint4 r = ", m.end())
            end = src.index(";", at) + 1
            pieces.append(src[prev:end])
            pieces.append(" r = %s;" % value)
            prev = end
        src = "".join(pieces) + src[prev:]
    elif how == "clamp":
        if src.count(OUT0) != 1:
            sys.exit("its first output is not written in the expected form")
        fix = (" am_o.o0.xyz = select(isfinite(am_o.o0.xyz), clamp(am_o.o0.xyz, 0.0f, %s), float3(0.0f, 0.0f, 0.0f)); }"
               % args[0])
        src = src.replace(OUT0, OUT0[:-1] + fix)
    else:
        sys.exit(__doc__)
    name = "-".join([how] + args).replace(",", "_")
    out = os.path.join(work, name + ".hlsl")
    open(out, "w").write(src)
    subprocess.run([dxc(), "-E", "main", "-T", "ps_6_6", "-HV", "2021", "-O3", "-Wno-parentheses-equality",
                    "-Fo", out[:-5] + ".dxil", out], check=True)
    shutil.copyfile(out[:-5] + ".dxil", cached)
    print("installed", name, "for", marker, "- now: lab.ps1 \"reload %s\" frame frame \"shot %s\"" % (marker[:8], name))


if __name__ == "__main__":
    main()
