r"""Names the americas_rt.dll+0x... frames of logs\hang.txt or crash.txt from the linker map.

usage: python -I scripts/symbolize.py <build>\bin\americas_rt.map <report>

Importable (scripts\analyze-run.py uses it): MapNames(map_path).name(rva) and name_line(line, names)."""
import bisect
import re
import sys

_FRAME = re.compile(r'americas_rt\.dll\+0x([0-9a-f]+)')


class MapNames:
    """The map's symbols by RVA (address minus the preferred load address)."""

    def __init__(self, map_path):
        base = None
        syms = []
        for line in open(map_path, encoding='utf-8', errors='replace'):
            m = re.search(r'Preferred load address is ([0-9a-fA-F]+)', line)
            if m:
                base = int(m.group(1), 16)
            m = re.match(r'\s*[0-9a-fA-F]{4}:[0-9a-fA-F]{8}\s+(\S+)\s+([0-9a-fA-F]{16})\s', line)
            if m and base is not None:
                syms.append((int(m.group(2), 16) - base, m.group(1)))
        syms.sort()
        self.syms = syms
        self.rvas = [r for r, _ in syms]

    def lookup(self, rva):
        """(symbol, offset) of the symbol holding `rva`, or None."""
        i = bisect.bisect_right(self.rvas, rva) - 1
        if i < 0:
            return None
        return self.syms[i][1], rva - self.syms[i][0]

    def name(self, rva):
        found = self.lookup(rva)
        return None if found is None else found[0] + '+0x%x' % found[1]


def name_line(line, names):
    """`line` with the names of its americas_rt.dll frames appended."""
    found = [n for n in (names.name(int(m.group(1), 16)) for m in _FRAME.finditer(line)) if n]
    return line + '   ' + ' | '.join(found) if found else line


def main():
    names = MapNames(sys.argv[1])
    for line in open(sys.argv[2], encoding='utf-8', errors='replace'):
        print(name_line(line.rstrip('\n'), names))


if __name__ == '__main__':
    main()
