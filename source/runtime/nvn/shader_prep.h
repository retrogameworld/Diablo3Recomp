// Shader preparation (first launch): the game's shader variants are translated, compiled and built into pipelines
// before the game starts, so a first visit anywhere has no compile hitch or pop-in. The approach follows
// SuperMarioWonderRecomp's ahead-of-time shaders (github.com/BelmanteGu/SuperMarioWonderRecomp).
//
// What ships is only a list of variant records (runtime/nvn/shader_variants.txt): pipeline / compute state in NVN terms
// (formats, vertex layout, blend state, ...) plus each shader's identity as a one-way hash of its code bytes. No
// shader code ships in any form: the code is found by that hash in the player's own game files (the BNSH shader
// containers in the romfs' shader archives, effects and UI archives, and in the main module's data), and each backend
// builds the variants on the player's machine through the same code its draws use. The objects are kept for the game,
// which finds them by content at first use (code addresses differ from run to run). Anything the list misses still
// compiles at first use (asynchronously, as before) and is logged as a first visit.
//
// The start screen runs it once the game files are set up or updated (runtime/ui/launcher.mm: a progress bar and
// Skip), and on every later start in the background (warm system shader caches: well under a second here); a PLAY
// before that is done shows the same bar. One run at a time. Later
// (phase 2): a Metal binary archive and periodic Vulkan pipeline cache saves (renderer_prepare_end), and a tag that
// invalidates them when the translator changes.
//
// LARECOMP_RECORD_KEYS=<file> (dev): every program / pipeline / compute variant the game builds is appended to <file>
// (one line each, deduplicated), e.g. during a shader tour (LARECOMP_SHADER_TOUR, runtime/ui/shader_tour.mm). Diablo
// III ships its own list, runtime/nvn/shader_variants_d3.txt (same format), made the same way from hidden test tours;
// LARECOMP_SHADER_LIST=<file> tries a list without a rebuild.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { SR_FLIP_Y = 1, SR_DEPTH_MINUS_ONE = 2, SR_FLIP_X = 4 };

typedef struct {
    char kind;               // 'G' graphics pipeline, 'C' compute program
    uint64_t vs, fs;         // code hashes (shader_code_hash); compute: vs
    uint8_t flags;           // SR_*: lower-left window origin, NVN depth mode [-1, 1], mirrored composite
    uint8_t nattrib, nstream, ncolor;
    uint32_t attrib[16];     // NVN vertex attribute state: format | stream << 8 | offset << 13
    uint32_t stream[16][2];  // vertex stream stride, divisor
    uint32_t color[8];       // render target texture formats (0: no target)
    uint32_t cview[8];       // render target view formats (0: the texture's own)
    uint32_t depth;          // depth / stencil target format (0: none)
    uint32_t samples;        // samples of the targets (1: single-sampled)
    uint32_t channel_mask;   // color write masks, 4 bits per target
    uint8_t blend_on;        // blending enabled, 1 bit per target
    uint8_t blend[8][8];     // NVN blend state per target (zero where blending is off)
    uint8_t a2c;             // alpha to coverage
    uint8_t topo;            // primitive class: 0 points, 1 lines, 2 triangles
    uint8_t poly_fill;       // filled polygons (0: lines)
    uint32_t local[3];       // compute: local size
} ShaderRec;

// The record's text form (one line, no newline) and back
void shader_rec_format(const ShaderRec *r, char *out, size_t n);
bool shader_rec_parse(const char *line, ShaderRec *r);

// One-way hash of a shader's code bytes: what identifies a shader in the records
uint64_t shader_code_hash(const uint8_t *code, size_t n);
struct NvnShaderStage;
uint64_t shader_stage_hash(const struct NvnShaderStage *s);  // its code up to the end of its constants; 0: unknown
uint8_t shader_topo_class(uint32_t mode);                     // NVN draw mode -> ShaderRec.topo

