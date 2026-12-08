// (Diablo III, Video tab) Picture looks: idea from NSD3Recomp, own code. GPL-2.0 (as the rest of this project).
//
// One extra full-screen pass over the finished 3D picture, just before the game copies it into the window image (its
// upscale composite, which exec.c recognises in its mirror-mode block). The HUD is drawn after that copy, so it is never
// touched. The picture there is the game's FXAA result at the render scale, whatever its shape (W x 900 wide base: hle/
// widescreen.c), so everything below works from the actual image sizes. Its used part is the top-left corner: the
// render scale (our Dynamic resolution) times the part the game drew the scene into - the game can draw the world into
// part of its targets (a 1120x630 viewport of 1600x900 in a laptop frame dump, work\gtao\g2_draws.txt; its post effects
// and FXAA keep that part and the composite stretches it). That part comes from the scene capture below; without one
// (menus) the whole picture is used.
//
// The scene capture: the ambient occlusion hook (exec.c gtao_draw_hook -> looks_scene) once a frame when the world's
// opaque part is done: the scene colour + depth images, the camera and the scene draws' viewport. exec.c runs that hook
// while any look is on (looks_need_scene), with ambient occlusion on or off.
//
// The pass: the picture's used part is copied to an image of ours (the pass reads one picture and writes the other),
// then one fragment pass writes it back, in this order:
//   distance fog -> depth outlines -> colour look (strength mixes with the original) -> vignette -> film grain.
// Fog and outlines come before the colour look so that a black-and-white or sepia look also turns the fog and the lines
// black-and-white or sepia. Fog and outlines need this frame's scene capture; without it (menus, a frame where no
// camera was found) they are left out and the rest still runs.
//   - Distance fog: from the view distance relative to the distance at the middle of the picture (where the hero
//     stands), so it starts behind the hero and needs no world units; the far plane (nothing drawn) is left alone.
//   - Depth outlines: the Laplacian of 1 / distance (zero on any flat surface, whatever its slant), relative to the
//     pixel's own 1 / distance; only the nearer side of a jump is darkened, so the line sits on the object's rim. Line
//     width: 1 px per 1080 lines of the depth image (2 px at 4K).
//   - Vignette: radial, measured on the height with the width counted up to 16:9 (wider pictures: the same falloff
//     stretched to their sides, so ultrawide edges darken as much as 16:9 ones).
//   - Grain: a hash of the pixel cell and the frame, cell = 1 px per 1080 lines (the same look at any resolution),
//     weighted to the mid-tones.
// Cost: one copy and one pass, 1 colour read + up to 6 depth reads per pixel (depth reads only with fog / outlines),
// plus the capture hook's few checks per draw on the CPU. All off: looks_active() is false and nothing runs, nothing is
// allocated, and the ambient occlusion hook doesn't run for us.
//
// Settings (settings.h): d3_look 0-7 (off, vivid, gritty, noir, sepia, warm, cold, bleach bypass), d3_look_strength
// 0-100, d3_vignette / d3_grain / d3_fog / d3_depth_lines 0-100. Tests (override the settings, read once):
// D3_LOOK, D3_LOOK_STRENGTH, D3_VIGNETTE, D3_GRAIN, D3_FOG, D3_DEPTH_LINES (same ranges), D3_FOG_COLOR=r,g,b (0-1),
// D3_LOOKS_FROM=<frame> (on from that presented frame: before / after shots in one run), D3_LOOKS_LOG=1.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "looks.h"
#include "vk.h"
#include "record.h"
#include "../../settings.h"
#include "../../game_addresses.h"

extern uint64_t renderer_exec_frame(void);
extern uint64_t renderer_present_count(void);
void renderer_texture_scale(NvnTexture *t, float *sx, float *sy);

