/* Render executor on OpenGL ES 3.0 through EGL: the Android alternative to render_wgpu.c.
 *
 * Runs the same recorder commands (render_cmd.h) with the same meaning, without wgpu in between.
 * Written for TV boxes: on a Mali-G31 (Amlogic, JioSTB) the Vulkan driver crashes in libGLES_mali.so
 * a little way into the menus, and wgpu's own GL backend manages 1-2 fps in a match. The GLES driver
 * is the one every Android game on such a box goes through.
 *
 * Shaders are GLSL ES 3.00 versions of render_wgpu.c's WGSL: the same fixed-function uber shader, and
 * ps.1.1 pixel shaders through pshader.c's GLSL mode. Everything is drawn into offscreen framebuffers
 * (the back buffer and render targets) with clip-space Y negated, so that their rows are stored
 * top-down exactly as in the WebGPU executor: Direct3D viewports, render-target sampling and
 * readbacks then need no flipping, and only the final blit to the window is the right way up.
 * Clip-space Z is mapped from Direct3D's 0..w to GL's -w..w, and glDepthRangef takes the viewport's
 * MinZ/MaxZ as WebGPU's viewport does.
 *
 * Selected by RC_RENDERER=gles (the TV app's default, --renderer=gles); see gpu_init_native(). */
#ifdef __ANDROID__
#include "render.h"
#include "render_cmd.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <android/native_window.h>
#include <math.h>
#include <pthread.h>
#include <time.h>

void android_drawable_size(int *w, int *h);
extern void *g_android_window;
extern int g_fill_screen;
extern size_t g_gpu_tex_bytes;
void *android_current_window(void);
void gpu_fps_tick(void);   /* render_wgpu.c: FPS overlay */

/* RC_GL_PROF=1: where the executor's time goes, logged every 120 frames */
#include <time.h>
#include <sys/system_properties.h>
static int g_prof = -1;
static int g_powervr; /* vendor-specific experiments; Mali keeps its existing path */
enum { P_SETUP, P_CONST, P_VERTS, P_IDX, P_DRAWEL, P_DRAWARR, P_TEX, P_CLEAR, P_TARGET, P_SWAP, P_BLIT, P_READ, P_N };
static const char *P_NAME[P_N] = { "setup", "vsconst", "vtxcopy", "idxcopy", "drawElements", "drawArrays(cpu-vs)",
                                   "texupload", "clear", "target", "swap", "blit", "readback" };
static double g_pt[P_N];
static double now_ms(void);
static void timer_init(void);
static __thread int g_glmode = -1;   /* debug.cricket07.glmode bits (experiments): 1 = glDrawRangeElements, 2 = glBufferSubData instead of mapping */
static int glmode(void) {
    static __thread double last;
    double t = now_ms();
    if (g_glmode < 0 || t - last > 2000) {   /* re-read every 2 s so it can be switched live */
        char v[PROP_VALUE_MAX] = "";
        __system_property_get("debug.cricket07.glmode", v);
        g_glmode = atoi(v);
        last = t;
    }
    return g_glmode;
}
/* Bit 4 returns to the original streaming path for live A/B comparisons. */
int gles_retained_geometry(void) { return !(glmode() & 4); }
static uint32_t g_pcount[P_N];
static double now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
#define PB double _pt0 = g_prof > 0 ? now_ms() : 0
#define PE(k) do { if (g_prof > 0) { double _t = now_ms(); g_pt[k] += _t - _pt0; g_pcount[k]++; _pt0 = _t; } } while (0)
#define PR do { if (g_prof > 0) _pt0 = now_ms(); } while (0)
void rc_store_pixels(const CmdReadback *c, const uint8_t *bgra, uint32_t gw, uint32_t gh, uint32_t stride);
char *ps_to_glsl(const uint32_t *code, uint32_t n, char *why, size_t why_n);
#include "vshader.h"

/* ------------------------------------------------------------------ shaders */

#define GLSL_HEAD \
"#version 300 es\n" \
"precision highp float;\n" \
"precision highp int;\n" \
"struct U { highp mat4 mvp; highp vec4 vp; highp uvec4 flags; highp uvec4 st0; highp uvec4 st0b; highp uvec4 st1;\n" \
"           highp uvec4 st1b; highp vec4 tfactor; highp vec4 misc; highp vec4 mat_diffuse; highp vec4 ambient;\n" \
"           highp vec4 psc[8]; highp vec4 bem[4]; highp vec4 bel[4]; };\n" \
"uniform U u;\n"

static const char *VS_SRC = GLSL_HEAD
"layout(location = 0) in vec4 a_pos;\n"
"layout(location = 1) in vec4 a_diffuse;\n"    /* D3DCOLOR bytes: b, g, r, a */
"layout(location = 2) in vec4 a_specular;\n"
"layout(location = 3) in vec4 a_tc0;\n"
"layout(location = 4) in vec4 a_tc1;\n"
"layout(location = 5) in vec4 a_tc2;\n"
"layout(location = 6) in vec4 a_tc3;\n"
"out vec4 v_diffuse; out vec4 v_specular; out vec4 v_tc0; out vec4 v_tc1; out vec4 v_tc2; out vec4 v_tc3;\n"
"void main() {\n"
"  vec4 p;\n"
"  if (u.flags.x == 1u) {\n"
"    float w = a_pos.w == 0.0 ? 1.0 : 1.0 / a_pos.w;\n"
"    float nx = (a_pos.x + 0.5 - u.vp.x) / u.vp.z * 2.0 - 1.0;\n"
"    float ny = 1.0 - (a_pos.y + 0.5 - u.vp.y) / u.vp.w * 2.0;\n"
"    p = vec4(nx * w, ny * w, a_pos.z * w, w);\n"
"  } else {\n"
"    p = u.mvp * vec4(a_pos.xyz, 1.0);\n"
"    if (u.flags.x == 2u) p = a_pos;\n"
"    p.x = p.x + p.w / u.vp.z;\n"
"    p.y = p.y - p.w / u.vp.w;\n"
"  }\n"
"  gl_Position = vec4(p.x, -p.y, 2.0 * p.z - p.w, p.w);\n"   /* rows top-down; D3D depth 0..1 */
"  gl_PointSize = 1.0;\n"
"  vec4 d = a_diffuse.zyxw;\n"
"  if (u.flags.w == 1u) d = clamp(d * u.mat_diffuse + u.ambient, vec4(0.0), vec4(1.0));\n"
"  v_diffuse = d;\n"
"  v_specular = a_specular.zyxw;\n"
"  v_tc0 = a_tc0; v_tc1 = a_tc1; v_tc2 = a_tc2; v_tc3 = a_tc3;\n"
"}\n";

static const char *FS_HEAD = GLSL_HEAD
"uniform sampler2D tex0; uniform sampler2D tex1; uniform sampler2D tex2; uniform sampler2D tex3;\n"
"in vec4 v_diffuse; in vec4 v_specular; in highp vec4 v_tc0; in highp vec4 v_tc1; in highp vec4 v_tc2; in highp vec4 v_tc3;\n"
"out vec4 frag;\n"
"struct VO { vec4 diffuse; vec4 specular; highp vec4 tc0; highp vec4 tc1; highp vec4 tc2; highp vec4 tc3; };\n"
"VO vin() { return VO(v_diffuse, v_specular, v_tc0, v_tc1, v_tc2, v_tc3); }\n"
"float saturate(float x) { return clamp(x, 0.0, 1.0); }\n"
"vec3 saturate(vec3 x) { return clamp(x, vec3(0.0), vec3(1.0)); }\n"
"vec4 saturate(vec4 x) { return clamp(x, vec4(0.0), vec4(1.0)); }\n"
"bool alpha_ok(float a) {\n"
"  float r = u.misc.x;\n"
"  switch (u.flags.y) {\n"
"    case 1u: return false; case 2u: return a < r; case 3u: return abs(a - r) < 0.002;\n"
"    case 4u: return a <= r; case 5u: return a > r; case 6u: return abs(a - r) >= 0.002;\n"
"    case 7u: return a >= r; default: return true;\n"
"  }\n"
"  return true;\n"
"}\n";

/* fixed-function texture stages: render_wgpu.c's WGSL_FF */
static const char *FS_FF =
"vec4 arg(uint a, vec4 cur, vec4 tex, vec4 dif, vec4 spc) {\n"
"  vec4 v = cur;\n"
"  switch (a & 7u) { case 0u: v = dif; break; case 2u: v = tex; break; case 3u: v = u.tfactor; break;\n"
"                    case 4u: v = spc; break; default: break; }\n"
"  if ((a & 0x10u) != 0u) v = vec4(1.0) - v;\n"
"  if ((a & 0x20u) != 0u) v = vec4(v.a);\n"
"  return v;\n"
"}\n"
"vec4 top(uint o, vec4 a0, vec4 a1, vec4 a2, vec4 cur, vec4 tex, vec4 dif) {\n"
"  switch (o) {\n"
"    case 2u: return a1;  case 3u: return a2;\n"
"    case 4u: return a1 * a2;  case 5u: return a1 * a2 * 2.0;  case 6u: return a1 * a2 * 4.0;\n"
"    case 7u: return a1 + a2;  case 8u: return a1 + a2 - 0.5;  case 9u: return (a1 + a2 - 0.5) * 2.0;\n"
"    case 10u: return a1 - a2;  case 11u: return a1 + a2 - a1 * a2;\n"
"    case 12u: return mix(a2, a1, dif.a);  case 13u: return mix(a2, a1, tex.a);\n"
"    case 14u: return mix(a2, a1, u.tfactor.a);  case 15u: return a1 + a2 * (1.0 - tex.a);\n"
"    case 16u: return mix(a2, a1, cur.a);\n"
"    case 18u: return vec4(a1.rgb + a1.a * a2.rgb, a1.a);\n"
"    case 19u: return vec4(a1.rgb * a2.rgb + vec3(a1.a), a1.a);\n"
"    case 20u: return vec4((1.0 - a1.a) * a2.rgb + a1.rgb, a1.a);\n"
"    case 21u: return vec4((vec3(1.0) - a1.rgb) * a2.rgb + vec3(a1.a), a1.a);\n"
"    case 24u: { float d = saturate(dot(a1.rgb - 0.5, a2.rgb - 0.5) * 4.0); return vec4(d); }\n"
"    case 25u: return a0 + a1 * a2;\n"
"    case 26u: return a0 * a1 + (vec4(1.0) - a0) * a2;\n"
"    default: return a1;\n"
"  }\n"
"  return a1;\n"
"}\n"
"vec4 stage(uvec4 s, uvec4 sb, vec4 cur, vec4 tex, vec4 dif, vec4 spc) {\n"
"  vec4 c0 = arg(sb.w & 255u, cur, tex, dif, spc);\n"
"  vec4 c = top(s.x, c0, arg(s.y, cur, tex, dif, spc), arg(s.z, cur, tex, dif, spc), cur, tex, dif);\n"
"  float a = cur.a;\n"
"  if (s.w > 1u) {\n"
"    vec4 a0 = arg(sb.w >> 8u, cur, tex, dif, spc);\n"
"    a = top(s.w, a0, arg(sb.x, cur, tex, dif, spc), arg(sb.y, cur, tex, dif, spc), cur, tex, dif).a;\n"
"  }\n"
"  return saturate(vec4(c.rgb, a));\n"
"}\n"
"void main() {\n"
"  VO i = vin();\n"
"  vec4 cur = i.diffuse;\n"
"  vec2 uv0 = u.st0b.z == 1u ? i.tc1.xy : i.tc0.xy;\n"
"  vec2 uv1 = u.st1b.z == 1u ? i.tc1.xy : i.tc0.xy;\n"
"  vec4 tx0 = texture(tex0, uv0);\n"
"  vec4 tx1 = texture(tex1, uv1);\n"
"  if (u.st0.x != 1u) {\n"
"    cur = stage(u.st0, u.st0b, cur, tx0, i.diffuse, i.specular);\n"
"    if (u.st1.x != 1u) cur = stage(u.st1, u.st1b, cur, tx1, i.diffuse, i.specular);\n"
"  }\n"
"  if (u.flags.z == 1u) cur = vec4(saturate(cur.rgb + i.specular.rgb), cur.a);\n"
"  if (!alpha_ok(cur.a)) discard;\n"
"  frag = cur;\n"
"}\n";