// Stale-program detector. The in-process program and compute lookups are keyed by guest code address; a hit is not
// otherwise checked against the code. Each program keeps a fingerprint of the code it was built from (its full hash,
// taken once, plus its length and a few sampled words); every bind compares only the length and the sampled words.
// A mismatch logs "[shader] stale program: ..." (16 lines at most) and stops checking that fingerprint. Detection
// only: the program returned is unchanged.
typedef struct ShaderFp {
    uint64_t hash;   // shader_stage_hash when taken
    uint32_t len;    // bytes hashed (code up to the end of its constants)
    uint32_t w[4];   // sampled words
    uint8_t state;   // 0 not taken, 1 checking, 2 off (no constants to bound the code, or already reported)
} ShaderFp;
// Takes the fingerprint on first use, compares it after that. stage: "vs", "fs", "cs" (for the log)
void shader_fp_check(ShaderFp *fp, const struct NvnShaderStage *s, const char *stage);

// (LARECOMP_RECORD_KEYS, the player's own list) note a variant the game builds; cheap when recording is off
bool shader_rec_recording(void);
void shader_rec_note(const ShaderRec *r);

// ---- the player's own list (runtime/nvn/shader_seen.c): cache/shader_seen.txt in the data folder, in the shipped
// list's format. Every variant the game builds that the shipped list doesn't have is added (queued by
// shader_rec_note, written by a background thread in batches and at exit; at most 20000 records), and the next
// preparation does them after the shipped list ("[shader] prepared N + M seen before"), so a shader met once is
// ready from the second run on. LARECOMP_SHADER_SEEN=0 turns it off (nothing recorded, nothing prepared from it).
bool shader_seen_on(void);
void shader_seen_note(const ShaderRec *r);
bool shader_seen_shipped(const char *line);  // the record (its text form) is in the shipped list
// (preparation) the file's text (NULL: none) and the game id in its header (0: none)
char *shader_seen_read(uint64_t *file_game);
// (preparation) game: the id of the game files' shaders; keep (not NULL: the file was of another game): the records
// whose shaders this game has, to replace the file's records with
void shader_seen_prep_done(uint64_t game, const char *keep);
const char *shader_prep_shipped_list(void);  // the shipped list's text

// ---- the player's own shader copies (Diablo III: its shaders aren't in BNSH containers the index reads): each shader
// the game builds is kept in cache/shader_code/<hash>.bin on this machine (the cache folder is never shared), and the
// next preparation takes a record's code from there when the game files' index hasn't got it. Cheap after the first
// call per shader. LARECOMP_SHADER_CODE=0 off (=1 on for any game).
void shader_code_keep(const struct NvnShaderStage *s);

// First visits: a program / pipeline / compute program the game had to build itself (preparation didn't cover it).
// what: "program", "pipeline", "compute"; a, b: its shaders' hashes; id: what it is (logged once per process)
void shader_first_visit(const char *what, uint64_t a, uint64_t b, uint64_t id);

// ---- preparation
// Shader code found in the game files for a record's hash
typedef struct {
    const uint8_t *code;     // the stage's code (graphics: with the 0x30-byte NVN header and the program header)
    uint32_t size;           // bytes up to the end of its constants
    const uint8_t *control;  // its control section (NULL: not needed - the record holds the compute local size)
    uint32_t const_offset, const_size;
} ShaderBlob;

// Backend (runtime/nvn/renderer.m, runtime/nvn/vulkan/exec.c): build what the record describes through the draw
// path's own code and keep it for the game. Called one at a time (shader_prep_lock): by the start-up preparation
// before the game runs, and (Diablo III; on Metal only with LARECOMP_SHADER_EARLY=1) by the early builds while it
// runs - the objects go into the prepared tables, which the draw path reads under their lock. Builds may finish
// later (renderer_prepare_pending). false: not built (the backend can't, or the translation failed).
bool renderer_prepare_begin(void);
bool renderer_prepare(const ShaderRec *r, const ShaderBlob *vs, const ShaderBlob *fs);
int renderer_prepare_pending(void);
void renderer_prepare_end(void);  // all builds done (e.g. keep the pipeline cache)

// Prepares every record of the shipped list (LARECOMP_SHADER_LIST=<file>: that list instead) from the game files in
// romfs (the extracted romfs folder), then the player's own list (shader_seen_*). progress(done, total) is called now
// and then; *cancel (any thread) stops it early (builds already started finish in the background). Logs
// "[shader] prepared N + M seen before, not found K". Returns false
// when it couldn't start (no list, no GPU device).
bool shader_prep_run(const char *romfs, void (*progress)(int done, int total), const volatile int *cancel);
// (LARECOMP_SHADER_PREP=1, tests) the same at game start, before the game's first frame: runtime/nvn/objects.c
void shader_prep_boot(const char *romfs);

