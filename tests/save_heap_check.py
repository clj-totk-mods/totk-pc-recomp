"""The save heap grown for a mod's GameDataList (runtime/save_heap.c, runtime/resolution.c save_heap_grow).

    .venv\\Scripts\\python tests\\save_heap_check.py --exe build\\v143\\totk.exe --romfs <dir>

Builds mods whose GameDataList is the game's own with only the declared size of save file 0 changed, runs `totk.exe
--probe-fs` on them and checks the `save heap:` lines of the log and the HeapDef table the start writes to the profile:
a list that fits leaves the table alone, one that does not grows SaveLoad, SceneHeapParent and Scene by the same amount,
one beyond the port's limit and TOTK_MODS_SAVE_HEAP=0 leave it alone. Needs a 1.4.3 exe and its extracted RomFS. The
pool's growth and a mod's own HeapDef as the base are not covered.
"""
import argparse
import json
import os
import struct
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import zstandard

HEAPDEF = 'System/HeapSize/Product.Nin_NX_NVN.HeapDef.byml.zs'
HEAPS = ('SaveLoad', 'SceneHeapParent', 'Scene')
RESERVE = 16 << 10   # save_heap.c RESERVE
# Nothing else may grow a heap: the same table would be written for it.
FIXED = {'TOTK_OUTPUT_RES': '1920x1080', 'TOTK_RENDER_SCALE': 'game', 'TOTK_SHADOW_RES': 'game', 'TOTK_GRASS_RANGE': '100',
         'TOTK_DRAW_DISTANCE': 'off', 'TOTK_TEX_HEAP_EXTRA_MB': '0', 'TOTK_MODS_SAVE_HEAP': '1',
         'TOTK_MODS_DISABLED': '', 'TOTK_MODS_ORDER': '', 'TOTK_BACKGROUND_WINDOW': '1', 'TOTK_ASSUME_FOCUS': '1'}
READ, GREW, LIMIT = "GameDataList asks for", 'save heap: HeapDef SaveLoad', 'more than the port adds'


class Byml:
    """Enough of a BYML (either byte order) to find a value's place."""

    def __init__(self, raw):
        self.raw, self.big = bytearray(raw), raw[:2] == b'BY'

    def u(self, at, n=4):
        return int.from_bytes(self.raw[at:at + n], 'big' if self.big else 'little')

    def entry(self, node, name):
        """The offset of the value of `name` in the hash node at `node`."""
        assert self.raw[node] == 0xc1
        keys = self.u(4)
        for i in range(self.u(node + 1, 3)):
            at = keys + self.u(keys + 4 + 4 * self.u(node + 4 + 8 * i, 3))
            if self.raw[at:self.raw.index(b'\0', at)] == name.encode():
                return node + 8 + 8 * i
        raise KeyError(name)

    def path(self, *names):
        node = self.u(12)
        for name in names:
            at = self.entry(node, name)
            node = self.u(at)
        return at


def dictionary(pack):
    """The member zs.zsdic of the SARC archive pack."""
    head, data = struct.unpack_from('<H', pack, 4)[0], struct.unpack_from('<I', pack, 12)[0]
    count = struct.unpack_from('<H', pack, head + 6)[0]
    names = head + 12 + 16 * count + 8
    for i in range(count):
        _, attr, lo, hi = struct.unpack_from('<4I', pack, head + 12 + 16 * i)
        at = names + 4 * (attr & 0xffffff)
        if pack[at:pack.index(b'\0', at)] == b'zs.zsdic':
            return zstandard.ZstdCompressionDict(pack[data + lo:data + hi])
    raise KeyError('zs.zsdic')


