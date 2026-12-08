# A quick check while working on a batch (docs/notes/decompile.md, "Working in batches"): the
# programs some name lists give (a class's list from scripts\classes.py, a hand-made list) are
# lifted (am-shaders lift @<list>) into a folder of their own and sent through the round trip
# (scripts\roundtrip.py: programs whose DXIL did not change come from its cache), then compared
# with a baseline: the last full run's roundtrip.tsv. It prints the identical programs gained
# and lost, and for the others whether the first difference moved later or earlier.
#
#   python -I scripts\check.py [--stage cs | vs | ps | ms] [--base <roundtrip.tsv>] [--guard] [--bin <dir>] [--tool <xbox-roundtrip.exe>] [<names.txt> ...] <out dir>
#
# --bin: the am-shaders build to lift with (default build\release\bin; another build tree lets a
# change be checked while a long job uses the release one).
# --guard adds every program the baseline has identical (none may be lost). The baseline is the
# stage's full run (cs: <cache>\shaders\lift, vs: lift-vs, ps: lift-ps). The full run, with the
# comparison against the last one, stays the proof at the end of a batch; this only says early
# whether a fix does what it should.
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).parent
sys.path.insert(0, str(HERE))
import memgate  # noqa: E402
BIN = Path(r"C:\Project Americas\build\release\bin")
DIRS = {"cs": "lift", "vs": "lift-vs", "ps": "lift-ps", "ms": "lift-ms"}


def read(tsv):
    return {l.split("\t")[0]: l.split("\t")[1:] for l in Path(tsv).read_text().splitlines()[1:] if l}


def dword(row):
    # How far a round trip matches: the first differing dword (identical: past the end).
    if row[0] == "identical":
        return float("inf")
    d = row[1] if len(row) > 1 else ""
    return int(d.split()[2]) if d.startswith("from dword") else -1


def main():
    args, stage, base, guard, bin_dir, tool = sys.argv[1:], "cs", None, False, BIN, None
    while args and args[0].startswith("--"):
        opt = args.pop(0)
        if opt == "--stage":
            stage = args.pop(0).lower()
        elif opt == "--base":
            base = Path(args.pop(0))
        elif opt == "--guard":
            guard = True
        elif opt == "--bin":
            bin_dir = Path(args.pop(0))
        elif opt == "--tool":
            tool = args.pop(0)
        else:
            sys.exit(f"unknown option {opt}")
    if not args:
        sys.exit("usage: check.py [--stage cs|vs|ps|ms] [--base <roundtrip.tsv>] [--guard] [<names.txt> ...] <out dir>")
    out = Path(args.pop()).resolve()
    base = base or Path(r"C:\Project Americas\cache\shaders") / DIRS[stage] / "roundtrip.tsv"
    before = read(base) if base.exists() else {}
    names = []
    for lst in args:
        names += [l.split("\t")[0].strip() for l in Path(lst).read_text().splitlines() if l.strip() and not l.startswith("#")]
    if guard:
        names += [n for n, r in before.items() if r[0] == "identical"]
    names = sorted(set(names))
    if not names:
        sys.exit("no programs to check")
    out.mkdir(parents=True, exist_ok=True)
    (out / "names.txt").write_text("".join(n + "\n" for n in names))
    # Their stderr (a line a program) goes on to the progress console (scripts\progress.ps1).
    sys.stdout.flush()
    # The lift runs when the memory gate allows (memgate.py: while the game runs, the free physical
    # memory must cover its measured peak).
    lift = memgate.run_gated(memgate.Gate(f"lift-{stage}"), "check",
                             [str(bin_dir / "am-shaders.exe"), "lift", f"@{out / 'names.txt'}", "--raw", str(out)],
                             cwd=bin_dir, stdout=subprocess.PIPE, text=True, creationflags=memgate.BELOW_NORMAL)
    print(lift.stdout.splitlines()[0] if lift.stdout else "the lift wrote nothing", flush=True)
    rt = subprocess.run([sys.executable, "-I", str(HERE / "roundtrip.py"), "--stage", stage] + (["--tool", tool] if tool else []) + [str(out)],
                        stdout=subprocess.PIPE, text=True)
    print(rt.stdout.splitlines()[0] if rt.stdout else "the round trip wrote nothing", flush=True)
    after = read(out / "roundtrip.tsv")
    lifted = read(out / "lift.tsv")
    gained = sorted(n for n, r in after.items() if r[0] == "identical" and before.get(n, ["?"])[0] != "identical")
    lost = sorted(n for n in names if before.get(n, ["?"])[0] == "identical" and after.get(n, ["?"])[0] != "identical")
    both = [n for n, r in after.items() if r[0] != "identical" and n in before and before[n][0] != "identical"]
    later = sum(1 for n in both if dword(after[n]) > dword(before[n]))
    earlier = sum(1 for n in both if dword(after[n]) < dword(before[n]))
    now_identical = sum(1 for r in after.values() if r[0] == "identical")
    was_identical = sum(1 for n in names if before.get(n, ["?"])[0] == "identical")
    refused = sorted(n for n in names if lifted.get(n, ["", "?"])[1] not in ("lifted", "pc invalid"))
    print(f"{len(names)} programs: identical {now_identical} (baseline {was_identical}); gained {len(gained)}, lost {len(lost)}; "
          f"still different {len(both)}: first difference later {later}, earlier {earlier}, same {len(both) - later - earlier}; "
          f"not lifted {len(refused)}")
    for title, group in (("gained", gained), ("LOST", lost), ("not lifted", refused)):
        if group:
            print(f"  {title}: " + " ".join(n for n in group[:40]) + (" ..." if len(group) > 40 else ""))
    return 1 if lost else 0


if __name__ == "__main__":
    sys.exit(main())
