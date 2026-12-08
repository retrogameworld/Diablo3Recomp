"""PS4 textures for the Diablo III recomp: builds a hotfix archive of larger textures from the player's own PS4 copy.

The PS4 version (2.6 / 2.7) ships many textures at twice the Switch's size. This tool reads the player's PS4 archives
(<ps4>/CPKs/*.cpk and <ps4>/Update/CPKs/*.cpk) and the Switch game files (<romfs>), and for every texture that is
larger on the PS4 (same SNO, same format, same picture) writes a Switch-layout .tex with the PS4 pixels into
PS4Textures_<n>.cpk archives. The game opens those as hotfix archives (runtime: PC Settings > Video > PS4 textures),
so a texture that isn't in them stays the Switch's own.

Everything runs locally on the player's files; nothing from the game is in this repository.

Texture files (both versions): a 0x10-byte file header, then the definition at 0x10:
  +0x00 SNO, +0x10 format, width, height, faces, depth, ?, first mip, last mip, +0x30 image offset, image size
  (offsets relative to 0x10), +0x200 frame count.
PS4 image: the mip levels, largest first, each in 8x8-block tiles (blocks in Morton order inside a tile, tiles row by
row), each level padded to whole tiles.
Switch image: an NVN package ("DFvN"): texture header at +0x10 (+0x30 data size, +0x3c 0x200, width, height, depth,
layers, NVN format, levels, total size, +0x60 level offsets 1..n-1, +0xa0 log2 block height of level 0), data block
header at +0xac (+0x08 size), level data from +0x200 in Tegra block-linear layout, then a 0x3c-byte end block.

Usage:
  python d3_ps4_textures.py --ps4 <PS4 folder> --romfs <Switch romfs folder> --out <folder> [--limit N] [--only name]
  python d3_ps4_textures.py --romfs <romfs> --check-switch      (layout self-check against the Switch's own files)
Own code (GPL-2.0, as the rest of the repository); idea from NSD3Recomp.
"""
import argparse
import os
import struct
import sys
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import d3_hotfix_cpk as hc  # noqa: E402
import d3_cpk_read as cr  # noqa: E402

B = 0x10  # definition offset in a .tex file
# format -> bytes per 4x4 block (block-compressed formats only)
BLOCK_FORMATS = {9: 8, 10: 8, 11: 16, 12: 16, 43: 16}
COLOR_AT = {9: 0, 10: 0, 11: 8, 12: 8, 43: None}  # (where the colour endpoints of a block are, for the picture check)
MAX_DIFF = 10.0  # (mean colour difference allowed between the two versions at a common level)
ARCHIVE_BYTES = 1 << 30  # (one output archive holds up to about this much)


def tex_def(d):
    sno = struct.unpack_from('<i', d, B)[0]
    fmt, w, h, faces, depth, _, mlo, mhi = struct.unpack_from('<8I', d, B + 0x10)
    off, size = struct.unpack_from('<2I', d, B + 0x30)
    frames = struct.unpack_from('<I', d, B + 0x210)[0] if len(d) >= B + 0x214 else 0
    return dict(sno=sno, fmt=fmt, w=w, h=h, faces=faces, depth=depth, mlo=mlo, mhi=mhi, off=off, size=size,
                frames=frames)