// ---------------------------------------------------------------- settings (+ test overrides)
typedef struct { int look, strength, vignette, grain, fog, lines; } LookSet;

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static void look_values(LookSet *s) {
    static int env[6] = {-2};
    static const char *const names[6] = {"D3_LOOK", "D3_LOOK_STRENGTH", "D3_VIGNETTE", "D3_GRAIN", "D3_FOG", "D3_DEPTH_LINES"};
    if (env[0] == -2)
        for (int i = 0; i < 6; i++) {
            const char *e = getenv(names[i]);
            env[i] = e && *e ? clampi(atoi(e), 0, i ? 100 : 7) : -1;
        }
    s->look = clampi(env[0] >= 0 ? env[0] : g_settings.d3_look, 0, 7);
    s->strength = clampi(env[1] >= 0 ? env[1] : g_settings.d3_look_strength, 0, 100);
    s->vignette = clampi(env[2] >= 0 ? env[2] : g_settings.d3_vignette, 0, 100);
    s->grain = clampi(env[3] >= 0 ? env[3] : g_settings.d3_grain, 0, 100);
    s->fog = clampi(env[4] >= 0 ? env[4] : g_settings.d3_fog, 0, 100);
    s->lines = clampi(env[5] >= 0 ? env[5] : g_settings.d3_depth_lines, 0, 100);
    if (!s->strength) s->look = 0;
}

static bool looks_from_ok(void) {
    static long from = -1;
    if (from < 0) from = getenv("D3_LOOKS_FROM") ? atol(getenv("D3_LOOKS_FROM")) : 0;
    return !from || renderer_present_count() >= (uint64_t)from;
}

static bool look_any(const LookSet *s) { return s->look || s->vignette || s->grain || s->fog || s->lines; }

bool looks_active(void) {
    if (!game_is_d3()) return false;
    LookSet s;
    look_values(&s);
    return look_any(&s) && looks_from_ok();
}

bool looks_need_scene(void) { return looks_active(); }

// ---------------------------------------------------------------- the scene capture (exec.c gtao_draw_hook)
static struct {
    NvnTexture *color, *depth;
    float proj[4], vp[2];
    uint64_t frame;
} scn = {.frame = ~0ull};

void looks_scene(NvnTexture *color, NvnTexture *depth, const float proj[4], float vp_w, float vp_h, uint64_t frame) {
    scn.color = color;
    scn.depth = depth;
    memcpy(scn.proj, proj, sizeof scn.proj);
    scn.vp[0] = vp_w, scn.vp[1] = vp_h;
    scn.frame = frame;
}

