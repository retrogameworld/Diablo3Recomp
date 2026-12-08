// SPDX-License-Identifier: GPL-2.0-only
// PS4 textures (d3_ps4tex.h): the C version of tools/textures/d3_ps4_textures.py, with the archive reader of
// d3_cpk_read.py and the archive writer of d3_hotfix_cpk.py; those three files document the formats, and this one
// follows them step by step so both give the same bytes. Idea from NSD3Recomp, own code.
//
// The run: list both games' archives (base archives, then patches oldest to newest, so the newest copy of a file wins)
// and read their indexes; then, for every texture both games have (sorted by name), read both copies, check that the
// PS4's is the same picture at a larger size, and build the Switch .tex with the PS4 pixels. The new files go into
// hotfix archives of about 1 GB, written as we go: each file's data is cut into 16 KB packets in a spool file next to
// the archive, and when the archive is full its header is written and the spool copied in after it.
#include "d3_ps4tex.h"

#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#endif

#define TEX_DEF 0x10                // definition offset in a .tex file
#define MAX_DIFF 10.0               // mean colour difference allowed between the two versions at a common level
#define ARCHIVE_BYTES (1ull << 30)  // one output archive holds up to about this much
#define CPK_MAGIC 0xA1B2C3D4u
#define CPK_CS 16384u               // compressed sector size of the archives we write
#define CPK_PER (CPK_CS - 17u)      // data bytes in one sector's packet (6-byte header + 11 bytes of zlib framing)
#define SECTOR_CACHE 4

// ---- small helpers

typedef struct {
    void (*progress)(double frac, const char *msg, void *ud);
    void *ud;
    char *err;
    size_t errlen;
    z_stream z;  // (one inflate state, reset for each packet)
    int z_ready;
    uint8_t *xor_buf;  // (an XOR-coded packet, decoded)
} Ctx;

static void say(Ctx *c, double frac, const char *fmt, ...) {
    if (!c->progress) return;
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    c->progress(frac, line, c->ud);
}

// Sets the error message (the first one wins: it's the most precise) and returns -1.
static int fail(Ctx *c, const char *fmt, ...) {
    if (c->err && c->errlen && !c->err[0]) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(c->err, c->errlen, fmt, ap);
        va_end(ap);
    }
    return -1;
}

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t rd64(const uint8_t *p) { return rd32(p) | (uint64_t)rd32(p + 4) << 32; }
static void wr16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) { wr16(p, v), wr16(p + 2, v >> 16); }
static void wr64(uint8_t *p, uint64_t v) { wr32(p, (uint32_t)v), wr32(p + 4, (uint32_t)(v >> 32)); }
static uint64_t min64(uint64_t a, uint64_t b) { return a < b ? a : b; }
static uint64_t max64(uint64_t a, uint64_t b) { return a > b ? a : b; }
static int bit_length(uint64_t v) { int n = 0; while (v) n++, v >>= 1; return n; }
static int bits_for(uint64_t v) { int n = bit_length(v); return n ? n : 1; }  // (at least one bit, as the writer)

// A growing byte buffer. oom is set once an allocation failed (checked where it matters).
typedef struct { uint8_t *p; size_t n, cap; int oom; } Buf;

static int buf_reserve(Buf *b, size_t need) {
    if (need <= b->cap) return 0;
    size_t cap = b->cap ? b->cap : 4096;
    while (cap < need) cap *= 2;
    uint8_t *p = realloc(b->p, cap);
    if (!p) { b->oom = 1; return -1; }
    b->p = p, b->cap = cap;
    return 0;
}
static int buf_put(Buf *b, const void *d, size_t n) {
    if (buf_reserve(b, b->n + n)) return -1;
    if (n) memcpy(b->p + b->n, d, n);
    b->n += n;
    return 0;
}
static int buf_zeros(Buf *b, size_t n) {
    if (buf_reserve(b, b->n + n)) return -1;
    memset(b->p + b->n, 0, n);
    b->n += n;
    return 0;
}
static void buf_free(Buf *b) { free(b->p); memset(b, 0, sizeof *b); }

// Strings that live as long as the run (archive file names, lower-case keys), in big chunks instead of one malloc each.
typedef struct PoolChunk { struct PoolChunk *next; size_t used, cap; char data[]; } PoolChunk;
typedef struct { PoolChunk *head; } Pool;

static char *pool_str(Pool *p, const char *s, size_t n) {
    if (!p->head || p->head->cap - p->head->used < n + 1) {
        size_t cap = n + 1 > (1u << 20) ? n + 1 : (1u << 20);
        PoolChunk *c = malloc(sizeof *c + cap);
        if (!c) return NULL;
        c->next = p->head, c->used = 0, c->cap = cap;
        p->head = c;
    }
    char *r = p->head->data + p->head->used;
    memcpy(r, s, n);
    r[n] = 0;
    p->head->used += n + 1;
    return r;
}
static void pool_free(Pool *p) {
    while (p->head) { PoolChunk *n = p->head->next; free(p->head); p->head = n; }
}

typedef struct { char **v; int n, cap; } StrList;
static int list_push(StrList *l, const char *s) {
    if (l->n == l->cap) {
        int cap = l->cap ? l->cap * 2 : 16;
        char **v = realloc(l->v, cap * sizeof *v);
        if (!v) return -1;
        l->v = v, l->cap = cap;
    }
    if (!(l->v[l->n] = strdup(s))) return -1;
    l->n++;
    return 0;
}
static void list_free(StrList *l) {
    for (int i = 0; i < l->n; i++) free(l->v[i]);
    free(l->v);
    memset(l, 0, sizeof *l);
}

static double now_s(void) {
#ifdef _WIN32
    return GetTickCount64() / 1000.0;
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
#endif
}

// ---- names

// Lower case as Python's str.lower() does it for a Latin-1 name (the archives' names are Latin-1).
static unsigned char lower1(unsigned char c) {
    if ((c >= 'A' && c <= 'Z') || (c >= 0xC0 && c <= 0xDE && c != 0xD7)) return (unsigned char)(c + 32);
    return c;
}

// The archives' name hash: FNV-1a 64 of the lower-case name, non-ASCII characters as '?'.
static uint64_t name_hash(const char *s) {
    uint64_t h = 0xCBF29CE484222325ull;
    for (; *s; s++) {
        unsigned c = lower1((unsigned char)*s);
        h = 0x100000001B3ull * (h ^ (c < 128 ? c : 63));
    }
    return h;
}

// ---- a hash table: (64-bit hash, optional string) -> int

typedef struct { uint64_t *h; const char **k; int *v; size_t cap, n; } Table;

// The slot holding the key, or the empty slot where it would go. k NULL: the hash alone is the key.
static size_t table_slot(const Table *t, uint64_t h, const char *k) {
    size_t mask = t->cap - 1, i = (size_t)(h ^ h >> 31) & mask;
    while (t->v[i] >= 0 && !(t->h[i] == h && (!k || strcmp(t->k[i], k) == 0))) i = (i + 1) & mask;
    return i;
}

static int table_grow(Table *t) {
    Table n = { 0 };
    n.cap = t->cap ? t->cap * 2 : 1024;
    n.h = malloc(n.cap * sizeof *n.h), n.k = malloc(n.cap * sizeof *n.k), n.v = malloc(n.cap * sizeof *n.v);
    if (!n.h || !n.k || !n.v) { free(n.h), free(n.k), free(n.v); return -1; }
    for (size_t i = 0; i < n.cap; i++) n.v[i] = -1;
    for (size_t i = 0; i < t->cap; i++) {
        if (t->v[i] < 0) continue;
        size_t s = (size_t)(t->h[i] ^ t->h[i] >> 31) & (n.cap - 1);
        while (n.v[s] >= 0) s = (s + 1) & (n.cap - 1);
        n.h[s] = t->h[i], n.k[s] = t->k[i], n.v[s] = t->v[i];
    }
    n.n = t->n;
    free(t->h), free(t->k), free(t->v);
    *t = n;
    return 0;
}

// Puts key -> v; returns the value it had before, -1 if it is new, -2 if out of memory.
static int table_put(Table *t, uint64_t h, const char *k, int v) {
    if ((t->n + 1) * 2 > t->cap && table_grow(t)) return -2;
    size_t s = table_slot(t, h, k);
    int old = t->v[s];
    if (old < 0) t->h[s] = h, t->k[s] = k, t->n++;
    t->v[s] = v;
    return old;
}

static int table_get(const Table *t, uint64_t h, const char *k) {
    return t->cap ? t->v[table_slot(t, h, k)] : -1;
}

static void table_free(Table *t) { free(t->h), free(t->k), free(t->v); memset(t, 0, sizeof *t); }

// ---- files and folders (paths are UTF-8)

#ifdef _WIN32
static wchar_t *widen(const char *s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t *w = n > 0 ? malloc(n * sizeof *w) : NULL;
    if (w) MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}
static char *narrow(const wchar_t *w, int len) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, len, NULL, 0, NULL, NULL);
    char *s = malloc(n + 1);
    if (s) WideCharToMultiByte(CP_UTF8, 0, w, len, s, n, NULL, NULL), s[n] = 0;
    return s;
}
#define SEP '\\'
static int is_sep(char c) { return c == '\\' || c == '/'; }
#else
#define SEP '/'
static int is_sep(char c) { return c == '/'; }
#endif

