// Function-entry profiler. LARECOMP_FNPROF=<from>:<to> counts guest function entries (every generated
// function calls FN_ENTER) between those presented frames, then writes build/fnprof.txt (addr count, most
// called first). Diffing two runs shows which game functions a change brings in; counts also show hot code.
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hle.h"
#include "platform.h"

volatile int g_fnprof;

#define NSLOT (1 << 18)
static struct { _Atomic uint64_t addr; _Atomic uint64_t count; } slots[NSLOT];

// LARECOMP_FNPROF_BT=<hex addr>[,...]: also print the host backtrace (guest functions are f_<addr>) the first time
// each listed function is entered inside the window - who calls it
static uint64_t bt_addrs[256];
static int bt_n = -1;
static _Atomic uint8_t bt_done[256];

uint64_t g_bt_first_x0;

static void bt_check(uint64_t a, uint64_t lr, uint64_t x0) {
    if (bt_n < 0) {
        bt_n = 0;
        const char *e = getenv("LARECOMP_FNPROF_BT");
        for (const char *p = e; p && *p && bt_n < 256;) {
            bt_addrs[bt_n++] = strtoull(p, (char **)&p, 16);
            while (*p == ',' || *p == ' ') p++;
        }
    }
    for (int i = 0; i < bt_n; i++)
        if (bt_addrs[i] == a && !atomic_exchange(&bt_done[i], 1)) {
            if (i == 0) g_bt_first_x0 = x0;
            uint64_t vt = x0 >= 0x7000000000ull && x0 < 0x7800000000ull ? *(uint64_t *)(uintptr_t)x0 : 0;
            uint64_t v100 = vt >= 0x7000000000ull && vt < 0x7800000000ull ? *(uint64_t *)(uintptr_t)(vt + 0x100) : 0;
            uint64_t p8 = x0 >= 0x7000000000ull && x0 < 0x7800000000ull ? *(uint64_t *)(uintptr_t)(x0 + 8) : 0;
            fprintf(stderr, "[fnprof-bt] %llx entered from guest lr %llx x0 %llx (vtable %llx, +0x100 %llx, [x0+8] %llx):\n",
                    (unsigned long long)a, (unsigned long long)lr, (unsigned long long)x0, (unsigned long long)vt,
                    (unsigned long long)v100, (unsigned long long)p8);
            plat_print_backtrace();  // (execinfo is macOS / glibc only)
        }
}

// LARECOMP_FNPROF_CALLERS=<hex addr>[,...] (up to 4): who calls those functions inside the window - the guest return
// addresses and how often, logged when the window ends
static uint64_t cl_addr[4];
static int cl_n = -1;
static struct { _Atomic uint64_t key; _Atomic uint64_t count; } cl_tab[4096];
static void cl_check(uint64_t a, uint64_t lr) {
    if (cl_n < 0) {
        int n = 0;
        for (const char *p = getenv("LARECOMP_FNPROF_CALLERS"); p && *p && n < 4;) {
            cl_addr[n++] = strtoull(p, (char **)&p, 16);
            while (*p == ',' || *p == ' ') p++;
        }
        cl_n = n;
    }
    for (int i = 0; i < cl_n; i++) {
        if (cl_addr[i] != a) continue;
        uint64_t key = lr ^ ((uint64_t)(i + 1) << 60);
        uint32_t h = (uint32_t)((lr >> 2) * 0x9E3779B1u) & 4095;
        for (int n = 0; n < 4096; n++, h = (h + 1) & 4095) {
            uint64_t cur = atomic_load(&cl_tab[h].key);
            if (cur == key || (cur == 0 && atomic_compare_exchange_strong(&cl_tab[h].key, &cur, key)) || cur == key) {
                atomic_fetch_add(&cl_tab[h].count, 1);
                return;
            }
        }
    }
}

