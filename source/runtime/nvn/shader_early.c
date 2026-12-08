// Builds at program creation (Diablo III) and the shader stutter measurements (LARECOMP_SHADER_TIMES): see
// shader_prep.h.
//
// The game thread (objects.c set_shaders) only copies each stage's code into a queue. One worker thread, below normal
// priority, takes the copies in order:
//   - hashes the copy (the records' shader identity, shader_code_hash) and, with the measurements on, notes when the
//     game created it (the first draw's line says how long before the draw that was);
//   - looks the hash up in the wanted table: every shader the variant records name (the shipped list - Diablo III's
//     shader_variants_d3.txt, or LARECOMP_SHADER_LIST - and the player's cache/shader_seen.txt). An unwanted copy is
//     dropped; a wanted one is kept for the run and in cache/shader_code (the next start's preparation has it then);
//   - builds every record of that shader whose other shader is there too (kept this run, or in cache/shader_code),
//     through renderer_prepare - the same path as the start-up preparation, so the draw finds the program and the
//     pipeline by content. Records the start-up preparation built are skipped (shader_early_prepared).
// The builds go at most a few at a time into the backend's shared build queue (renderer_prepare_pending), so a build
// a draw needs right now is never queued behind a long line of these. Anything not built in time is built at the
// first draw as before, and the draw waits for a program still building (exec.c wait_program), never longer than
// before.
#ifdef _WIN32
#include <windows.h>
#endif
#include <inttypes.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "nvn.h"
#include "shader_prep.h"

uint64_t renderer_present_count(void);

// ------------------------------------------------------------------ switches
static bool early_on(void) {  // LARECOMP_SHADER_EARLY=0: off
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("LARECOMP_SHADER_EARLY");
#ifdef __APPLE__
        v = e && *e && atoi(e);  // (Metal's renderer_prepare isn't checked for use while the game runs: =1 to try)
#else
        v = !(e && *e && !atoi(e));
#endif
    }
    return v;
}

int shader_times_on(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("LARECOMP_SHADER_TIMES");
        int t = e && *e ? atoi(e) : 0;
        v = t < 0 ? 0 : t;
    }
    return v;
}

// ------------------------------------------------------------------ measurement lines
#define TIMES_MAX_LINES 20000
static _Atomic int times_lines;

void shader_times_log(const char *fmt, ...) {
    int n = atomic_fetch_add(&times_lines, 1);
    if (n >= TIMES_MAX_LINES) {
        if (n == TIMES_MAX_LINES) LOG("[stutter] %d lines: no more from here on\n", TIMES_MAX_LINES);
        return;
    }
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    LOG("[stutter] %s", b);
}

const char *shader_origin_name(int origin) {
    return origin == 1 ? "start-up preparation" : origin == 2 ? "early build" : "first draw";
}

// The render thread's waits for builds (exec.c wait_program: programs; record.c: pipelines), and the game's shader
// creations (shader_early_stage), per frame
static _Atomic uint64_t wait_ns[2], wait_n[2], wait_total_ns;
static _Atomic uint64_t made_n, made_bytes, made_copy_ns;

void shader_times_wait(int pipeline, uint64_t ns) {
    if (!shader_times_on() || !ns) return;
    pipeline = pipeline != 0;
    atomic_fetch_add(&wait_ns[pipeline], ns);
    atomic_fetch_add(&wait_n[pipeline], 1);
    atomic_fetch_add(&wait_total_ns, ns);
}

