"""Diablo III (2.7.7, Switch) CPK archives: write an uncompressed archive that the game opens as a hotfix.

The game opens every *.cpk in data:\\Update\\CPKs and then data:\\Update2\\CPKs as a hotfix archive (priority 12, CRC not
checked). A hotfix archive's files win over the base archives' files with the same name, so an archive in
<romfs>/Update2/CPKs replaces game files (e.g. textures) without touching the game's own archives.

Archive layout (version 7, all little-endian except the bit tables):
  0x00 magic 0xA1B2C3D4, version 7, u64 data size, flags, file count, location count, header size,
       bit widths: file size, location count, location index, location, comp sector -> data offset, data sector -> comp
       sector; crc, read sector size (65536), comp sector size (16384); 4 bytes padding -> 0x48
  file records, sorted by name hash: hash64 | size | location count | location index, packed MSB first
  locations (data offsets), packed MSB first
  (compressed archives only: the two sector tables)
  name offsets (u32 each, relative to the name blob), name blob (NUL-terminated names)
  data: flag 8 = the header size field is in bytes and the data starts right after it; flag 2 = compressed (not set
  here: the data is stored as is, each file at its location).
File names are like 'Textures\\Foo.tex'; the hash is FNV-1a 64 of the lower-case name.
"""
import struct
import zlib

MAGIC = 0xA1B2C3D4
FLAG_COMPRESSED = 2
FLAG_HEADER_BYTES = 8
HEADER_FMT = '<IIqIiiiiiiiiiIii'  # 68 bytes, padded to 0x48


def name_hash(name):
    h = 0xCBF29CE484222325
    for c in name.lower():
        b = ord(c) if ord(c) < 128 else 63
        h = (0x100000001B3 * (h ^ b)) & 0xFFFFFFFFFFFFFFFF
    return h


def _bits_for(n):
    return max(1, int(n).bit_length())