/* the back buffer onto the window, scaled with a linear filter */
static const char *VS_BLIT =
"#version 300 es\n"
"out vec2 uv;\n"
"void main() {\n"
"  float x = float((gl_VertexID << 1) & 2), y = float(gl_VertexID & 2);\n"
"  gl_Position = vec4(x * 2.0 - 1.0, 1.0 - y * 2.0, 0.0, 1.0);\n"
"  uv = vec2(x, y);\n"
"}\n";
static const char *FS_BLIT =
"#version 300 es\n"
"precision mediump float;\n"
"uniform sampler2D t;\n"
"in vec2 uv;\n"
"out vec4 frag;\n"
"void main() { frag = vec4(texture(t, uv).rgb, 1.0); }\n";

/* ------------------------------------------------------------------ state */

typedef struct {
    GLuint prog;
    GLint loc[14];    /* one per Uniforms member, in order */
    Uniforms last;    /* what this program's uniforms hold now */
    int have_last;
} GProg;

typedef struct { GLuint tex; uint32_t w, h, levels; size_t bytes; } GTex;
typedef struct { GLuint tex, rb; uint32_t w, h; int depth, gpu_dirty; } GSurf;

static EGLDisplay g_dpy = EGL_NO_DISPLAY;
static EGLContext g_ctx = EGL_NO_CONTEXT;
static EGLSurface g_esurf = EGL_NO_SURFACE;
static EGLConfig g_cfg;
static int g_ready;

static int g_win_w, g_win_h;      /* window */
static int g_surf_w, g_surf_h;    /* back buffer (render resolution) */
static int g_dst_w, g_dst_h;      /* where the back buffer lands in the window */
static int g_fill_applied, g_render_cap = -1;
static GLuint g_bb_tex, g_bb_rb, g_bb_fbo;

static GProg g_ff;                /* fixed function */
static GLuint g_vs;
static GLuint g_blit_prog, g_blit_vao, g_blit_samp;
static GLuint g_vao, g_vbo;
static uint32_t g_vpos;
/* GPU vertex shaders: raw vertex ranges and indices stream through their own buffers */
static GLuint g_vao_vs, g_vring, g_iring;
static uint32_t g_vrpos, g_irpos;
#define VRING_SIZE (16u << 20)
#define IRING_SIZE (4u << 20)
static GLuint g_cur_vao = (GLuint)-1, g_cur_abuf = (GLuint)-1;
static uint32_t g_vs_attr_on;   /* attributes enabled on g_vao_vs */
#define VB_SIZE (16u * 88u * 8192u)   /* 11.5 MB, a whole number of vertices */

/* Persistent stream rings (GL_EXT_buffer_storage). On the TCL's PowerVR driver every
   glMapBufferRange/glUnmapBuffer pair and every orphaning glBufferData stalled the GL worker
   (glUnmapBuffer ~9 s of a 20 s trace). Here each stream buffer is allocated once, mapped once
   (persistent + coherent) and written in place; it is split into four segments, a fence is
   placed when writing leaves a segment, and the writer waits for that fence only when it comes
   round to the segment again. Never call glBufferData on these buffers (immutable storage).
   debug.cricket07.persist: 1 = on, 0 = off, unset = on for PowerVR only (read at startup). */
#ifndef GL_MAP_PERSISTENT_BIT_EXT
#define GL_MAP_PERSISTENT_BIT_EXT 0x0040
#define GL_MAP_COHERENT_BIT_EXT 0x0080
#endif
typedef void (*PFN_BufferStorageEXT)(GLenum, GLsizeiptr, const void *, GLbitfield);
typedef struct {
    GLuint buf;
    uint8_t *map;
    uint32_t size, pos, seg;
    uint64_t lap;          /* times the ring wrapped: absolute position = lap * size + offset */
    GLsync fence[4];
} PRing;
static int g_persist;
static int g_discard_depth;
static PRing g_pr_vs, g_pr_idx, g_pr_cv;   /* GPU-VS streams, indices, CPU-path CVerts */
static uint32_t g_pr_waits;
static double g_pr_wait_ms;
#define PR_VS_SIZE (32u << 20)
#define PR_IDX_SIZE (8u << 20)

static void pr_step(PRing *r) {   /* leave the current segment, enter the next one */
    if (r->fence[r->seg]) glDeleteSync(r->fence[r->seg]);
    r->fence[r->seg] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    r->seg = (r->seg + 1) & 3;
    if (r->fence[r->seg]) {
        GLenum st = glClientWaitSync(r->fence[r->seg], 0, 0);
        if (st == GL_TIMEOUT_EXPIRED) {
            double t0 = now_ms();
            glClientWaitSync(r->fence[r->seg], GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
            g_pr_waits++; g_pr_wait_ms += now_ms() - t0;
        }
        glDeleteSync(r->fence[r->seg]);
        r->fence[r->seg] = 0;
    }
}

/* Reserve `bytes` at a multiple of `align`; returns the offset, or UINT32_MAX if it can never fit. */
static uint32_t pr_alloc(PRing *r, uint32_t bytes, uint32_t align) {
    if (!bytes || bytes > r->size / 2) return UINT32_MAX;
    uint32_t seg_size = r->size / 4;
    uint32_t at = (r->pos + align - 1) / align * align;
    if (at + bytes > r->size) {   /* wrap: step through the remaining segments to segment 0 */
        do pr_step(r); while (r->seg != 0);
        r->lap++;
        at = 0;
    }
    uint32_t last = (at + bytes - 1) / seg_size;
    while (r->seg != last) pr_step(r);
    r->pos = at + bytes;
    return at;
}

static int pr_init(PRing *r, GLenum target, GLuint buf, uint32_t size, PFN_BufferStorageEXT storage) {
    memset(r, 0, sizeof *r);
    r->buf = buf; r->size = size;
    glBindBuffer(target, buf);
    storage(target, size, NULL, GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT_EXT | GL_MAP_COHERENT_BIT_EXT);
    r->map = glMapBufferRange(target, 0, size, GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT_EXT | GL_MAP_COHERENT_BIT_EXT);
    return r->map != NULL && glGetError() == GL_NO_ERROR;
}

static GLuint g_white, g_black;
static GLuint g_samp[1024];

/* current target */
static GLuint g_tgt_fbo, g_tgt_color;   /* g_tgt_color: colour texture being drawn into */
static uint32_t g_tgt_w, g_tgt_h, g_tgt_lw = 640, g_tgt_lh = 480;
static GSurf *g_tgt_gs;
static int g_frame_open, g_frame_drawn;

/* GL state cache: avoids re-sending unchanged state on every draw */
static GLuint g_cur_fbo = (GLuint)-1, g_cur_prog = (GLuint)-1;
static GLuint g_unit_tex[4], g_unit_samp[4];
static PKey g_cur_key;
static int g_key_valid;

/* ids -> GTex / GSurf (same scheme as render_wgpu.c) */
#define OBJ_CAP 16384
static struct { uint32_t id; void *p; } g_objs[OBJ_CAP];
static void *obj_get(uint32_t id) {
    for (uint32_t i = 0, h = id * 2654435761u; i < OBJ_CAP; i++) {
        uint32_t k = (h + i) & (OBJ_CAP - 1);
        if (g_objs[k].id == id) return g_objs[k].p;
        if (!g_objs[k].id) return NULL;
    }
    return NULL;
}
static void obj_put(uint32_t id, void *p) {
    for (uint32_t i = 0, h = id * 2654435761u; i < OBJ_CAP; i++) {
        uint32_t k = (h + i) & (OBJ_CAP - 1);
        if (g_objs[k].id == id || !g_objs[k].id || g_objs[k].id == 0xFFFFFFFFu) { g_objs[k].id = id; g_objs[k].p = p; return; }
    }
    fprintf(stderr, "[gles] object table full\n");
}
static void obj_del(uint32_t id) {
    for (uint32_t i = 0, h = id * 2654435761u; i < OBJ_CAP; i++) {
        uint32_t k = (h + i) & (OBJ_CAP - 1);
        if (g_objs[k].id == id) { g_objs[k].id = 0xFFFFFFFFu; g_objs[k].p = NULL; return; }
        if (!g_objs[k].id) return;
    }
}

static void check_gl(const char *where) {
    static int reported;
    GLenum e = glGetError();
    if (e != GL_NO_ERROR && reported < 20) {
        reported++;
        fprintf(stderr, "[gles] GL error %#x after %s\n", e, where);
    }
}

/* ------------------------------------------------------------------ programs */

/* Fragment shaders at mediump: colour maths and ps.1.x registers (range +-8) fit FP16, which
   PowerVR runs at twice the rate; texture coordinates and uniforms stay highp (tiled ground
   textures use large coordinates). debug.cricket07.fsprec=highp|mediump; unset = mediump on
   PowerVR only. Read once at startup (fs_head_init). */
static const char *g_fs_head;
static void fs_head_init(int powervr) {
    char v[PROP_VALUE_MAX] = "";
    __system_property_get("debug.cricket07.fsprec", v);
    int mediump = v[0] ? !strcmp(v, "mediump") : powervr;
    g_fs_head = FS_HEAD;
    if (mediump) {
        const char *hp = "precision highp float;";
        const char *at = strstr(FS_HEAD, hp);
        char *h = at ? malloc(strlen(FS_HEAD) + 8) : NULL;
        if (h) {
            size_t pre = (size_t)(at - FS_HEAD);
            memcpy(h, FS_HEAD, pre);
            strcpy(h + pre, "precision mediump float;");
            strcat(h, at + strlen(hp));
            g_fs_head = h;
        }
    }
    fprintf(stderr, "[gles] fragment shaders: %s\n", g_fs_head != FS_HEAD ? "mediump (texcoords highp)" : "highp");
}

static GLuint compile(GLenum type, const char *a, const char *b) {
    GLuint s = glCreateShader(type);
    const char *src[2] = { a, b ? b : "" };
    glShaderSource(s, 2, src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048] = "";
        glGetShaderInfoLog(s, sizeof log, NULL, log);
        fprintf(stderr, "[gles] %s shader failed to compile:\n%s\n", type == GL_VERTEX_SHADER ? "vertex" : "fragment", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

static GLuint link(GLuint vs, GLuint fs) {
    GLuint p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048] = "";
        glGetProgramInfoLog(p, sizeof log, NULL, log);
        fprintf(stderr, "[gles] program failed to link:\n%s\n", log);
        glDeleteProgram(p);
        return 0;
    }
    return p;
}

static const char *U_NAMES[14] = { "u.mvp", "u.vp", "u.flags", "u.st0", "u.st0b", "u.st1", "u.st1b", "u.tfactor",
                                   "u.misc", "u.mat_diffuse", "u.ambient", "u.psc", "u.bem", "u.bel" };

static int make_prog(GProg *g, const char *fs_body) {
    GLuint fs = compile(GL_FRAGMENT_SHADER, g_fs_head, fs_body);
    if (!fs) return 0;
    g->prog = link(g_vs, fs);
    glDeleteShader(fs);   /* stays alive while attached */
    if (!g->prog) return 0;
    for (int i = 0; i < 14; i++) g->loc[i] = glGetUniformLocation(g->prog, U_NAMES[i]);
    glUseProgram(g->prog);
    g_cur_prog = g->prog;
    static const char *tn[4] = { "tex0", "tex1", "tex2", "tex3" };
    for (int i = 0; i < 4; i++) {
        GLint l = glGetUniformLocation(g->prog, tn[i]);
        if (l >= 0) glUniform1i(l, i);
    }
    g->have_last = 0;
    return 1;
}

/* NULL when the shader can't be translated or compiled: such draws use the fixed-function stage */
static GProg *ps_program(uint32_t handle) {
    Shader *sh = shader_get(handle);
    if (!sh || !sh->pixel) return NULL;
    if (sh->backend) return sh->backend == (void *)1 ? NULL : sh->backend;
    char why[96] = "";
    char *fs = ps_to_glsl(sh->code, sh->code_len, why, sizeof why);
    if (!fs) {
        fprintf(stderr, "[gles] pixel shader %x not translated: %s\n", handle, why);
        sh->backend = (void *)1;
        return NULL;
    }
    GProg *p = calloc(1, sizeof *p);
    if (!make_prog(p, fs)) {
        fprintf(stderr, "[gles] pixel shader %x: generated GLSL rejected:\n%s", handle, fs);
        free(p);
        free(fs);
        sh->backend = (void *)1;
        return NULL;
    }
    free(fs);
    sh->backend = p;
    return p;
}

/* send only the members that changed since this program last drew */
static void set_uniforms(GProg *g, const Uniforms *u) {
#define SEG(i, field, call)                                                                              \
    if (g->loc[i] >= 0 && (!g->have_last || memcmp(&g->last.field, &u->field, sizeof u->field))) call;
    SEG(0, mvp, glUniformMatrix4fv(g->loc[0], 1, GL_FALSE, u->mvp))
    SEG(1, vp, glUniform4fv(g->loc[1], 1, u->vp))
    SEG(2, flags, glUniform4uiv(g->loc[2], 1, u->flags))
    SEG(3, st0, glUniform4uiv(g->loc[3], 1, u->st0))
    SEG(4, st0b, glUniform4uiv(g->loc[4], 1, u->st0b))
    SEG(5, st1, glUniform4uiv(g->loc[5], 1, u->st1))
    SEG(6, st1b, glUniform4uiv(g->loc[6], 1, u->st1b))
    SEG(7, tfactor, glUniform4fv(g->loc[7], 1, u->tfactor))
    SEG(8, misc, glUniform4fv(g->loc[8], 1, u->misc))
    SEG(9, mat_diffuse, glUniform4fv(g->loc[9], 1, u->mat_diffuse))
    SEG(10, ambient, glUniform4fv(g->loc[10], 1, u->ambient))
    SEG(11, psc, glUniform4fv(g->loc[11], 8, &u->psc[0][0]))
    SEG(12, bem, glUniform4fv(g->loc[12], 4, &u->bem[0][0]))
    SEG(13, bel, glUniform4fv(g->loc[13], 4, &u->bel[0][0]))
#undef SEG
    g->last = *u;
    g->have_last = 1;
}

/* ------------------------------------------------------------------ framebuffers */

/* framebuffer objects by (colour texture, depth renderbuffer) */
#define FBO_CAP 64
static struct { GLuint color, depth, fbo; uint32_t stamp; } g_fbos[FBO_CAP];
static uint32_t g_fbo_stamp;

static void bind_fbo(GLuint f) {
    if (f != g_cur_fbo) { glBindFramebuffer(GL_FRAMEBUFFER, f); g_cur_fbo = f; }
}

static GLuint make_fbo(GLuint color, GLuint depth) {
    GLuint f;
    glGenFramebuffers(1, &f);
    glBindFramebuffer(GL_FRAMEBUFFER, f);
    g_cur_fbo = f;
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color, 0);
    if (depth) glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depth);
    GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (st != GL_FRAMEBUFFER_COMPLETE) fprintf(stderr, "[gles] framebuffer incomplete: %#x\n", st);
    return f;
}