// ---------------------------------------------------------------- the shader
// pc.proj = (P00, P11, A, B): 1 / distance = (depth - A) / B. pc.size = (picture contents w, h, depth contents w, h).
// pc.amt = (look strength, vignette, grain, fog) 0..1. pc.amt2 = (outlines 0..1, line width in depth pixels, grain
// cell in pixels, vignette width factor). pc.fogc = fog colour. pc.mode = (look 0-7, flags: 1 depth usable, 2 the
// picture is sRGB (reads come linear: worked on gamma-encoded, as the other formats), frame seed, 0).
static const char LOOKS_FS[] =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform sampler2D pic;\n"
    "layout(set = 0, binding = 1) uniform sampler2D dep;\n"
    "layout(push_constant) uniform P { vec4 proj; vec4 size; vec4 amt; vec4 amt2; vec4 fogc; ivec4 mode; } pc;\n"
    "layout(location = 0) out vec4 o;\n"
    "float lum(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }\n"
    "float inv_dist(ivec2 p) {\n"  // 1 / view distance: linear across the screen on any flat surface
    "  p = clamp(p, ivec2(0), ivec2(pc.size.zw) - 1);\n"
    "  return (texelFetch(dep, p, 0).r - pc.proj.z) / pc.proj.w;\n"
    "}\n"
    "vec3 grade(vec3 c, int k) {\n"
    "  float l = lum(c);\n"
    "  if (k == 1) {\n"  // vivid: more colour, a little more contrast
    "    c = mix(vec3(l), c, 1.3);\n"
    "    c = (c - 0.5) * 1.08 + 0.5;\n"
    "  } else if (k == 2) {\n"  // gritty: less colour, hard contrast, deep blacks, an olive cast
    "    c = mix(vec3(l), c, 0.75);\n"
    "    c = (c - 0.5) * 1.2 + 0.5;\n"
    "    c = max(c - 0.04, 0.0) / 0.96;\n"
    "    c *= vec3(1.02, 1.03, 0.90);\n"
    "  } else if (k == 3) {\n"  // noir: black and white, more contrast
    "    c = vec3((l - 0.5) * 1.25 + 0.5);\n"
    "  } else if (k == 4) {\n"  // sepia
    "    c = vec3(dot(c, vec3(0.393, 0.769, 0.189)), dot(c, vec3(0.349, 0.686, 0.168)), dot(c, vec3(0.272, 0.534, 0.131)));\n"
    "  } else if (k == 5) {\n"  // warm
    "    c *= vec3(1.08, 1.0, 0.90);\n"
    "  } else if (k == 6) {\n"  // cold
    "    c *= vec3(0.92, 1.0, 1.10);\n"
    "  } else if (k == 7) {\n"  // bleach bypass: the picture laid over its own grey (multiply in the darks, screen
    "    vec3 dark = 2.0 * c * l;\n"  // in the lights): silvery, low colour, hard
    "    vec3 light = 1.0 - 2.0 * (1.0 - c) * (1.0 - l);\n"
    "    c = mix(dark, light, clamp((l - 0.45) * 10.0, 0.0, 1.0));\n"
    "  }\n"
    "  return clamp(c, 0.0, 1.0);\n"
    "}\n"
    "uint hash3(uvec3 v) {\n"
    "  uint h = v.x * 0x8da6b343u ^ v.y * 0xd8163841u ^ v.z * 0xcb1ab31fu;\n"
    "  h ^= h >> 16; h *= 0x7feb352du; h ^= h >> 15; h *= 0x846ca68bu; h ^= h >> 16;\n"
    "  return h;\n"
    "}\n"
    "void main() {\n"
    "  ivec2 pix = ivec2(gl_FragCoord.xy);\n"
    "  vec4 src = texelFetch(pic, pix, 0);\n"
    "  vec3 c = src.rgb;\n"
    "  bool srgb = (pc.mode.y & 2) != 0;\n"
    "  if (srgb) c = pow(max(c, 0.0), vec3(1.0 / 2.2));\n"
    "  vec2 uv = (vec2(pix) + 0.5) / pc.size.xy;\n"
    "  if ((pc.mode.y & 1) != 0) {\n"
    "    ivec2 dp = ivec2(uv * pc.size.zw);\n"
    "    float wc = inv_dist(dp);\n"
    "    float wfar = (1.0 - pc.proj.z) / pc.proj.w;\n"
    "    if (pc.amt.w > 0.0 && wc > wfar * 1.001) {\n"  // fog: from the hero's distance on (the middle of the picture)
    "      float wref = inv_dist(ivec2(pc.size.zw * 0.5));\n"
    "      float t = max(wref / max(wc, 1e-7) - 1.0, 0.0);\n"
    "      c = mix(c, pc.fogc.rgb, (1.0 - exp(-2.5 * t)) * pc.amt.w * 0.85);\n"
    "    }\n"
    "    if (pc.amt2.x > 0.0) {\n"  // outlines: > 0 on the nearer side of a jump in distance
    "      int k = int(pc.amt2.y);\n"
    "      float s = inv_dist(dp + ivec2(-k, 0)) + inv_dist(dp + ivec2(k, 0)) + inv_dist(dp + ivec2(0, -k)) + inv_dist(dp + ivec2(0, k));\n"
    "      float rel = (4.0 * wc - s) / max(wc, 1e-7);\n"
    "      c *= 1.0 - smoothstep(0.02, 0.08, rel) * pc.amt2.x * 0.85;\n"
    "    }\n"
    "  }\n"
    "  if (pc.mode.x > 0) c = mix(c, grade(c, pc.mode.x), pc.amt.x);\n"
    "  if (pc.amt.y > 0.0) {\n"
    "    vec2 v = uv - 0.5;\n"
    "    v.x *= pc.amt2.w;\n"
    "    c *= 1.0 - smoothstep(0.45, 1.1, length(v)) * pc.amt.y * 0.75;\n"
    "  }\n"
    "  if (pc.amt.z > 0.0) {\n"
    "    uvec2 cell = uvec2(pix) / uint(pc.amt2.z);\n"
    "    float n = float(hash3(uvec3(cell, uint(pc.mode.z))) & 0xffffu) * (1.0 / 65535.0) - 0.5;\n"
    "    float l = clamp(lum(c), 0.0, 1.0);\n"
    "    c += n * pc.amt.z * 0.16 * (0.25 + 3.0 * l * (1.0 - l));\n"
    "  }\n"
    "  c = clamp(c, 0.0, 1.0);\n"
    "  if (srgb) c = pow(c, vec3(2.2));\n"
    "  o = vec4(c, src.a);\n"
    "}\n";