void shader_times_frame(void) {
    if (!shader_times_on()) return;
    uint64_t f = renderer_present_count();
    uint64_t mn = atomic_exchange(&made_n, 0);
    if (mn) {
        uint64_t by = atomic_exchange(&made_bytes, 0), ns = atomic_exchange(&made_copy_ns, 0);
        shader_times_log("frame %llu: the game created %llu shader stage%s (%llu KB), copies %.0f us on its thread\n",
                         (unsigned long long)f, (unsigned long long)mn, mn == 1 ? "" : "s",
                         (unsigned long long)(by + 1023) / 1024, ns / 1e3);
    }
    uint64_t pn = atomic_exchange(&wait_n[0], 0), qn = atomic_exchange(&wait_n[1], 0);
    if (pn || qn) {
        uint64_t pns = atomic_exchange(&wait_ns[0], 0), qns = atomic_exchange(&wait_ns[1], 0);
        shader_times_log("frame %llu: render thread waited %.1f ms for %llu program%s, %.1f ms for %llu pipeline%s "
                         "(run total %.0f ms)\n", (unsigned long long)f, pns / 1e6, (unsigned long long)pn, pn == 1 ? "" : "s",
                         qns / 1e6, (unsigned long long)qn, qn == 1 ? "" : "s", atomic_load(&wait_total_ns) / 1e6);
    }
}

// When the game created each shader (hash -> time, frame); measurements only
typedef struct { uint64_t hash, ns, frame; } Made;
static pthread_mutex_t made_lock = PTHREAD_MUTEX_INITIALIZER;
static Made *made_tab;
static size_t made_cap, made_cnt;

static void made_put(uint64_t h, uint64_t ns, uint64_t frame) {
    if (!h) return;
    pthread_mutex_lock(&made_lock);
    if (made_cnt * 2 >= made_cap) {
        size_t cap = made_cap ? made_cap * 2 : 4096;
        Made *t = calloc(cap, sizeof *t);
        for (size_t i = 0; t && i < made_cap; i++)
            if (made_tab[i].hash) {
                size_t j = made_tab[i].hash & (cap - 1);
                while (t[j].hash) j = (j + 1) & (cap - 1);
                t[j] = made_tab[i];
            }
        if (!t) { pthread_mutex_unlock(&made_lock); return; }
        free(made_tab);
        made_tab = t, made_cap = cap;
    }
    size_t j = h & (made_cap - 1);
    while (made_tab[j].hash && made_tab[j].hash != h) j = (j + 1) & (made_cap - 1);
    if (!made_tab[j].hash) made_tab[j] = (Made){h, ns, frame}, made_cnt++;  // (the first creation counts)
    pthread_mutex_unlock(&made_lock);
}

bool shader_times_created(uint64_t hash, uint64_t *ns, uint64_t *frame) {
    bool found = false;
    pthread_mutex_lock(&made_lock);
    if (made_cap && hash)
        for (size_t j = hash & (made_cap - 1); made_tab[j].hash; j = (j + 1) & (made_cap - 1))
            if (made_tab[j].hash == hash) { *ns = made_tab[j].ns, *frame = made_tab[j].frame, found = true; break; }
    pthread_mutex_unlock(&made_lock);
    return found;
}

// ------------------------------------------------------------------ records the start-up preparation built
static pthread_mutex_t boot_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t *boot_tab;  // canonical record line hashes (open addressing, 0 = empty)
static size_t boot_cap, boot_cnt;

static uint64_t rec_key(const ShaderRec *r) {  // (the record's own text form: the same for any spelling of the line)
    char line[2048];
    shader_rec_format(r, line, sizeof line);
    uint64_t h = shader_code_hash((const uint8_t *)line, strlen(line));
    return h ? h : 1;
}

static bool set_add(uint64_t **tab, size_t *cap, size_t *cnt, uint64_t h) {  // false: there already
    if (*cnt * 2 >= *cap) {
        size_t nc = *cap ? *cap * 2 : 1024;
        uint64_t *t = calloc(nc, sizeof *t);
        if (!t) return false;
        for (size_t i = 0; i < *cap; i++)
            if ((*tab)[i]) {
                size_t j = (*tab)[i] & (nc - 1);
                while (t[j]) j = (j + 1) & (nc - 1);
                t[j] = (*tab)[i];
            }
        free(*tab);
        *tab = t, *cap = nc;
    }
    size_t j = h & (*cap - 1);
    while ((*tab)[j]) {
        if ((*tab)[j] == h) return false;
        j = (j + 1) & (*cap - 1);
    }
    (*tab)[j] = h;
    (*cnt)++;
    return true;
}