static GLuint fbo_for(GLuint color, GLuint depth) {
    int victim = 0;
    for (int i = 0; i < FBO_CAP; i++) {
        if (g_fbos[i].fbo && g_fbos[i].color == color && g_fbos[i].depth == depth) {
            g_fbos[i].stamp = ++g_fbo_stamp;
            return g_fbos[i].fbo;
        }
        if (!g_fbos[i].fbo) victim = i;
        else if (g_fbos[victim].fbo && g_fbos[i].stamp < g_fbos[victim].stamp) victim = i;
    }
    if (g_fbos[victim].fbo) {
        if (g_cur_fbo == g_fbos[victim].fbo) g_cur_fbo = (GLuint)-1;
        glDeleteFramebuffers(1, &g_fbos[victim].fbo);
    }
    GLuint f = make_fbo(color, depth);
    g_fbos[victim].color = color;
    g_fbos[victim].depth = depth;
    g_fbos[victim].fbo = f;
    g_fbos[victim].stamp = ++g_fbo_stamp;
    return f;
}

/* drop every framebuffer that uses this texture or renderbuffer (before deleting it) */
static void fbo_forget(GLuint color, GLuint depth) {
    for (int i = 0; i < FBO_CAP; i++)
        if (g_fbos[i].fbo && ((color && g_fbos[i].color == color) || (depth && g_fbos[i].depth == depth))) {
            if (g_cur_fbo == g_fbos[i].fbo) g_cur_fbo = (GLuint)-1;
            if (g_tgt_fbo == g_fbos[i].fbo) g_tgt_fbo = 0;
            glDeleteFramebuffers(1, &g_fbos[i].fbo);
            g_fbos[i].fbo = 0;
        }
}

static GLuint new_rb(uint32_t w, uint32_t h) {
    GLuint rb;
    glGenRenderbuffers(1, &rb);
    glBindRenderbuffer(GL_RENDERBUFFER, rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, (GLsizei)w, (GLsizei)h);
    return rb;
}
static GLuint new_tex(uint32_t w, uint32_t h, uint32_t levels) {
    GLuint t;
    glGenTextures(1, &t);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, t);
    g_unit_tex[0] = t;
    glTexStorage2D(GL_TEXTURE_2D, (GLsizei)levels, GL_RGBA8, (GLsizei)w, (GLsizei)h);
    return t;
}
static void forget_tex_binding(GLuint t) {
    for (int i = 0; i < 4; i++) if (g_unit_tex[i] == t) g_unit_tex[i] = (GLuint)-1;
}

/* depth buffer for targets whose depth surface doesn't match their size (as render_wgpu.c) */
static GLuint scratch_depth(uint32_t w, uint32_t h) {
    static struct { uint32_t w, h; GLuint rb; } cache[8];
    for (int i = 0; i < 8; i++) if (cache[i].rb && cache[i].w == w && cache[i].h == h) return cache[i].rb;
    for (int i = 0; i < 8; i++)
        if (!cache[i].rb) { cache[i].rb = new_rb(w, h); cache[i].w = w; cache[i].h = h; return cache[i].rb; }
    return cache[0].rb;
}

static void use_backbuffer(void) {
    g_tgt_fbo = g_bb_fbo;
    g_tgt_color = g_bb_tex;
    g_tgt_gs = NULL;
    g_tgt_w = (uint32_t)g_surf_w; g_tgt_h = (uint32_t)g_surf_h;
}

static void configure(void) {
    android_drawable_size(&g_win_w, &g_win_h);
    g_fill_applied = __atomic_load_n(&g_fill_screen,__ATOMIC_RELAXED);
    if (g_fill_applied) { g_surf_w = g_win_w; g_surf_h = g_win_h; }
    else if (g_win_w * 3 > g_win_h * 4) { g_surf_h = g_win_h; g_surf_w = g_win_h * 4 / 3; }
    else { g_surf_w = g_win_w; g_surf_h = g_win_w * 3 / 4; }
    g_dst_w = g_surf_w; g_dst_h = g_surf_h;
    if (g_render_cap < 0) { const char *e = getenv("RC_RENDER_HEIGHT"); g_render_cap = e ? atoi(e) : 0; }
    if (g_render_cap > 0 && g_surf_h > g_render_cap) {
        g_surf_w = (int)((int64_t)g_surf_w * g_render_cap / g_surf_h) & ~1;
        g_surf_h = g_render_cap;
    }
    if (g_bb_tex) {
        fbo_forget(g_bb_tex, g_bb_rb);
        if (g_cur_fbo == g_bb_fbo) g_cur_fbo = (GLuint)-1;
        glDeleteFramebuffers(1, &g_bb_fbo);
        forget_tex_binding(g_bb_tex);
        glDeleteTextures(1, &g_bb_tex);
        glDeleteRenderbuffers(1, &g_bb_rb);
    }
    g_bb_tex = new_tex((uint32_t)g_surf_w, (uint32_t)g_surf_h, 1);
    g_bb_rb = new_rb((uint32_t)g_surf_w, (uint32_t)g_surf_h);
    g_bb_fbo = make_fbo(g_bb_tex, g_bb_rb);   /* not in the cache: never evicted */
    use_backbuffer();
    fprintf(stderr, "[gles] rendering at %dx%d, shown at %dx%d in a %dx%d window\n", g_surf_w, g_surf_h, g_dst_w, g_dst_h,
            g_win_w, g_win_h);
}

/* ------------------------------------------------------------------ EGL and setup */