static char *path_join(const char *a, const char *b) {
    size_t na = strlen(a), nb = strlen(b);
    char *p = malloc(na + nb + 2);
    if (!p) return NULL;
    memcpy(p, a, na);
    if (na && !is_sep(a[na - 1]) && !(na == 2 && a[1] == ':')) p[na++] = SEP;
    memcpy(p + na, b, nb + 1);
    return p;
}

static const char *base_name(const char *p) {
    const char *b = p;
    for (; *p; p++)
        if (is_sep(*p)) b = p + 1;
    return b;
}

static FILE *open_file(const char *path, const char *mode) {
#ifdef _WIN32
    wchar_t *w = widen(path), wm[8];
    MultiByteToWideChar(CP_UTF8, 0, mode, -1, wm, 8);
    FILE *f = w ? _wfopen(w, wm) : NULL;
    free(w);
    return f;
#else
    return fopen(path, mode);
#endif
}

static int is_dir(const char *path) {
#ifdef _WIN32
    wchar_t *w = widen(path);
    DWORD a = w ? GetFileAttributesW(w) : INVALID_FILE_ATTRIBUTES;
    free(w);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

static int make_dir(const char *path) {
#ifdef _WIN32
    wchar_t *w = widen(path);
    int ok = w && CreateDirectoryW(w, NULL);
    free(w);
    return ok ? 0 : -1;
#else
    return mkdir(path, 0777);
#endif
}

// mkdir -p
static int make_dirs(const char *path) {
    if (is_dir(path)) return 0;
    char *p = strdup(path);
    if (!p) return -1;
    for (char *s = p + 1; *s; s++) {
        if (!is_sep(*s) || s[-1] == ':') continue;
        char k = *s;
        *s = 0;
        if (!is_dir(p)) make_dir(p);
        *s = k;
    }
    make_dir(p);
    free(p);
    return is_dir(path) ? 0 : -1;
}

static int remove_file(const char *path) {
#ifdef _WIN32
    wchar_t *w = widen(path);
    int ok = w && DeleteFileW(w);
    free(w);
    return ok ? 0 : -1;
#else
    return remove(path);
#endif
}

// rename, replacing what is there (Python's os.replace)
static int replace_file(const char *from, const char *to) {
#ifdef _WIN32
    wchar_t *a = widen(from), *b = widen(to);
    int ok = a && b && MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING);
    free(a), free(b);
    return ok ? 0 : -1;
#else
    return rename(from, to);
#endif
}

// The names in a folder (no "." and ".."), in the order the system gives them. Missing folder: none.
static int list_dir(const char *dir, StrList *out) {
#ifdef _WIN32
    char *pat = path_join(dir, "*");
    wchar_t *w = pat ? widen(pat) : NULL;
    free(pat);
    if (!w) return -1;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(w, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, 0);
    free(w);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int r = 0;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        char *s = narrow(fd.cFileName, -1);
        if (!s || list_push(out, s)) r = -1;
        free(s);
    } while (r == 0 && FindNextFileW(h, &fd));
    FindClose(h);
    return r;
#else
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *e;
    int r = 0;
    while (r == 0 && (e = readdir(d)))
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) r = list_push(out, e->d_name);
    closedir(d);
    return r;
#endif
}

// The file's real path, for spotting the same archive reached twice (Python: normcase(realpath(p))).
static char *real_key(const char *path) {
#ifdef _WIN32
    wchar_t *w = widen(path), *buf = malloc(32768 * sizeof *buf);
    char *r = NULL;
    if (w && buf) {
        DWORD n = 0;
        HANDLE h = CreateFileW(w, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                               FILE_FLAG_BACKUP_SEMANTICS, NULL);
        if (h != INVALID_HANDLE_VALUE) n = GetFinalPathNameByHandleW(h, buf, 32768, 0), CloseHandle(h);
        if (!n || n >= 32768) n = GetFullPathNameW(w, 32768, buf, NULL);
        if (n && n < 32768) {
            for (DWORD i = 0; i < n; i++)
                if (buf[i] == L'/') buf[i] = L'\\';
            CharLowerBuffW(buf, n);
            r = narrow(buf, (int)n);
        }
    }
    free(w), free(buf);
    return r ? r : strdup(path);
#else
    char *r = realpath(path, NULL);
    return r ? r : strdup(path);
#endif
}

// A whole file mapped read-only into memory (the archives are up to a few GB: 64-bit sizes throughout).
typedef struct {
    const uint8_t *p;
    uint64_t n;
#ifdef _WIN32
    HANDLE file, map;
#endif
} Mapped;

static int map_file(Mapped *m, const char *path) {
    memset(m, 0, sizeof *m);
#ifdef _WIN32
    wchar_t *w = widen(path);
    m->file = w ? CreateFileW(w, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL)
                : INVALID_HANDLE_VALUE;
    free(w);
    if (m->file == INVALID_HANDLE_VALUE) return m->file = NULL, -1;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(m->file, &sz) || sz.QuadPart <= 0) return -1;
    m->n = (uint64_t)sz.QuadPart;
    m->map = CreateFileMappingW(m->file, NULL, PAGE_READONLY, 0, 0, NULL);
    if (!m->map) return -1;
    m->p = MapViewOfFile(m->map, FILE_MAP_READ, 0, 0, 0);
    return m->p ? 0 : -1;
#else
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) || st.st_size <= 0) { close(fd); return -1; }
    void *p = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return -1;
    m->p = p, m->n = (uint64_t)st.st_size;
    return 0;
#endif
}

static void unmap_file(Mapped *m) {
#ifdef _WIN32
    if (m->p) UnmapViewOfFile(m->p);
    if (m->map) CloseHandle(m->map);
    if (m->file) CloseHandle(m->file);
#else
    if (m->p) munmap((void *)m->p, (size_t)m->n);
#endif
    memset(m, 0, sizeof *m);
}

// ---- reading the game's archives (d3_cpk_read.py)

typedef struct { const char *name; uint64_t size, off; } Entry;
typedef struct { int64_t idx; Buf data; } Sector;

typedef struct {
    char *path;
    const char *base;  // its file name
    int is_patch;
    Mapped f;
    int compressed;
    uint64_t first;        // where the data (or the first compressed sector) starts
    uint64_t cs, csc;      // compressed sector size and count
    uint64_t *cs2do;       // compressed sector -> the data offset it starts at
    Entry *e;              // files, in the order of the name table (a name met twice keeps its first place)
    int ne;
    Sector cache[SECTOR_CACHE];
    int cache_next;
} Archive;

// width bits (MSB first, at most 64) from bit position bit of p
static uint64_t bits_at(const uint8_t *p, uint64_t bit, int width) {
    uint64_t v = 0;
    const uint8_t *b = p + (bit >> 3);
    int off = (int)(bit & 7);
    while (width > 0) {
        int avail = 8 - off, take = width < avail ? width : avail;
        v = v << take | (uint64_t)((*b >> (avail - take)) & ((1u << take) - 1));
        width -= take, off = 0, b++;
    }
    return v;
}

typedef struct { uint64_t size, lcount, lindex; } Row;