static bool set_has(const uint64_t *tab, size_t cap, uint64_t h) {
    if (!cap) return false;
    for (size_t j = h & (cap - 1); tab[j]; j = (j + 1) & (cap - 1))
        if (tab[j] == h) return true;
    return false;
}

void shader_early_prepared(const ShaderRec *r) {
    if (!early_on()) return;
    uint64_t k = rec_key(r);
    pthread_mutex_lock(&boot_lock);
    set_add(&boot_tab, &boot_cap, &boot_cnt, k);
    pthread_mutex_unlock(&boot_lock);
}

// ------------------------------------------------------------------ the wanted table (worker thread only)
typedef struct {
    uint64_t hash;
    uint8_t *code;      // the shader's code (+ constants, zero padding): kept this run, or read from cache/shader_code
    ShaderBlob blob;
    bool disk_checked;  // cache/shader_code looked at for it already
    int *recs, nrecs, caprecs;  // the records that name it
} Want;
static Want *want_tab;
static size_t want_cap, want_cnt;
static ShaderRec *recs;
static uint8_t *rec_done;
static int nrecs, caprecs;
static int st_boot, st_built, st_failed, st_wanted_seen, st_stages;

static Want *want_get(uint64_t h) {
    if (!want_cap || !h) return NULL;
    for (size_t j = h & (want_cap - 1); want_tab[j].hash; j = (j + 1) & (want_cap - 1))
        if (want_tab[j].hash == h) return &want_tab[j];
    return NULL;
}

static Want *want_add(uint64_t h) {
    Want *w = want_get(h);
    if (w) return w;
    if (want_cnt * 2 >= want_cap) {
        size_t cap = want_cap ? want_cap * 2 : 1024;
        Want *t = calloc(cap, sizeof *t);
        if (!t) return NULL;
        for (size_t i = 0; i < want_cap; i++)
            if (want_tab[i].hash) {
                size_t j = want_tab[i].hash & (cap - 1);
                while (t[j].hash) j = (j + 1) & (cap - 1);
                t[j] = want_tab[i];
            }
        free(want_tab);
        want_tab = t, want_cap = cap;
    }
    size_t j = h & (want_cap - 1);
    while (want_tab[j].hash) j = (j + 1) & (want_cap - 1);
    want_tab[j].hash = h;
    want_cnt++;
    return &want_tab[j];
}

static void want_link(uint64_t h, int rec) {
    Want *w = want_add(h);
    if (!w) return;
    if (w->nrecs == w->caprecs) {
        int cap = w->caprecs ? w->caprecs * 2 : 4;
        int *t = realloc(w->recs, sizeof *t * (size_t)cap);
        if (!t) return;
        w->recs = t, w->caprecs = cap;
    }
    w->recs[w->nrecs++] = rec;
}

static void add_records(const char *text, uint64_t **seen, size_t *seen_cap, size_t *seen_cnt, int *count) {
    for (const char *p = text; p && *p;) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        char line[2048];
        ShaderRec r;
        if (n < sizeof line) {
            memcpy(line, p, n);
            line[n] = 0;
            if (shader_rec_parse(line, &r) && set_add(seen, seen_cap, seen_cnt, rec_key(&r))) {
                if (nrecs == caprecs) {
                    int cap = caprecs ? caprecs * 2 : 1024;
                    ShaderRec *t = realloc(recs, sizeof *t * (size_t)cap);
                    uint8_t *d = t ? realloc(rec_done, (size_t)cap) : NULL;
                    if (t) recs = t;
                    if (!t || !d) return;
                    rec_done = d, caprecs = cap;
                }
                int i = nrecs++;
                recs[i] = r;
                pthread_mutex_lock(&boot_lock);
                rec_done[i] = set_has(boot_tab, boot_cap, rec_key(&r));
                pthread_mutex_unlock(&boot_lock);
                st_boot += rec_done[i];
                if (!rec_done[i]) {  // (built at start-up: never wanted here)
                    want_link(r.vs, i);
                    if (r.kind == 'G' && r.fs != r.vs) want_link(r.fs, i);
                }
                (*count)++;
            }
        }
        p += n + (e != NULL);
    }
}