static int egl_make_window_surface(void) {
    ANativeWindow *w = (ANativeWindow *)g_android_window;
    EGLint fmt = 0;
    eglGetConfigAttrib(g_dpy, g_cfg, EGL_NATIVE_VISUAL_ID, &fmt);
    ANativeWindow_setBuffersGeometry(w, 0, 0, fmt);
    g_esurf = eglCreateWindowSurface(g_dpy, g_cfg, w, NULL);
    if (g_esurf == EGL_NO_SURFACE) { fprintf(stderr, "[gles] eglCreateWindowSurface failed: %#x\n", eglGetError()); return 0; }
    if (!eglMakeCurrent(g_dpy, g_esurf, g_esurf, g_ctx)) {
        fprintf(stderr, "[gles] eglMakeCurrent failed: %#x\n", eglGetError());
        return 0;
    }
    eglSwapInterval(g_dpy, 1);   /* vsync, like D3DPRESENT_INTERVAL_ONE */
    g_cur_fbo = (GLuint)-1;
    return 1;
}

int gles_init(void) {
    if (g_ready) return 1;
    if (!g_android_window) { fprintf(stderr, "[gles] no window\n"); return 0; }
    g_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (g_dpy == EGL_NO_DISPLAY || !eglInitialize(g_dpy, NULL, NULL)) { fprintf(stderr, "[gles] no EGL display\n"); return 0; }
    const EGLint want[] = { EGL_RENDERABLE_TYPE, 0x40 /* EGL_OPENGL_ES3_BIT */, EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
                            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE };
    EGLConfig cfgs[64];
    EGLint n = 0;
    if (!eglChooseConfig(g_dpy, want, cfgs, 64, &n) || n <= 0) { fprintf(stderr, "[gles] no ES3 EGL config\n"); return 0; }
    /* exactly 8-8-8, opaque (no alpha), no depth: everything is drawn offscreen first */
    int best = -1, best_score = -1;
    for (int i = 0; i < n; i++) {
        EGLint r, g, b, a, d, s;
        eglGetConfigAttrib(g_dpy, cfgs[i], EGL_RED_SIZE, &r);
        eglGetConfigAttrib(g_dpy, cfgs[i], EGL_GREEN_SIZE, &g);
        eglGetConfigAttrib(g_dpy, cfgs[i], EGL_BLUE_SIZE, &b);
        eglGetConfigAttrib(g_dpy, cfgs[i], EGL_ALPHA_SIZE, &a);
        eglGetConfigAttrib(g_dpy, cfgs[i], EGL_DEPTH_SIZE, &d);
        eglGetConfigAttrib(g_dpy, cfgs[i], EGL_STENCIL_SIZE, &s);
        if (r != 8 || g != 8 || b != 8) continue;
        int score = (a == 0 ? 4 : 0) + (d == 0 ? 2 : 0) + (s == 0 ? 1 : 0);
        if (score > best_score) { best = i; best_score = score; }
    }
    g_cfg = cfgs[best >= 0 ? best : 0];
    const EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    g_ctx = eglCreateContext(g_dpy, g_cfg, EGL_NO_CONTEXT, ctx_attr);
    if (g_ctx == EGL_NO_CONTEXT) { fprintf(stderr, "[gles] eglCreateContext failed: %#x\n", eglGetError()); return 0; }
    if (!egl_make_window_surface()) return 0;
    rc_rung("wgpu-surface");
    fprintf(stderr, "[gles] OpenGL ES: %s / %s / %s\n", (const char *)glGetString(GL_RENDERER),
            (const char *)glGetString(GL_VERSION), (const char *)glGetString(GL_SHADING_LANGUAGE_VERSION));
    g_powervr = strstr((const char *)glGetString(GL_RENDERER), "PowerVR") != NULL;
    fs_head_init(g_powervr);
    {   /* depth/stencil discard at present, see exec_present */
        char v[PROP_VALUE_MAX] = "";
        __system_property_get("debug.cricket07.discard", v);
        g_discard_depth = v[0] ? v[0] == '1' : g_powervr;
        fprintf(stderr, "[gles] back buffer depth/stencil: %s at present\n", g_discard_depth ? "discarded" : "kept");
    }
    fprintf(stderr, "[gles] upload path: %s\n", g_powervr ? "PowerVR (live experiments available)" : "standard mapped (unchanged)");
    rc_rung("wgpu-adapter");

    g_vs = compile(GL_VERTEX_SHADER, VS_SRC, NULL);
    if (!g_vs || !make_prog(&g_ff, FS_FF)) return 0;
    GLuint bv = compile(GL_VERTEX_SHADER, VS_BLIT, NULL), bf = compile(GL_FRAGMENT_SHADER, FS_BLIT, NULL);
    if (!bv || !bf || !(g_blit_prog = link(bv, bf))) return 0;
    glDeleteShader(bv); glDeleteShader(bf);
    glUseProgram(g_blit_prog);
    glUniform1i(glGetUniformLocation(g_blit_prog, "t"), 0);
    g_cur_prog = g_blit_prog;
    glGenVertexArrays(1, &g_blit_vao);
    glGenSamplers(1, &g_blit_samp);
    glSamplerParameteri(g_blit_samp, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glSamplerParameteri(g_blit_samp, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glSamplerParameteri(g_blit_samp, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glSamplerParameteri(g_blit_samp, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    /* persistent rings? (see PRing) */
    PFN_BufferStorageEXT storage = NULL;
    {
        const char *ext = (const char *)glGetString(GL_EXTENSIONS);
        char v[PROP_VALUE_MAX] = "";
        __system_property_get("debug.cricket07.persist", v);
        int want = v[0] ? v[0] == '1' : g_powervr;
        if (want && ext && strstr(ext, "GL_EXT_buffer_storage"))
            storage = (PFN_BufferStorageEXT)eglGetProcAddress("glBufferStorageEXT");
    }
    /* one stream vertex buffer; draws start at whole vertices so the attribute layout never changes */
    glGenVertexArrays(1, &g_vao);
    glBindVertexArray(g_vao);
    glGenBuffers(1, &g_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
    if (storage) g_persist = pr_init(&g_pr_cv, GL_ARRAY_BUFFER, g_vbo, VB_SIZE, storage);
    else glBufferData(GL_ARRAY_BUFFER, VB_SIZE, NULL, GL_STREAM_DRAW);
    const GLsizei st = (GLsizei)sizeof(CVert);
    glEnableVertexAttribArray(0); glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, st, (void *)0);
    glEnableVertexAttribArray(1); glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, st, (void *)16);
    glEnableVertexAttribArray(2); glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, st, (void *)20);
    for (int i = 0; i < 4; i++) {
        glEnableVertexAttribArray(3 + i);
        glVertexAttribPointer(3 + i, 4, GL_FLOAT, GL_FALSE, st, (void *)(uintptr_t)(24 + 16 * i));
    }

    g_cur_vao = g_vao; g_cur_abuf = g_vbo;

    /* GPU vertex shaders: the element buffer binding is part of g_vao_vs */
    glGenVertexArrays(1, &g_vao_vs);
    glBindVertexArray(g_vao_vs);
    glGenBuffers(1, &g_vring);
    glGenBuffers(1, &g_iring);
    if (g_persist)   /* the index ring is bound while g_vao_vs is: it becomes that VAO's element buffer */
        g_persist = pr_init(&g_pr_vs, GL_ARRAY_BUFFER, g_vring, PR_VS_SIZE, storage)
                 && pr_init(&g_pr_idx, GL_ELEMENT_ARRAY_BUFFER, g_iring, PR_IDX_SIZE, storage);
    if (storage && !g_persist) {   /* half set up: these names are unusable now, start again plainly */
        fprintf(stderr, "[gles] persistent stream buffers failed (%#x); using mapped streams\n", glGetError());
        GLuint old[3] = { g_vbo, g_vring, g_iring };
        glBindVertexArray(g_vao);
        glDeleteBuffers(3, old);
        glGenBuffers(1, &g_vbo);
        glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
        glBufferData(GL_ARRAY_BUFFER, VB_SIZE, NULL, GL_STREAM_DRAW);
        const GLsizei st2 = (GLsizei)sizeof(CVert);
        glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, st2, (void *)0);
        glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, st2, (void *)16);
        glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, st2, (void *)20);
        for (int i = 0; i < 4; i++) glVertexAttribPointer(3 + i, 4, GL_FLOAT, GL_FALSE, st2, (void *)(uintptr_t)(24 + 16 * i));
        glBindVertexArray(g_vao_vs);
        glGenBuffers(1, &g_vring);
        glGenBuffers(1, &g_iring);
    }
    if (!g_persist) {
        glBindBuffer(GL_ARRAY_BUFFER, g_vring);
        glBufferData(GL_ARRAY_BUFFER, VRING_SIZE, NULL, GL_STREAM_DRAW);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_iring);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, IRING_SIZE, NULL, GL_STREAM_DRAW);
    }
    fprintf(stderr, "[gles] stream buffers: %s\n", g_persist ? "persistent (GL_EXT_buffer_storage, fenced rings)"
                                                            : "mapped per draw");
    glBindVertexArray(g_vao);
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
    g_cur_vao = g_vao; g_cur_abuf = g_vbo;
    g_gpu_vs = !getenv("RC_CPU_VS");
    timer_init();
    fprintf(stderr, "[gles] vertex shaders run on the %s\n", g_gpu_vs ? "GPU" : "CPU (RC_CPU_VS)");

    static const uint8_t white[4] = { 255, 255, 255, 255 }, black[4] = { 0, 0, 0, 255 };
    g_white = new_tex(1, 1, 1);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, white);
    g_black = new_tex(1, 1, 1);   /* pixel shaders sampling an empty stage read (0, 0, 0, 1) */
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, black);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glFrontFace(GL_CCW);   /* visually clockwise once the Y flip is undone: Direct3D's front */
    glDisable(GL_DITHER);

    g_gpu_bc = 0;   /* no BC on GLES: DXT textures are expanded to RGBA8 by the recorder */
    configure();
    check_gl("setup");
    rc_rung("wgpu-device");
    rc_rung("resources");
    g_ready = 1;
    return 1;
}

/* ------------------------------------------------------------------ Android background / foreground

   As in render_wgpu.c: the UI thread marks the app backgrounded (holding the lock, so no present is
   in flight), and the next present parks the game thread. Here the EGL window surface is released
   (the context and every texture survive) and a new one is made on the new ANativeWindow. */
static pthread_mutex_t g_life_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_life_cond = PTHREAD_COND_INITIALIZER;
static int g_life_bg;

void gles_set_background(int bg) {
    pthread_mutex_lock(&g_life_lock);
    g_life_bg = bg;
    pthread_cond_broadcast(&g_life_cond);
    pthread_mutex_unlock(&g_life_lock);
}

static void park_while_background(void) {
    if (!g_life_bg) return;
    fprintf(stderr, "[gles] app in background: game paused\n");
    eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, g_ctx);   /* surfaceless: Mali has it */
    if (g_esurf != EGL_NO_SURFACE) { eglDestroySurface(g_dpy, g_esurf); g_esurf = EGL_NO_SURFACE; }
    for (;;) {
        while (g_life_bg) pthread_cond_wait(&g_life_cond, &g_life_lock);
        void *w = android_current_window();
        if (w) {
            g_android_window = w;
            break;
        }
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 50 * 1000000L;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&g_life_cond, &g_life_lock, &ts);
    }
    egl_make_window_surface();
    fprintf(stderr, "[gles] app in foreground: new surface, game resumed\n");
}