// The archive's index: file records (by name hash), locations, sector table, names.
static int archive_index(Ctx *c, Archive *a, Pool *pool) {
    const uint8_t *m = a->f.p;
    uint64_t len = a->f.n;
    if (len < 0x48 || rd32(m) != CPK_MAGIC || rd32(m + 4) != 7) return fail(c, "%s: not a version 7 CPK", a->base);
    int64_t dsize = (int64_t)rd64(m + 8);
    uint32_t flags = rd32(m + 16);
    int32_t fc = (int32_t)rd32(m + 20), lc = (int32_t)rd32(m + 24), hs = (int32_t)rd32(m + 28);
    int fsb = (int32_t)rd32(m + 32), lcb = (int32_t)rd32(m + 36), lib = (int32_t)rd32(m + 40);
    int locb = (int32_t)rd32(m + 44), csb = (int32_t)rd32(m + 48), dsb = (int32_t)rd32(m + 52);
    uint32_t rs = rd32(m + 60), cs = rd32(m + 64);
    a->compressed = (flags & 2) != 0;
    if (fc == 0) return a->csc = 0, 0;
    if (fc < 0 || lc < 0 || hs < 0 || dsize < 0 || fsb < 0 || fsb > 64 || lcb < 0 || lcb > 64 || lib < 0 || lib > 64 ||
        locb < 0 || locb > 64 || csb < 0 || csb > 64 || dsb < 0 || dsb > 64 || !rs || !cs)
        return fail(c, "%s: unexpected archive header", a->base);
    // file records, packed MSB first: hash64 | size | location count | location index (the last of a hash wins)
    uint64_t pos = 0x48, rec = 64 + (uint64_t)fsb + lcb + lib, nb = ((uint64_t)fc * rec + 7) / 8;
    if (pos + nb > len) return fail(c, "%s: index cut short", a->base);
    Row *rows = malloc((size_t)fc * sizeof *rows);
    Table byhash = { 0 }, byname = { 0 };
    int r = -1;
    if (!rows) goto out;
    for (int32_t i = 0; i < fc; i++) {
        uint64_t b = (uint64_t)i * rec;
        uint64_t h = bits_at(m + pos, b, 64);
        rows[i].size = bits_at(m + pos, b + 64, fsb);
        rows[i].lcount = bits_at(m + pos, b + 64 + fsb, lcb);
        rows[i].lindex = bits_at(m + pos, b + 64 + fsb + lcb, lib);
        if (table_put(&byhash, h, NULL, i) == -2) goto out;
    }
    pos += nb;
    // locations (data offsets)
    uint64_t locs_at = pos, lb = ((uint64_t)lc * locb + 7) / 8;
    if (pos + lb > len) { fail(c, "%s: index cut short", a->base); goto out; }
    pos += lb;
    if (flags & 8)
        a->first = (uint64_t)hs;  // (the header size in bytes: the data starts right after it)
    else {
        a->first = ((uint64_t)rs * (uint64_t)hs) & 0xFFFF0000u;
        if (a->first % rs) a->first += rs;
    }
    // the sector tables (compressed archives)
    a->cs = cs;
    if (a->compressed) {
        int64_t t = (int64_t)cs + (int64_t)len - 1 - (int64_t)a->first;
        a->csc = t > 0 ? (uint64_t)t / cs : 0;
        uint64_t cb = (a->csc * csb + 7) / 8;
        if (pos + cb > len || !(a->cs2do = malloc((a->csc + 1) * sizeof *a->cs2do))) {
            fail(c, "%s: sector table cut short", a->base);
            goto out;
        }
        for (uint64_t i = 0; i < a->csc; i++) a->cs2do[i] = bits_at(m + pos, i * csb, csb);
        pos += cb;
        uint64_t d = dsb ? (uint64_t)dsb : (uint64_t)bit_length(a->csc);
        pos += (d * (((uint64_t)dsize + cs - 1) / cs) + 7) / 8;
    }
    // name offsets, then the names; each name finds its record by its hash
    if (pos + 4ull * fc > len) { fail(c, "%s: name table cut short", a->base); goto out; }
    if (!(a->e = malloc((size_t)fc * sizeof *a->e))) goto out;
    uint64_t names = pos + 4ull * fc;
    for (int32_t i = 0; i < fc; i++) {
        uint64_t p = names + rd32(m + pos + 4ull * i), e;
        const uint8_t *z = p < len ? memchr(m + p, 0, len - p) : NULL;
        e = z ? (uint64_t)(z - m) : len - 1;  // (no end: Python's m.find() gives -1, so the name runs to len - 1)
        const char *name = pool_str(pool, (const char *)m + min64(p, len), e > p ? e - p : 0);
        if (!name) goto out;
        int ri = table_get(&byhash, name_hash(name), NULL);
        if (ri < 0) continue;
        Entry en = { name, rows[ri].size,
                     rows[ri].lcount > 0 && rows[ri].lindex < (uint64_t)lc ? bits_at(m + locs_at, rows[ri].lindex * locb, locb) : 0 };
        int old = table_put(&byname, name_hash(name), name, a->ne);
        if (old == -2) goto out;
        if (old >= 0) {
            a->e[old] = en;  // (the same name again: a dict keeps its first place, with the new value)
            table_put(&byname, name_hash(name), name, old);
        } else
            a->e[a->ne++] = en;
    }
    r = 0;
out:
    if (r && !(c->err && c->err[0])) fail(c, "out of memory reading %s", a->base);
    free(rows);
    table_free(&byhash), table_free(&byname);
    return r;
}

// Inflates one zlib packet (as Python's zlib.decompressobj().decompress(z)) into exactly n bytes: what comes out past n
// is dropped, missing bytes are zeros. -1 on bad data.
static int inflate_packet(Ctx *c, const uint8_t *z, uint64_t zn, uint8_t *out, uint64_t n) {
    if (!c->z_ready) {
        memset(&c->z, 0, sizeof c->z);
        if (inflateInit(&c->z) != Z_OK) return -1;
        c->z_ready = 1;
    } else if (inflateReset(&c->z) != Z_OK)
        return -1;
    uint8_t spill[4096];
    int over = n == 0;  // (writing into spill: the n bytes are full)
    uint64_t got = 0;
    c->z.next_in = (Bytef *)z, c->z.avail_in = (uInt)zn;
    c->z.next_out = over ? spill : out, c->z.avail_out = over ? sizeof spill : (uInt)n;
    for (;;) {
        int r = inflate(&c->z, Z_NO_FLUSH);
        if (!over) got = n - c->z.avail_out;
        if (r == Z_STREAM_END || r == Z_BUF_ERROR) break;  // (done, or the input ran out: Python keeps what came out)
        if (r != Z_OK) return -1;
        if (c->z.avail_out == 0) over = 1, c->z.next_out = spill, c->z.avail_out = sizeof spill;
    }
    if (got < n) memset(out + got, 0, n - got);
    return 0;
}

// One compressed sector's data: its packets one after another (6-byte header: data size lo/hi, packet size with the
// top bit for XOR coding).
static const Buf *archive_sector(Ctx *c, Archive *a, uint64_t idx) {
    for (int i = 0; i < SECTOR_CACHE; i++)
        if (a->cache[i].idx == (int64_t)idx) return &a->cache[i].data;
    Sector *s = &a->cache[a->cache_next];
    a->cache_next = (a->cache_next + 1) % SECTOR_CACHE;
    s->idx = -1, s->data.n = 0;
    const uint8_t *m = a->f.p;
    uint64_t len = a->f.n, p = a->first + idx * a->cs, end = min64(p + a->cs, len);
    static const uint8_t zero6[6];
    if (idx == 0 && p + 6 <= len && !memcmp(m + p, zero6, 6)) p += 6;
    while (p + 6 <= end) {
        uint32_t lo = rd16(m + p), hi = rd16(m + p + 2), zr = rd16(m + p + 4);
        if (zr == 0) break;
        uint64_t zs = zr & 0x7FFF, n = (uint64_t)hi << 16 | lo, zn = min64(zs, len - (p + 6));
        const uint8_t *z = m + p + 6;
        if (zr & 0x8000) {  // XOR-coded: byte i ^ key byte i for the first 8, then ^ (coded) byte i - 8
            static const uint8_t key[8] = { 0x61, 0xD7, 0x11, 0x3C, 0xE5, 0xE8, 0x3A, 0x87 };
            if (zn < zs) return NULL;
            for (uint64_t i = 0; i < zs; i++) c->xor_buf[i] = z[i] ^ (i < 8 ? key[i] : z[i - 8]);
            z = c->xor_buf;
        }
        if (buf_reserve(&s->data, s->data.n + n) || inflate_packet(c, z, zn, s->data.p + s->data.n, n)) return NULL;
        s->data.n += n;
        p += 6 + zs;
    }
    s->idx = (int64_t)idx;
    return &s->data;
}

// A file's bytes into out. -1: it can't be read (bad packet data).
static int archive_read(Ctx *c, Archive *a, const Entry *e, Buf *out) {
    out->n = 0;
    if (!a->compressed) {
        uint64_t s = min64(a->first + e->off, a->f.n), t = min64(s + e->size, a->f.n);
        return buf_put(out, a->f.p + s, t - s);
    }
    if (buf_zeros(out, e->size)) return -1;
    uint64_t off = e->off, end = off + e->size, lo = 0, hi = a->csc;
    while (lo < hi) {  // (bisect_right(cs2do, off) - 1: the sector holding off)
        uint64_t mid = (lo + hi) / 2;
        if (off < a->cs2do[mid]) hi = mid;
        else lo = mid + 1;
    }
    for (uint64_t s = lo ? lo - 1 : 0; s < a->csc && a->cs2do[s] < end; s++) {
        const Buf *sb = archive_sector(c, a, s);
        if (!sb) return -1;
        uint64_t st = a->cs2do[s], l = max64(st, off), h = min64(st + sb->n, end);
        if (l < h) memcpy(out->p + (l - off), sb->p + (l - st), h - l);
    }
    return 0;
}

static void archive_free(Archive *a) {
    unmap_file(&a->f);
    free(a->path), free(a->cs2do), free(a->e);
    for (int i = 0; i < SECTOR_CACHE; i++) buf_free(&a->cache[i].data);
    memset(a, 0, sizeof *a);
}

// ---- which archives, in which order (d3_cpk_read.archive_order)

static int is_digit(char ch) { return ch >= '0' && ch <= '9'; }

// two runs of digits as numbers
static int cmp_number(const char *a, size_t na, const char *b, size_t nb) {
    while (na && *a == '0') a++, na--;
    while (nb && *b == '0') b++, nb--;
    if (na != nb) return na < nb ? -1 : 1;
    int r = memcmp(a, b, na);
    return (r > 0) - (r < 0);
}

static int cmp_text(const char *a, size_t na, const char *b, size_t nb) {
    int r = memcmp(a, b, min64(na, nb));
    if (r) return (r > 0) - (r < 0);
    return (na > nb) - (na < nb);
}