def heap_sizes(z):
    b = Byml(zstandard.ZstdDecompressor().decompress(z, max_output_size=1 << 24))
    return [b.u(b.path('Heaps', name, 'Size')) for name in HEAPS]


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--exe', type=Path, required=True)
    ap.add_argument('--romfs', type=Path, required=True, help='the extracted romfs (romfs.bin and index.json)')
    args = ap.parse_args()
    files = {f['path']: f for f in json.loads((args.romfs / 'index.json').read_text(encoding='utf-8'))['files']}
    with (args.romfs / 'romfs.bin').open('rb') as image:
        def read(path):
            image.seek(files[path]['offset'])
            return image.read(files[path]['size'])
        rel = next(p for p in files if p.startswith('GameData/GameDataList.Product.') and p.endswith('.byml.zs'))
        plain = zstandard.ZstdDecompressor()
        dic = dictionary(plain.decompress(read('Pack/ZsDic.pack.zs'), max_output_size=1 << 24))
        raw = zstandard.ZstdDecompressor(dict_data=dic).decompress(read(rel), max_output_size=1 << 26)
        game = heap_sizes(read(HEAPDEF))
    sizes = Byml(raw)
    array = sizes.u(sizes.path('MetaData', 'SaveDataSize'))
    count = sizes.u(array + 1, 3)
    first = array + 4 + (count + 3 & ~3)
    total = sum(sizes.u(first + 4 * i) for i in range(count))
    fits = (game[0] << 10) - RESERVE - total   # what the largest list that still fits adds

    def case(tmp, tag, add, env=None, packed=True, name=rel):
        """The heap sizes served with a list `add` bytes larger (None: the game's table), and the log."""
        root = Path(tmp) / tag
        b = Byml(raw)
        size = b.u(first) + add
        b.raw[first:first + 4] = size.to_bytes(4, 'big' if b.big else 'little')
        out = root / 'mods' / 'Save' / 'romfs' / name
        out.parent.mkdir(parents=True)
        out.write_bytes(zstandard.ZstdCompressor(dict_data=dic if packed else None, write_content_size=True,
                                                 level=1).compress(bytes(b.raw)))
        r = subprocess.run([str(args.exe), '--profile', str(root / 'profile'), '--probe-fs'], capture_output=True,
                           timeout=600, env=dict(os.environ, TOTK_MODS_DIR=str(root / 'mods'), **FIXED | (env or {})))
        table = root / 'profile' / 'resolution' / HEAPDEF.rsplit('/', 1)[1]
        return r.returncode, heap_sizes(table.read_bytes()) if table.is_file() else None, \
            (r.stdout + r.stderr).decode('utf-8', 'replace')

    over = fits + (100 << 10)
    grown = [s + 100 for s in game]
    cases = [   # tag, bytes added, case() options, the heap sizes served, the log lines it must have, what it shows
        ('fits', fits, {}, None, {READ}, 'a list that just fits leaves the table alone'),
        ('one', fits + 1, {}, [s + 1 for s in game], {READ, GREW}, 'one byte more grows the three heaps by 1 KiB'),
        ('over', over, {}, grown, {READ, GREW}, 'a list 100 KiB too large grows the three heaps by 100 KiB'),
        ('plain', over, {'packed': False}, grown, {READ, GREW}, 'the same without a dictionary'),
        ('case', over, {'name': rel.lower()}, grown, {READ, GREW}, 'the same with a path in lower case'),
        ('off', over, {'env': {'TOTK_MODS_SAVE_HEAP': '0'}}, None, set(), 'TOTK_MODS_SAVE_HEAP=0 leaves the table alone'),
        ('huge', 64 << 20, {}, None, {READ, LIMIT}, 'a list beyond the limit leaves the table alone'),
    ]
    fails = 0
    with tempfile.TemporaryDirectory() as tmp, ThreadPoolExecutor(2) as pool:
        runs = [pool.submit(case, tmp, tag, add, **options) for tag, add, options, _, _, _ in cases]
        for (_, _, _, want, lines, what), run in zip(cases, runs):
            code, got, log = run.result()
            seen = {line for line in (READ, GREW, LIMIT) if line in log}
            ok = code == 0 and got == want and seen == lines
            print(('PASS ' if ok else 'FAIL ') + what)
            if not ok:
                fails += 1
                print(f'  exit {code}, heaps {got}, expected {want}; log lines {sorted(seen)}, expected {sorted(lines)}')
                print('\n'.join('  ' + l for l in log.splitlines() if 'save heap' in l or 'HeapDef' in l)[-2000:])
    print('save_heap_check:', 'FAIL' if fails else 'ok')
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
