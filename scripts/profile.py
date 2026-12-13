r"""Where the lab's replays spend their CPU time, by function: the folded stacks of the lab's
`profile [n]` (logs\lab\profile-<k>.txt) named through the runtime's linker map.

usage: python -I scripts\profile.py <profile-k.txt> [--map <americas_rt.map>] [--top N] [--under <text>]

  self       the leaf's function (a leaf in a system or driver module: that module, then our
             first frame above it, "via")
  inclusive  every function on the stack, once a sample
  --under    only samples whose stack holds a function containing the text (e.g. execute_indirect):
             what that function's time is made of

A function's share is of all samples; the replay's own time per replay is in the file's first line."""
import argparse
import collections
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import importlib.util  # noqa: E402
import symbolize  # noqa: E402

# Names as the run analyzer writes them (scripts\analyze-run.py, whose file name is no module name).
_spec = importlib.util.spec_from_file_location('analyze_run', os.path.join(os.path.dirname(os.path.abspath(__file__)), 'analyze-run.py'))
_analyze = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_analyze)
readable = _analyze.readable

DEFAULT_MAP = r'C:\Project Americas\build\release\bin\americas_rt.map'
_OURS = re.compile(r'^americas_rt\.dll\+0x([0-9a-f]+)$')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('profile')
    ap.add_argument('--map', default=DEFAULT_MAP)
    ap.add_argument('--top', type=int, default=40)
    ap.add_argument('--under', default=None)
    a = ap.parse_args()
    names = symbolize.MapNames(a.map)
    cache = {}

    def name(frame):
        if frame not in cache:
            m = _OURS.match(frame)
            if m:
                found = names.lookup(int(m.group(1), 16))
                cache[frame] = readable(found[0]) if found else frame
            else:
                cache[frame] = None  # another module: named by the module alone
        return cache[frame]

    head = ''
    self_ = collections.Counter()
    incl = collections.Counter()
    total = 0
    for line in open(a.profile, encoding='utf-8', errors='replace'):
        if line.startswith('#'):
            head = line.strip()
            continue
        count, _, stack = line.rstrip('\n').partition('\t')
        frames = stack.split(';')
        named = []
        for f in frames:
            n = name(f)
            named.append(n if n else f.split('+')[0])
        if a.under and not any(a.under in n for n in named):
            continue
        count = int(count)
        total += count
        leaf = named[0]
        if not _OURS.match(frames[0]):
            ours = next((n for f, n in zip(frames, named) if _OURS.match(f)), None)
            leaf = leaf + (' via ' + ours if ours else '')
        self_[leaf] += count
        for n in set(named):
            incl[n] += count
    print(head)
    print('%d samples%s' % (total, ' under "%s"' % a.under if a.under else ''))
    if not total:
        return
    print('\n-- self')
    for n, c in self_.most_common(a.top):
        print('%6.2f%% %6d  %s' % (100.0 * c / total, c, n))
    print('\n-- inclusive')
    for n, c in incl.most_common(a.top):
        print('%6.2f%% %6d  %s' % (100.0 * c / total, c, n))


if __name__ == '__main__':
    main()
