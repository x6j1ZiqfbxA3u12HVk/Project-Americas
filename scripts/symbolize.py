r"""Names the americas_rt.dll+0x... frames of logs\hang.txt or crash.txt from the linker map.

usage: python -I scripts/symbolize.py <build>\bin\americas_rt.map <report> [--system]

--system also names the frames of Windows' own modules (d3d12.dll+0x..., D3D12Core.dll+0x..., the
memory owners' census lines) from Microsoft's public symbols: each module's PDB is downloaded once
into C:\Project Americas\cache\symbols and read with Windows' dbghelp. Modules without public
symbols (the GPU driver's) stay as they are.

Importable (scripts\analyze-run.py uses it): MapNames(map_path).name(rva) and name_line(line, names)."""
import bisect
import ctypes
import ctypes.wintypes as wt
import os
import re
import struct
import sys
import urllib.request
import uuid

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


_SYSTEM_FRAME = re.compile(r'\b([A-Za-z0-9_.]+\.dll)\+0x([0-9a-f]+)', re.IGNORECASE)
_SYMBOL_CACHE = r'C:\Project Americas\cache\symbols'
_SYMBOL_SERVER = 'https://msdl.microsoft.com/download/symbols'


def _pdb_id(image):
    """(pdb name, the symbol server's id) from a PE image's CodeView record, or None."""
    b = open(image, 'rb').read()
    pe = struct.unpack_from('<I', b, 0x3c)[0]
    sections, optional = struct.unpack_from('<H', b, pe + 6)[0], pe + 24
    optional_size = struct.unpack_from('<H', b, pe + 20)[0]
    debug_rva, debug_size = struct.unpack_from('<II', b, optional + 112 + 6 * 8)  # PE32+
    for i in range(sections):
        _, vsize, va, rsize, raw = struct.unpack_from('<8sIIII', b, optional + optional_size + i * 40)
        if va <= debug_rva < va + max(vsize, rsize):
            at = debug_rva - va + raw
            break
    else:
        return None
    for i in range(debug_size // 28):
        kind = struct.unpack_from('<I', b, at + i * 28 + 12)[0]  # IMAGE_DEBUG_DIRECTORY: Type, PointerToRawData
        ptr = struct.unpack_from('<I', b, at + i * 28 + 24)[0]
        if kind == 2 and b[ptr:ptr + 4] == b'RSDS':
            guid = uuid.UUID(bytes_le=b[ptr + 4:ptr + 20]).hex.upper()
            age = struct.unpack_from('<I', b, ptr + 20)[0]
            name = b[ptr + 24:b.index(b'\0', ptr + 24)].decode().split('\\')[-1]
            return name, guid + '%X' % age
    return None


class _SymbolInfo(ctypes.Structure):
    _fields_ = [('SizeOfStruct', wt.ULONG), ('TypeIndex', wt.ULONG), ('Reserved', ctypes.c_uint64 * 2), ('Index', wt.ULONG),
                ('Size', wt.ULONG), ('ModBase', ctypes.c_uint64), ('Flags', wt.ULONG), ('Value', ctypes.c_uint64),
                ('Address', ctypes.c_uint64), ('Register', wt.ULONG), ('Scope', wt.ULONG), ('Tag', wt.ULONG),
                ('NameLen', wt.ULONG), ('MaxNameLen', wt.ULONG), ('Name', ctypes.c_wchar * 512)]


class SystemNames:
    """Windows' modules' symbols, from Microsoft's public PDBs (downloaded once into the cache)."""

    def __init__(self):
        self.dbghelp = ctypes.WinDLL(os.path.join(os.environ.get('SystemRoot', r'C:\Windows'), 'System32', 'dbghelp.dll'))
        self.dbghelp.SymLoadModuleExW.restype = ctypes.c_uint64
        self.process = ctypes.c_void_p(0x5A5A)
        self.dbghelp.SymSetOptions(0x2)  # undecorated names
        if not self.dbghelp.SymInitializeW(self.process, None, False):
            raise OSError('SymInitialize failed: %d' % ctypes.GetLastError())
        self.bases = {}  # module name (lower case) -> base it is loaded at, or 0: no symbols

    def _load(self, module):
        image = os.path.join(os.environ.get('SystemRoot', r'C:\Windows'), 'System32', module)
        found = _pdb_id(image) if os.path.isfile(image) else None
        if not found:
            return 0
        pdb, ident = found
        folder = os.path.join(_SYMBOL_CACHE, pdb, ident)
        path = os.path.join(folder, pdb)
        if not os.path.isfile(path):
            os.makedirs(folder, exist_ok=True)
            request = urllib.request.Request('%s/%s/%s/%s' % (_SYMBOL_SERVER, pdb, ident, pdb),
                                             headers={'User-Agent': 'Microsoft-Symbol-Server/10.0'})
            try:
                with urllib.request.urlopen(request, timeout=120) as r, open(path + '.part', 'wb') as out:
                    out.write(r.read())
                os.replace(path + '.part', path)
            except OSError as e:
                print('symbolize: no public symbols for %s (%s)' % (module, e), file=sys.stderr)
                return 0
        self.dbghelp.SymSetSearchPathW(self.process, ctypes.c_wchar_p(folder))
        base = 0x10000000 * (len(self.bases) + 1)
        got = self.dbghelp.SymLoadModuleExW(self.process, None, ctypes.c_wchar_p(image), None, ctypes.c_uint64(base), 0, None, 0)
        return got or 0

    def name(self, module, rva):
        key = module.lower()
        if key not in self.bases:
            self.bases[key] = self._load(module)
        base = self.bases[key]
        if not base:
            return None
        info = _SymbolInfo()
        info.SizeOfStruct = 88  # SYMBOL_INFOW without its name
        info.MaxNameLen = len(info.Name) - 1
        displacement = ctypes.c_uint64(0)
        if not self.dbghelp.SymFromAddrW(self.process, ctypes.c_uint64(base + rva), ctypes.byref(displacement), ctypes.byref(info)):
            return None
        return '%s!%s+0x%x' % (module, info.Name, displacement.value)


def name_line(line, names, system=None):
    """`line` with the names of its americas_rt.dll frames (and, given `system`, Windows' modules' frames) appended."""
    found = [n for n in (names.name(int(m.group(1), 16)) for m in _FRAME.finditer(line)) if n]
    if system is not None:
        for m in _SYSTEM_FRAME.finditer(line):
            if m.group(1).lower() != 'americas_rt.dll':
                n = system.name(m.group(1), int(m.group(2), 16))
                if n and n not in found:
                    found.append(n)
    return line + '   ' + ' | '.join(found) if found else line


def main():
    names = MapNames(sys.argv[1])
    system = SystemNames() if '--system' in sys.argv[3:] else None
    for line in open(sys.argv[2], encoding='utf-8', errors='replace'):
        print(name_line(line.rstrip('\n'), names, system))


if __name__ == '__main__':
    main()
