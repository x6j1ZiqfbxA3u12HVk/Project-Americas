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
  zero <a-b> [skip]     image reads at sites a..b (not those in skip) as ones the table lacks
                        (read 0, no descriptor touched)
  set <a-b> <v>         image reads at sites a..b return v in every channel (bisect a term)
  clamp <max>           its first output's colour: NaN, infinite and negative to 0, at most max
  ident3d [which]       3D samples (all, or e.g. 3) return their coordinate (a grading table left out)
  show <k> [halves|float] image read k's raw result as the first output (x, y, z as integers;
                        halves: x's low and high 16 bits, x all ones; float: x, y, z as floats):
                        measure an image with lab `stats`
  at <line> <expr> [first] a float4 HLSL expression kept after that line of the base HLSL and shown
                        as the first output (its last value, or its first): measure any term
  probe3d <k> [z]       3D sample k reads its table at the pixel's screen position, depth z (0.5),
                        and the first output shows that: a slice of the table
  spinprobe [limit]     compute, dispatcher form: the runaway guard at <limit> passes (65536),
                        stops counted in debug slot 0, their blocks (pc) in slots 1-32
  returnat <n>          compute: every thread returns before main's n-th top-level memory access
                        (0: at once; `loop`: before its first loop); bisects which access faults (live runs too)
  pagecache             prototype: each thread keeps its last page-table entry (exact results)
  scache                prototype: scalar loads keep the last page-table entry (per wave; exact results)
  winprobe              which windows its loads read: debug slot 1 + window (vector loads),
                        2048 + window (scalar loads); lab `debug` (AMERICAS_DEBUG_BUFFER=1)
  bvhmiss               the ray test answers "no hit" (the old stand-in): A/B of ray tracing on a frame
  storeconst <v>        compute: every 2D image store writes v (alpha 1): does an (indirect)
                        dispatch run at all, and which texels does it write (lab `stats`)
  current               today's translation unchanged (a translator change, tried before a recompile)
  uniform               prototype: today's translation with the wave's scalars kept uniform
  uniformwin            timing only: memory accesses take the first lane's window (no waterfall)
  plainzero             the legacy multiply's older zero test (x == 0.0f) instead of today's
                        (exponent bits); compute programs too (cs_6_6)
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
    hlsl = os.path.join(work, marker + ".hlsl")
    # The cache's program is the original unless it is one of our variants: a program translated
    # again since (a translator change, a recompile) is the new original, and the base HLSL is
    # translated again. (Kept once only, an 11:38 original was restored over 868f80d5's 20:04
    # sliced translation: every later run ran it unsliced, 16 times the work; 2026-12-03.)
    data = open(cached, "rb").read()
    plain = (original, os.path.join(work, marker + ".dxil"))  # not variants
    ours = [f for f in glob.glob(os.path.join(work, "*.dxil"))
            if os.path.normcase(f) not in map(os.path.normcase, plain) and open(f, "rb").read() == data]
    if os.path.exists(original) and open(original, "rb").read() == data:
        ours = [original]
    if not ours:
        if os.path.exists(original) and open(original, "rb").read() != data:
            print("the cache has a newer translation than the kept original: it is the original now")
            if os.path.exists(hlsl):
                os.remove(hlsl)
        shutil.copyfile(cached, original)
    if how == "restore":
        shutil.copyfile(original, cached)
        print("restored", marker)
        return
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
    elif how == "bvhmiss":
        # The ray test answers "no hit" again (the stand-in before 2026-12-03): what the real
        # test changes, on the same frame.
        head = "uint4 am_bvh(uint4 t, uint64_t ptr, float extent, float3 o, float3 d, float3 id) {"
        if src.count(head) != 1:
            sys.exit("no ray test in this program")
        src = src.replace(head, head + " return uint4(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu);")
    elif how == "storeconst":
        # Compute: every 2D image store writes v (a float, all channels; alpha 1) instead: does the
        # dispatch run, and which texels does it write? (An indirect dispatch of 0 groups shows nothing.)
        store = re.compile(r"am_store_2d\(im, (int4\([^;]*?\)), uint4\([^;]*?\)\);")
        found = len(store.findall(src))
        if not found:
            sys.exit("no 2D image store")
        v = "asuint(%sf)" % float(args[0])
        src = store.sub(lambda m: "am_store_2d(im, %s, uint4(%s, %s, %s, asuint(1.0f)));" % (m.group(1), v, v, v), src)
        print("%d image stores write %s" % (found, args[0]))
    elif how in ("misses", "zero"):
        if how == "misses":
            lo, _, hi = args[0].partition("-")
            chosen = set(range(int(lo), int(hi or lo) + 1)) - ranges(args[1] if len(args) > 1 else "")
            mark = " im.flags |= 0x20000000u;"
        else:
            # One site, or a range with exceptions like misses (e.g. 7-50 29): no descriptor used.
            lo, _, hi = args[0].partition("-")
            chosen = set(range(int(lo), int(hi or lo) + 1)) - ranges(args[1] if len(args) > 1 else "")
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
    elif how == "ident3d":
        # Every 3D sample returns its own coordinate: a colour-grading table taken out (identity).
        # Optional: which of them (0-based, file order, e.g. "1,3"); all by default.
        call = "float4 rf = am_sample_3d(im, sm, cc, 0.0f);"
        which = ranges(args[0]) if args else None
        pieces, prev, k = [], 0, 0
        while True:
            at = src.find(call, prev)
            if at < 0:
                break
            pieces.append(src[prev:at + len(call)])
            if which is None or k in which:
                pieces.append(" rf = float4(cc, 1.0f);")
            prev, k = at + len(call), k + 1
        src = "".join(pieces) + src[prev:]
        print("3D samples:", k, "made identity:", sorted(which) if which is not None else "all")
    elif how == "show":
        # Image read k's raw result (its `uint4 r`, the last one a pixel makes there) as the first
        # output, so `stats` measures what the image holds: x, y, z as integers; with `halves`,
        # x's low and high 16 bits and whether x is all ones (a packed range such as the light
        # grid's first-last light, 630380d5 site 68).
        k_want = int(args[0])
        if not 0 <= k_want < len(sites):
            sys.exit("there is no image read %d" % k_want)
        at = src.index("uint4 r = ", sites[k_want].end())
        end = src.index(";", at) + 1
        form = args[1] if len(args) > 1 else ""
        grab = {"halves": " am_probe = float4(float(r.x & 0xFFFFu), float(r.x >> 16), (r.x == 0xFFFFFFFFu) ? 1.0f : 0.0f, 1.0f);",
                "float": " am_probe = float4(asfloat(r.x), asfloat(r.y), asfloat(r.z), 1.0f);"}.get(
                    form, " am_probe = float4(float(r.x), float(r.y), float(r.z), 1.0f);")
        src = src[:end] + grab + " am_probed = true;" + src[end:]
        src = src.replace("void am_body(AmIn am_in, inout AmOut am_o) {",
                          "static float4 am_probe = 0.0f; static bool am_probed = false;\n"
                          "void am_body(AmIn am_in, inout AmOut am_o) {", 1)
        if src.count(OUT0) != 1:
            sys.exit("its first output is not written in the expected form")
        src = src.replace(OUT0, OUT0[:-1] + " if (am_probed) am_o.o0 = am_probe; }")
    elif how == "at":
        # Any value, measured: after line <n> of the base HLSL (the `list` numbering's lines) the
        # float4 expression (e.g. "float4(asfloat(v[12]), asfloat(v[32]), 0, 1)") is kept, and the
        # first output shows its last value; with `first`, its first value instead (a loop's).
        line_no, expr = int(args[0]), args[1]
        keep_first = len(args) > 2 and args[2] == "first"
        lines = src.split("\n")
        if not 1 <= line_no <= len(lines):
            sys.exit("there is no line %d" % line_no)
        grab = ("if (!am_probed) { am_probe = %s; am_probed = true; }" if keep_first else "am_probe = %s; am_probed = true;") % expr
        lines.insert(line_no, "    " + grab)
        src = "\n".join(lines)
        src = src.replace("void am_body(AmIn am_in, inout AmOut am_o) {",
                          "static float4 am_probe = 0.0f; static bool am_probed = false;\n"
                          "void am_body(AmIn am_in, inout AmOut am_o) {", 1)
        if src.count(OUT0) != 1:
            sys.exit("its first output is not written in the expected form")
        src = src.replace(OUT0, OUT0[:-1] + " if (am_probed) am_o.o0 = am_probe; }")
    elif how == "probe3d":
        # 3D sample k reads the table at the pixel's screen position instead (x, y across the
        # screen, z = the given depth, 0.5 by default), and the first output shows it: a slice
        # of the table to look at (shot) and measure (stats).
        k_want, depth = int(args[0]), (args[1] if len(args) > 1 else "0.5")
        call = "float4 rf = am_sample_3d(im, sm, cc, 0.0f);"
        at, k = -1, -1
        while k < k_want:
            at = src.find(call, at + 1)
            if at < 0:
                sys.exit("there is no 3D sample %d" % k_want)
            k += 1
        probe = (" rf = am_sample_3d(im, sm, float3(am_in.am_pos.x / 2560.0f, am_in.am_pos.y / 1440.0f, %s), 0.0f);"
                 " am_probe = rf; am_probed = true;" % depth)
        src = src[:at + len(call)] + probe + src[at + len(call):]
        src = src.replace("void am_body(AmIn am_in, inout AmOut am_o) {",
                          "static float4 am_probe = 0.0f; static bool am_probed = false;\n"
                          "void am_body(AmIn am_in, inout AmOut am_o) {", 1)
        if src.count(OUT0) != 1:
            sys.exit("its first output is not written in the expected form")
        src = src.replace(OUT0, OUT0[:-1] + " if (am_probed) am_o.o0 = float4(am_probe.rgb, 1.0f); }")
    elif how == "ftz":
        # Float compares with zero (the legacy multiply's `x == 0.0f`, v_cmp with 0) as the console
        # reads them: a denormal is zero (exponent bits zero), whatever the host's denormal mode
        # (the reference: victory emit/lower.rs legacy_mul / ftz).
        pat = re.compile(r"(\(-asfloat\([^()]*\)\)|asfloat\([^()]*\)) == 0\.0f")
        src, n = pat.subn(r"am_fz(\1)", src)
        src = src.replace("void am_body(", "bool am_fz(float f) { return (asuint(f) & 0x7F800000u) == 0u; }\nvoid am_body(", 1)
        print("compares with zero made denormal-aware:", n)
    elif how == "spinprobe":
        # A dispatcher-form program's runaway guard lowered to <limit> passes a thread (default
        # 65536), so a thread that spins stops long before the driver's 2 s timeout, and each stop
        # is counted in AMERICAS_DEBUG_BUFFER slot 0 with the block it was in (its pc) in slots
        # 1-32 (the 32 latest, by stop count): lab `debug` shows them.
        # Structured form: each loop's guard (`if (++am_spins > AM_SPIN_LIMIT) return;`) instead, and
        # slots 1-32 get the loop's number (in file order) that stopped.
        limit = args[0] if args else "65536"
        guard = "if (++am_spins > AM_DISPATCH_LIMIT) return;"
        stop = ("if (++am_spins > %su) { uint64_t am_db = am_u64(0u, 0xFFu); uint am_k = am_atomic(2u, am_db, 1u, 0u); "
                "am_store(am_db + uint64_t(4u * (1u + (am_k & 31u))), %s); return; }")
        if src.count(guard) == 1:
            src = src.replace(guard, stop % (limit, "pc"))
        else:
            loop_guard = "if (++am_spins > AM_SPIN_LIMIT) return;"
            src = src.replace("if (++am_spins > AM_SPIN_LIMIT) { am_guard(); return; }", loop_guard)  # today's form
            n = src.count(loop_guard)
            if not n:
                sys.exit("no runaway guard to probe")
            for k in range(n):
                src = src.replace(loop_guard, stop % (limit, "%du" % k), 1)
            print("loops probed:", n)
        # Slot 40: the threads that started (so a quiet slot 0 means the program ran and no thread spun).
        src = src.replace("uint am_spins = 0u;", "uint am_spins = 0u; am_atomic(2u, am_u64(0u, 0xFFu) + 160u, 1u, 0u);", 1)
    elif how == "passprobe":
        # Where a structured-form program's time goes, by loop passes (AMERICAS_DEBUG_BUFFER):
        # dword 0 the threads stopped at <cap> passes (default 1000); dwords 16+k (slot 1) the
        # threads whose passes reached 2^k; slot 4+loop (its first dword: lab `debug` shows only
        # slots whose first dword is not 0) the threads past 1,024 passes by the loop they were in
        # (file order); slot 63 the threads that started.
        cap = args[0] if args else "1000"
        loop_guard = "if (++am_spins > AM_SPIN_LIMIT) return;"
        src = src.replace("if (++am_spins > AM_SPIN_LIMIT) { am_guard(); return; }", loop_guard)  # today's form
        n = src.count(loop_guard)
        if not n:
            sys.exit("no loop guard to probe")
        probe = ("{ ++am_spins; if ((am_spins & (am_spins - 1u)) == 0u) { uint am_k = firstbithigh(am_spins); "
                 "am_atomic(2u, am_u64(64u + 4u * am_k, 0xFFu), 1u, 0u); "
                 "if (am_k >= 10u) am_atomic(2u, am_u64(256u + 64u * %du, 0xFFu), 1u, 0u); } "
                 "if (am_spins > %su) { am_atomic(2u, am_u64(0u, 0xFFu), 1u, 0u); return; } }")
        for k in range(n):
            src = src.replace(loop_guard, probe % (k, cap), 1)
        src = src.replace("uint am_spins = 0u;", "uint am_spins = 0u; am_atomic(2u, am_u64(4032u, 0xFFu), 1u, 0u);", 1)
        print("loops probed:", n)
    elif how == "sgprs":
        # After each write of the SGPRs <r1,r2,...> (comma-separated): debug slot 100+k (k: the
        # register's place in the list) dword 0 the writes, 1 the largest value, 2 the writes of
        # 0, 3 the last. Several registers in one variant (the debug buffer keeps its slots: a second
        # probe of the same slot adds to the first).
        regs = [int(x) for x in args[0].split(",")]
        for k, reg in enumerate(regs):
            base = 64 * (100 + k)
            tail = ("{ uint64_t am_db = am_u64(%du, 0xFFu); uint am_x = s[%d]; am_atomic(2u, am_db, 1u, 0u); "
                    "am_atomic(7u, am_db + 4u, am_x, 0u); if (am_x == 0u) am_atomic(2u, am_db + 8u, 1u, 0u); am_store(am_db + 12u, am_x); }"
                    % (base, reg))
            pat = re.compile(r"(s\[%d\] = [^;]*;)" % reg)
            src, n = pat.subn(lambda m: m.group(1) + " " + tail, src)
            print("writes of s[%d] probed: %d (slot %d)" % (reg, n, 100 + k))
    elif how == "probesgpr":
        # After each write of SGPR <r>: debug slot 2 the largest value (as bits), slot 3 the
        # writes, slot 4 the writes whose value read as a float and made an integer is <lo> or more
        # (868f80d5: s68 is a table index that must stay under 4), slot 5 the last such value.
        reg, lo = int(args[0]), args[1] if len(args) > 1 else "4"
        tail = ("{ uint64_t am_db = am_u64(0u, 0xFFu); uint am_x = s[%d]; am_atomic(7u, am_db + 8u, am_x, 0u); "
                "am_atomic(2u, am_db + 12u, 1u, 0u); if (int(asfloat(am_x)) >= %s) { am_atomic(2u, am_db + 16u, 1u, 0u); "
                "am_store(am_db + 20u, am_x); } }" % (reg, lo))
        pat = re.compile(r"(s\[%d\] = [^;]*;)" % reg)
        src, n = pat.subn(lambda m: m.group(1) + " " + tail, src)
        print("writes of s[%d] probed: %d" % (reg, n))
    elif how == "returnat":
        # Compute: every thread returns before main's <n>-th memory access (scalar or buffer load,
        # image bind) in file order; 0 = at the start (the program does nothing). Bisects which
        # access of a program faults (868f80d5: the lost devices, 2026-12-02), in live runs too.
        # `loop`: before main's first top-level loop.
        n = args[0] if args else "0"
        start = src.index("uint am_br = 0u;") + len("uint am_br = 0u;")
        sites = [m.start() for m in re.finditer(r"\n  (\{ uint64_t p|am_im_\d+ = am_image|\{ uint4 rs)", src[start:])]
        if n == "loop":
            at = start + src[start:].index("\n  [loop]")
        else:
            n = int(n)
            at = start if n == 0 else start + sites[n - 1]
        src = src[:at] + "\n  if (am_br == 0u) return;" + src[at:]
        print("return before access", n, "of", len(sites), "in main")
    elif how == "flatmem":
        # Not for running (wrong results): every memory access skips the page table and uses one
        # fixed view: RGA's registers and code size for a flat memory path (an upper bound).
        n = src.count("uint e = am_entry(a);")
        src = src.replace("uint e = am_entry(a);", "uint e = 0x00010000u;")
        print("memory accesses made flat:", n)
    elif how == "pagecache":
        # A prototype (exact results): each thread keeps the last page-table entry it read, so loads
        # that stay in one 64 KiB page skip the table's read (one dependent memory round trip
        # less). The table does not change while a program runs (it is written between lists).
        old = ("uint am_entry(uint64_t a) {\n  ByteAddressBuffer t = ResourceDescriptorHeap[0];\n"
               "  return t.Load(((a >> 40) != 0 ? 0xFFFFFFu : uint(a >> 16)) * 4u);\n}")
        new = ("static uint am_cpage = 0xFFFFFFFFu, am_centry = 0u;\n"
               "uint am_entry(uint64_t a) {\n  uint page = (a >> 40) != 0 ? 0xFFFFFFu : uint(a >> 16);\n"
               "  [branch] if (page != am_cpage) {\n    ByteAddressBuffer t = ResourceDescriptorHeap[0];\n"
               "    am_centry = t.Load(page * 4u);\n    am_cpage = page;\n  }\n  return am_centry;\n}")
        if src.count(old) != 1:
            sys.exit("am_entry is not in the expected form")
        src = src.replace(old, new)
        print("page-table entries cached per thread")
    elif how == "fast32":
        # A prototype (exact results): typed loads whose channels are all 32 bits wide (the 32,
        # 32_32, 32_32_32, 32_32_32_32 formats, any type) take the dwords as they are; the generic
        # decoder (every type and channel computed, then picked by select) only for the others.
        head = "uint4 am_fmt_load(uint64_t p, uint lim, uint info, uint w3) {"
        if src.count(head) != 1:
            sys.exit("am_fmt_load is not in the expected form")
        fast = ("uint4 am_fmt_load(uint64_t p, uint lim, uint info, uint w3) {\n"
                "  uint n = (info >> 3) & 7u;\n"
                "  bool plain = n != 0u && ((info >> 6) & 0xFFFFFFu) == (0x820820u & ((1u << (6u * n)) - 1u));\n"
                "  [branch] if (plain) {\n"
                "    uint4 q = am_load4(p & ~uint64_t(3));\n"
                "    uint4 c = uint4(q.x, select(n >= 2u, q.y, 0u), select(n >= 3u, q.z, 0u), select(n >= 4u, q.w, am_fmt_one(info)));\n"
                "    uint4 res = uint4(am_fmt_select(c, info, w3 & 7u), am_fmt_select(c, info, (w3 >> 3) & 7u),\n"
                "                      am_fmt_select(c, info, (w3 >> 6) & 7u), am_fmt_select(c, info, (w3 >> 9) & 7u));\n"
                "    return select(4u * n > lim, uint4(0u, 0u, 0u, 0u), res);\n"
                "  }\n"
                "  return am_fmt_load_any(p, lim, info, w3);\n"
                "}\n")
        src = src.replace(head, "uint4 am_fmt_load_any(uint64_t p, uint lim, uint info, uint w3) {", 1)
        at = src.index("uint4 am_fmt_load_any(")
        end = src.index("\n}\n", at) + 3
        src = src[:end] + fast + src[end:]
        print("typed loads: 32-bit formats taken as they are")
    elif how == "scache":
        # A prototype (exact results): scalar loads keep the last page-table entry they read (the
        # address is the wave's, so the cache is too) and read the table again only for another
        # 64 KiB page. The page table does not change during a submission.
        helpers = (
            "static uint am_sc_page = 0xFFFFFFFFu, am_sc_e = 0u;\n"
            "uint am_sentry(uint64_t a) {\n"
            "  uint pg = (a >> 40) != 0 ? 0xFFFFFFu : uint(a >> 16);\n"
            "  [branch] if (pg != am_sc_page) { ByteAddressBuffer t = ResourceDescriptorHeap[0]; am_sc_e = t.Load(pg * 4u); am_sc_page = pg; }\n"
            "  return am_sc_e;\n}\n")
        n = 0
        for suf in ("", "2", "4"):
            old = "uint%s am_sload%s(uint64_t a) {\n  uint e = am_entry(a);" % (suf, suf)
            if old not in src:
                sys.exit("no am_sload" + suf)
            src = src.replace(old, "uint%s am_sload%s(uint64_t a) {\n  uint e = am_sentry(a);" % (suf, suf), 1)
            n += 1
        src = src.replace("uint am_sload(uint64_t a) {\n  uint e = am_sentry(a);", helpers + "uint am_sload(uint64_t a) {\n  uint e = am_sentry(a);", 1)
        print("scalar loads through the cached entry: %d sites" % src.count("am_sload"))
    elif how == "fmtconst":
        # Timing (exact only for a program whose typed accesses all use format <f>, as fmtprobe
        # shows): the format table's lookup (a static array indexed by a value, which compilers
        # copy into each thread's scratch memory) made a constant: what the table costs.
        f = int(args[0]) if args else 22
        table = re.search(r"static const uint am_formats\[\d+\] = \{([^}]*)\};", src)
        info = table.group(1).split(",")[f].strip()
        old = "uint am_fmt_info(uint f) { return f < 78u ? am_formats[f] : 0u; }"
        if src.count(old) != 1:
            sys.exit("am_fmt_info is not in the expected form")
        src = src.replace(old, "uint am_fmt_info(uint f) { return %s; }" % info)
        print("format table lookups made the constant", info, "(format %d)" % f)
    elif how == "fmtprobe":
        # Which buffer formats a program's typed loads and stores use (AMERICAS_DEBUG_BUFFER): debug
        # slot 128 + the V#'s format (bits 12-18 of word 3) counts them, its second dword the last
        # word 3 seen (its channel selects).
        probe = ("uint am_fmtp(uint f, uint w3) { uint64_t d = am_u64(64u * (128u + (f & 0x7Fu)), 0xFFu); "
                 "am_atomic(2u, d, 1u, 0u); am_store(d + 4u, w3); return am_fmt_info(f); }\n")
        src = src.replace("[numthreads(", probe + "[numthreads(", 1)
        src, n = re.subn(r"am_fmt_info\(\(\(rs\.w >> 12\) & 0x7Fu\)\)", "am_fmtp(((rs.w >> 12) & 0x7Fu), rs.w)", src)
        print("typed accesses probed:", n)
    elif how == "winprobe":
        # Which windows a program's loads read (AMERICAS_DEBUG_BUFFER): each vector load adds 1 to
        # debug slot 1 + its window, each scalar load to slot 2048 + its window (window 0 or the
        # null view: no window). Window numbers as the log's "gpu memory: window N over ..." lines
        # name them: title allocations and the pool are system memory, lazy-pool chunks video memory.
        probe = ("void am_winprobe(uint e, uint base) { uint w = min(e >> 16, 2000u); "
                 "uint64_t d = am_u64(64u * (base + w), 0xFFu); uint de = am_entry(d); "
                 "RWByteAddressBuffer b = ResourceDescriptorHeap[NonUniformResourceIndex(am_win(de))]; "
                 "uint o; b.InterlockedAdd(am_at(de, d), 1u, o); }\n")
        src = src.replace("uint am_load(uint64_t a) {", probe + "uint am_load(uint64_t a) {", 1)
        n = 0
        for name, base in (("am_load", 1), ("am_load2", 1), ("am_load3", 1), ("am_load4", 1),
                           ("am_sload", 2048), ("am_sload2", 2048), ("am_sload4", 2048)):
            pat = re.compile(r"(\n\w+ %s\(uint64_t a\) \{\n  uint e = am_entry\(a\);)" % name)
            src, k = pat.subn(lambda m: m.group(1) + " am_winprobe(e, %du);" % base, src)
            n += k
        print("load helpers probed:", n)
    elif how == "uniformwin":
        # Timing only (results may be wrong where a wave's lanes use different windows): the memory
        # helpers take the first lane's window (WaveReadLaneFirst) instead of the non-uniform index
        # (a waterfall loop an access): how much of a program's GPU time the page-table path costs.
        n = src.count("NonUniformResourceIndex(am_win(e))")
        src = src.replace("NonUniformResourceIndex(am_win(e))", "WaveReadLaneFirst(am_win(e))")
        print("memory accesses made uniform:", n)
    elif how in ("current", "uniform"):
        # Today's translation as it is (a translator change tried in the lab before a recompile):
        # translated again with the am-shaders build there is now. `uniform`: with the wave's
        # scalars kept uniform (AM_SHADERS_UNIFORM, a prototype: TranslateInput::uniform_scalars).
        # Translated into a folder of its own: the base HLSL here stays today's plain form.
        env = dict(os.environ)
        if how == "uniform":
            env["AM_SHADERS_UNIFORM"] = "1"
        side = os.path.join(work, how + "-translation")
        os.makedirs(side, exist_ok=True)
        subprocess.run([TOOL, "translate", marker, "--raw", side], check=True, env=env)
        src = open(os.path.join(side, marker + ".hlsl")).read()
    elif how == "plainzero":
        # The legacy multiply's older zero test (`x == 0.0f`: a denormal is not zero), today's form
        # (the exponent bits) undone: whether a program's change of form changes what it does.
        pat = re.compile(r"\(asuint\(((?:[^()]|\((?:[^()]|\([^()]*\))*\))*)\) & 0x7F800000u\) == 0u")
        src, n = pat.subn(r"\1 == 0.0f", src)
        print("legacy multiply zero tests made plain:", n)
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
    # A compute program (numthreads) compiles as one; pixel programs as before.
    profile = "cs_6_6" if "[numthreads(" in src else "ps_6_6"
    subprocess.run([dxc(), "-E", "main", "-T", profile, "-HV", "2021", "-O3", "-Wno-parentheses-equality",
                    "-Fo", out[:-5] + ".dxil", out], check=True)
    shutil.copyfile(out[:-5] + ".dxil", cached)
    print("installed", name, "for", marker, "- now: lab.ps1 \"reload %s\" frame frame \"shot %s\"" % (marker[:8], name))


if __name__ == "__main__":
    main()