/* ------------------------------------------------------------------ draws */

/* GPU busy time, for the overlay: one GL_TIME_ELAPSED query around each frame's GPU work, read back a
   few frames later (GL_EXT_disjoint_timer_query; this Mali has no utilisation file in sysfs) */
#define GL_TIME_ELAPSED_EXT 0x88BF
#define GL_GPU_DISJOINT_EXT 0x8FBB
#define NQ 6
static int g_tq_ok;
static GLuint g_tq[NQ];
static int g_tq_head, g_tq_tail, g_tq_active;
static double g_gpu_ns;       /* busy time collected since the last gles_gpu_ms_take() */

static void timer_init(void) {
    const char *ext = (const char *)glGetString(GL_EXTENSIONS);
    g_tq_ok = ext && strstr(ext, "GL_EXT_disjoint_timer_query") != NULL;
    if (g_tq_ok) glGenQueries(NQ, g_tq);
    fprintf(stderr, "[gles] GPU timer queries: %s\n", g_tq_ok ? "yes" : "no (GPU usage not shown)");
}
static void timer_begin(void) {
    if (!g_tq_ok || g_tq_active || (g_tq_head + 1) % NQ == g_tq_tail) return;   /* ring full: skip a frame */
    glBeginQuery(GL_TIME_ELAPSED_EXT, g_tq[g_tq_head]);
    g_tq_active = 1;
}
static void timer_end(void) {
    if (!g_tq_active) return;
    glEndQuery(GL_TIME_ELAPSED_EXT);
    g_tq_active = 0;
    g_tq_head = (g_tq_head + 1) % NQ;
    GLint disjoint = 0;
    glGetIntegerv(GL_GPU_DISJOINT_EXT, &disjoint);
    while (g_tq_tail != g_tq_head) {
        GLuint avail = 0, ns = 0;
        glGetQueryObjectuiv(g_tq[g_tq_tail], GL_QUERY_RESULT_AVAILABLE, &avail);
        if (!avail) break;
        glGetQueryObjectuiv(g_tq[g_tq_tail], GL_QUERY_RESULT, &ns);
        if (!disjoint) g_gpu_ns += ns;
        g_tq_tail = (g_tq_tail + 1) % NQ;
    }
}
double gles_gpu_ms_take(void) {   /* -1: not measurable */
    if (!g_tq_ok) return -1;
    double ms = g_gpu_ns / 1e6;
    g_gpu_ns = 0;
    return ms;
}

static int g_bilinear_mips = -1;   /* see sampler_for */
static void bilinear_mips_poll(void);
static void begin_frame(void) {
    if (g_frame_open) return;
    {
        static double last_mip;
        double now = now_ms();
        if (g_bilinear_mips < 0 || now - last_mip > 2000) { bilinear_mips_poll(); last_mip = now; }
    }
    if (g_powervr) {
        static double last;
        double now = now_ms();
        if (now - last > 2000) {
            char v[PROP_VALUE_MAX] = "";
            __system_property_get("debug.cricket07.height", v);
            int cap = atoi(v);
            if (cap != 540 && cap != 720 && cap != 900 && cap != 1080) {
                const char *e = getenv("RC_RENDER_HEIGHT"); cap = e ? atoi(e) : 0;
            }
            if (cap != g_render_cap) { g_render_cap = cap; configure(); }
            last = now;
        }
    }
    int w,h; android_drawable_size(&w,&h);
    if (w != g_win_w || h != g_win_h || g_fill_applied != __atomic_load_n(&g_fill_screen,__ATOMIC_RELAXED)) configure();
    g_frame_open = 1;
    timer_begin();
}

/* Trilinear (LINEAR_MIPMAP_LINEAR) reads two mip levels per lookup. On a bandwidth-bound GPU at
   1080p, bilinear from the nearest level halves the texel traffic for a faint seam where levels
   meet. debug.cricket07.trilinear=0 downgrades; default keeps trilinear (the TCL at 1080p is
   bound by pixels written, not texels read: no measurable gain).
   Re-read every 2 s (begin_frame), so it can be compared live. */
static void samplers_reset(void) {
    for (int i = 0; i < 1024; i++) if (g_samp[i]) { glDeleteSamplers(1, &g_samp[i]); g_samp[i] = 0; }
    for (int i = 0; i < 4; i++) g_unit_samp[i] = (GLuint)-1;
}
static void bilinear_mips_poll(void) {
    char v[PROP_VALUE_MAX] = "";
    __system_property_get("debug.cricket07.trilinear", v);
    int want = v[0] == '0';   /* measured on the TCL at 1080p: no gain, so off unless asked */
    if (want != g_bilinear_mips) {
        if (g_bilinear_mips >= 0) samplers_reset();
        g_bilinear_mips = want;
        fprintf(stderr, "[gles] mipmapped textures: %s\n", want ? "bilinear, nearest level" : "trilinear (as the game asks)");
    }
}

static GLuint sampler_for(uint32_t key) {
    key &= 1023;
    if (g_samp[key]) return g_samp[key];
    uint32_t mag = key & 1, min = (key >> 1) & 1, mip = (key >> 2) & 3, au = (key >> 4) & 7, av = (key >> 7) & 7;
    if (mip == 2 && g_bilinear_mips > 0) mip = 1;
    GLuint s;
    glGenSamplers(1, &s);
    GLenum mf = !mip ? (min ? GL_LINEAR : GL_NEAREST)
              : mip == 2 ? (min ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR)
                         : (min ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST);
    glSamplerParameteri(s, GL_TEXTURE_MIN_FILTER, (GLint)mf);
    glSamplerParameteri(s, GL_TEXTURE_MAG_FILTER, mag ? GL_LINEAR : GL_NEAREST);
    GLint wrap[2];
    uint32_t am[2] = { au, av };
    for (int i = 0; i < 2; i++)
        wrap[i] = am[i] == 2 ? GL_MIRRORED_REPEAT : (am[i] >= 3 && am[i] <= 5) ? GL_CLAMP_TO_EDGE : GL_REPEAT;
    glSamplerParameteri(s, GL_TEXTURE_WRAP_S, wrap[0]);
    glSamplerParameteri(s, GL_TEXTURE_WRAP_T, wrap[1]);
    if (!mip) glSamplerParameterf(s, GL_TEXTURE_MAX_LOD, 0.f);
    g_samp[key] = s;
    return s;
}

static GLenum bf(uint32_t b, int dst) {
    switch (b) {
    case 1: return GL_ZERO; case 2: return GL_ONE;
    case 3: return GL_SRC_COLOR; case 4: return GL_ONE_MINUS_SRC_COLOR;
    case 5: return GL_SRC_ALPHA; case 6: return GL_ONE_MINUS_SRC_ALPHA;
    case 7: return GL_DST_ALPHA; case 8: return GL_ONE_MINUS_DST_ALPHA;
    case 9: return GL_DST_COLOR; case 10: return GL_ONE_MINUS_DST_COLOR;
    case 11: return dst ? GL_ONE : GL_SRC_ALPHA_SATURATE;   /* ES: source factor only */
    case 12: return GL_ONE_MINUS_SRC_ALPHA;                  /* BOTHSRCALPHA (approximation, as render_wgpu.c) */
    case 13: return GL_SRC_ALPHA;                            /* BOTHINVSRCALPHA */
    default: return GL_ONE;
    }
}
static GLenum cmpf(uint32_t f) {
    switch (f) {
    case 1: return GL_NEVER; case 2: return GL_LESS; case 3: return GL_EQUAL; case 4: return GL_LEQUAL;
    case 5: return GL_GREATER; case 6: return GL_NOTEQUAL; case 7: return GL_GEQUAL; default: return GL_ALWAYS;
    }
}
static GLenum bop(uint32_t o) {
    switch (o) { case 2: return GL_FUNC_SUBTRACT; case 3: return GL_FUNC_REVERSE_SUBTRACT;
                 case 4: return GL_MIN; case 5: return GL_MAX; default: return GL_FUNC_ADD; }
}

/* fixed-function state of a draw; only what differs from the previous draw is sent */
static void apply_state(const PKey *k) {
    const PKey *o = g_key_valid ? &g_cur_key : NULL;
    if (!o || o->blend != k->blend) { if (k->blend) glEnable(GL_BLEND); else glDisable(GL_BLEND); }
    if (k->blend && (!o || !o->blend || o->src != k->src || o->dst != k->dst || o->op != k->op)) {
        glBlendFunc(bf(k->src, 0), bf(k->dst, 1));
        glBlendEquation(bop(k->op));
    }
    if (!o || o->zen != k->zen) { if (k->zen) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST); }
    if (!o || o->zen != k->zen || o->zwrite != k->zwrite) glDepthMask(k->zen && k->zwrite ? GL_TRUE : GL_FALSE);
    if (k->zen && (!o || !o->zen || o->zfunc != k->zfunc)) glDepthFunc(cmpf(k->zfunc));
    if (!o || o->cull != k->cull) {
        if (k->cull == 2 || k->cull == 3) { glEnable(GL_CULL_FACE); glCullFace(k->cull == 2 ? GL_FRONT : GL_BACK); }
        else glDisable(GL_CULL_FACE);
    }
    if (!o || o->cmask != k->cmask)
        glColorMask(k->cmask & 1 ? GL_TRUE : GL_FALSE, k->cmask & 2 ? GL_TRUE : GL_FALSE,
                    k->cmask & 4 ? GL_TRUE : GL_FALSE, k->cmask & 8 ? GL_TRUE : GL_FALSE);
    g_cur_key = *k;
    g_key_valid = 1;
}

static GSurf *gsurf(uint32_t id, uint32_t w, uint32_t h, int depth) {
    GSurf *g = obj_get(id);
    if (g) return g;
    g = calloc(1, sizeof *g);
    g->w = w ? w : 1; g->h = h ? h : 1; g->depth = depth;
    if (depth) g->rb = new_rb(g->w, g->h);
    else g->tex = new_tex(g->w, g->h, 1);
    obj_put(id, g);
    return g;
}

static void exec_target(const CmdTarget *c) {
    GSurf *gs = NULL;
    GLuint color, depth;
    uint32_t w, h;
    if (c->color_id) { gs = gsurf(c->color_id, c->color_w, c->color_h, 0); color = gs->tex; w = gs->w; h = gs->h; }
    else { color = g_bb_tex; w = (uint32_t)g_surf_w; h = (uint32_t)g_surf_h; }
    if (!c->color_id && !c->depth_id) depth = g_bb_rb;
    else if (c->depth_id) {
        GSurf *gd = gsurf(c->depth_id, c->depth_w, c->depth_h, 1);
        depth = gd->w == w && gd->h == h ? gd->rb : scratch_depth(w, h);
    } else depth = scratch_depth(w, h);
    g_tgt_fbo = color == g_bb_tex && depth == g_bb_rb ? g_bb_fbo : fbo_for(color, depth);
    g_tgt_color = color;
    g_tgt_w = w; g_tgt_h = h; g_tgt_lw = c->lw; g_tgt_lh = c->lh; g_tgt_gs = gs;
}