// LARECOMP_FNPROF_ARGS=<hex addr>[,...] (up to 8): log x0-x3 and the return address on the first 40 entries of each
// listed function inside the window, plus 4 words at x1 and 8 words at [x1] when they are guest pointers (bring-up:
// arguments and the object an argument points to)
static uint64_t ar_addr[8];
static int ar_n = -1;
static _Atomic int ar_count[8];
static int guest_ptr(uint64_t p) { return p >= 0x7000000000ull && p < 0x7800000000ull && !(p & 7); }
static void ar_check(uint64_t a, uint64_t lr) {
    if (ar_n < 0) {
        int n = 0;
        for (const char *p = getenv("LARECOMP_FNPROF_ARGS"); p && *p && n < 8;) {
            ar_addr[n++] = strtoull(p, (char **)&p, 16);
            while (*p == ',' || *p == ' ') p++;
        }
        ar_n = n;
    }
    for (int i = 0; i < ar_n; i++) {
        if (ar_addr[i] != a) continue;
        Cpu *c = kernel_current_cpu();
        if (!c) return;
        static uint64_t saved_x1;  // (x1 at the last entry of the first listed function: DEREF register 99)
        if (i == 0) saved_x1 = c->x[1];
        static uint64_t skip = ~0ull;  // LARECOMP_FNPROF_ARGS_SKIPX0=<hex>: leave out entries with this x0
        if (skip == ~0ull) skip = getenv("LARECOMP_FNPROF_ARGS_SKIPX0") ? strtoull(getenv("LARECOMP_FNPROF_ARGS_SKIPX0"), NULL, 16) : 0;
        if (skip && c->x[0] == skip) return;
        static uint64_t only_lr = ~0ull;  // LARECOMP_FNPROF_ARGS_LR=<hex>: only entries from this return address
        if (only_lr == ~0ull) only_lr = getenv("LARECOMP_FNPROF_ARGS_LR") ? strtoull(getenv("LARECOMP_FNPROF_ARGS_LR"), NULL, 16) : 0;
        if (only_lr && lr != only_lr) return;
        if (atomic_fetch_add(&ar_count[i], 1) >= 40) return;
        uint64_t x1 = c->x[1];
        LOG("[fnprof-args] %llx from %llx: x0 %llx x1 %llx x2 %llx x3 %llx\n", (unsigned long long)a,
            (unsigned long long)lr, (unsigned long long)c->x[0], (unsigned long long)x1, (unsigned long long)c->x[2],
            (unsigned long long)c->x[3]);
        // LARECOMP_FNPROF_ARGS_DEREF=<reg>:<off>,<off>,...,<last>[/...]: from x<reg>, follow pointers at each offset,
        // then log the 32-bit value at the last offset (a field of an object the caller keeps in a register)
        for (const char *d = getenv("LARECOMP_FNPROF_ARGS_DEREF"); d && *d;) {
            int reg = (int)strtol(d, (char **)&d, 10);
            if (*d++ != ':' || reg < 0 || (reg > 30 && reg != 99)) break;
            uint64_t p = reg == 99 ? saved_x1 : c->x[reg];
            int ok = 1;
            for (;;) {
                uint64_t off = strtoull(d, (char **)&d, 16);
                if (*d == ',') {
                    d++;
                    if (p + off < 0x7000000000ull || p + off >= 0x7800000000ull) {
                        LOG("[fnprof-args]   x%d chain stops at %llx + %llx\n", reg, (unsigned long long)p,
                            (unsigned long long)off);
                        ok = 0;
                        break;
                    }
                    memcpy(&p, (const void *)(uintptr_t)(p + off), 8);  // (objects may be 4-aligned)
                } else {
                    if (ok && p + off >= 0x7000000000ull && p + off < 0x7800000000ull)
                        LOG("[fnprof-args]   x%d chain -> %llx: u32 %x\n", reg, (unsigned long long)(p + off),
                            *(const uint32_t *)(uintptr_t)(p + off));
                    break;
                }
            }
            if (!ok) LOG("[fnprof-args]   x%d chain: not a pointer\n", reg);
            while (*d && *d != ';' && *d != '/') d++;  // ('/' too: test scripts split their env lists at ';')
            if (*d == ';' || *d == '/') d++;
        }
        if (getenv("LARECOMP_FNPROF_ARGS_OBJ")) {  // (+ 0xc0 bytes at x0 and at x1: two objects compared)
            for (int k = 0; k < 2; k++) {
                uint64_t o = c->x[k];
                if (!guest_ptr(o)) continue;
                const uint64_t *w = (const uint64_t *)(uintptr_t)o;
                for (int r = 0; r < 24; r += 6)
                    LOG("[fnprof-args]   x%d+%02x: %llx %llx %llx %llx %llx %llx\n", k, r * 8, (unsigned long long)w[r],
                        (unsigned long long)w[r + 1], (unsigned long long)w[r + 2], (unsigned long long)w[r + 3],
                        (unsigned long long)w[r + 4], (unsigned long long)w[r + 5]);
                if (guest_ptr(w[2])) {  // (bdCommonAddr: m_localAddrs data at +0x10 - the first bdAddr)
                    const uint64_t *v = (const uint64_t *)(uintptr_t)w[2];
                    LOG("[fnprof-args]   x%d [+10]: %llx %llx %llx %llx\n", k, (unsigned long long)v[0],
                        (unsigned long long)v[1], (unsigned long long)v[2], (unsigned long long)v[3]);
                }
            }
        }
        if (guest_ptr(x1)) {
            const uint64_t *w = (const uint64_t *)(uintptr_t)x1;
            LOG("[fnprof-args]   [x1] %llx %llx %llx %llx\n", (unsigned long long)w[0], (unsigned long long)w[1],
                (unsigned long long)w[2], (unsigned long long)w[3]);
            if (guest_ptr(w[0])) {
                const uint64_t *v = (const uint64_t *)(uintptr_t)w[0];
                LOG("[fnprof-args]   [[x1]] %llx %llx %llx %llx %llx %llx %llx %llx\n", (unsigned long long)v[0],
                    (unsigned long long)v[1], (unsigned long long)v[2], (unsigned long long)v[3], (unsigned long long)v[4],
                    (unsigned long long)v[5], (unsigned long long)v[6], (unsigned long long)v[7]);
            }
        }
        return;
    }
}