static void wanted_init(void) {
    shader_prep_lock();  // (after any start-up preparation: its records are known then)
    uint64_t *seen = NULL;
    size_t seen_cap = 0, seen_cnt = 0;
    int shipped = 0, own = 0;
    char *list = shader_prep_list_text();
    add_records(list, &seen, &seen_cap, &seen_cnt, &shipped);
    free(list);
    uint64_t g;
    char *mine = shader_seen_read(&g);  // (NULL when the player's own list is off)
    add_records(mine, &seen, &seen_cap, &seen_cnt, &own);
    free(mine);
    free(seen);
    shader_prep_unlock();
    LOG("[shader] early builds on: %d records (%d listed, %d seen before), %d built at start-up already, %zu shaders wanted\n",
        nrecs, shipped, own, st_boot, want_cnt);
}

// ------------------------------------------------------------------ building
static bool want_have(Want *w) {
    if (!w) return false;
    if (w->code) return true;
    if (!w->disk_checked) {  // (the player's own copy from an earlier run)
        w->disk_checked = true;
        ShaderBlob b;
        uint8_t *d = shader_code_read(w->hash, &b);
        if (d) w->code = d, w->blob = b;
    }
    return w->code != NULL;
}

static void build_record(int i) {
    if (rec_done[i]) return;
    const ShaderRec *r = &recs[i];
    Want *wv = want_get(r->vs), *wf = r->kind == 'G' ? want_get(r->fs) : wv;
    if (!want_have(wv) || !want_have(wf)) return;  // (the other shader comes later: built then)
    if (!renderer_prepare_begin()) return;          // (no GPU device: tried again with the next shader)
    rec_done[i] = 1;
    // a few builds at a time in the shared build queue: a draw's own build never waits behind a long line of these
    for (int k = 0; k < 2000 && renderer_prepare_pending() > 4; k++) {
        struct timespec ts = {0, 2000000};
        nanosleep(&ts, NULL);
    }
    shader_prep_lock();
    shader_prep_origin = 2;
    bool ok = renderer_prepare(r, &wv->blob, &wf->blob);
    shader_prep_origin = 0;
    shader_prep_unlock();
    if (ok) st_built++;
    else st_failed++;
}

typedef struct Job {
    struct Job *next;
    uint8_t *code;
    uint32_t len, const_offset, const_size;
    uint64_t ns, frame;
} Job;

static void job_run(Job *j) {
    uint64_t h = shader_code_hash(j->code, j->len);
    int times = shader_times_on();
    if (times) {
        made_put(h, j->ns, j->frame);
        if (times >= 2) shader_times_log("create frame %llu: shader %016llx, %u bytes\n", (unsigned long long)j->frame,
                                         (unsigned long long)h, j->len);
    }
    st_stages++;
    Want *w = early_on() ? want_get(h) : NULL;
    if (!w || w->code) { free(j->code); return; }  // (not wanted, or kept already)
    w->code = j->code;
    w->blob = (ShaderBlob){j->code, j->len, NULL, j->const_offset, j->const_size};
    w->disk_checked = true;
    st_wanted_seen++;
    if (shader_code_on()) {  // (the next start's preparation has it then; no-op when the file is there)
        NvnShaderStage s = {.code_addr = (uint64_t)(uintptr_t)j->code, .const_offset = j->const_offset, .const_size = j->const_size};
        shader_code_keep(&s);
    }
    for (int k = 0; k < w->nrecs; k++) build_record(w->recs[k]);
}