static void exec_clear(const CmdClear *c) {
    begin_frame();
    if (!g_tgt_fbo) use_backbuffer();
    bind_fbo(g_tgt_fbo);
    GLbitfield bits = 0;
    if (c->flags & 1) {
        bits |= GL_COLOR_BUFFER_BIT;
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearColor(((c->color >> 16) & 255) / 255.f, ((c->color >> 8) & 255) / 255.f, (c->color & 255) / 255.f,
                     (c->color >> 24) / 255.f);
    }
    if (c->flags & 2) { bits |= GL_DEPTH_BUFFER_BIT; glDepthMask(GL_TRUE); glClearDepthf(c->z); }
    if (c->flags & 4) { bits |= GL_STENCIL_BUFFER_BIT; glStencilMask(0xFF); glClearStencil((GLint)c->stencil); }
    if (bits) glClear(bits);
    g_key_valid = 0;   /* the masks above changed */
    if (g_tgt_gs) g_tgt_gs->gpu_dirty = 1;
    if (!g_tgt_gs) g_frame_drawn = 1;
}

static const GLenum TOPO[6] = { GL_TRIANGLES, GL_POINTS, GL_LINES, GL_LINE_STRIP, GL_TRIANGLES, GL_TRIANGLE_STRIP };

static void bind_vao(GLuint v) { if (v != g_cur_vao) { glBindVertexArray(v); g_cur_vao = v; } }
static void bind_abuf(GLuint b) { if (b != g_cur_abuf) { glBindBuffer(GL_ARRAY_BUFFER, b); g_cur_abuf = b; } }

/* Everything a draw needs but its vertices: target, program and uniforms, textures, fixed-function
   state, viewport. `ps` is the translated pixel shader (it decides what empty texture stages read).
   Returns 0 when the viewport is empty and nothing is to be drawn. */
static int draw_setup(const CmdDraw *c, GProg *prog, int ps) {
    begin_frame();
    if (!g_tgt_fbo) use_backbuffer();
    float vx, vy, vw, vh;
    if (c->full_viewport) { vx = vy = 0; vw = (float)g_tgt_w; vh = (float)g_tgt_h; }
    else {
        float sx = (float)g_tgt_w / (float)g_tgt_lw, sy = (float)g_tgt_h / (float)g_tgt_lh;
        vx = c->vp[0] * sx; vy = c->vp[1] * sy; vw = c->vp[2] * sx; vh = c->vp[3] * sy;
        if (vx + vw > g_tgt_w) vw = g_tgt_w - vx;
        if (vy + vh > g_tgt_h) vh = g_tgt_h - vy;
    }
    if (vw <= 0 || vh <= 0) return 0;
    bind_fbo(g_tgt_fbo);
    if (g_cur_prog != prog->prog) { glUseProgram(prog->prog); g_cur_prog = prog->prog; }
    set_uniforms(prog, &c->u);
    for (int s = 0; s < 4; s++) {
        GLuint t = ps ? g_black : g_white;
        if (c->slot_kind[s] == TS_TEX) {
            GTex *g = obj_get(c->slot_id[s]);
            if (g) t = g->tex;
        } else if (c->slot_kind[s] == TS_RTSURF) {
            GSurf *gs = obj_get(c->slot_id[s]);
            /* a render-target texture is never sampled while it is being drawn into */
            t = gs && !gs->depth && gs->tex != g_tgt_color ? gs->tex : g_black;
        }
        GLuint smp = sampler_for(c->samp_key[s]);
        if (g_unit_tex[s] != t) { glActiveTexture(GL_TEXTURE0 + (GLenum)s); glBindTexture(GL_TEXTURE_2D, t); g_unit_tex[s] = t; }
        if (g_unit_samp[s] != smp) { glBindSampler((GLuint)s, smp); g_unit_samp[s] = smp; }
    }
    apply_state(&c->key);
    glViewport((GLint)lrintf(vx), (GLint)lrintf(vy), (GLsizei)lrintf(vw), (GLsizei)lrintf(vh));
    glDepthRangef(c->minz, c->maxz);
    return 1;
}

static void drew(void) {
    if (g_tgt_gs) g_tgt_gs->gpu_dirty = 1;
    else g_frame_drawn = 1;
}

/* copy `bytes` into a stream buffer ring at an aligned position; returns the offset */
static uint32_t ring_put(GLenum target, GLuint buf, uint32_t *pos, uint32_t size, const void *data, uint32_t bytes) {
    if (g_persist) {
        PRing *r = buf == g_iring ? &g_pr_idx : &g_pr_vs;
        uint32_t off = pr_alloc(r, bytes, 16);
        if (off == UINT32_MAX) return UINT32_MAX;
        memcpy(r->map + off, data, bytes);
        return off;
    }
    uint32_t at = (*pos + 15u) & ~15u;
    if (at + bytes > size) {   /* wrap: orphan the storage, draws in flight keep the old one */
        glBufferData(target, size, NULL, GL_STREAM_DRAW);
        at = 0;
    }
    void *dst = !(glmode() & 2) ? glMapBufferRange(target, at, bytes, GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT | GL_MAP_INVALIDATE_RANGE_BIT) : NULL;
    if (dst) { memcpy(dst, data, bytes); glUnmapBuffer(target); }
    else glBufferSubData(target, at, bytes, data);
    *pos = at + bytes;
    return at;
}

static void exec_draw(const CmdDraw *c) {
    uint32_t n = c->nverts, bytes = n * (uint32_t)sizeof(CVert);
    if (!n || bytes > VB_SIZE) return;
    GProg *ps = c->key.ps ? ps_program(c->key.ps) : NULL;
    PB;
    if (!draw_setup(c, ps ? ps : &g_ff, ps != NULL)) return;
    PE(P_SETUP);
    bind_vao(g_vao);
    bind_abuf(g_vbo);
    static int small_storage;
    if (g_persist) {
        uint32_t off = pr_alloc(&g_pr_cv, bytes, (uint32_t)sizeof(CVert));
        if (off == UINT32_MAX) return;
        memcpy(g_pr_cv.map + off, c + 1, bytes);
        g_vpos = off;
    } else if (g_powervr && (glmode() & 16)) {
        small_storage = 1;
        glBufferData(GL_ARRAY_BUFFER, bytes, c + 1, GL_STREAM_DRAW);
        g_vpos = 0;
    } else {
    if (small_storage || g_vpos + bytes > VB_SIZE) {
        small_storage = 0;   /* wrap: orphan the buffer, the driver keeps the old one for draws in flight */
        glBufferData(GL_ARRAY_BUFFER, VB_SIZE, NULL, GL_STREAM_DRAW);
        g_vpos = 0;
    }
    void *dst = glMapBufferRange(GL_ARRAY_BUFFER, g_vpos, bytes,
                                 GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT | GL_MAP_INVALIDATE_RANGE_BIT);
    if (dst) { memcpy(dst, c + 1, bytes); glUnmapBuffer(GL_ARRAY_BUFFER); }
    else glBufferSubData(GL_ARRAY_BUFFER, g_vpos, bytes, c + 1);
    }
    glDrawArrays(TOPO[c->key.topo < 6 ? c->key.topo : 4], (GLint)(g_vpos / sizeof(CVert)), (GLsizei)n);
    g_vpos += bytes;
    PE(P_DRAWARR);
    drew();
}

/* ---- GPU vertex shaders */

typedef struct VsProg {
    uint32_t vs, ps;          /* shader handles (ps 0: fixed function) */
    GProg g;
    GLint loc_c;
    float last_c[96][4];
    int have_c, failed;
    struct VsProg *next;
} VsProg;
#define VSP_BUCKETS 256
static VsProg *g_vsp[VSP_BUCKETS];

static const char *VS_EPILOGUE =
"  vec4 p = oPos;\n"
"  p.x = p.x + p.w / u.vp.z;\n"
"  p.y = p.y - p.w / u.vp.w;\n"
"  gl_Position = vec4(p.x, -p.y, 2.0 * p.z - p.w, p.w);\n"   /* as VS_SRC: rows top-down, D3D depth */
"  gl_PointSize = 1.0;\n"
"  v_diffuse = clamp(oD0, vec4(0.0), vec4(1.0));\n"
"  v_specular = clamp(oD1, vec4(0.0), vec4(1.0));\n"
"  v_tc0 = oT0; v_tc1 = oT1; v_tc2 = oT2; v_tc3 = oT3;\n"
"}\n";

static VsProg *vs_program(uint32_t vs, uint32_t ps_handle, int ps_ok) {
    uint32_t key_ps = ps_ok ? ps_handle : 0;
    uint32_t h = (vs * 2654435761u ^ key_ps * 40503u) % VSP_BUCKETS;
    for (VsProg *e = g_vsp[h]; e; e = e->next) if (e->vs == vs && e->ps == key_ps) return e->failed ? NULL : e;
    VsProg *e = calloc(1, sizeof *e);
    e->vs = vs; e->ps = key_ps;
    e->next = g_vsp[h]; g_vsp[h] = e;
    Shader *sh = shader_get(vs);
    char why[96] = "";
    char *body = sh ? vs_to_glsl(sh, why, sizeof why) : NULL;
    if (!body) { fprintf(stderr, "[gles] vertex shader %x stays on the CPU: %s\n", vs, why); e->failed = 1; return NULL; }
    size_t n = strlen(body) + strlen(VS_EPILOGUE) + 1;
    char *src = malloc(n);
    snprintf(src, n, "%s%s", body, VS_EPILOGUE);
    free(body);
    GLuint vsh = compile(GL_VERTEX_SHADER, GLSL_HEAD, src);
    char *fs_body = NULL;
    if (key_ps) {
        Shader *psh = shader_get(key_ps);
        if (psh) fs_body = ps_to_glsl(psh->code, psh->code_len, why, sizeof why);
    }
    GLuint fsh = compile(GL_FRAGMENT_SHADER, g_fs_head, fs_body ? fs_body : FS_FF);
    free(fs_body);
    if (vsh && fsh) e->g.prog = link(vsh, fsh);
    if (vsh) glDeleteShader(vsh);
    if (fsh) glDeleteShader(fsh);
    if (!e->g.prog) {
        fprintf(stderr, "[gles] vertex shader %x stays on the CPU (GLSL rejected):\n%s", vs, src);
        free(src);
        e->failed = 1;
        return NULL;
    }
    free(src);
    for (int i = 0; i < 14; i++) e->g.loc[i] = glGetUniformLocation(e->g.prog, U_NAMES[i]);
    e->loc_c = glGetUniformLocation(e->g.prog, "c");
    glUseProgram(e->g.prog);
    g_cur_prog = e->g.prog;
    static const char *tn[4] = { "tex0", "tex1", "tex2", "tex3" };
    for (int i = 0; i < 4; i++) {
        GLint l = glGetUniformLocation(e->g.prog, tn[i]);
        if (l >= 0) glUniform1i(l, i);
    }
    return e;
}