// Natural order of two lower-case names: runs of digits compare as numbers ("act2" < "act10").
static int cmp_natural(const char *a, const char *b) {
    for (;;) {
        size_t ta = 0, tb = 0;
        while (a[ta] && !is_digit(a[ta])) ta++;
        while (b[tb] && !is_digit(b[tb])) tb++;
        int r = cmp_text(a, ta, b, tb);
        if (r) return r;
        a += ta, b += tb;
        if (!*a || !*b) return (*a != 0) - (*b != 0);
        size_t da = 0, db = 0;
        while (is_digit(a[da])) da++;
        while (is_digit(b[db])) db++;
        if ((r = cmp_number(a, da, b, db))) return r;
        a += da, b += db;
    }
}

// A patch archive's version: the first "patch<a>_<b>_<c><letters>" in its name (none: 0.0.0).
typedef struct { const char *num[3]; size_t len[3]; const char *suf; size_t nsuf; } PatchVer;

static void patch_ver(const char *n, PatchVer *v) {
    memset(v, 0, sizeof *v);
    v->suf = "";
    for (const char *p = strstr(n, "patch"); p; p = strstr(p + 1, "patch")) {
        const char *q = p + 5;
        PatchVer t = { 0 };
        int k;
        for (k = 0; k < 3; k++) {
            t.num[k] = q;
            while (is_digit(*q)) q++;
            t.len[k] = (size_t)(q - t.num[k]);
            if (!t.len[k] || (k < 2 && *q++ != '_')) break;
        }
        if (k < 3) continue;
        t.suf = q;
        while (*q >= 'a' && *q <= 'z') q++;
        t.nsuf = (size_t)(q - t.suf);
        *v = t;
        return;
    }
}

typedef struct { char *path, *lower; } Cand;  // an archive file and its lower-case file name

static int cmp_patch(const Cand *a, const Cand *b) {
    PatchVer x, y;
    patch_ver(a->lower, &x), patch_ver(b->lower, &y);
    for (int k = 0; k < 3; k++) {
        int r = cmp_number(x.num[k] ? x.num[k] : "", x.len[k], y.num[k] ? y.num[k] : "", y.len[k]);
        if (r) return r;
    }
    int r = cmp_text(x.suf, x.nsuf, y.suf, y.nsuf);
    return r ? r : cmp_natural(a->lower, b->lower);
}
static int cmp_base(const Cand *a, const Cand *b) { return cmp_natural(a->lower, b->lower); }

// stable sort (insertion: a few dozen archives)
static void sort_cands(Cand *v, int n, int (*cmp)(const Cand *, const Cand *)) {
    for (int i = 1; i < n; i++) {
        Cand t = v[i];
        int j = i;
        while (j > 0 && cmp(&v[j - 1], &t) > 0) v[j] = v[j - 1], j--;
        v[j] = t;
    }
}

typedef struct { Cand *v; int n, cap; } CandList;

static int cand_add(CandList *l, StrList *seen, const char *path) {
    char *k = real_key(path);
    if (!k) return -1;
    for (int i = 0; i < seen->n; i++)
        if (!strcmp(seen->v[i], k)) { free(k); return 0; }  // (the same archive reached twice counts once)
    int r = list_push(seen, k);
    free(k);
    if (r) return -1;
    if (l->n == l->cap) {
        int cap = l->cap ? l->cap * 2 : 32;
        Cand *v = realloc(l->v, cap * sizeof *v);
        if (!v) return -1;
        l->v = v, l->cap = cap;
    }
    Cand *c = &l->v[l->n];
    c->path = strdup(path), c->lower = strdup(base_name(path));
    if (!c->path || !c->lower) return free(c->path), free(c->lower), -1;
    for (char *s = c->lower; *s; s++)
        if (*s >= 'A' && *s <= 'Z') *s += 32;
    l->n++;
    return 0;
}

// The *.cpk in a folder into base or patch (patch: always, or when the name starts with "patch").
static int add_cpks(const char *dir, CandList *base, CandList *patch, int all_patch, StrList *seen) {
    if (!is_dir(dir)) return 0;
    StrList names = { 0 };
    int r = list_dir(dir, &names);
    for (int i = 0; r == 0 && i < names.n; i++) {
        const char *n = names.v[i];
        size_t len = strlen(n);
        if (len < 4 || n[len - 4] != '.' || (n[len - 3] | 32) != 'c' || (n[len - 2] | 32) != 'p' || (n[len - 1] | 32) != 'k')
            continue;
        char *p = path_join(dir, n);
        int is_patch = all_patch || ((n[0] | 32) == 'p' && (n[1] | 32) == 'a' && (n[2] | 32) == 't' &&
                                     (n[3] | 32) == 'c' && len > 4 && (n[4] | 32) == 'h');
        r = p ? cand_add(is_patch ? patch : base, seen, p) : -1;
        free(p);
    }
    list_free(&names);
    return r;
}

// One game's archives spread over the roots: <root>/CPKs/*.cpk and <root>/*.cpk (base, or patch if named Patch*),
// <root>/Update[2]/CPKs/*.cpk and <root>/Update[2]/*.cpk (patches). Base archives in natural name order, patches by
// version, so a newer patch's copy of a file wins.
static int archive_order(const char *const *roots, int nroots, CandList *base, CandList *patch) {
    StrList seen = { 0 };
    int r = 0;
    for (int i = 0; r == 0 && i < nroots; i++) {
        char *cpks = path_join(roots[i], "CPKs");
        r = cpks ? add_cpks(cpks, base, patch, 0, &seen) : -1;
        free(cpks);
        if (r == 0) r = add_cpks(roots[i], base, patch, 0, &seen);
        static const char *const subs[2] = { "Update", "Update2" };
        for (int s = 0; r == 0 && s < 2; s++) {
            char *sub = path_join(roots[i], subs[s]), *subc = sub ? path_join(sub, "CPKs") : NULL;
            r = subc ? add_cpks(subc, base, patch, 1, &seen) : -1;
            if (r == 0) r = add_cpks(sub, base, patch, 1, &seen);
            free(sub), free(subc);
        }
    }
    list_free(&seen);
    sort_cands(base->v, base->n, cmp_base);
    sort_cands(patch->v, patch->n, cmp_patch);
    return r;
}

static void cands_free(CandList *l) {
    for (int i = 0; i < l->n; i++) free(l->v[i].path), free(l->v[i].lower);
    free(l->v);
    memset(l, 0, sizeof *l);
}

// ---- one game's files (d3_cpk_read.Fs): lower-case name -> the newest archive's copy

typedef struct { int arch, ent; const char *key; } Ref;

typedef struct {
    Archive *a;
    int na;
    Table files;  // lower-case name -> index in refs
    Ref *refs;
    int nrefs, cap;
    int from_patch;
    Pool pool;
} Fs;

static int fs_add(Fs *fs, int arch, int ent) {
    const char *name = fs->a[arch].e[ent].name;
    char low[1024], *key;
    size_t n = strlen(name);
    char *tmp = n < sizeof low ? low : malloc(n + 1);
    if (!tmp) return -1;
    for (size_t i = 0; i <= n; i++) tmp[i] = (char)lower1((unsigned char)name[i]);
    uint64_t h = name_hash(tmp);
    int i = table_get(&fs->files, h, tmp);
    if (i >= 0) {
        fs->refs[i].arch = arch, fs->refs[i].ent = ent;
    } else {
        if (fs->nrefs == fs->cap) {
            int cap = fs->cap ? fs->cap * 2 : 65536;
            Ref *v = realloc(fs->refs, cap * sizeof *v);
            if (!v) goto oom;
            fs->refs = v, fs->cap = cap;
        }
        if (!(key = pool_str(&fs->pool, tmp, n))) goto oom;
        fs->refs[fs->nrefs] = (Ref){ arch, ent, key };
        if (table_put(&fs->files, h, key, fs->nrefs) == -2) goto oom;
        fs->nrefs++;
    }
    if (tmp != low) free(tmp);
    return 0;
oom:
    if (tmp != low) free(tmp);
    return -1;
}

static int fs_open(Ctx *c, Fs *fs, const char *const *roots, int nroots) {
    CandList base = { 0 }, patch = { 0 };
    int r = archive_order(roots, nroots, &base, &patch);
    if (r) { fail(c, "out of memory listing the archives"); goto out; }
    if (!(fs->a = calloc((size_t)(base.n + patch.n) + 1, sizeof *fs->a))) { r = fail(c, "out of memory"); goto out; }
    for (int i = 0; i < base.n + patch.n; i++) {
        Cand *cd = i < base.n ? &base.v[i] : &patch.v[i - base.n];
        const char *bn = base_name(cd->path);
        size_t bl = strlen(bn);
        char stem[1024];
        snprintf(stem, sizeof stem, "%.*s", (int)(bl > 4 ? bl - 4 : 0), bn);
        if (strstr(stem, "Cutscene")) continue;  // (cut-scene archives: videos only)
        Archive *a = &fs->a[fs->na++];
        for (int k = 0; k < SECTOR_CACHE; k++) a->cache[k].idx = -1;
        a->path = strdup(cd->path), a->is_patch = i >= base.n;
        if (!a->path) { r = fail(c, "out of memory"); goto out; }
        a->base = base_name(a->path);
        if (map_file(&a->f, a->path)) { r = fail(c, "can't read %s", a->path); goto out; }
        if ((r = archive_index(c, a, &fs->pool))) goto out;
        for (int k = 0; k < a->ne; k++)
            if (fs_add(fs, fs->na - 1, k)) { r = fail(c, "out of memory"); goto out; }
    }
    for (int i = 0; i < fs->nrefs; i++) fs->from_patch += fs->a[fs->refs[i].arch].is_patch;
out:
    cands_free(&base), cands_free(&patch);
    return r;
}