typedef struct { float proj[4], size[4], amt[4], amt2[4], fogc[4]; int32_t mode[4]; } LooksPC;
_Static_assert(sizeof(LooksPC) == 96, "looks push constants: 96 bytes (Vulkan guarantees 128)");

// ---------------------------------------------------------------- pipeline (own layout: picture + depth, 96 bytes)
static VkPipelineLayout lk_layout;
static VkDescriptorSetLayout lk_set_layout;
static VkShaderModule lk_fs;
static bool lk_broken;  // (the shader didn't compile: looks stay off, logged once)

static bool lk_init(void) {
    if (lk_layout) return true;
    if (lk_broken) return false;
    lk_fs = vk_compile_glsl(LOOKS_FS, STAGE_FRAGMENT, "looks.frag");
    if (!lk_fs) {
        lk_broken = true;
        LOG("[looks] shader failed to compile: picture looks off\n");
        return false;
    }
    VkDescriptorSetLayoutBinding b[2];
    for (uint32_t i = 0; i < 2; i++)
        b[i] = (VkDescriptorSetLayoutBinding){i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = b};
    VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &lk_set_layout));
    VkPushConstantRange r = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(LooksPC)};
    VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &lk_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &r};
    VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &lk_layout));
    return true;
}

// The pass's pipeline for a picture format (a fullscreen triangle: shaders.c's post.vert; no blending)
static VkPipeline lk_pipeline(VkFormat fmt) {
    static struct { VkFormat f; VkPipeline p; } cache[8];
    int slot = 0;
    for (; slot < 8 && cache[slot].p; slot++) if (cache[slot].f == fmt) return cache[slot].p;
    if (slot == 8 || !lk_init()) return VK_NULL_HANDLE;  // (8 picture formats: never, in practice)
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("post.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = lk_fs, .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
                                              .pAttachments = &cba};
    // (as exec.c fullscreen_vertex_dyn: with dynamic vertex input on, an AMD driver drew nothing from a pipeline with
    // fixed vertex input - the triangle has no attributes, so the dynamic layout is empty)
    VkDynamicState dyn[3] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_VERTEX_INPUT_EXT};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = g_vk.vids ? 3 : 2, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                        .pColorAttachmentFormats = &fmt};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = lk_layout};
    VkPipeline p;
    if (vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p) != VK_SUCCESS) {
        LOG("[looks] pipeline for format %d failed\n", fmt);
        return VK_NULL_HANDLE;
    }
    cache[slot].f = fmt, cache[slot].p = p;
    return p;
}

// ---------------------------------------------------------------- the copy of the picture
// Kept until the picture's size or format changes; the whole image's size, so Dynamic resolution never reallocates it.
static TexBackend *lk_copy_image(VkCommandBuffer cb, VkFormat f, uint32_t w, uint32_t h) {
    static TexBackend img;
    TexBackend *d = &img;
    if (d->image && (d->width != w || d->height != h || d->format != f)) {
        vk_views_forget(d);
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                                .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL) != VK_SUCCESS) {
            d->image = VK_NULL_HANDLE;
            d->mem = VK_NULL_HANDLE;
            return NULL;
        }
        d->format = f; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(cb, d->image, d->aspect);
        LOG("[looks] picture copy %ux%u format %d\n", w, h, f);
    }
    return d;
}

static bool fmt_usable(VkFormat f) {  // the picture can be drawn into and sampled
    static struct { VkFormat f; bool ok; } known[4];
    static int n;
    for (int i = 0; i < n; i++) if (known[i].f == f) return known[i].ok;
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(g_vk.phys, f, &fp);
    VkFormatFeatureFlags need = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    bool ok = (fp.optimalTilingFeatures & need) == need;
    if (n < 4) known[n].f = f, known[n++].ok = ok;
    if (!ok) LOG("[looks] picture format %d can't be drawn into: looks skipped\n", f);
    return ok;
}

static bool fmt_srgb(VkFormat f) {
    return f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_B8G8R8A8_SRGB || f == VK_FORMAT_A8B8G8R8_SRGB_PACK32;
}

