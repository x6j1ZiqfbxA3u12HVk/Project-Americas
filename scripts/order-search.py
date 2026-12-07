# The order search (docs/notes/decompile.md, "Order search"): for programs no lifter rule makes
# identical, find the order DXC wrote their DXIL in by search against the game's code. Each step
# runs scripts\orders.py (every single move of one instruction, or a commutative swap, within a
# span, each variant through the console's compiler) after the moves found so far, and keeps the
# variant closest to the game's code (opcode distance, then differing instructions); it stops at
# identical (the moves go to cache\shaders\lift-moves.tsv, game data kept out of the repository,
# which am-shaders' lift applies) or where no
# move gets closer. Resumable: the state is in cache\shaders\order-search\state.tsv.
#
#   python -I scripts\order-search.py [--stage cs] [--span 8] [--steps 40] [--max-distance N]
#                                     [--names <file>] [--limit N] [--retry stuck]
#
# --retry stuck: the programs a narrower search left stuck, again from their moves (a wider
# --span finds moves across longer stretches).
#
# Programs come from the last full run (cache\shaders\lift: roundtrip.tsv's different ones, by
# hunks.tsv's distance, nearest first), or --names.
import os
import re
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).parent
REPO = HERE.parent
LIFT = Path(r"C:\Project Americas\cache\shaders\lift")
STATE_DIR = Path(r"C:\Project Americas\cache\shaders\order-search")
MOVES = Path(r"C:\Project Americas\cache\shaders\lift-moves.tsv")
LOG = Path(r"C:\Project Americas\logs\work.log")


def log(msg):
    line = f"{time.strftime('%H:%M:%S')} {msg}"
    print(line, flush=True)
    with LOG.open("a", encoding="utf-8") as f:
        f.write("order-search " + line + "\n")


def run_orders(name, span, moves):
    args = [sys.executable, "-I", str(HERE / "orders.py"), name, "--span", str(span)]
    if moves:
        args += ["--then", ",".join(moves)]
    env = dict(os.environ, AMERICAS_LIFT_MOVES="0")  # the search's own moves only
    p = subprocess.run(args, capture_output=True, text=True, env=env)
    out = p.stdout
    base, ident, best = None, [], []
    for line in out.splitlines():
        m = re.match(r"base distance \((\d+), (\d+)\)", line)
        if m:
            base = (int(m.group(1)), int(m.group(2)))
        m = re.match(r"\s+IDENTICAL: (\S+)", line)
        if m:
            ident.append(m.group(1))
        m = re.match(r"\s+(\d+)\s+(\d+)\s+(\S+)$", line)
        if m:
            best.append(((int(m.group(1)), int(m.group(2))), m.group(3)))
    return base, ident, best, out + p.stderr


def load_state():
    st = {}
    f = STATE_DIR / "state.tsv"
    if f.exists():
        for line in f.read_text(encoding="utf-8").splitlines()[1:]:
            c = line.split("\t")
            if len(c) >= 4:
                st[c[0]] = c
    return st


def save_state(st):
    STATE_DIR.mkdir(parents=True, exist_ok=True)
    f = STATE_DIR / "state.tsv"
    f.write_text("program\tstatus\tmoves\tdistance\n" + "".join("\t".join(v) + "\n" for v in st.values()), encoding="utf-8")


def learned():
    out = {}
    if MOVES.exists():
        for line in MOVES.read_text(encoding="utf-8").splitlines():
            if line and not line.startswith("#") and "\t" in line:
                n, m = line.split("\t", 1)
                out[n] = m
    return out


def main():
    a = sys.argv[1:]
    opt = {"--span": "8", "--steps": "40", "--max-distance": "1000000000", "--names": "", "--limit": "1000000", "--retry": ""}
    for k in range(0, len(a) - 1, 2):
        opt[a[k]] = a[k + 1]
    span, steps, maxd, limit = int(opt["--span"]), int(opt["--steps"]), int(opt["--max-distance"]), int(opt["--limit"])
    if opt["--names"]:
        names = [l.split("\t")[0].strip() for l in Path(opt["--names"]).read_text().splitlines() if l.strip()]
    else:
        different = {l.split("\t")[0] for l in (LIFT / "roundtrip.tsv").read_text().splitlines()[1:] if "\tdifferent" in l}
        dist = {}
        for l in (LIFT / "hunks.tsv").read_text(errors="replace").splitlines()[1:]:
            c = l.split("\t")
            if len(c) > 2 and c[0] in different:
                dist[c[0]] = int(c[2])
        names = [n for n in sorted(dist, key=lambda n: (dist[n], n)) if dist[n] <= maxd]
    st = load_state()
    have = learned()
    done = 0
    for name in names:
        if done >= limit:
            break
        if name in have or (name in st and st[name][1] in ("identical", "failed")):
            continue
        if name in st and st[name][1] == "stuck" and opt["--retry"] != "stuck":
            continue
        if opt["--retry"] == "stuck" and (name not in st or st[name][1] != "stuck"):
            continue
        done += 1
        moves = [m for m in st[name][2].split(",") if m] if name in st else []
        t0 = time.time()
        status, dist = "stuck", ""
        for step in range(steps):
            base, ident, best, text = run_orders(name, span, moves)
            if base is None and not ident:
                status = "failed"
                (STATE_DIR / f"{name}.err.txt").write_text(text[-4000:], encoding="utf-8")
                break
            if ident:
                moves.append(ident[0])
                status, dist = "identical", "0"
                break
            better = [b for b in best if base and b[0] < base]
            if not better:
                dist = str(base[0]) if base else ""
                break
            moves.append(better[0][1])
            dist = str(better[0][0][0])
            st[name] = [name, "searching", ",".join(moves), dist]
            save_state(st)
            log(f"{name}: step {step + 1}, distance {base[0]} -> {better[0][0][0]} ({better[0][1]})")
        else:
            status = "steps"
        st[name] = [name, status, ",".join(moves), dist]
        save_state(st)
        if status == "identical":
            with MOVES.open("a", encoding="utf-8") as f:
                f.write(f"{name}\t{';'.join(moves)}\n")
        log(f"{name}: {status} after {len(moves)} moves, {time.time() - t0:.0f} s")


if __name__ == "__main__":
    main()