static const Ref *fs_find(const Fs *fs, const char *key) {
    int i = table_get(&fs->files, name_hash(key), key);
    return i >= 0 ? &fs->refs[i] : NULL;
}

static void fs_free(Fs *fs) {
    for (int i = 0; i < fs->na; i++) archive_free(&fs->a[i]);
    free(fs->a), free(fs->refs);
    table_free(&fs->files);
    pool_free(&fs->pool);
    memset(fs, 0, sizeof *fs);
}

// ---- textures (d3_ps4_textures.py)

// Block-compressed formats: bytes per 4x4 block, and where a block's colour endpoints are (-1: two-channel blocks).
static int format_bpe(uint32_t fmt) {
    switch (fmt) {
    case 9: case 10: return 8;
    case 11: case 12: case 43: return 16;
    }
    return 0;
}
static int format_colour_at(uint32_t fmt) { return fmt == 43 ? -1 : fmt == 11 || fmt == 12 ? 8 : 0; }

// The definition at 0x10 of a .tex file
typedef struct { int32_t sno; uint32_t fmt, w, h, faces, depth, mlo, mhi, off, size, frames; } TexDef;

static int tex_def(const Buf *d, TexDef *t) {
    if (d->n < TEX_DEF + 0x38) return -1;
    const uint8_t *p = d->p + TEX_DEF;
    t->sno = (int32_t)rd32(p);
    t->fmt = rd32(p + 0x10), t->w = rd32(p + 0x14), t->h = rd32(p + 0x18), t->faces = rd32(p + 0x1c);
    t->depth = rd32(p + 0x20), t->mlo = rd32(p + 0x28), t->mhi = rd32(p + 0x2c);
    t->off = rd32(p + 0x30), t->size = rd32(p + 0x34);
    t->frames = d->n >= TEX_DEF + 0x214 ? rd32(p + 0x210) : 0;
    return 0;
}

static uint64_t blocks_of(uint64_t v) { uint64_t b = (v + 3) / 4; return b ? b : 1; }
static uint32_t level_dim(uint32_t v, uint64_t lv) { uint32_t r = lv < 32 ? v >> lv : 0; return r ? r : 1; }

// A mip level as row-major 4x4 blocks
typedef struct { uint32_t w, h; uint64_t wb, hb; uint8_t *blocks; } Level;

static void levels_free(Level *l, int n) {
    for (int i = 0; i < n; i++) free(l[i].blocks);
    free(l);
}

// -- Tegra block-linear (Switch)

// Block height in GOBs (8 rows each) for a level with this many block rows: the largest power of two, at most 16,
// whose rows stay under 1.5 x the level's rows (the Switch's own files all follow it).
static uint64_t bl_block_height(uint64_t rows) {
    uint64_t p = 1;
    while (p < 16 && (p * 2) * 16 < rows * 3) p *= 2;
    return p;
}

typedef struct { uint64_t wb, hb, gx, bh, size; } BlGeom;

static BlGeom bl_geom(uint64_t wb, uint64_t hb, int bpe, uint64_t bh) {
    BlGeom g = { wb, hb, (wb * bpe + 63) / 64, bh, 0 };
    uint64_t rows = 8 * bh, hpad = (hb + rows - 1) / rows * rows;
    g.size = g.gx * 512 * bh * (hpad / rows);
    return g;
}

// A block's byte offset in the level is bl_y(row) + bl_x(column) (always a multiple of the block size).
static uint64_t bl_y(const BlGeom *g, uint64_t by) {
    uint64_t rows = 8 * g->bh;
    return (by / rows) * (g->gx * 512 * g->bh) + ((by % rows) / 8) * 512 + ((by % 8) / 2) * 64 + (by % 2) * 16;
}
static uint64_t bl_x(const BlGeom *g, uint64_t bx, int bpe) {
    uint64_t xb = bx * bpe;
    return (xb / 64) * (512 * g->bh) + ((xb % 64) / 32) * 256 + ((xb % 32) / 16) * 32 + (xb % 16);
}

// The NVN layout of a texture's levels: each level's block height from its own rows, capped by level 0's; each level
// aligned to its block height. Fills at[] and geom[] for n levels; returns the total size.
static uint64_t switch_layout(uint32_t w, uint32_t h, int n, int bpe, uint64_t *bh0, uint64_t *at, BlGeom *geom) {
    *bh0 = bl_block_height(blocks_of(h));
    uint64_t pos = 0;
    for (int lv = 0; lv < n; lv++) {
        uint64_t wb = blocks_of(level_dim(w, lv)), hb = blocks_of(level_dim(h, lv));
        uint64_t bh = min64(*bh0, bl_block_height(hb)), align = 512 * bh;
        geom[lv] = bl_geom(wb, hb, bpe, bh);
        pos = (pos + align - 1) / align * align;
        at[lv] = pos;
        pos += geom[lv].size;
    }
    return pos;
}

static void copy_block(uint8_t *dst, const uint8_t *src, int bpe) {
    if (bpe == 8) memcpy(dst, src, 8);
    else memcpy(dst, src, 16);
}

// The Switch file's levels: checks that every level's data is there (as the Python reads them all) and returns level
// 0 as blocks. -1: no NVN package, or cut short.
static int switch_level0(const Buf *d, const TexDef *df, int bpe, Level *out) {
    uint64_t pk = TEX_DEF + (uint64_t)df->off;
    if (pk + 4 > d->n || memcmp(d->p + pk, "DFvN", 4) || pk + 0x58 > d->n) return -1;
    uint32_t w = rd32(d->p + pk + 0x40), h = rd32(d->p + pk + 0x44), levels = rd32(d->p + pk + 0x54);
    if (levels == 0) return -1;
    const uint8_t *data = d->p + pk + 0x200;
    uint64_t avail = d->n > pk + 0x200 ? d->n - (pk + 0x200) : 0;
    uint64_t bh0 = bl_block_height(blocks_of(h)), pos = 0;
    for (uint64_t lv = 0; lv < levels; lv++) {
        uint64_t wb = blocks_of(level_dim(w, lv)), hb = blocks_of(level_dim(h, lv));
        uint64_t bh = min64(bh0, bl_block_height(hb)), align = 512 * bh;
        BlGeom g = bl_geom(wb, hb, bpe, bh);
        pos = (pos + align - 1) / align * align;
        uint64_t have = avail > pos ? min64(avail - pos, g.size) : 0;
        // (Python: the level's bytes as rows of bpe, indexed by each block: whole rows, and the last block inside)
        if (have % bpe || (bl_y(&g, hb - 1) + bl_x(&g, wb - 1, bpe)) / bpe >= have / bpe) return -1;
        if (lv == 0) {
            out->w = level_dim(w, 0), out->h = level_dim(h, 0), out->wb = wb, out->hb = hb;
            if (!(out->blocks = malloc(wb * hb * bpe))) return -1;
            uint64_t *xo = malloc(wb * sizeof *xo);
            if (!xo) return free(out->blocks), out->blocks = NULL, -1;
            for (uint64_t bx = 0; bx < wb; bx++) xo[bx] = bl_x(&g, bx, bpe);
            for (uint64_t by = 0; by < hb; by++) {
                const uint8_t *row = data + pos + bl_y(&g, by);
                uint8_t *dst = out->blocks + by * wb * bpe;
                for (uint64_t bx = 0; bx < wb; bx++) copy_block(dst + bx * bpe, row + xo[bx], bpe);
            }
            free(xo);
        }
        pos += g.size;
    }
    return 0;
}

// -- PS4 tiles: each level in 8x8-block tiles (tiles row by row, blocks in Morton order inside a tile), padded to whole
// tiles

static const uint8_t SPREAD3[8] = { 0, 1, 4, 5, 16, 17, 20, 21 };  // (bits 0..2 to bits 0, 2, 4)

// The PS4 levels, largest first, as long as the image holds them. -1: out of memory.
static int ps4_levels(const Buf *d, const TexDef *df, int bpe, Level **out, int *nout) {
    const uint8_t *img = d->p + TEX_DEF + df->off;
    uint64_t len = df->size, pos = 0;
    int64_t count = (int64_t)df->mhi - (int64_t)df->mlo + 1;
    Level *lv = NULL;
    int n = 0, cap = 0;
    for (int64_t l = 0; l < count; l++) {
        uint32_t lw = level_dim(df->w, l), lh = level_dim(df->h, l);
        uint64_t wb = blocks_of(lw), hb = blocks_of(lh), tx = (wb + 7) / 8, ty = (hb + 7) / 8;
        uint64_t size = tx * ty * 64 * bpe;
        if (pos + size > len) break;
        if (n == cap) {
            cap = cap ? cap * 2 : 16;
            Level *v = realloc(lv, cap * sizeof *v);
            if (!v) goto oom;
            lv = v;
        }
        Level *L = &lv[n];
        *L = (Level){ lw, lh, wb, hb, malloc(wb * hb * bpe) };
        if (!L->blocks) goto oom;
        n++;
        const uint8_t *src = img + pos;
        for (uint64_t by = 0; by < hb; by++) {
            uint64_t rowbase = (by / 8) * tx * 64 + ((uint64_t)SPREAD3[by % 8] << 1);
            uint8_t *dst = L->blocks + by * wb * bpe;
            for (uint64_t bx = 0; bx < wb; bx++)
                copy_block(dst + bx * bpe, src + (rowbase + (bx / 8) * 64 + SPREAD3[bx % 8]) * bpe, bpe);
        }
        pos += size;
    }
    *out = lv, *nout = n;
    return 0;
oom:
    levels_free(lv, n);
    *out = NULL, *nout = 0;
    return -1;
}