void fnprof_hit(uint64_t a, uint64_t lr, uint64_t x0) {
    if (ar_n) ar_check(a, lr);
    if (bt_n) bt_check(a, lr, x0);
    if (cl_n) cl_check(a, lr);
    uint32_t h = (uint32_t)((a >> 2) * 0x9E3779B1u) & (NSLOT - 1);
    for (int n = 0; n < NSLOT; n++, h = (h + 1) & (NSLOT - 1)) {
        uint64_t cur = atomic_load_explicit(&slots[h].addr, memory_order_relaxed);
        if (cur == a || (cur == 0 && atomic_compare_exchange_strong(&slots[h].addr, &cur, a)) || cur == a) {
            atomic_fetch_add_explicit(&slots[h].count, 1, memory_order_relaxed);
            return;
        }
    }
}

static int cmp(const void *x, const void *y) {
    uint64_t a = ((const uint64_t *)x)[1], b = ((const uint64_t *)y)[1];
    return a < b ? 1 : a > b ? -1 : 0;
}

void fnprof_frame(uint64_t frame) {
    static long from = -2, to;
    if (from == -2) {
        from = -1;
        const char *e = getenv("LARECOMP_FNPROF");
        if (e && sscanf(e, "%ld:%ld", &from, &to) != 2) from = -1;
    }
    if (from < 0) return;
    if ((long)frame == from) { g_fnprof = 1; LOG("[fnprof] on at frame %llu\n", (unsigned long long)frame); }
    if ((long)frame != to) return;
    g_fnprof = 0;
    uint64_t (*rows)[2] = malloc(sizeof(uint64_t[2]) * NSLOT);
    int n = 0;
    for (int i = 0; i < NSLOT; i++)
        if (slots[i].addr) { rows[n][0] = slots[i].addr; rows[n][1] = slots[i].count; n++; }
    qsort(rows, n, sizeof rows[0], cmp);
    const char *out = getenv("LARECOMP_FNPROF_OUT") ? getenv("LARECOMP_FNPROF_OUT") : "build/fnprof.txt";  // (parallel runs)
    FILE *f = fopen(out, "w");
    for (int i = 0; f && i < n; i++) fprintf(f, "%llx %llu\n", (unsigned long long)rows[i][0], (unsigned long long)rows[i][1]);
    if (f) fclose(f);
    free(rows);
    LOG("[fnprof] %d functions, written %s (frames %ld-%ld)\n", n, out, from, to);
    for (int i = 0; i < 4096; i++)
        if (cl_tab[i].key)
            LOG("[fnprof-callers] %llx called from lr %llx: %llu times\n", (unsigned long long)cl_addr[(cl_tab[i].key >> 60) - 1],
                (unsigned long long)(cl_tab[i].key & ((1ull << 60) - 1)), (unsigned long long)cl_tab[i].count);
    from = -1;
}

// LARECOMP_FNPROF=0:<to>: profile from process start (threads the game starts before the first frame)
__attribute__((constructor)) static void fnprof_early(void) {
    const char *e = getenv("LARECOMP_FNPROF");
    if (e && e[0] == '0' && e[1] == ':') g_fnprof = 1;
}