def _pack(values_widths):
    """[(value, width), ...] -> bytes, MSB first, zero-padded to a whole byte"""
    acc, nbits = 0, 0
    for v, w in values_widths:
        if v < 0 or v >= (1 << w):
            raise ValueError('value %d does not fit in %d bits' % (v, w))
        acc = (acc << w) | v
        nbits += w
    pad = (-nbits) % 8
    return (acc << pad).to_bytes((nbits + pad) // 8, 'big') if nbits else b''


def _unpack(buf, count, widths, start=0):
    """count records of the given bit widths from buf (MSB first) -> list of tuples"""
    n = int.from_bytes(buf, 'big')
    total = len(buf) * 8
    rec = sum(widths)
    out = []
    for i in range(count):
        s = start + i * rec
        v = (n >> (total - s - rec)) & ((1 << rec) - 1)
        fields = []
        for w in reversed(widths):
            fields.append(v & ((1 << w) - 1))
            v >>= w
        out.append(tuple(reversed(fields)))
    return out


def _stored_packet(raw):
    """one packet: 6-byte header (data size lo/hi u16, packet size u16; top bit = XOR-encrypted, not used here) + a
    zlib stream holding raw in one stored (uncompressed) deflate block: exactly len(raw) + 17 bytes"""
    n = len(raw)
    z = b'\x78\x01' + bytes([1]) + struct.pack('<HH', n, n ^ 0xFFFF) + raw + struct.pack('>I', zlib.adler32(raw))
    return struct.pack('<HHH', n & 0xFFFF, n >> 16, len(z)) + z


def write_cpk(path, files, align=16):
    """files: [(name, bytes)] -> a hotfix archive at path, laid out like the game's own Patch*.cpk (flags 2|8): the
    files' data as one stream cut into 16 KB compressed sectors, each sector exactly one packet of stored deflate
    data (16367 data bytes a sector; texture data hardly compresses, and every packet fills its sector, as in the
    game's archives). Returns the file count."""
    return _write(path, files, align, compressed=True)


def write_cpk_plain(path, files, align=16):
    """the same as an uncompressed archive (flags 8). NOTE: the game opens it, but its data comes out wrong (tested
    2026-12-08: a texture from such an archive showed as block noise); use write_cpk."""
    return _write(path, files, align, compressed=False)


def _write(path, files, align, compressed):
    seen = {}
    for name, data in files:
        h = name_hash(name)
        if h in seen and seen[h] != name.lower():
            raise ValueError('hash collision: %s / %s' % (seen[h], name))
        seen[h] = name.lower()
    # data: files in the given order, each aligned
    blob = bytearray()
    loc = {}
    for name, data in files:
        blob += b'\0' * ((-len(blob)) % align)
        loc[name] = len(blob)
        blob += data
    entries = sorted(((name_hash(n), n, len(d)) for n, d in files), key=lambda e: e[0])
    fc = len(entries)
    size_bits = _bits_for(max(e[2] for e in entries))
    lcount_bits = 1
    lindex_bits = _bits_for(fc - 1)
    loc_bits = _bits_for(max(len(blob), 1))
    recs = []
    for i, (h, n, sz) in enumerate(entries):
        recs += [(h, 64), (sz, size_bits), (1, lcount_bits), (i, lindex_bits)]
    locs = [(loc[n], loc_bits) for h, n, sz in entries]
    names = bytearray()
    offs = []
    for h, n, sz in entries:
        offs.append(len(names))
        names += n.encode('latin1') + b'\0'
    CS = 16384
    sector_tables = b''
    flags = FLAG_HEADER_BYTES
    cs_bits = ds_bits = 0
    data = bytes(blob)
    if compressed:
        per = CS - 17  # (data bytes in one sector's packet)
        sectors = [data[i:i + per] for i in range(0, len(data), per)]
        cs2do = [i * per for i in range(len(sectors))]
        nds = (len(data) + CS - 1) // CS
        ds2cs = [(k * CS) // per for k in range(nds)]  # (the sector holding data offset k * 16 KB)
        cs_bits = loc_bits  # (the game sizes this table with the location width: keep them equal, like its archives)
        ds_bits = _bits_for(len(sectors))
        sector_tables = _pack([(v, cs_bits) for v in cs2do]) + _pack([(v, ds_bits) for v in ds2cs])
        flags |= FLAG_COMPRESSED
        data = b''.join(_stored_packet(s) for s in sectors)
        assert all(len(_stored_packet(s)) == CS for s in sectors[:-1])
    tables = _pack(recs) + _pack(locs) + sector_tables + struct.pack('<%dI' % fc, *offs) + bytes(names)
    header_size = 0x48 + len(tables)
    header_size += (-header_size) % align
    crc = zlib.crc32(data) & 0xFFFFFFFF  # (not checked for hotfix archives)
    head = struct.pack(HEADER_FMT, MAGIC, 7, len(blob), flags, fc, fc, header_size,
                       size_bits, lcount_bits, lindex_bits, loc_bits, cs_bits, ds_bits, crc, 65536, CS) + b'\0' * 4
    out = head + tables
    out += b'\0' * (header_size - len(out))
    with open(path, 'wb') as f:
        f.write(out)
        f.write(data)
    return fc


def read_index(path):
    """-> (header tuple, {hash: (size, data offset)}, [names], data) for an archive with flag 8 (the layout write_cpk
    and the game's Patch*.cpk use). data = the whole decompressed data stream, decoded the way the game finds it (a
    data offset's sector from the data-sector table, then forward through the sector-offset table). Checks the
    game's rules on the way: hashes sorted, names hashing to their records, every packet's size."""
    raw = open(path, 'rb').read()
    hd = struct.unpack_from(HEADER_FMT, raw, 0)
    magic, ver, dsize, flags, fc, lc, hs, fsb, lcb, lib, locb, csb, dsb, crc, rs, cs = hd
    assert magic == MAGIC and ver == 7, 'not a v7 CPK'
    assert flags & FLAG_HEADER_BYTES, 'checks only flag-8 archives'
    pos = 0x48
    rec_bits = 64 + fsb + lcb + lib
    nb = (fc * rec_bits + 7) // 8
    recs = _unpack(raw[pos:pos + nb], fc, [64, fsb, lcb, lib])
    pos += nb
    lb = (lc * locb + 7) // 8
    locs = [v[0] for v in _unpack(raw[pos:pos + lb], lc, [locb])]
    pos += lb
    first = hs
    if flags & FLAG_COMPRESSED:
        csc = (len(raw) - first + cs - 1) // cs
        nds = (dsize + cs - 1) // cs
        b1 = (csc * csb + 7) // 8
        cs2do = [v[0] for v in _unpack(raw[pos:pos + b1], csc, [csb])]
        pos += b1
        b2 = (nds * dsb + 7) // 8
        ds2cs = [v[0] for v in _unpack(raw[pos:pos + b2], nds, [dsb])]
        pos += b2
        data = bytearray()
        for i in range(csc):  # each sector: packets until fewer than 6 bytes are left
            assert cs2do[i] == len(data), 'sector %d starts at %d, table says %d' % (i, len(data), cs2do[i])
            p, end = first + i * cs, min(first + (i + 1) * cs, len(raw))
            while end - p > 6:
                lo, hi, zr = struct.unpack_from('<3H', raw, p)
                n, zs = (hi << 16) | lo, zr & 0x7FFF
                assert p + 6 + zs <= end, 'packet past its sector'
                z = raw[p + 6:p + 6 + zs]
                if zr & 0x8000:  # (XOR-encrypted packet, in the game's archives: byte i ^ key byte, then ^ byte i-8)
                    key, plain = struct.pack('<Q', 0x873AE8E53C11D761), bytearray(zs)
                    for i in range(zs): plain[i] = z[i] ^ (key[i] if i < 8 else z[i - 8])
                    z = bytes(plain)
                d = zlib.decompressobj().decompress(z)
                assert len(d) == n
                data += d
                p += 6 + zs
        for k in range(nds):  # the data-sector table: the sector holding each 16 KB step (or one before it)
            s = ds2cs[k]
            assert cs2do[s] <= k * cs and (s + 1 == csc or cs2do[s + 1] > k * cs or ds2cs[k] < s), 'bad ds2cs %d' % k
        data = bytes(data)
    else:
        data = raw[first:]
    offs = struct.unpack_from('<%dI' % fc, raw, pos)
    pos += 4 * fc
    names = []
    for o in offs:
        e = raw.index(b'\0', pos + o)
        names.append(raw[pos + o:e].decode('latin1'))
    assert pos + max(offs) < hs, 'names run into the data'
    hashes = [r[0] for r in recs]
    assert hashes == sorted(hashes), 'file records not sorted by hash'
    assert set(name_hash(n) for n in names) == set(hashes), 'names and hashes differ'
    assert len(data) == dsize, 'data size %d, header says %d' % (len(data), dsize)
    index = {}
    for h, sz, lcn, li in recs:
        assert lcn >= 1 and li < lc
        assert locs[li] + sz <= dsize, 'file data past the end'
        index[h] = (sz, locs[li])
    return hd, index, names, data


def read_file(path, name):
    hd, index, names, data = read_index(path)
    sz, off = index[name_hash(name)]
    return data[off:off + sz]


if __name__ == '__main__':
    import sys
    hd, index, names, data = read_index(sys.argv[1])
    print('%d files, %d data bytes, header %d bytes' % (hd[4], hd[2], hd[6]))
    for n in sorted(names):
        print('%10d  %s' % (index[name_hash(n)][0], n))