// -- picture check: mean difference of the blocks' endpoint colours, computed in float32 exactly as numpy does it
// (pairwise sums), so the same textures pass

static float pairwise_sum(const float *a, uint64_t n) {
    if (n < 8) {
        float r = 0.f;
        for (uint64_t i = 0; i < n; i++) r += a[i];
        return r;
    }
    if (n <= 128) {
        float r[8];
        uint64_t i;
        for (int j = 0; j < 8; j++) r[j] = a[j];
        for (i = 8; i < n - n % 8; i += 8)
            for (int j = 0; j < 8; j++) r[j] += a[i + j];
        float res = ((r[0] + r[1]) + (r[2] + r[3])) + ((r[4] + r[5]) + (r[6] + r[7]));
        for (; i < n; i++) res += a[i];
        return res;
    }
    uint64_t n2 = n / 2;
    n2 -= n2 % 8;
    return pairwise_sum(a, n2) + pairwise_sum(a + n2, n - n2);
}

// a, b: n blocks each. -1: out of memory.
static double picture_diff(uint32_t fmt, const uint8_t *a, const uint8_t *b, uint64_t n, int bpe) {
    int at = format_colour_at(fmt), k = at < 0 ? 2 : 3;
    float *d = malloc(n * k * sizeof *d), *o = d;
    if (!d) return -1;
    if (at < 0) {  // two-channel blocks: the means of the two endpoint pairs
        for (uint64_t i = 0; i < n; i++, a += bpe, b += bpe) {
            *o++ = fabsf(((float)a[0] + (float)a[1]) / 2.0f - ((float)b[0] + (float)b[1]) / 2.0f);
            *o++ = fabsf(((float)a[8] + (float)a[9]) / 2.0f - ((float)b[8] + (float)b[9]) / 2.0f);
        }
    } else {  // the mean of the two 565 endpoints, as float RGB (tables: no multiply-add for the compiler to fuse)
        float t31[32], t63[64];
        for (int q = 0; q < 32; q++) t31[q] = (float)q * (float)(255.0 / 31.0);
        for (int q = 0; q < 64; q++) t63[q] = (float)q * (float)(255.0 / 63.0);
        for (uint64_t i = 0; i < n; i++, a += bpe, b += bpe) {
            uint32_t a0 = rd16(a + at), a1 = rd16(a + at + 2), b0 = rd16(b + at), b1 = rd16(b + at + 2);
            *o++ = fabsf((t31[a0 >> 11] + t31[a1 >> 11]) / 2.0f - (t31[b0 >> 11] + t31[b1 >> 11]) / 2.0f);
            *o++ = fabsf((t63[a0 >> 5 & 63] + t63[a1 >> 5 & 63]) / 2.0f - (t63[b0 >> 5 & 63] + t63[b1 >> 5 & 63]) / 2.0f);
            *o++ = fabsf((t31[a0 & 31] + t31[a1 & 31]) / 2.0f - (t31[b0 & 31] + t31[b1 & 31]) / 2.0f);
        }
    }
    float sum = pairwise_sum(d, n * k);
    free(d);
    return (float)((double)sum / (double)(n * k));
}

// -- the Switch file with the PS4 pixels

// sw: the Switch .tex; lv: the PS4 levels (largest first). -1: can't be built.
static int build_switch_tex(const Buf *sw, const TexDef *sdf, const Level *lv, int n, int bpe, Buf *out) {
    uint64_t at[17], bh0;
    BlGeom geom[17];
    uint64_t pk = TEX_DEF + (uint64_t)sdf->off, size = sdf->size;
    if (n < 1 || n > 17 || size < 0xb8) return -1;  // (16 level offsets in the header; the header fields we set)
    uint32_t w = lv[0].w, h = lv[0].h;
    uint64_t total = switch_layout(w, h, n, bpe, &bh0, at, geom);
    const uint8_t *old = sw->p + pk;
    uint64_t old_total = rd32(old + 0x34), headn = min64(size, 0x200), tail_at = 0x200 + old_total;
    uint64_t tailn = tail_at < size ? size - tail_at : 0, pkg = headn + total + tailn;
    if (total >> 32 || pkg >> 32) return -1;
    out->n = 0;
    if (buf_reserve(out, pk + pkg + (sw->n - pk - size))) return -1;
    buf_put(out, sw->p, pk);
    uint8_t *head = out->p + out->n;
    buf_put(out, old, headn);
    uint8_t *data = out->p + out->n;
    buf_zeros(out, total);
    for (int l = 0; l < n; l++) {
        const BlGeom *g = &geom[l];
        uint64_t *xo = malloc(g->wb * sizeof *xo);
        if (!xo) return -1;
        for (uint64_t bx = 0; bx < g->wb; bx++) xo[bx] = bl_x(g, bx, bpe);
        for (uint64_t by = 0; by < g->hb; by++) {
            uint8_t *row = data + at[l] + bl_y(g, by);
            const uint8_t *src = lv[l].blocks + by * g->wb * bpe;
            for (uint64_t bx = 0; bx < g->wb; bx++) copy_block(row + xo[bx], src + bx * bpe, bpe);
        }
        free(xo);
    }
    if (tailn) buf_put(out, old + tail_at, tailn);
    buf_put(out, sw->p + pk + size, sw->n - pk - size);
    // the NVN header: data size, size, level count, level offsets, block height
    wr32(head + 0x34, (uint32_t)total);
    wr32(head + 0x40, w), wr32(head + 0x44, h);
    wr32(head + 0x54, (uint32_t)n);
    wr32(head + 0x58, (uint32_t)total);
    memset(head + 0x60, 0, 0x40);
    for (int l = 1; l < n; l++) wr32(head + 0x60 + 4 * (l - 1), (uint32_t)at[l]);
    wr32(head + 0xa0, (uint32_t)(bit_length(bh0) - 1));
    wr32(head + 0xb4, (uint32_t)total);
    // the definition: the PS4's size and mip range, the new image size
    wr32(out->p + TEX_DEF + 0x14, w), wr32(out->p + TEX_DEF + 0x18, h);
    wr32(out->p + TEX_DEF + 0x28, 0), wr32(out->p + TEX_DEF + 0x2c, (uint32_t)(n - 1));
    wr32(out->p + TEX_DEF + 0x34, (uint32_t)pkg);
    return 0;
}

// ---- writing the hotfix archives (d3_hotfix_cpk.write_cpk): flags 2|8, the files' data as one stream cut into
// 16 KB sectors, each one packet of stored (uncompressed) deflate data

typedef struct { const char *name; uint64_t hash, size, loc; int order; } OutFile;

typedef struct {
    const char *dir;
    int index;          // PS4Textures_<index>.cpk
    char *spool_path;
    FILE *spool;        // the packets so far
    OutFile *f;
    int nf, cap;
    uint64_t stream;    // data stream length so far
    uint64_t batch;     // bytes of the files themselves (an archive is full at ARCHIVE_BYTES)
    uint64_t nsect;
    uint32_t crc;       // of the packets
    uint8_t chunk[CPK_PER];
    size_t nchunk;
    Pool names;
} Writer;

static int emit_packet(Writer *w) {
    uint8_t pkt[CPK_CS];
    uint32_t n = (uint32_t)w->nchunk;
    wr16(pkt, n & 0xFFFF), wr16(pkt + 2, n >> 16), wr16(pkt + 4, n + 11);
    pkt[6] = 0x78, pkt[7] = 0x01, pkt[8] = 1;  // (zlib header, a final stored block)
    wr16(pkt + 9, n), wr16(pkt + 11, n ^ 0xFFFF);
    memcpy(pkt + 13, w->chunk, n);
    uint32_t ad = (uint32_t)adler32(adler32(0, NULL, 0), w->chunk, n);
    pkt[13 + n] = (uint8_t)(ad >> 24), pkt[14 + n] = (uint8_t)(ad >> 16), pkt[15 + n] = (uint8_t)(ad >> 8);
    pkt[16 + n] = (uint8_t)ad;
    if (fwrite(pkt, 1, n + 17, w->spool) != n + 17) return -1;
    w->crc = (uint32_t)crc32(w->crc, pkt, n + 17);
    w->nsect++, w->nchunk = 0;
    return 0;
}

static int stream_put(Writer *w, const uint8_t *d, uint64_t n, int zeros) {
    while (n) {
        size_t k = (size_t)min64(n, CPK_PER - w->nchunk);
        if (zeros) memset(w->chunk + w->nchunk, 0, k);
        else memcpy(w->chunk + w->nchunk, d, k), d += k;
        w->nchunk += k, w->stream += k, n -= k;
        if (w->nchunk == CPK_PER && emit_packet(w)) return -1;
    }
    return 0;
}