def blocks_of(w, h):
    return max(1, (w + 3) // 4), max(1, (h + 3) // 4)


# ---- Tegra block-linear (Switch) ----

def next_pow2(n):
    p = 1
    while p < n:
        p *= 2
    return p


def bl_block_height(rows):
    """block height in GOBs (8 rows each) for a level with this many block rows: the largest power of two, at most 16,
    whose rows (8 a GOB) stay under 1.5 x the level's rows (found from the Switch's own files, which all follow it:
    --check-switch)"""
    p = 1
    while p < 16 and (p * 2) * 16 < rows * 3:
        p *= 2
    return p


_bl_cache = {}


def bl_index(wb, hb, bpe, bh):
    """element index (in units of bpe) of each block (row-major wb x hb) in the block-linear level, and its size"""
    key = (wb, hb, bpe, bh)
    if key in _bl_cache:
        return _bl_cache[key]
    gx = (wb * bpe + 63) // 64
    rows = 8 * bh
    hpad = (hb + rows - 1) // rows * rows
    size = gx * 512 * bh * (hpad // rows)
    by, bx = np.mgrid[0:hb, 0:wb]
    xb = bx * bpe
    off = ((by // rows) * (gx * 512 * bh) + (xb // 64) * (512 * bh) + ((by % rows) // 8) * 512 +
           ((xb % 64) // 32) * 256 + ((by % 8) // 2) * 64 + ((xb % 32) // 16) * 32 + (by % 2) * 16 + (xb % 16))
    idx = (off // bpe).reshape(-1).astype(np.int64)
    _bl_cache[key] = (idx, size)
    return idx, size


def switch_layout(w, h, levels, bpe):
    """[(offset, size, wb, hb, bh)] per level and the total size, NVN rules (level block height from its own rows,
    capped by level 0's)"""
    wb0, hb0 = blocks_of(w, h)
    bh0 = bl_block_height(hb0)
    out, at = [], 0
    for lv in range(levels):
        lw, lh = max(1, w >> lv), max(1, h >> lv)
        wb, hb = blocks_of(lw, lh)
        bh = min(bh0, bl_block_height(hb))
        _, size = bl_index(wb, hb, bpe, bh)
        align = 512 * bh
        at = (at + align - 1) // align * align
        out.append((at, size, wb, hb, bh))
        at += size
    return out, at, bh0


def swizzle(blocks, wb, hb, bpe, bh):
    """blocks: uint8 array (hb*wb, bpe) row-major -> block-linear bytes"""
    idx, size = bl_index(wb, hb, bpe, bh)
    out = np.zeros((size // bpe, bpe), np.uint8)
    out[idx] = blocks
    return out.tobytes()


def deswizzle(data, wb, hb, bpe, bh):
    idx, size = bl_index(wb, hb, bpe, bh)
    arr = np.frombuffer(data[:size], np.uint8).reshape(-1, bpe)
    return arr[idx]


# ---- PS4 tiles ----

_morton = None


def morton64():
    global _morton
    if _morton is None:
        xs, ys = np.zeros(64, np.int64), np.zeros(64, np.int64)
        for i in range(64):
            x = y = 0
            for b in range(3):
                x |= ((i >> (2 * b)) & 1) << b
                y |= ((i >> (2 * b + 1)) & 1) << b
            xs[i], ys[i] = x, y
        _morton = (xs, ys)
    return _morton


_ps4_cache = {}


def ps4_index(wb, hb):
    """for each block (row-major) its index in the tiled PS4 level, and the level's block count (padded)"""
    key = (wb, hb)
    if key in _ps4_cache:
        return _ps4_cache[key]
    tx, ty = (wb + 7) // 8, (hb + 7) // 8
    xs, ys = morton64()
    inv = np.zeros(64, np.int64)
    inv[ys * 8 + xs] = np.arange(64)  # (position in the tile -> Morton index)
    by, bx = np.mgrid[0:hb, 0:wb]
    idx = ((by // 8) * tx + (bx // 8)) * 64 + inv[(by % 8) * 8 + (bx % 8)]
    r = (idx.reshape(-1).astype(np.int64), tx * ty * 64)
    _ps4_cache[key] = r
    return r


def ps4_levels(d, df, bpe):
    """the PS4 levels as row-major block arrays: [(w, h, blocks)]"""
    img = d[B + df['off']:B + df['off'] + df['size']]
    out, at = [], 0
    for lv in range(df['mhi'] - df['mlo'] + 1):
        lw, lh = max(1, df['w'] >> lv), max(1, df['h'] >> lv)
        wb, hb = blocks_of(lw, lh)
        idx, n = ps4_index(wb, hb)
        size = n * bpe
        if at + size > len(img):
            break
        arr = np.frombuffer(img[at:at + size], np.uint8).reshape(-1, bpe)
        out.append((lw, lh, arr[idx]))
        at += size
    return out


def switch_levels(d, df, bpe):
    pk = B + df['off']
    if d[pk:pk + 4] != b'DFvN':
        return None, None
    w, h = struct.unpack_from('<2I', d, pk + 0x40)
    levels = struct.unpack_from('<I', d, pk + 0x54)[0]
    lay, total, bh0 = switch_layout(w, h, levels, bpe)
    data = d[pk + 0x200:pk + 0x200 + total]
    out = []
    for (at, size, wb, hb, bh), lv in zip(lay, range(levels)):
        out.append((max(1, w >> lv), max(1, h >> lv), deswizzle(data[at:at + size], wb, hb, bpe, bh)))
    return out, (w, h, levels, lay, total, bh0)


# ---- picture check ----

def block_colours(blocks, at):
    """mean of the two 565 endpoints of each block, as float RGB"""
    c = blocks[:, at:at + 4].copy().view('<u2').astype(np.float32)
    r = ((c // 2048) % 32) * (255 / 31)
    g = ((c // 32) % 64) * (255 / 63)
    b = (c % 32) * (255 / 31)
    return np.stack([r.mean(1), g.mean(1), b.mean(1)], 1)


def block_channels(blocks):
    """two-channel (BC5-like) blocks: the two endpoint pairs' means"""
    a = blocks[:, [0, 1]].astype(np.float32).mean(1)
    b = blocks[:, [8, 9]].astype(np.float32).mean(1)
    return np.stack([a, b], 1)


def picture_diff(fmt, a, b):
    at = COLOR_AT.get(fmt)
    if at is None:
        return float(np.abs(block_channels(a) - block_channels(b)).mean())
    return float(np.abs(block_colours(a, at) - block_colours(b, at)).mean())


# ---- the Switch file with the PS4 pixels ----

def build_switch_tex(sw, swdf, levels, bpe):
    """sw: the Switch .tex bytes; levels: [(w, h, blocks)] (PS4, largest first) -> new .tex bytes"""
    pk = B + swdf['off']
    w, h = levels[0][0], levels[0][1]
    n = len(levels)
    lay, total, bh0 = switch_layout(w, h, n, bpe)
    data = bytearray(total)
    for (at, size, wb, hb, bh), (lw, lh, blocks) in zip(lay, levels):
        data[at:at + size] = swizzle(blocks, wb, hb, bpe, bh)
    old = sw[pk:pk + swdf['size']]
    old_total = struct.unpack_from('<I', old, 0x34)[0]
    head = bytearray(old[:0x200])
    tail = old[0x200 + old_total:]
    struct.pack_into('<I', head, 0x34, total)
    struct.pack_into('<2I', head, 0x40, w, h)
    struct.pack_into('<I', head, 0x54, n)
    struct.pack_into('<I', head, 0x58, total)
    for i in range(0x60, 0xa0, 4):
        struct.pack_into('<I', head, i, 0)
    for i, (at, *_r) in enumerate(lay[1:]):
        if 0x60 + 4 * i >= 0xa0:
            raise ValueError('too many levels')
        struct.pack_into('<I', head, 0x60 + 4 * i, at)
    struct.pack_into('<I', head, 0xa0, bh0.bit_length() - 1)
    struct.pack_into('<I', head, 0xb4, total)
    pkg = bytes(head) + bytes(data) + tail
    out = bytearray(sw[:pk]) + pkg + sw[pk + swdf['size']:]
    # the definition: the PS4's size and mip range, the new image size
    struct.pack_into('<2I', out, B + 0x14, w, h)
    struct.pack_into('<2I', out, B + 0x28, 0, n - 1 + 0)
    struct.pack_into('<I', out, B + 0x34, len(pkg))
    return bytes(out)


# ---- the run ----

def tex_names(fs):
    T = 'textures' + chr(92)
    return sorted(k for k in fs.files if k.startswith(T) and k.endswith('.tex'))


def check_switch(romfs, limit):
    """our layout must give every Switch texture's own level offsets, total size and block height"""
    sw = cr.Fs(romfs)
    names = tex_names(sw)
    stats = {}
    for i, n in enumerate(names[:limit] if limit else names):
        d = sw.read(n)
        df = tex_def(d)
        bpe = BLOCK_FORMATS.get(df['fmt'])
        if not bpe or df['faces'] != 1 or df['depth'] != 1:
            stats['other'] = stats.get('other', 0) + 1
            continue
        pk = B + df['off']
        if d[pk:pk + 4] != b'DFvN':
            stats['no package'] = stats.get('no package', 0) + 1
            continue
        w, h = struct.unpack_from('<2I', d, pk + 0x40)
        lv = struct.unpack_from('<I', d, pk + 0x54)[0]
        offs = list(struct.unpack_from('<16I', d, pk + 0x60))
        total = struct.unpack_from('<I', d, pk + 0x58)[0]
        bhl = struct.unpack_from('<I', d, pk + 0xa0)[0]
        lay, t, bh0 = switch_layout(w, h, lv, bpe)
        mine = [a for a, *_ in lay[1:]]
        ok = t == total and offs[:len(mine)] == mine and bh0.bit_length() - 1 == bhl
        k = 'ok' if ok else 'MISMATCH'
        stats[k] = stats.get(k, 0) + 1
        if not ok and stats[k] <= 10:
            print('mismatch', n, w, h, lv, 'fmt', df['fmt'], 'total', hex(total), hex(t), 'bh', bhl, bh0,
                  [hex(x) for x in offs[:len(mine)]], [hex(x) for x in mine])
    print('switch layout check:', stats)
    return stats.get('MISMATCH', 0) == 0


def convert(ps4, romfs, out, limit=0, only=None, log=print):
    t0 = time.time()
    if isinstance(ps4, str):
        ps4 = [ps4]
    log('reading the archive indexes ...')
    ps = cr.Fs(ps4)
    sw = cr.Fs(romfs)
    if not ps.files:
        raise SystemExit('no PS4 archives in %s (expected CPKs folders)' % ', '.join(ps4))
    for line in ps.describe():
        log('  PS4 ' + line)
    log('  %d PS4 files, %d of them from a patch (newest patch wins)' % (len(ps.files), ps.from_patch))
    names = sorted(set(tex_names(ps)) & set(tex_names(sw)))
    if only:
        names = [n for n in names if only.lower() in n]
    if limit:
        names = names[:limit]
    log('%d textures in both versions (%.0f s)' % (len(names), time.time() - t0))
    os.makedirs(out, exist_ok=True)
    for f in os.listdir(out):
        if f.lower().startswith('ps4textures') and f.lower().endswith(('.cpk', '.part')):
            os.remove(os.path.join(out, f))
    stats, batch, batch_bytes, narch, total_in, total_out = {}, [], 0, 0, 0, 0
    last_pct = -5

    def skip(why):
        stats[why] = stats.get(why, 0) + 1

    def flush():
        nonlocal batch, batch_bytes, narch
        if not batch:
            return
        path = os.path.join(out, 'PS4Textures_%02d.cpk' % narch)
        hc.write_cpk(path + '.part', batch)
        os.replace(path + '.part', path)
        log('  wrote %s (%d files, %d MB)' % (os.path.basename(path), len(batch), batch_bytes >> 20))
        narch += 1
        batch, batch_bytes = [], 0

    for i, n in enumerate(names):
        pct = 100 * i // max(1, len(names))
        if pct >= last_pct + 5:
            last_pct = pct - pct % 5
            log('%3d%%  %d/%d  converted %d (%.0f s)' % (last_pct, i, len(names), stats.get('converted', 0),
                                                       time.time() - t0))
        try:
            pd = ps.read(n)
            sd = sw.read(n)
            pdf, sdf = tex_def(pd), tex_def(sd)
        except Exception:
            skip('unreadable')
            continue
        if pdf['sno'] != sdf['sno']:
            skip('different SNO')
            continue
        if sdf['off'] + sdf['size'] > len(sd) - B or pdf['off'] + pdf['size'] > len(pd) - B:
            skip('unreadable')
            continue
        if pdf['fmt'] != sdf['fmt']:
            skip('different format')
            continue
        bpe = BLOCK_FORMATS.get(sdf['fmt'])
        if not bpe:
            skip('format %d not converted' % sdf['fmt'])
            continue
        if pdf['faces'] != 1 or pdf['depth'] != 1 or sdf['faces'] != 1 or sdf['depth'] != 1:
            skip('cube map / volume')
            continue
        if pdf['frames'] != sdf['frames']:
            skip('different frame count')
            continue
        if pdf['w'] <= sdf['w'] and pdf['h'] <= sdf['h']:
            skip('not larger on PS4')
            continue
        if pdf['w'] * sdf['h'] != pdf['h'] * sdf['w']:
            skip('different shape')
            continue
        try:
            plv = ps4_levels(pd, pdf, bpe)
            slv, _ = switch_levels(sd, sdf, bpe)
        except Exception:
            skip('unreadable')
            continue
        if not slv or not plv:
            skip('unreadable')
            continue
        # drop PS4 levels below 4x4 (the Switch's stop there) and check the picture at the Switch's top size
        plv = [lv for lv in plv if lv[0] >= 4 and lv[1] >= 4] or plv[:1]
        common = next((p for p in plv if p[0] == slv[0][0] and p[1] == slv[0][1]), None)
        if common is None:
            skip('no common level')
            continue
        diff = picture_diff(sdf['fmt'], common[2], slv[0][2])
        if diff > MAX_DIFF:
            skip('different picture')
            continue
        try:
            nd = build_switch_tex(sd, sdf, plv, bpe)
        except Exception:
            skip('build failed')
            continue
        name = cr.real_name(sw, n)
        if ps.files[n][0].is_patch:
            skip('converted, from a PS4 patch')
        batch.append((name, nd))
        batch_bytes += len(nd)
        total_in += len(sd)
        total_out += len(nd)
        skip('converted')
        if batch_bytes >= ARCHIVE_BYTES:
            flush()
    flush()
    log('100%%  done in %.0f s: %d textures, %d MB on the Switch -> %d MB' % (
        time.time() - t0, stats.get('converted', 0), total_in >> 20, total_out >> 20))
    for k in sorted(stats, key=lambda k: -stats[k]):
        log('  %-28s %d' % (k, stats[k]))
    with open(os.path.join(out, 'PS4Textures.txt'), 'w') as f:
        f.write('PS4 textures made by d3_ps4_textures.py from your own PS4 copy (local files only; do not share)\n')
        for a in ps.archives:
            f.write('  %s%s\n' % ('patch ' if a.is_patch else '', os.path.basename(a.path)))
        for k in sorted(stats, key=lambda k: -stats[k]):
            f.write('%s: %d\n' % (k, stats[k]))
    return stats


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--ps4', action='append', help='PS4 game folder (CPKs, Update/CPKs); give it again for a separate '
                    'update dump (its Patch*.cpk win over the base game, newest patch first)')
    ap.add_argument('--romfs', required=True, help='the Switch game files (romfs folder)')
    ap.add_argument('--out', help='output folder for PS4Textures_*.cpk')
    ap.add_argument('--limit', type=int, default=0)
    ap.add_argument('--only', help='only textures whose name contains this')
    ap.add_argument('--check-switch', action='store_true', help='check the block-linear layout against the Switch files')
    a = ap.parse_args()
    if a.check_switch:
        sys.exit(0 if check_switch(a.romfs, a.limit) else 1)
    if not a.ps4 or not a.out:
        ap.error('--ps4 and --out are needed')
    convert(a.ps4, a.romfs, a.out, a.limit, a.only, log=lambda s: print(s, flush=True))


if __name__ == '__main__':
    main()