/* D3DVSDT_* -> GL attribute format */
static void attr_format(int type, GLint *size, GLenum *gltype, GLboolean *norm) {
    *norm = GL_FALSE;
    switch (type) {
    case 0: *size = 1; *gltype = GL_FLOAT; break;
    case 1: *size = 2; *gltype = GL_FLOAT; break;
    case 2: *size = 3; *gltype = GL_FLOAT; break;
    case 3: *size = 4; *gltype = GL_FLOAT; break;
    case 4: *size = 4; *gltype = GL_UNSIGNED_BYTE; *norm = GL_TRUE; break;   /* D3DCOLOR: swizzled in the shader */
    case 5: *size = 4; *gltype = GL_UNSIGNED_BYTE; break;                    /* UBYTE4 */
    case 6: *size = 2; *gltype = GL_SHORT; break;                            /* SHORT2 */
    case 7: *size = 4; *gltype = GL_SHORT; break;                            /* SHORT4 */
    default: *size = 1; *gltype = GL_FLOAT; break;
    }
}

/* Retained D3D buffers. Stable IDs prevent guest address reuse from aliasing.
   Reclaim only between frames: every attribute in a draw stays alive. */
typedef struct GBuffer {
    struct GBuffer *next;
    uint32_t id, version, size, frame;
    GLuint name;
    uint32_t seen_version, seen_size, change_frame, streak;   /* new versions in back-to-back frames */
    uint32_t ring_version, ring_off; /* with persistent rings: this version's copy in the ring */
    uint64_t ring_abs;
    int in_ring;
} GBuffer;
static GBuffer *g_buffers[1024];
static uint32_t g_buffer_frame;
static size_t g_buffer_bytes, g_buffer_uploaded;
static uint32_t g_buffer_hits, g_buffer_misses;
static GLuint retained_buffer(GLenum target, uint32_t id, uint32_t version,
                              uint32_t size, uint64_t ptr, uint32_t *base) {
    *base = 0;
    if (!id || !size || !ptr) return 0;
    GBuffer **head = &g_buffers[id % 1024], *b = *head;
    while (b && b->id != id) b = b->next;
    if (!b) {
        b = calloc(1, sizeof *b);
        if (!b) return 0;
        b->id = id; b->next = *head; *head = b;
        glGenBuffers(1, &b->name);
    }
    /* version/size describe the buffer's own GL storage; seen_* what the game last drew with */
    if (b->seen_version != version || b->seen_size != size) {
        b->streak = b->seen_size && b->change_frame + 2 >= g_buffer_frame ? b->streak + 1 : 0;
        b->change_frame = g_buffer_frame;
        b->seen_version = version; b->seen_size = size;
    }
    /* Buffers the game rewrites frame after frame: copy each version once into the persistent ring
       instead of reallocating and mapping a buffer of their own. */
    if (g_persist && b->streak >= 2) {
        PRing *r = target == GL_ELEMENT_ARRAY_BUFFER ? &g_pr_idx : &g_pr_vs;
        uint64_t now = r->lap * r->size + r->pos;
        if (!b->in_ring || b->ring_version != version || now - b->ring_abs > r->size / 2) {
            uint32_t off = pr_alloc(r, size, 16);
            if (off != UINT32_MAX) {
                memcpy(r->map + off, (const void *)(uintptr_t)ptr, size);
                b->ring_off = off; b->ring_version = version; b->in_ring = 1;
                b->ring_abs = r->lap * r->size + off;
                g_buffer_uploaded += size; g_buffer_misses++;
            } else b->in_ring = 0;
        } else g_buffer_hits++;
        if (b->in_ring) {
            b->frame = g_buffer_frame;   /* own storage untouched: still holds b->version */
            if (target == GL_ARRAY_BUFFER) bind_abuf(r->buf);
            else glBindBuffer(target, r->buf);
            *base = b->ring_off;
            return r->buf;
        }
    }
    b->in_ring = 0;
    if (target == GL_ARRAY_BUFFER) bind_abuf(b->name);
    else glBindBuffer(target, b->name);
    if (b->size != size || b->version != version) {
        /* Orphan first so pending draws keep the old contents. No SubData. */
        if (g_powervr && (glmode() & 8)) {
            glBufferData(target, size, (const void *)(uintptr_t)ptr, GL_STREAM_DRAW);
        } else {
        glBufferData(target, size, NULL, GL_STATIC_DRAW);
        void *dst = glMapBufferRange(target, 0, size, GL_MAP_WRITE_BIT | ((g_powervr && (glmode() & 64)) ? GL_MAP_UNSYNCHRONIZED_BIT : GL_MAP_INVALIDATE_BUFFER_BIT));
        if (dst) {
            memcpy(dst, (const void *)(uintptr_t)ptr, size);
            if (!glUnmapBuffer(target)) glBufferData(target, size, (const void *)(uintptr_t)ptr, GL_STATIC_DRAW);
        } else glBufferData(target, size, (const void *)(uintptr_t)ptr, GL_STATIC_DRAW);
        }
        GLenum error=glGetError();
        if(error!=GL_NO_ERROR) {
            fprintf(stderr,"[gles] retained buffer upload failed: %#x; retrying next draw\n",error);
            g_buffer_bytes-=b->size;b->size=0; /* never cache a failed upload */
            return 0;
        }
        g_buffer_bytes = g_buffer_bytes - b->size + size;
        b->size = size; b->version = version;
        g_buffer_uploaded += size; g_buffer_misses++;
    } else g_buffer_hits++;
    b->frame = g_buffer_frame;
    return b->name;
}
static void retained_end_frame(void) {
    /* Bound idle/deleted D3D objects without calling GL from a COM release thread. */
    for (int i = 0; i < 1024; i++) {
        GBuffer **p = &g_buffers[i];
        while (*p) {
            GBuffer *b = *p;
            if (g_buffer_frame - b->frame > 120 ||
                (g_buffer_bytes > (64u << 20) && b->frame != g_buffer_frame)) {
                *p = b->next;
                if (g_cur_abuf == b->name) g_cur_abuf = 0;
                glDeleteBuffers(1, &b->name);
                g_buffer_bytes -= b->size;
                free(b);
            } else p = &b->next;
        }
    }
    if (++g_buffer_frame % 120 == 0) {
        fprintf(stderr, "[geometry] retained %.2f MB, uploads %.2f MB / 120 frames, hits %u misses %u, mode %d, ring waits %u (%.1f ms)\n",
                g_buffer_bytes / 1048576., g_buffer_uploaded / 1048576., g_buffer_hits, g_buffer_misses, glmode(),
                g_pr_waits, g_pr_wait_ms);
        g_buffer_uploaded = 0; g_buffer_hits = g_buffer_misses = 0; g_pr_waits = 0; g_pr_wait_ms = 0;
    }
}

static void exec_draw_vs(const CmdDrawVs *c) {
    if (!c->nidx) return;
    GProg *psp = c->d.key.ps ? ps_program(c->d.key.ps) : NULL;
    VsProg *vp = vs_program(c->vs, c->d.key.ps, psp != NULL);
    Shader *sh = shader_get(c->vs);
    if (!vp || !sh) return;   /* (failures are logged once by vs_program) */
    PB;
    if (!draw_setup(&c->d, &vp->g, psp != NULL)) return;
    PE(P_SETUP);
    if (vp->loc_c >= 0 && (!vp->have_c || memcmp(vp->last_c, c->consts, sizeof vp->last_c))) {
        glUniform4fv(vp->loc_c, 96, &c->consts[0][0]);
        memcpy(vp->last_c, c->consts, sizeof vp->last_c);
        vp->have_c = 1;
    }
    PE(P_CONST);
    bind_vao(g_vao_vs);
    bind_abuf(g_vring);
    /* each stream the declaration uses: its vertices lo..hi, once */
    uint32_t stream_off[16], stream_buf[16], have_stream = 0, range = c->hi - c->lo + 1;
    uint32_t on = 0;
    for (int i = 0; i < 16; i++) {
        int stream, type, offset;
        if (!vs_input(sh, i, &stream, &type, &offset)) continue;
        if (!c->stream_ptr[stream] || !c->stream_stride[stream]) continue;   /* reads (0, 0, 0, 1) */
        uint32_t stride = c->stream_stride[stream];
        if (!(have_stream & (1u << stream))) {
            if (c->native_prim) {
                uint32_t base;
                stream_buf[stream] = retained_buffer(GL_ARRAY_BUFFER, c->stream_id[stream],
                    c->stream_version[stream], c->stream_size[stream], c->stream_ptr[stream], &base);
                if (!stream_buf[stream]) return;
                stream_off[stream] = base + c->base_vertex * stride;
            } else {
            bind_abuf(g_vring);
            stream_buf[stream] = g_vring;
            const uint8_t *src = (const uint8_t *)(uintptr_t)c->stream_ptr[stream] + (size_t)c->lo * stride;
            uint64_t bytes = (uint64_t)range * stride;
            if (bytes > VRING_SIZE) return;
            stream_off[stream] = ring_put(GL_ARRAY_BUFFER, g_vring, &g_vrpos, VRING_SIZE, src, (uint32_t)bytes);
            if (stream_off[stream] == UINT32_MAX) return;
            }
            have_stream |= 1u << stream;
        }
        bind_abuf(stream_buf[stream]);
        GLint size; GLenum gt; GLboolean norm;
        attr_format(type, &size, &gt, &norm);
        glVertexAttribPointer((GLuint)i, size, gt, norm, (GLsizei)stride, (void *)(uintptr_t)(stream_off[stream] + (uint32_t)offset));
        on |= 1u << i;
    }
    for (int i = 0; i < 16; i++) {
        uint32_t bit = 1u << i;
        if ((on & bit) && !(g_vs_attr_on & bit)) glEnableVertexAttribArray((GLuint)i);
        if (!(on & bit) && (g_vs_attr_on & bit)) glDisableVertexAttribArray((GLuint)i);
        if (!(on & bit)) glVertexAttrib4f((GLuint)i, 0.f, 0.f, 0.f, 1.f);
    }
    g_vs_attr_on = on;
    PE(P_VERTS);
    /* indices, 16-bit when the range allows */
    const uint32_t *ix = (const uint32_t *)(c + 1);
    GLenum it;
    uint32_t ioff;
    if (c->native_prim) {
        uint32_t base;
        if (!retained_buffer(GL_ELEMENT_ARRAY_BUFFER, c->index_id, c->index_version,
                             c->index_size, c->index_ptr, &base)) return;
        it = c->index32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT;
        ioff = base + c->start_index * (c->index32 ? 4 : 2);
    } else {
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_iring);
    if (range <= 65536) {
        uint16_t *tmp = malloc((size_t)c->nidx * 2);
        for (uint32_t i = 0; i < c->nidx; i++) tmp[i] = (uint16_t)ix[i];
        ioff = ring_put(GL_ELEMENT_ARRAY_BUFFER, g_iring, &g_irpos, IRING_SIZE, tmp, c->nidx * 2);
        free(tmp);
        if (ioff == UINT32_MAX) return;
        it = GL_UNSIGNED_SHORT;
    } else {
        if ((uint64_t)c->nidx * 4 > IRING_SIZE) return;
        ioff = ring_put(GL_ELEMENT_ARRAY_BUFFER, g_iring, &g_irpos, IRING_SIZE, ix, c->nidx * 4);
        if (ioff == UINT32_MAX) return;
        it = GL_UNSIGNED_INT;
    }
    }
    PE(P_IDX);
    static const GLenum native_topo[] = { 0, GL_POINTS, GL_LINES, GL_LINE_STRIP, GL_TRIANGLES, GL_TRIANGLE_STRIP, GL_TRIANGLE_FAN };
    if (c->native_prim) glDrawElements(native_topo[c->native_prim], (GLsizei)c->nidx, it, (void *)(uintptr_t)ioff);
    else if (!(glmode() & 1)) glDrawElements(TOPO[c->d.key.topo < 6 ? c->d.key.topo : 4], (GLsizei)c->nidx, it, (void *)(uintptr_t)ioff);
    else glDrawRangeElements(TOPO[c->d.key.topo < 6 ? c->d.key.topo : 4], 0, range - 1, (GLsizei)c->nidx, it, (void *)(uintptr_t)ioff);
    PE(P_DRAWEL);
    drew();
}