static char *archive_path(const Writer *w, const char *suffix) {
    char name[64];
    snprintf(name, sizeof name, "PS4Textures_%02d.cpk%s", w->index, suffix);
    return path_join(w->dir, name);
}

static int writer_add(Ctx *c, Writer *w, const char *name, const Buf *d) {
    if (!w->spool) {
        free(w->spool_path);
        if (!(w->spool_path = archive_path(w, ".data.part")) || !(w->spool = open_file(w->spool_path, "w+b")))
            return fail(c, "can't write in %s", w->dir);
        setvbuf(w->spool, NULL, _IOFBF, 1 << 20);
    }
    if (w->nf == w->cap) {
        int cap = w->cap ? w->cap * 2 : 4096;
        OutFile *v = realloc(w->f, cap * sizeof *v);
        if (!v) return fail(c, "out of memory");
        w->f = v, w->cap = cap;
    }
    const char *nm = pool_str(&w->names, name, strlen(name));
    if (!nm) return fail(c, "out of memory");
    if (stream_put(w, NULL, (16 - w->stream % 16) % 16, 1)) return fail(c, "can't write %s (disk full?)", w->spool_path);
    w->f[w->nf] = (OutFile){ nm, name_hash(nm), d->n, w->stream, w->nf };
    w->nf++;
    if (stream_put(w, d->p, d->n, 0)) return fail(c, "can't write %s (disk full?)", w->spool_path);
    w->batch += d->n;
    return 0;
}

// MSB-first bit fields into a buffer, each table padded to a whole byte
typedef struct { Buf *b; uint32_t cur; int nbits; } BitWriter;
static void bits_put(BitWriter *bw, uint64_t v, int width) {
    for (int i = width - 1; i >= 0; i--) {
        bw->cur = bw->cur << 1 | (uint32_t)(v >> i & 1);
        if (++bw->nbits == 8) {
            uint8_t byte = (uint8_t)bw->cur;
            buf_put(bw->b, &byte, 1);
            bw->cur = 0, bw->nbits = 0;
        }
    }
}
static void bits_end(BitWriter *bw) {
    if (bw->nbits) bits_put(bw, 0, 8 - bw->nbits);
}

static int by_hash(const void *x, const void *y) {
    const OutFile *a = x, *b = y;
    if (a->hash != b->hash) return a->hash < b->hash ? -1 : 1;
    return (a->order > b->order) - (a->order < b->order);
}

// Writes the archive: header and tables into <name>.part, the spooled packets after them, then renames it.
static int writer_flush(Ctx *c, Writer *w, uint64_t *files_out) {
    if (!w->nf) return 0;
    if (w->nchunk && emit_packet(w)) return fail(c, "can't write %s (disk full?)", w->spool_path);
    if (fflush(w->spool) || ferror(w->spool)) return fail(c, "can't write %s (disk full?)", w->spool_path);
    qsort(w->f, w->nf, sizeof *w->f, by_hash);
    for (int i = 1; i < w->nf; i++)
        if (w->f[i].hash == w->f[i - 1].hash) return fail(c, "hash collision: %s / %s", w->f[i - 1].name, w->f[i].name);
    uint64_t fc = (uint64_t)w->nf, max_size = 0;
    for (int i = 0; i < w->nf; i++) max_size = max64(max_size, w->f[i].size);
    int size_bits = bits_for(max_size), lcount_bits = 1, lindex_bits = bits_for(fc - 1);
    int loc_bits = bits_for(max64(w->stream, 1)), cs_bits = loc_bits, ds_bits = bits_for(w->nsect);
    uint64_t nds = (w->stream + CPK_CS - 1) / CPK_CS;
    Buf t = { 0 };
    BitWriter bw = { &t, 0, 0 };
    for (int i = 0; i < w->nf; i++) {  // file records
        bits_put(&bw, w->f[i].hash, 64), bits_put(&bw, w->f[i].size, size_bits);
        bits_put(&bw, 1, lcount_bits), bits_put(&bw, (uint64_t)i, lindex_bits);
    }
    bits_end(&bw);
    for (int i = 0; i < w->nf; i++) bits_put(&bw, w->f[i].loc, loc_bits);  // locations
    bits_end(&bw);
    for (uint64_t s = 0; s < w->nsect; s++) bits_put(&bw, s * CPK_PER, cs_bits);  // sector -> data offset
    bits_end(&bw);
    for (uint64_t k = 0; k < nds; k++) bits_put(&bw, k * CPK_CS / CPK_PER, ds_bits);  // data offset k * 16 KB -> sector
    bits_end(&bw);
    uint32_t noff = 0;
    for (int i = 0; i < w->nf; i++) {  // name offsets, then the names
        uint8_t o[4];
        wr32(o, noff);
        buf_put(&t, o, 4);
        noff += (uint32_t)strlen(w->f[i].name) + 1;
    }
    for (int i = 0; i < w->nf; i++) buf_put(&t, w->f[i].name, strlen(w->f[i].name) + 1);
    uint64_t header_size = 0x48 + t.n;
    header_size += (16 - header_size % 16) % 16;
    uint8_t head[0x48] = { 0 };
    wr32(head, CPK_MAGIC), wr32(head + 4, 7), wr64(head + 8, w->stream), wr32(head + 16, 2 | 8);
    wr32(head + 20, (uint32_t)fc), wr32(head + 24, (uint32_t)fc), wr32(head + 28, (uint32_t)header_size);
    wr32(head + 32, size_bits), wr32(head + 36, lcount_bits), wr32(head + 40, lindex_bits), wr32(head + 44, loc_bits);
    wr32(head + 48, cs_bits), wr32(head + 52, ds_bits), wr32(head + 56, w->crc), wr32(head + 60, 65536);
    wr32(head + 64, CPK_CS);
    buf_zeros(&t, header_size - 0x48 - t.n);
    if (t.oom) { buf_free(&t); return fail(c, "out of memory"); }
    char *part = archive_path(w, ".part"), *final = archive_path(w, "");
    FILE *f = part ? open_file(part, "wb") : NULL;
    int r = f ? 0 : fail(c, "can't write in %s", w->dir);
    if (r == 0) {
        setvbuf(f, NULL, _IOFBF, 1 << 20);
        fwrite(head, 1, sizeof head, f);
        fwrite(t.p, 1, t.n, f);
        rewind(w->spool);
        uint8_t *copy = malloc(1 << 20);
        size_t k;
        int bad = !copy;
        while (!bad && (k = fread(copy, 1, 1 << 20, w->spool)) > 0) bad = fwrite(copy, 1, k, f) != k;
        free(copy);
        bad |= ferror(w->spool) || ferror(f);
        bad |= fclose(f) != 0;
        if (bad) r = fail(c, "can't write %s (disk full?)", part);
        else if (replace_file(part, final)) r = fail(c, "can't rename %s", part);
    }
    buf_free(&t);
    fclose(w->spool);
    w->spool = NULL;
    remove_file(w->spool_path);
    if (files_out) *files_out = fc;
    free(part), free(final);
    w->index++, w->nf = 0, w->stream = 0, w->batch = 0, w->nsect = 0, w->crc = 0, w->nchunk = 0;
    pool_free(&w->names);
    return r;
}

static void writer_free(Writer *w) {
    if (w->spool) fclose(w->spool), remove_file(w->spool_path);
    free(w->spool_path), free(w->f);
    pool_free(&w->names);
}

// ---- the run

typedef struct { char key[64]; int n; } Stat;
typedef struct { Stat *v; int n, cap; } Stats;

static void stat_add(Stats *s, const char *key) {
    for (int i = 0; i < s->n; i++)
        if (!strcmp(s->v[i].key, key)) { s->v[i].n++; return; }
    if (s->n == s->cap) {
        int cap = s->cap ? s->cap * 2 : 32;
        Stat *v = realloc(s->v, cap * sizeof *v);
        if (!v) return;
        s->v = v, s->cap = cap;
    }
    snprintf(s->v[s->n].key, sizeof s->v[s->n].key, "%s", key);
    s->v[s->n++].n = 1;
}

static int stat_get(const Stats *s, const char *key) {
    for (int i = 0; i < s->n; i++)
        if (!strcmp(s->v[i].key, key)) return s->v[i].n;
    return 0;
}

// most first, ties in the order they first came up
static void stats_sort(Stats *s) {
    for (int i = 1; i < s->n; i++) {
        Stat t = s->v[i];
        int j = i;
        while (j > 0 && s->v[j - 1].n < t.n) s->v[j] = s->v[j - 1], j--;
        s->v[j] = t;
    }
}

static int cmp_str(const void *a, const void *b) { return strcmp(*(const char *const *)a, *(const char *const *)b); }

// The texture names both games have, sorted.
static int tex_names(const Fs *ps, const Fs *sw, const char ***out) {
    const char **v = malloc((sw->nrefs + 1) * sizeof *v);
    int n = 0;
    if (!v) return -1;
    for (int i = 0; i < sw->nrefs; i++) {
        const char *k = sw->refs[i].key;
        size_t len = strlen(k);
        if (len >= 13 && !strncmp(k, "textures\\", 9) && !strcmp(k + len - 4, ".tex") && fs_find(ps, k)) v[n++] = k;
    }
    qsort(v, n, sizeof *v, cmp_str);
    *out = v;
    return n;
}