// ------------------------------------------------------------------ the queue
#define QUEUE_MAX_BYTES (64u << 20)  // (copies waiting; past this a copy is dropped: its draw builds it, as before)
static pthread_mutex_t q_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t q_cond = PTHREAD_COND_INITIALIZER;
static Job *q_head, *q_tail;
static size_t q_bytes;
static bool q_started;

static void *worker(void *arg) {
    (void)arg;
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
    if (early_on()) wanted_init();
    int last_built = 0, last_failed = 0, last_wanted = 0, last_stages = 0;
    for (;;) {
        pthread_mutex_lock(&q_lock);
        while (!q_head) {
            // (the queue ran dry: one line for what this batch - typically a loading screen's - did)
            if (early_on() && (st_built != last_built || st_failed != last_failed || st_wanted_seen != last_wanted)) {
                int done = 0;
                for (int i = 0; i < nrecs; i++) done += rec_done[i];
                LOG("[shader] early builds: %d shaders created, %d wanted, %d records built (%d failed); run: %d built, "
                    "%d of %d records still waiting for their shaders\n", st_stages - last_stages, st_wanted_seen - last_wanted,
                    st_built - last_built, st_failed - last_failed, st_built, nrecs - done, nrecs);
                last_built = st_built, last_failed = st_failed, last_wanted = st_wanted_seen, last_stages = st_stages;
            }
            pthread_cond_wait(&q_cond, &q_lock);
        }
        Job *j = q_head;
        q_head = j->next;
        if (!q_head) q_tail = NULL;
        q_bytes -= j->len;
        pthread_mutex_unlock(&q_lock);
        job_run(j);
        free(j);
    }
    return NULL;
}

void shader_early_stage(const NvnShaderStage *s) {
    int times = shader_times_on();
    if ((!early_on() && !times) || !s->code_addr || !s->const_offset) return;
    uint32_t len = s->const_offset + s->const_size;
    if (len < 4 || len > (16u << 20)) return;
    uint64_t t0 = plat_now_ns();
    pthread_mutex_lock(&q_lock);
    bool room = q_bytes + len <= QUEUE_MAX_BYTES;
    if (room) q_bytes += len;  // (reserved before the copy: the lock isn't held for it)
    pthread_mutex_unlock(&q_lock);
    if (!room) {
        static _Atomic int logged;
        if (!atomic_exchange(&logged, 1)) LOG("[shader] early builds: queue full, shaders dropped (built at their first draw)\n");
        return;
    }
    Job *j = malloc(sizeof *j);
    uint8_t *d = malloc((size_t)len + 0x100);  // (zero padding past the constants, as the preparation's copies)
    if (!j || !d) {
        free(j), free(d);
        pthread_mutex_lock(&q_lock);
        q_bytes -= len;
        pthread_mutex_unlock(&q_lock);
        return;
    }
    memcpy(d, (const void *)(uintptr_t)s->code_addr, len);
    memset(d + len, 0, 0x100);
    *j = (Job){NULL, d, len, s->const_offset, s->const_size, t0, renderer_present_count()};
    pthread_mutex_lock(&q_lock);
    if (q_tail) q_tail->next = j;
    else q_head = j;
    q_tail = j;
    if (!q_started) {
        q_started = true;
        pthread_t t;
        if (pthread_create(&t, NULL, worker, NULL) == 0) pthread_detach(t);
    }
    pthread_cond_signal(&q_cond);
    pthread_mutex_unlock(&q_lock);
    if (times) {
        atomic_fetch_add(&made_n, 1);
        atomic_fetch_add(&made_bytes, len);
        atomic_fetch_add(&made_copy_ns, plat_now_ns() - t0);
    }
}