static uint32_t clampu(long v, uint32_t hi) { return v < 1 ? 1 : (uint32_t)v > hi ? hi : (uint32_t)v; }

// ---------------------------------------------------------------- the pass
bool looks_apply(NvnTexture *src) {
    if (!src || !game_is_d3()) return false;
    LookSet s;
    look_values(&s);
    if (!look_any(&s) || !looks_from_ok()) return false;
    TexBackend *cbk = (TexBackend *)src->backend;
    if (!cbk || !cbk->image || cbk->samples != 1 || !(cbk->aspect & VK_IMAGE_ASPECT_COLOR_BIT)) return false;
    uint64_t frame = renderer_exec_frame();
    static uint64_t last_frame = ~0ull;
    static NvnTexture *last_src;
    if (frame == last_frame && src == last_src) return false;  // (a second composite of the same picture: done already)
    if (!fmt_usable(cbk->format)) return false;
    // (the picture's used part: its guest size at the render scale - our Dynamic resolution: the top-left part - times
    // the part of its scene image the game drew the world into this frame)
    bool have_scene = scn.frame == frame && scn.color && scn.color->width && scn.color->height;
    float fx = 1, fy = 1;
    if (have_scene && scn.vp[0] > 0 && scn.vp[1] > 0) {
        fx = scn.vp[0] / (float)scn.color->width, fy = scn.vp[1] / (float)scn.color->height;
        if (fx > 1) fx = 1;
        if (fy > 1) fy = 1;
    }
    float sx = 1, sy = 1;
    renderer_texture_scale(src, &sx, &sy);
    uint32_t cw = clampu(lroundf(src->width * sx * fx), cbk->width), ch = clampu(lroundf(src->height * sy * fy), cbk->height);
    if (cw < 16 || ch < 16) return false;
    // depth: this frame's scene capture, if fog or outlines are on
    TexBackend *dbk = NULL;
    uint32_t dw = 0, dh = 0;
    if ((s.fog || s.lines) && have_scene && scn.depth && scn.proj[2] > 1.0f && scn.proj[3] < 0.0f) {
        dbk = (TexBackend *)scn.depth->backend;
        if (dbk && dbk->image && dbk->samples == 1 && (dbk->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) {
            float dsx = 1, dsy = 1;
            renderer_texture_scale(scn.depth, &dsx, &dsy);
            dw = scn.vp[0] > 0 ? clampu(lroundf(scn.vp[0] * dsx), dbk->width) : dbk->width;
            dh = scn.vp[1] > 0 ? clampu(lroundf(scn.vp[1] * dsy), dbk->height) : dbk->height;
            if (dw < 16 || dh < 16) dbk = NULL;
        } else {
            dbk = NULL;
        }
    }
    if (!dbk && !s.look && !s.vignette && !s.grain) return false;  // (only depth looks, and no depth this frame)
    VkPipeline pipe = lk_pipeline(cbk->format);  // (before any rendering begins, as exec.c's post passes)
    if (!pipe) return false;
    last_frame = frame, last_src = src;

    // (from here on true: the game's render pass is ended and commands may be recorded, so the caller forgets its state)
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    TexBackend *tmp = lk_copy_image(cb, cbk->format, cbk->width, cbk->height);
    if (!tmp) return true;
    static const VkComponentMapping id = {0};
    VkImageView tv = vk_image_view(tmp, VK_IMAGE_VIEW_TYPE_2D, tmp->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView cv = vk_image_view(cbk, VK_IMAGE_VIEW_TYPE_2D, cbk->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView dv = dbk ? vk_image_view(dbk, VK_IMAGE_VIEW_TYPE_2D, dbk->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_DEPTH_BIT) : VK_NULL_HANDLE;
    if (!tv || !cv) return true;
    if (!dv) dbk = NULL;

    // 1. the picture's contents -> the copy
    vk_full_barrier(cb);
    VkImageCopy rg = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                      .extent = {cw, ch, 1}};
    rec_CmdCopyImage(cb, cbk->image, VK_IMAGE_LAYOUT_GENERAL, tmp->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
    vk_full_barrier(cb);

    // 2. the copy (+ depth) -> the picture's contents
    LooksPC pc = {0};
    memcpy(pc.proj, scn.proj, sizeof pc.proj);
    pc.size[0] = (float)cw, pc.size[1] = (float)ch, pc.size[2] = (float)(dbk ? dw : 1), pc.size[3] = (float)(dbk ? dh : 1);
    pc.amt[0] = s.look ? s.strength / 100.0f : 0, pc.amt[1] = s.vignette / 100.0f, pc.amt[2] = s.grain / 100.0f;
    pc.amt[3] = dbk ? s.fog / 100.0f : 0;
    pc.amt2[0] = dbk ? s.lines / 100.0f : 0;
    pc.amt2[1] = (float)(dh >= 1620 ? lroundf(dh / 1080.0f) : 1);  // (line width in depth pixels: 2 from 1620 lines)
    pc.amt2[2] = (float)(ch >= 1620 ? lroundf(ch / 1080.0f) : 1);  // (grain cell)
    float asp = (float)cw / (float)ch;
    pc.amt2[3] = asp < 16.0f / 9.0f ? asp : 16.0f / 9.0f;
    static float fogc[3] = {-1};
    if (fogc[0] < 0) {
        fogc[0] = 0.36f, fogc[1] = 0.38f, fogc[2] = 0.42f;  // (a dusky blue-grey; the colour look tints it with the rest)
        const char *e = getenv("D3_FOG_COLOR");
        float r, g, b;
        if (e && sscanf(e, "%f,%f,%f", &r, &g, &b) == 3) fogc[0] = r, fogc[1] = g, fogc[2] = b;
    }
    pc.fogc[0] = fogc[0], pc.fogc[1] = fogc[1], pc.fogc[2] = fogc[2];
    pc.mode[0] = s.look;
    pc.mode[1] = (dbk ? 1 : 0) | (fmt_srgb(cbk->format) ? 2 : 0);
    pc.mode[2] = (int32_t)(frame & 0x3fffffff);

    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = cv,
                                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {cw, ch}},
                          .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca};
    rec_CmdBeginRendering(cb, &ri);
    VkDescriptorSet ds = vk_alloc_set(lk_set_layout);
    VkDescriptorImageInfo ii[2] = {{vk_default_sampler(false), tv, VK_IMAGE_LAYOUT_GENERAL},
                                   {vk_default_sampler(false), dbk ? dv : tv, VK_IMAGE_LAYOUT_GENERAL}};  // (no depth: unused)
    VkWriteDescriptorSet w[2];
    for (int i = 0; i < 2; i++)
        w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = (uint32_t)i,
                                      .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                      .pImageInfo = &ii[i]};
    rec_UpdateDescriptorSets(2, w);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, lk_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)cbk->width, (float)cbk->height, 0, 1};  // (the whole image: gl_FragCoord is the pixel)
    VkRect2D sc = {{0, 0}, {cw, ch}};
    rec_CmdSetViewport(cb, 0, 1, &vp);
    rec_CmdSetScissor(cb, 0, 1, &sc);
    rec_CmdPushConstants(cb, lk_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc);
    if (g_vk.vids) {
        VkVertexInputBindingDescription2EXT b = {.sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT};
        VkVertexInputAttributeDescription2EXT a = {.sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT};
        rec_CmdSetVertexInputEXT(cb, 0, &b, 0, &a);
    }
    rec_CmdDraw(cb, 3, 1, 0, 0);
    rec_CmdEndRendering(cb);
    vk_full_barrier(cb);

    static int dbg = -1, logged;
    static uint64_t next_log;
    if (dbg < 0) dbg = getenv("D3_LOOKS_LOG") != NULL;
    if (dbg && (logged < 10 || frame >= next_log)) {
        logged++, next_log = frame + 600;
        LOG("[looks] frame %llu: picture %ux%u of %ux%u (fmt %d, scene part %.3f x %.3f%s), depth %s %ux%u, look %d at %d%%, "
            "vignette %d, grain %d, fog %d, lines %d\n", (unsigned long long)frame, cw, ch, cbk->width, cbk->height,
            cbk->format, fx, fy, have_scene ? "" : ", no scene capture",
            dbk ? "yes" : (s.fog || s.lines) ? "NO" : "not needed", dw, dh, s.look, s.strength, s.vignette, s.grain, s.fog,
            s.lines);
    }
    return true;
}