/* ------------------------------------------------------------------ textures and surfaces */

static void exec_upload_tex(const CmdUploadTex *c) {
    if (c->fmt != TEXFMT_RGBA8) return;   /* g_gpu_bc is 0: the recorder never sends BC here */
    GTex *g = obj_get(c->id);
    if (g && (g->w != c->w[0] || g->h != c->h_[0] || g->levels != c->levels)) {
        forget_tex_binding(g->tex);
        glDeleteTextures(1, &g->tex);
        __atomic_fetch_sub(&g_gpu_tex_bytes, g->bytes, __ATOMIC_RELAXED);
        free(g);
        obj_del(c->id);
        g = NULL;
    }
    if (!g) {
        g = calloc(1, sizeof *g);
        g->w = c->w[0]; g->h = c->h_[0]; g->levels = c->levels ? c->levels : 1;
        g->tex = new_tex(g->w, g->h, g->levels);
        for (uint32_t l = 0; l < g->levels; l++) g->bytes += (size_t)c->w[l] * c->h_[l] * 4;
        __atomic_fetch_add(&g_gpu_tex_bytes, g->bytes, __ATOMIC_RELAXED);
        obj_put(c->id, g);
    } else {
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, g->tex);
        g_unit_tex[0] = g->tex;
    }
    /* GL keeps Direct3D's ordering by itself: draws already issued still see the old contents */
    const uint8_t *px = (const uint8_t *)(c + 1);
    for (uint32_t l = 0; l < g->levels; l++) {
        glTexSubImage2D(GL_TEXTURE_2D, (GLint)l, 0, 0, (GLsizei)c->w[l], (GLsizei)c->h_[l], GL_RGBA, GL_UNSIGNED_BYTE, px);
        px += (size_t)c->w[l] * c->h_[l] * 4;
    }
}

static void exec_destroy(uint32_t id, int surface) {
    void *p = obj_get(id);
    if (!p) return;
    if (surface) {
        GSurf *g = p;
        if (g->tex && g->tex == g_tgt_color) use_backbuffer();
        fbo_forget(g->tex, g->rb);   /* clears g_tgt_fbo if the current target used it */
        if (!g_tgt_fbo) use_backbuffer();
        if (g->tex) { forget_tex_binding(g->tex); glDeleteTextures(1, &g->tex); }
        if (g->rb) glDeleteRenderbuffers(1, &g->rb);
    } else {
        GTex *g = p;
        forget_tex_binding(g->tex);
        glDeleteTextures(1, &g->tex);
        __atomic_fetch_sub(&g_gpu_tex_bytes, g->bytes, __ATOMIC_RELAXED);
    }
    free(p);
    obj_del(id);
}

static void exec_upload_surf(const CmdUploadSurf *c) {
    GSurf *gs = gsurf(c->id, c->w, c->h_, 0);
    if (gs->depth) return;
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, gs->tex);
    g_unit_tex[0] = gs->tex;
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)gs->w, (GLsizei)gs->h, GL_RGBA, GL_UNSIGNED_BYTE, c + 1);
    gs->gpu_dirty = 0;
}

static void exec_readback(const CmdReadback *c) {
    GSurf *gs = c->id ? obj_get(c->id) : NULL;
    if (!c->id || (gs && !gs->depth && gs->gpu_dirty)) {
        uint32_t w = gs ? gs->w : (uint32_t)g_surf_w, h = gs ? gs->h : (uint32_t)g_surf_h;
        bind_fbo(gs ? fbo_for(gs->tex, 0) : g_bb_fbo);
        uint8_t *px = malloc((size_t)w * h * 4);
        glReadPixels(0, 0, (GLsizei)w, (GLsizei)h, GL_RGBA, GL_UNSIGNED_BYTE, px);
        for (size_t k = 0; k < (size_t)w * h; k++) { uint8_t t = px[4 * k]; px[4 * k] = px[4 * k + 2]; px[4 * k + 2] = t; }
        rc_store_pixels(c, px, w, h, w * 4);   /* rows are top-down: see the file comment */
        free(px);
        if (gs) gs->gpu_dirty = 0;
    }
    __atomic_store_n((volatile int *)(uintptr_t)c->done_ptr, 1, __ATOMIC_RELEASE);
}

/* ------------------------------------------------------------------ present */

static void exec_present(const CmdPresent *c) {
    (void)c;
    begin_frame();
    use_backbuffer();
    if (!g_frame_drawn) {   /* nothing drawn: present black */
        bind_fbo(g_bb_fbo);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        g_key_valid = 0;
    }
    g_frame_open = 0;
    g_frame_drawn = 0;
    timer_end();

    /* Tile-based GPUs write the depth/stencil tiles back to memory when the pass ends (8 MB a
       frame at 1080p) and read them in again on the next bind. The game clears depth at the start
       of a frame, so nothing needs them after present: tell the driver. */
    if (g_discard_depth) {
        static const GLenum ds[1] = { GL_DEPTH_STENCIL_ATTACHMENT };
        bind_fbo(g_bb_fbo);
        glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, ds);
    }
    pthread_mutex_lock(&g_life_lock);
    park_while_background();
    if (g_esurf != EGL_NO_SURFACE) {
        EGLint ww = g_win_w, wh = g_win_h;
        eglQuerySurface(g_dpy, g_esurf, EGL_WIDTH, &ww);
        eglQuerySurface(g_dpy, g_esurf, EGL_HEIGHT, &wh);
        bind_fbo(0);
        glDisable(GL_DEPTH_TEST); glDisable(GL_BLEND); glDisable(GL_CULL_FACE); glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        g_key_valid = 0;
        glViewport(0, 0, ww, wh);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        /* the destination rectangle, scaled from the configured window size to the real buffer */
        int dw = (int)((int64_t)g_dst_w * ww / (g_win_w ? g_win_w : ww));
        int dh = (int)((int64_t)g_dst_h * wh / (g_win_h ? g_win_h : wh));
        glViewport((ww - dw) / 2, (wh - dh) / 2, dw, dh);
        glDepthRangef(0.f, 1.f);
        glUseProgram(g_blit_prog);
        g_cur_prog = g_blit_prog;
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, g_bb_tex);
        g_unit_tex[0] = g_bb_tex;
        glBindSampler(0, g_blit_samp);
        g_unit_samp[0] = g_blit_samp;
        bind_vao(g_blit_vao);
        PB;
        glDrawArrays(GL_TRIANGLES, 0, 3);   /* skipping it saved nothing measurable on the TCL at 1080p */
        PE(P_BLIT);
        if (g_powervr) eglSwapInterval(g_dpy, (glmode() & 32) ? 0 : 1);
        int swap_ok = eglSwapBuffers(g_dpy, g_esurf);
        PE(P_SWAP);
        if (!swap_ok) {
            EGLint e = eglGetError();
            static int warned;
            if (warned++ < 5) fprintf(stderr, "[gles] eglSwapBuffers failed: %#x\n", e);
        }
        rc_rung("frame-1");
    }
    pthread_mutex_unlock(&g_life_lock);
    check_gl("frame");
    retained_end_frame();
    gpu_fps_tick();
    if (g_prof > 0) {
        static int frames;
        static double t0;
        if (!t0) t0 = now_ms();
        if (++frames == 120) {
            double wall = now_ms() - t0, sum = 0;
            char line[768];
            int o = 0;
            for (int k = 0; k < P_N; k++) sum += g_pt[k];
            o += snprintf(line + o, sizeof line - (size_t)o, "[glprof] per frame %.1f ms, GL %.1f ms:", wall / 120, sum / 120);
            for (int k = 0; k < P_N; k++)
                if (g_pcount[k]) o += snprintf(line + o, sizeof line - (size_t)o, " %s %.2f (%u)", P_NAME[k], g_pt[k] / 120, g_pcount[k] / 120);
            fprintf(stderr, "%s\n", line);
            memset(g_pt, 0, sizeof g_pt); memset(g_pcount, 0, sizeof g_pcount);
            frames = 0; t0 = now_ms();
        }
    }
}

/* ------------------------------------------------------------------ entry */

void gles_exec(const CmdHdr *h) {
    if (g_prof < 0 || h->type == CMD_PRESENT) {   /* Live toggle at frame boundaries. */
        char v[PROP_VALUE_MAX] = "";
        __system_property_get("debug.cricket07.glprof", v);
        g_prof = getenv("RC_GL_PROF") ? atoi(getenv("RC_GL_PROF")) : atoi(v);
    }
    PB;
    switch (h->type) {
    case CMD_TARGET: exec_target((const CmdTarget *)h); PE(P_TARGET); break;
    case CMD_CLEAR: exec_clear((const CmdClear *)h); PE(P_CLEAR); break;
    case CMD_DRAW: exec_draw((const CmdDraw *)h); break;
    case CMD_UPLOAD_TEX: exec_upload_tex((const CmdUploadTex *)h); PE(P_TEX); break;
    case CMD_DESTROY_TEX: exec_destroy(((const CmdDestroy *)h)->id, 0); break;
    case CMD_UPLOAD_SURF: exec_upload_surf((const CmdUploadSurf *)h); PE(P_TEX); break;
    case CMD_DESTROY_SURF: exec_destroy(((const CmdDestroy *)h)->id, 1); break;
    case CMD_PRESENT: exec_present((const CmdPresent *)h); break;
    case CMD_READBACK: exec_readback((const CmdReadback *)h); PE(P_READ); break;
    case CMD_DRAW_VS: exec_draw_vs((const CmdDrawVs *)h); break;
    }
}
#endif /* __ANDROID__ */
