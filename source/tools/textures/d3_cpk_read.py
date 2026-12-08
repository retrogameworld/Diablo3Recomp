"""Diablo III CPK archives (version 7: the Switch's and the PS4's): read files by name without unpacking the archive.

Layout notes: d3_hotfix_cpk.py. The base archives keep their data in 16 KB compressed sectors (zlib packets, some
XOR-coded); a sector-offset table gives the data offset each sector starts at. Own code (GPL-2.0).
"""
import bisect
import mmap
import os
import re
import struct
import zlib

KEY = struct.pack('<Q', 0x873AE8E53C11D761)


def name_hash(name):
    h = 0xCBF29CE484222325
    for c in name.lower():
        b = ord(c) if ord(c) < 128 else 63
        h = (0x100000001B3 * (h ^ b)) & 0xFFFFFFFFFFFFFFFF
    return h


def _fields(buf, count, width):
    n = int.from_bytes(buf, 'big')
    total = len(buf) * 8
    mask = (1 << width) - 1
    return [(n >> (total - (i + 1) * width)) & mask for i in range(count)]


class Archive:
    def __init__(self, path):
        self.path = path
        self.f = open(path, 'rb')
        self.m = mmap.mmap(self.f.fileno(), 0, access=mmap.ACCESS_READ)
        self.entries = {}  # name -> (size, data offset)
        self.cache = {}
        self._index()

    def _index(self):
        m = self.m
        magic, ver, dsize, flags, fc, lc, hs, fsb, lcb, lib, locb, csb, dsb = struct.unpack_from('<IIqIiiiiiiiii', m, 0)
        if magic != 0xA1B2C3D4 or ver != 7:
            raise ValueError('%s: not a version 7 CPK' % self.path)
        self.rs, self.cs = struct.unpack_from('<2I', m, 60)
        self.compressed = bool(flags & 2)
        if fc == 0:
            self.csc = 0
            return
        pos = 0x48
        rec = 64 + fsb + lcb + lib
        nb = (fc * rec + 7) // 8
        big, total = int.from_bytes(m[pos:pos + nb], 'big'), nb * 8
        rows = {}
        for i in range(fc):
            v = (big >> (total - (i + 1) * rec)) & ((1 << rec) - 1)
            li = v & ((1 << lib) - 1)
            v >>= lib
            lcn = v & ((1 << lcb) - 1)
            v >>= lcb
            sz = v & ((1 << fsb) - 1)
            v >>= fsb
            rows[v] = (sz, lcn, li)
        pos += nb
        lb = (lc * locb + 7) // 8
        locs = _fields(m[pos:pos + lb], lc, locb) if lc else []
        pos += lb
        if flags & 8:
            self.first = hs
        else:
            self.first = (self.rs * hs) & 0xFFFF0000
            if self.first % self.rs:
                self.first += self.rs
        self.csc = max(0, (self.cs + len(m) - 1 - self.first) // self.cs) if self.compressed else 0
        if self.compressed:
            cb = (self.csc * csb + 7) // 8
            self.cs2do = _fields(m[pos:pos + cb], self.csc, csb)
            pos += cb
            d = dsb if dsb else self.csc.bit_length()
            pos += (d * ((dsize + self.cs - 1) // self.cs) + 7) // 8
        offs = struct.unpack_from('<%dI' % fc, m, pos)
        pos += 4 * fc
        for o in offs:
            p = pos + o
            e = m.find(b'\0', p)
            name = m[p:e].decode('latin1')
            r = rows.get(name_hash(name))
            if r is None:
                continue
            sz, lcn, li = r
            self.entries[name] = (sz, locs[li] if lcn > 0 and li < len(locs) else 0)

    def _sector(self, idx):
        c = self.cache.get(idx)
        if c is not None:
            return c
        if len(self.cache) > 256:
            self.cache.clear()
        m = self.m
        p = self.first + idx * self.cs
        end = min(p + self.cs, len(m))
        if idx == 0 and m[p:p + 6] == b'\0' * 6:
            p += 6
        out = []
        while p + 6 <= end:
            lo, hi, zr = struct.unpack_from('<3H', m, p)
            if zr == 0:
                break
            zs, n = zr & 0x7FFF, (hi << 16) | lo
            z = m[p + 6:p + 6 + zs]
            if zr & 0x8000:
                plain = bytearray(zs)
                for i in range(zs):
                    plain[i] = z[i] ^ (KEY[i] if i < 8 else z[i - 8])
                z = bytes(plain)
            d = zlib.decompressobj().decompress(z)
            out.append(d[:n] + b'\0' * max(0, n - len(d)))
            p += 6 + zs
        r = b''.join(out)
        self.cache[idx] = r
        return r

    def read(self, name):
        size, off = self.entries[name]
        if not self.compressed:
            return bytes(self.m[self.first + off:self.first + off + size])
        out = bytearray(size)
        end = off + size
        s = max(0, bisect.bisect_right(self.cs2do, off) - 1)
        while s < self.csc and self.cs2do[s] < end:
            sb = self._sector(s)
            st = self.cs2do[s]
            lo, hi = max(st, off), min(st + len(sb), end)
            if lo < hi:
                out[lo - off:hi - off] = sb[lo - st:hi - st]
            s += 1
        return bytes(out)


def _natural(s):
    return [int(t) if t.isdigit() else t for t in re.split(r'(\d+)', s)]


def _cpks(d):
    if not os.path.isdir(d):
        return []
    return [os.path.join(d, f) for f in os.listdir(d) if f.lower().endswith('.cpk')]


def archive_order(roots):
    """(base archives, patch archives) of one game spread over one or more folders (a base dump and an update dump,
    in any order). Base: <root>/CPKs/*.cpk. Patches: <root>/Update/CPKs, <root>/Update2/CPKs, and Patch*.cpk lying
    in a root or its CPKs folder (an update dump given on its own). Patches are sorted by their version number
    (Patch2_6_0 before Patch2_7_7), so a newer patch's copy of a file wins; the same archive file reached twice is
    counted once."""
    base, patch, seen = [], [], set()

    def add(lst, p):
        k = os.path.normcase(os.path.realpath(p))
        if k not in seen:
            seen.add(k)
            lst.append(p)

    for r in roots:
        for p in _cpks(os.path.join(r, 'CPKs')) + _cpks(r):
            add(patch if os.path.basename(p).lower().startswith('patch') else base, p)
        for sub in ('Update', 'Update2'):
            for p in _cpks(os.path.join(r, sub, 'CPKs')) + _cpks(os.path.join(r, sub)):
                add(patch, p)
    key = lambda p: _natural(os.path.basename(p).lower())
    return sorted(base, key=key), sorted(patch, key=patch_version)


def patch_version(p):
    """sort key of a patch archive: its version (Patch2_6_0 < Patch2_6_0b < Patch2_6_10 < Patch2_7_6), then its name
    (a language's patch next to the general one of the same version)"""
    n = os.path.basename(p).lower()
    m = re.search(r'patch(\d+)_(\d+)_(\d+)([a-z]*)', n)
    v = (int(m.group(1)), int(m.group(2)), int(m.group(3)), m.group(4)) if m else (0, 0, 0, '')
    return v, _natural(n)


class Fs:
    """a game's archives (archive_order): base archives first, then patches oldest to newest, so the newest copy of a
    file wins and each file is listed once. Cut-scene archives left out unless want() says otherwise.
    files: lower-case name -> (archive, name); from_patch: how many of the files come from a patch archive."""

    def __init__(self, roots, want=lambda n: 'Cutscene' not in n):
        if isinstance(roots, str):
            roots = [roots]
        base, patch = archive_order(roots)
        self.archives = []
        self.files = {}
        self.base_count = self.patch_count = 0
        for p in base + patch:
            if not want(os.path.basename(p)[:-4]):
                continue
            a = Archive(p)
            a.is_patch = p in patch
            self.archives.append(a)
            for k in a.entries:
                self.files[k.lower()] = (a, k)
        self.from_patch = sum(1 for a, _ in self.files.values() if a.is_patch)

    def describe(self):
        return ['%s%s: %d files' % ('patch ' if a.is_patch else '', os.path.basename(a.path), len(a.entries))
                for a in self.archives]

    def read(self, name):
        a, k = self.files[name.lower()]
        return a.read(k)


def real_name(fs, lower):
    return fs.files[lower][1]