// Old output in out_dir: PS4Textures*.cpk and *.part.
static void remove_old(const char *dir) {
    StrList names = { 0 };
    list_dir(dir, &names);
    for (int i = 0; i < names.n; i++) {
        char low[512];
        snprintf(low, sizeof low, "%s", names.v[i]);
        for (char *s = low; *s; s++)
            if (*s >= 'A' && *s <= 'Z') *s += 32;
        size_t n = strlen(low);
        if (strncmp(low, "ps4textures", 11) || n < 4 || (strcmp(low + n - 4, ".cpk") && (n < 5 || strcmp(low + n - 5, ".part"))))
            continue;
        char *p = path_join(dir, names.v[i]);
        if (p) remove_file(p);
        free(p);
    }
    list_free(&names);
}

// One texture: checks both copies and builds the new file into nd. Returns NULL when converted, else why not.
static const char *convert_one(Ctx *c, Fs *ps, Fs *sw, const Ref *pr, const Ref *sr, Buf *pd, Buf *sd, Buf *nd,
                               char *why, size_t whylen) {
    Archive *pa = &ps->a[pr->arch], *sa = &sw->a[sr->arch];
    TexDef pdf, sdf;
    if (archive_read(c, pa, &pa->e[pr->ent], pd) || archive_read(c, sa, &sa->e[sr->ent], sd) || tex_def(pd, &pdf) ||
        tex_def(sd, &sdf))
        return "unreadable";
    if (pdf.sno != sdf.sno) return "different SNO";
    if ((uint64_t)sdf.off + sdf.size > sd->n - TEX_DEF || (uint64_t)pdf.off + pdf.size > pd->n - TEX_DEF)
        return "unreadable";
    if (pdf.fmt != sdf.fmt) return "different format";
    int bpe = format_bpe(sdf.fmt);
    if (!bpe) {
        snprintf(why, whylen, "format %u not converted", sdf.fmt);
        return why;
    }
    if (pdf.faces != 1 || pdf.depth != 1 || sdf.faces != 1 || sdf.depth != 1) return "cube map / volume";
    if (pdf.frames != sdf.frames) return "different frame count";
    if (pdf.w <= sdf.w && pdf.h <= sdf.h) return "not larger on PS4";
    if ((uint64_t)pdf.w * sdf.h != (uint64_t)pdf.h * sdf.w) return "different shape";
    Level *plv = NULL, slv0 = { 0 };
    int np = 0;
    const char *r = NULL;
    if (ps4_levels(pd, &pdf, bpe, &plv, &np) || switch_level0(sd, &sdf, bpe, &slv0) || !np) {
        r = "unreadable";
        goto out;
    }
    // drop PS4 levels below 4x4 (the Switch's stop there) and check the picture at the Switch's top size
    int keep = 0;
    for (int i = 0; i < np; i++) {
        if (plv[i].w >= 4 && plv[i].h >= 4) {
            Level t = plv[keep];
            plv[keep++] = plv[i], plv[i] = t;
        }
    }
    if (!keep) keep = 1;  // (none that size: the first level alone)
    const Level *common = NULL;
    for (int i = 0; i < keep && !common; i++)
        if (plv[i].w == slv0.w && plv[i].h == slv0.h) common = &plv[i];
    if (!common) { r = "no common level"; goto out; }
    double diff = picture_diff(sdf.fmt, common->blocks, slv0.blocks, common->wb * common->hb, bpe);
    if (diff < 0) { r = "unreadable"; goto out; }
    if (diff > MAX_DIFF) { r = "different picture"; goto out; }
    if (build_switch_tex(sd, &sdf, plv, keep, bpe, nd) || nd->oom) r = "build failed";
out:
    levels_free(plv, np);
    free(slv0.blocks);
    return r;
}

static int write_report(Ctx *c, const char *out_dir, const Fs *ps, Stats *st) {
    char *path = path_join(out_dir, "PS4Textures.txt");
    FILE *f = path ? open_file(path, "w") : NULL;  // (text mode: CRLF on Windows, as Python writes it)
    free(path);
    if (!f) return fail(c, "can't write PS4Textures.txt in %s", out_dir);
    fprintf(f, "PS4 textures made from your own PS4 copy (local files only; do not share)\n");
    for (int i = 0; i < ps->na; i++) fprintf(f, "  %s%s\n", ps->a[i].is_patch ? "patch " : "", ps->a[i].base);
    for (int i = 0; i < st->n; i++) fprintf(f, "%s: %d\n", st->v[i].key, st->v[i].n);
    return fclose(f) ? fail(c, "can't write PS4Textures.txt in %s", out_dir) : 0;
}

int d3_ps4tex_convert(const char *const *ps4_roots, int nroots, const char *romfs_dir, const char *out_dir,
                      void (*progress)(double frac, const char *msg, void *ud), void *ud, char *err, size_t errlen) {
    Ctx c = { progress, ud, err, errlen, { 0 }, 0, malloc(0x8000) };
    if (err && errlen) err[0] = 0;
    double t0 = now_s();
    Fs ps = { 0 }, sw = { 0 };
    Writer w = { 0 };
    Stats st = { 0 };
    Buf pd = { 0 }, sd = { 0 }, nd = { 0 };
    const char **names = NULL;
    int ret = -1;
    w.dir = out_dir;
    if (!c.xor_buf) { fail(&c, "out of memory"); goto done; }
    say(&c, 0, "reading the archive indexes ...");
    if (fs_open(&c, &ps, ps4_roots, nroots) || fs_open(&c, &sw, &romfs_dir, 1)) goto done;
    if (!ps.nrefs) {
        char roots[1024] = "";
        for (int i = 0; i < nroots; i++)
            snprintf(roots + strlen(roots), sizeof roots - strlen(roots), "%s%s", i ? ", " : "", ps4_roots[i]);
        fail(&c, "no PS4 archives in %s (expected CPKs folders)", roots);
        goto done;
    }
    for (int i = 0; i < ps.na; i++)
        say(&c, 0, "  PS4 %s%s: %d files", ps.a[i].is_patch ? "patch " : "", ps.a[i].base, ps.a[i].ne);
    say(&c, 0, "  %d PS4 files, %d of them from a patch (newest patch wins)", ps.nrefs, ps.from_patch);
    int nn = tex_names(&ps, &sw, &names);
    if (nn < 0) { fail(&c, "out of memory"); goto done; }
    say(&c, 0, "%d textures in both versions (%.0f s)", nn, now_s() - t0);
    if (make_dirs(out_dir)) { fail(&c, "can't make the folder %s", out_dir); goto done; }
    remove_old(out_dir);
    uint64_t total_in = 0, total_out = 0;
    int last_pct = -5, converted = 0;
    for (int i = 0; i < nn; i++) {
        int pct = (int)(100ll * i / (nn > 1 ? nn : 1));
        if (pct >= last_pct + 5) {
            last_pct = pct - pct % 5;
            say(&c, (double)i / nn, "%3d%%  %d/%d  converted %d (%.0f s)", last_pct, i, nn, converted, now_s() - t0);
        }
        const Ref *pr = fs_find(&ps, names[i]), *sr = fs_find(&sw, names[i]);
        char why[64];
        const char *skip = convert_one(&c, &ps, &sw, pr, sr, &pd, &sd, &nd, why, sizeof why);
        if (skip) { stat_add(&st, skip); continue; }
        if (ps.a[pr->arch].is_patch) stat_add(&st, "converted, from a PS4 patch");
        if (writer_add(&c, &w, sw.a[sr->arch].e[sr->ent].name, &nd)) goto done;
        total_in += sd.n, total_out += nd.n;
        stat_add(&st, "converted");
        converted++;
        if (w.batch >= ARCHIVE_BYTES) {
            uint64_t files = 0, mb = w.batch >> 20;
            int idx = w.index;
            if (writer_flush(&c, &w, &files)) goto done;
            say(&c, (double)(i + 1) / nn, "  wrote PS4Textures_%02d.cpk (%d files, %d MB)", idx, (int)files, (int)mb);
        }
    }
    if (w.nf) {
        uint64_t files = 0, mb = w.batch >> 20;
        int idx = w.index;
        if (writer_flush(&c, &w, &files)) goto done;
        say(&c, 1, "  wrote PS4Textures_%02d.cpk (%d files, %d MB)", idx, (int)files, (int)mb);
    }
    stats_sort(&st);
    say(&c, 1, "100%%  done in %.0f s: %d textures, %d MB on the Switch -> %d MB", now_s() - t0,
        stat_get(&st, "converted"), (int)(total_in >> 20), (int)(total_out >> 20));
    for (int i = 0; i < st.n; i++) say(&c, 1, "  %-28s %d", st.v[i].key, st.v[i].n);
    if (write_report(&c, out_dir, &ps, &st)) goto done;
    ret = converted;
done:
    writer_free(&w);
    free(names);
    buf_free(&pd), buf_free(&sd), buf_free(&nd);
    free(st.v);
    fs_free(&ps), fs_free(&sw);
    if (c.z_ready) inflateEnd(&c.z);
    free(c.xor_buf);
    return ret;
}