// The variant list preparation uses (malloc'd text): LARECOMP_SHADER_LIST=<file> if set, else the shipped one
// (Diablo III: runtime/nvn/shader_variants_d3.txt, other games: runtime/nvn/shader_variants.txt). NULL: none.
char *shader_prep_list_text(void);
// (shader_early.c) one preparation at a time: shader_prep_run and the early builds below
void shader_prep_lock(void);
void shader_prep_unlock(void);
// A record's code from cache/shader_code (NULL: not there, or LARECOMP_SHADER_CODE off); the caller frees it
uint8_t *shader_code_read(uint64_t hash, ShaderBlob *b);
bool shader_code_on(void);

// ---- the "cold player" switch (measurements): LARECOMP_SHADER_COLD=1 ignores every shader cache of this machine
// without deleting or writing any: no shader_seen.txt, no cache/shader_code, no start-up preparation, no SPIR-V cache,
// no cache/vk_pipelines.bin (neither loaded nor saved). =2 also makes every pipeline new to the GPU driver's own
// cache (Vulkan: a per-run specialization constant no shader reads). The shipped list and the early builds below
// still work (from the code the game hands over in this run).
int shader_cold(void);  // 0 off, 1, 2

// ---- builds at program creation (Diablo III; runtime/nvn/shader_early.c)
// Diablo III makes one NVN program per shader stage when a shader definition loads (mostly behind loading screens),
// long before the first draw. objects.c set_shaders hands each stage here: its code (up to the end of its constants)
// is copied on the game thread - nothing else happens there - and a low-priority worker hashes the copy. A shader
// some variant record wants (the shipped list + the player's own shader_seen.txt) is kept (cache/shader_code too), and
// each record whose shaders are all there now is built through renderer_prepare, so the first draw finds the program
// and the pipeline ready (or still building: it waits as before, exec.c wait_program). Records the start-up
// preparation built already are skipped. LARECOMP_SHADER_EARLY=0: off (as before; on Metal off unless =1).
void shader_early_stage(const struct NvnShaderStage *s);
void shader_early_prepared(const ShaderRec *r);  // (shader_prep.c) a record the start-up preparation built
// (renderer_prepare) who is preparing, for the measurement lines: 0 a draw, 1 start-up preparation, 2 early build
extern __thread int shader_prep_origin;

// ---- shader stutter measurements: LARECOMP_SHADER_TIMES=1 (off by default) logs "[stutter]" lines:
//   - per frame in which the game created shaders: how many, their bytes, the game thread's copy time;
//   - per program the first draw needs: where it came from (start-up / early / built now) and how long before the
//     draw its shaders were created;
//   - per program built: translate / SPIR-V (how many from the SPIR-V cache) / module ms; per pipeline: create ms
//     and whether the driver's cache had it;
//   - per frame in which the render thread waited for a program or a pipeline still building: how long.
// =2 also logs every shader stage the game creates (hash, bytes). At most 20000 lines.
int shader_times_on(void);
void shader_times_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
const char *shader_origin_name(int origin);
void shader_times_wait(int pipeline, uint64_t ns);  // the render thread waited ns for a program (0) / pipeline (1)
void shader_times_frame(void);                      // (slowframe.c, every present) the frame's lines
// (times on) when the game created the shader with this hash: ns (plat_now_ns) and frame; false: not seen
bool shader_times_created(uint64_t hash, uint64_t *ns, uint64_t *frame);

// ---- the shader caches' tag (Metal binary archive, Vulkan pipeline cache): this build, the translator, the prepared
// objects' format and the GPU / driver; a cache with another tag is discarded (rebuilt as the game runs)
#define SHADER_CACHE_VERSION 1  // (bump when what goes into the caches changes meaning)
void shader_cache_tag(char *out, size_t n, const char *gpu);       // gpu: device name, driver / OS version
bool shader_cache_tag_ok(const char *tag_path, const char *tag);   // the cache's tag file says tag
void shader_cache_tag_write(const char *tag_path, const char *tag);  // (written atomically)
bool shader_cache_write(const char *path, const void *data, size_t n);  // temp file + rename: never half-written
