/* Render recorder: the game-thread half of the renderer (see render_cmd.h).
 *
 * Implements the Direct3D backend interface by doing all CPU work here - expanding primitives to
 * lists, running vertex shaders, converting changed textures to RGBA, building uniforms and pipeline
 * keys - and emitting self-contained commands for the executor (render_wgpu.c). Natively every
 * command normally runs immediately; Android GLES snapshots and queues to its GL worker,
 * while browser commands are queued per frame for the page's thread. */
#include "render.h"
#include "render_cmd.h"
#include "vshader.h"
#include "render_geometry.h"
#ifdef __ANDROID__
#include "android_pause.h"
#endif
#ifdef __ANDROID__
#include <sys/system_properties.h>
#include <sys/syscall.h>
#endif
#ifdef __ANDROID__
int gles_retained_geometry(void);
#endif

#include <math.h>
#include <sys/stat.h>
#include <unistd.h>

int texture_to_rgba8(uint32_t fmt, const uint8_t *src, uint32_t pitch, uint32_t w, uint32_t h, uint8_t *dst,
                     const uint8_t *palette);
extern uint8_t g_palettes[][1024];

/* WGPUPrimitiveTopology values (kept numeric so this file doesn't need webgpu.h) */
enum { TOPO_POINTS = 1, TOPO_LINES = 2, TOPO_TRIANGLES = 4 };

/* ------------------------------------------------------------------ command buffer
 * One recorder for the whole process: Direct3D calls come from the game thread, but objects can be
 * released from others, so every entry point holds g_rec_lock (recursive). */

#include <pthread.h>
static pthread_mutex_t g_rec_lock;
static pthread_once_t g_rec_once = PTHREAD_ONCE_INIT;
static void rec_lock_init(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_rec_lock, &a);
}
static void rec_enter(void) { pthread_once(&g_rec_once, rec_lock_init); pthread_mutex_lock(&g_rec_lock); }
static void rec_leave(void) { pthread_mutex_unlock(&g_rec_lock); }

static uint8_t *g_cb;
static size_t g_cb_len, g_cb_cap;

/* Every upload in a frame is staged here in host memory before the frame is submitted, and with
   g_gpu_bc == 0 (any GPU without BC, which is every Mali phone) sync_texture stages the whole
   UNCOMPRESSED mip chain. A match load therefore pushes its working set through this buffer at
   4-8x its on-disk size, so the growth is 1.5x rather than 2x: doubling here over-reserves by the
   size of the working set again, and realloc has to hold the old and the new block at once, which
   is what actually decides whether a phone can do this. */
static void *cmd_alloc(uint32_t type, size_t size) {
    size = (size + 7) & ~(size_t)7;
    if (g_cb_len + size > g_cb_cap) {
        size_t want = g_cb_len + size;
        size_t cap = want + want / 2 + (1u << 20);
        uint8_t *grown = realloc(g_cb, cap);
        if (!grown) {   /* named failure beats the NULL + offset dereference two lines down */
            fprintf(stderr, "[render] out of memory: could not grow the command buffer to %zu MB "
                            "(%zu MB in use, %zu MB wanted for one command)\n",
                    cap >> 20, (size_t)(g_cb_len >> 20), size >> 20);
            rc_rung("oom-cmdbuf");
            exit(1);
        }
        g_cb = grown;
        g_cb_cap = cap;
    }
    CmdHdr *h = (CmdHdr *)(g_cb + g_cb_len);
    memset(h, 0, size);
    h->type = type;
    h->size = (uint32_t)size;
    g_cb_len += size;
    return h;
}

#ifdef __ANDROID__
/* GLES submission worker (debug.cricket07.glthread=0 disables at startup). Every guest pointer in CMD_DRAW_VS is snapshotted
   before the game resumes; chunks own those snapshots until execution finishes.
   Bounded outstanding bytes/chunks/frames provide backpressure, including when
   Android parks the worker at present. READBACK flushes and waits as before. */
/* Opt-in wall-time counters; queue state and counters share g_queue_lock. */
#include <time.h>
static double queue_ms(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}
static int g_queue_prof;
static double g_queue_wait_ms, g_worker_idle_ms;
static unsigned g_queue_waits, g_queue_peak_frames, g_queue_peak_chunks;
static size_t g_queue_peak_bytes;
typedef struct Snapshot {
    struct Snapshot *next;
    uint32_t id, version, size;
    uint64_t original;
    uint8_t data[];
} Snapshot;
typedef struct RenderChunk {
    struct RenderChunk *next;
    uint8_t *commands;
    size_t len, bytes;
    Snapshot *snapshots;
    int frame;
} RenderChunk;
static pthread_mutex_t g_queue_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_queue_cond = PTHREAD_COND_INITIALIZER;
static RenderChunk *g_queue_head, *g_queue_tail;
static size_t g_queue_bytes, g_snapshot_bytes;
static unsigned g_queue_chunks, g_queue_frames;
static Snapshot *g_snapshots;
static int g_async, g_worker_ready, g_worker_ok, g_worker_started;
static size_t g_snapshot_end;
long g_render_game_tid;

static void *render_worker(void *unused) {
    (void)unused;
    pthread_setname_np(pthread_self(), "CricketGL");
#ifdef __ANDROID__
    { extern void android_pin_big_cores(const char *); android_pin_big_cores("GL worker"); }
#endif
    int ok = gpu_init_native();
    pthread_mutex_lock(&g_queue_lock);
    g_worker_ok = ok; g_worker_ready = 1;
    pthread_cond_broadcast(&g_queue_cond);
    for (;;) {
        while (!g_queue_head) {
            double start = g_queue_prof ? queue_ms() : 0;
            pthread_cond_wait(&g_queue_cond, &g_queue_lock);
            if (start) g_worker_idle_ms += queue_ms() - start;
        }
        RenderChunk *q = g_queue_head;
        g_queue_head = q->next;
        if (!g_queue_head) g_queue_tail = NULL;
        pthread_mutex_unlock(&g_queue_lock);
        for (size_t off = 0; off < q->len;) {
            const CmdHdr *h = (const CmdHdr *)(q->commands + off);
            gpu_exec(h); off += h->size;
        }
        free(q->commands);
        Snapshot *p = q->snapshots;
        while (p) { Snapshot *next = p->next; free(p); p = next; }
        pthread_mutex_lock(&g_queue_lock);
        g_queue_bytes -= q->bytes; g_queue_chunks--; g_queue_frames -= q->frame;
        free(q);
        pthread_cond_broadcast(&g_queue_cond);
    }
    return NULL;
}
static uint64_t snapshot_buffer(uint32_t id, uint32_t version, uint32_t size, uint64_t ptr) {
    if (!ptr || !size) return ptr;
    if (id) for (Snapshot *p = g_snapshots; p; p = p->next)
        if (p->id == id && p->version == version && p->size == size && p->original == ptr)
            return (uint64_t)(uintptr_t)p->data;
    Snapshot *p = malloc(sizeof *p + (size_t)size);
    if (!p) { fprintf(stderr, "[render] snapshot allocation failed\n"); abort(); }
    p->id=id; p->version=version; p->size=size; p->original=ptr;
    memcpy(p->data, (const void *)(uintptr_t)ptr, size);
    p->next=g_snapshots; g_snapshots=p; g_snapshot_bytes += sizeof *p + size;
    return (uint64_t)(uintptr_t)p->data;
}
static void snapshot_draw(CmdDrawVs *c) {
    if (c->native_prim) {
        c->index_ptr = snapshot_buffer(c->index_id,c->index_version,c->index_size,c->index_ptr);
        Shader *sh=shader_get(c->vs);
        uint32_t used=0;
        for(int i=0;i<16;i++) {
            int stream,type,offset;
            if(!vs_input(sh,i,&stream,&type,&offset) || (used & (1u<<stream))) continue;
            used |= 1u<<stream;
            c->stream_ptr[stream] = snapshot_buffer(c->stream_id[stream],c->stream_version[stream],
                                                   c->stream_size[stream],c->stream_ptr[stream]);
        }
    } else {
        /* Copy only the referenced range; reset lo so the executor addresses it
           from the start. Indices already refer to this same range. */
        Shader *sh=shader_get(c->vs);
        uint32_t used=0, range=c->hi-c->lo+1;
        for(int i=0;i<16;i++) {
            int stream,type,offset;
            if(!vs_input(sh,i,&stream,&type,&offset) || (used & (1u<<stream))) continue;
            used |= 1u<<stream;
            if(!c->stream_ptr[stream] || !c->stream_stride[stream]) continue;
            uint64_t size=(uint64_t)range*c->stream_stride[stream];
            if(size>UINT32_MAX) abort();
            c->stream_ptr[stream]=snapshot_buffer(0,0,(uint32_t)size,
                c->stream_ptr[stream]+(uint64_t)c->lo*c->stream_stride[stream]);
        }
        c->lo=0;c->hi=range-1;
    }
}
static void queue_flush(int frame) {
    if (!g_cb_len) return;
    RenderChunk *q=calloc(1,sizeof *q);
    if(!q) abort();
    q->commands=g_cb;q->len=g_cb_len;q->bytes=g_cb_cap+g_snapshot_bytes;
    q->snapshots=g_snapshots;q->frame=frame;
    pthread_mutex_lock(&g_queue_lock);
    if (frame) {
        char v[PROP_VALUE_MAX] = "";
        __system_property_get("debug.cricket07.waitprof", v);
        g_queue_prof = atoi(v);
    }
    double wait_start = g_queue_prof ? queue_ms() : 0;
    int blocked = 0;
    while(g_queue_chunks && (g_queue_bytes+q->bytes>(32u<<20) || g_queue_chunks>=8 ||
                             (frame && g_queue_frames>=2)))
    {
        blocked = 1;
        pthread_cond_wait(&g_queue_cond,&g_queue_lock);
    }
    if (wait_start && blocked) { g_queue_waits++; g_queue_wait_ms += queue_ms() - wait_start; }
    if(g_queue_tail) g_queue_tail->next=q; else g_queue_head=q;
    g_queue_tail=q;g_queue_bytes+=q->bytes;g_queue_chunks++;g_queue_frames+=frame;
    if (g_queue_prof) {
        static unsigned frames;
        if (g_queue_frames > g_queue_peak_frames) g_queue_peak_frames = g_queue_frames;
        if (g_queue_chunks > g_queue_peak_chunks) g_queue_peak_chunks = g_queue_chunks;
        if (g_queue_bytes > g_queue_peak_bytes) g_queue_peak_bytes = g_queue_bytes;
        if (frame && ++frames == 120) {
            fprintf(stderr, "[waitprof] 120 frames: queue waits %u %.2f ms/frame, worker idle %.2f ms/frame, peak %u frames %u chunks %.2f MiB\n",
                g_queue_waits, g_queue_wait_ms / 120, g_worker_idle_ms / 120,
                g_queue_peak_frames, g_queue_peak_chunks, g_queue_peak_bytes / 1048576.);
            frames = 0; g_queue_waits = g_queue_peak_frames = g_queue_peak_chunks = 0;
            g_queue_peak_bytes = 0; g_queue_wait_ms = g_worker_idle_ms = 0;
        }
    }
    pthread_cond_broadcast(&g_queue_cond);
    pthread_mutex_unlock(&g_queue_lock);
    g_cb=NULL;g_cb_len=g_cb_cap=0;g_snapshots=NULL;g_snapshot_bytes=0;g_snapshot_end=0;
}
static int render_init_android(void) {
    g_render_game_tid=(long)syscall(SYS_gettid);
    char v[PROP_VALUE_MAX]="";
    __system_property_get("debug.cricket07.glthread",v);
    const char *renderer=getenv("RC_RENDERER");
    if((!v[0] || atoi(v)) && (!renderer || !strcmp(renderer,"gles") || !strcmp(renderer,"gl"))) {
        pthread_t t;
        pthread_mutex_lock(&g_queue_lock);
        if (g_worker_started) {
            while(!g_worker_ready) pthread_cond_wait(&g_queue_cond,&g_queue_lock);
            int ok=g_worker_ok;
            pthread_mutex_unlock(&g_queue_lock);
            return ok;
        }
        if(!pthread_create(&t,NULL,render_worker,NULL)) {
            g_worker_started=1;
            pthread_detach(t);
            while(!g_worker_ready) pthread_cond_wait(&g_queue_cond,&g_queue_lock);
            g_async=g_worker_ok;
            pthread_mutex_unlock(&g_queue_lock);
            fprintf(stderr,"[render] GL worker %s, queue thresholds 32 MB / 2 frames\n",g_async?"enabled":"failed");
            return g_worker_ok;
        }
        pthread_mutex_unlock(&g_queue_lock);
    }
    return gpu_init_native();
}
#endif

#ifdef __EMSCRIPTEN__
/* browser: completed command chunks go to the page's thread (web_gpu.c) */
void web_queue_chunk(uint8_t *buf, size_t len, int ends_frame);
int web_queued_frames(void);
int web_gpu_ready(void);

static void cmd_end(void) {}

static void cmd_flush(int ends_frame) {
    if (!g_cb_len && !ends_frame) return;
    web_queue_chunk(g_cb, g_cb_len, ends_frame);   /* takes ownership */
    g_cb = NULL; g_cb_len = g_cb_cap = 0;
}
#else
/* native: run each command as soon as it is recorded */
static void cmd_end(void) {
#ifdef __ANDROID__
    if (g_async) {
        /* Only the last command is new: earlier commands are already owned. */
        if (!g_cb_len || g_snapshot_end > g_cb_len) g_snapshot_end=0;
        const CmdHdr *last=NULL;
        for(size_t off=g_snapshot_end;off<g_cb_len;) {
            CmdHdr *h=(CmdHdr *)(g_cb+off);
            last=h;
            if(h->type==CMD_DRAW_VS) snapshot_draw((CmdDrawVs *)h);
            off+=h->size;
        }
        g_snapshot_end=g_cb_len;
        if(last && last->type!=CMD_PRESENT && (g_cb_len>(1u<<20) || g_snapshot_bytes>(8u<<20))) {
            queue_flush(0);g_snapshot_end=0;
        }
        return;
    }
#endif
    size_t off = 0;
    while (off < g_cb_len) {
        const CmdHdr *h = (const CmdHdr *)(g_cb + off);
        gpu_exec(h);
        off += h->size;
    }
    g_cb_len = 0;
}
static void cmd_flush(int ends_frame) {
#ifdef __ANDROID__
    if(g_async) queue_flush(ends_frame);
    /* With the GL worker the game thread no longer parks inside present: park it here instead. */
    if(ends_frame) android_guest_wait_active();
#else
    (void)ends_frame;
#endif
}
#endif

/* ------------------------------------------------------------------ debugging aids
 * RC_SCREENSHOTS="120,600" saves /tmp/rc_frame_N.png; `touch /tmp/rc_snap` or RC_CAPTURE=N logs
 * every draw of a frame and saves the back buffer after each one (native only). */

static int g_snap_detail;
int g_gpu_vs;   /* set by an executor that runs vertex shaders itself (render_gles.c) */
static uint32_t g_f_drawn;
static uint32_t g_trace_vs;

static int want_screenshot(uint32_t frame) {
    static uint32_t last_check;
    static int cap_frame = -1;
    if (cap_frame < 0) {
        cap_frame = getenv("RC_CAPTURE") ? atoi(getenv("RC_CAPTURE")) : 0;
        g_trace_vs = getenv("RC_TRACE_VS") ? (uint32_t)strtoul(getenv("RC_TRACE_VS"), NULL, 16) : 0;
    }
    if (cap_frame && frame + 1 == (uint32_t)cap_frame) { g_snap_detail = 1; return 0; }
    if (frame - last_check >= 15) {
        last_check = frame;
        if (!access("/tmp/rc_snap", F_OK)) {
            unlink("/tmp/rc_snap");
            g_snap_detail = 1;
            return 0;
        }
    }
    if (g_snap_detail) {
        g_snap_detail = 0;
        fprintf(stderr, "[snap] frame %u: %u draws\n", frame, g_f_drawn);
        return 1;
    }
    static const char *list = (const char *)1;
    if (list == (const char *)1) list = getenv("RC_SCREENSHOTS");
    if (!list) return 0;
    char tmp[64];
    snprintf(tmp, sizeof tmp, "%u", frame);
    for (const char *p = list; *p;) {
        size_t n = strcspn(p, ",");
        if (n == strlen(tmp) && !strncmp(p, tmp, n)) return 1;
        p += n + (p[n] == ',');
    }
    return 0;
}

/* ------------------------------------------------------------------ render target tracking */

static CmdTarget g_last_target;   /* zero: back buffer, not yet sent */
static int g_target_sent;
static uint32_t g_tgt_lw, g_tgt_lh;

static void select_target(Device *d) {
    const DevState *st = &d->st;
    Surface *rt = st->render_target && st->render_target != d->backbuffer ? com_data(st->render_target) : NULL;
    Surface *ds = st->depth_stencil && st->depth_stencil != d->depth ? com_data(st->depth_stencil) : NULL;
    CmdTarget t;
    memset(&t, 0, sizeof t);
    if (rt) { t.color_id = rt->gpu_id; t.color_w = rt->width; t.color_h = rt->height; t.lw = rt->width; t.lh = rt->height; }
    else { t.lw = d->width; t.lh = d->height; }
    if (ds) { t.depth_id = ds->gpu_id; t.depth_w = ds->width; t.depth_h = ds->height; }
    g_tgt_lw = t.lw; g_tgt_lh = t.lh;
    if (g_target_sent && !memcmp(&t.color_id, &g_last_target.color_id, sizeof t - sizeof t.h)) return;
    if (g_snap_detail)
        fprintf(stderr, "[target] color %u (%ux%u, logical %ux%u) depth %u\n", t.color_id, t.color_w, t.color_h, t.lw, t.lh,
                t.depth_id);
    CmdTarget *c = cmd_alloc(CMD_TARGET, sizeof *c);
    memcpy(&c->color_id, &t.color_id, sizeof t - sizeof t.h);
    cmd_end();
    g_last_target = t;
    g_target_sent = 1;
}

/* ------------------------------------------------------------------ vertices */

typedef struct { uint32_t stride, pos_type, has_normal, has_psize, has_diffuse, has_specular, ntex,
                 off_normal, off_diffuse, off_specular, off_tex[8]; } FvfLayout;

static void fvf_layout(uint32_t fvf, FvfLayout *L) {
    memset(L, 0, sizeof *L);
    uint32_t off = 0;
    L->pos_type = fvf & 0xE;
    switch (L->pos_type) {
    case 0x2: off = 12; break;              /* XYZ */
    case 0x4: off = 16; break;              /* XYZRHW */
    case 0x6: off = 16; break; case 0x8: off = 20; break; case 0xA: off = 24; break;   /* XYZB1-3 */
    case 0xC: off = 28; break; case 0xE: off = 32; break;
    }
    if (fvf & 0x10) { L->has_normal = 1; L->off_normal = off; off += 12; }
    if (fvf & 0x20) { L->has_psize = 1; off += 4; }
    if (fvf & 0x40) { L->has_diffuse = 1; L->off_diffuse = off; off += 4; }
    if (fvf & 0x80) { L->has_specular = 1; L->off_specular = off; off += 4; }
    L->ntex = (fvf >> 8) & 0xF;
    for (uint32_t i = 0; i < L->ntex && i < 8; i++) {
        L->off_tex[i] = off;
        uint32_t f = (fvf >> (16 + 2 * i)) & 3;
        off += f == 0 ? 8 : f == 1 ? 12 : f == 2 ? 16 : 4;
    }
    L->stride = off;
}

static void convert_vertex(const uint8_t *v, const FvfLayout *L, CVert *o) {
    float f[4] = { 0, 0, 0, 1 };
    memcpy(f, v, L->pos_type == 0x4 ? 16 : 12);
    o->x = f[0]; o->y = f[1]; o->z = f[2]; o->w = L->pos_type == 0x4 ? f[3] : 1.f;
    o->diffuse = 0xFFFFFFFFu; o->specular = 0;
    if (L->has_diffuse) memcpy(&o->diffuse, v + L->off_diffuse, 4);
    if (L->has_specular) memcpy(&o->specular, v + L->off_specular, 4);
    memset(o->tc, 0, sizeof o->tc);
    for (uint32_t t = 0; t < 4; t++) {
        o->tc[t][3] = 1.f;
        if (t < L->ntex) memcpy(o->tc[t], v + L->off_tex[t], 8);
    }
}

static void mat_mul(const float *a, const float *b, float *r) {
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) {
            float s = 0;
            for (int k = 0; k < 4; k++) s += a[i * 4 + k] * b[k * 4 + j];
            r[i * 4 + j] = s;
        }
}

static uint32_t pack_color(const float *f) {   /* RGBA floats -> D3DCOLOR (ARGB) */
    uint32_t b[4];
    for (int i = 0; i < 4; i++) { float v = f[i] < 0 ? 0 : f[i] > 1 ? 1 : f[i]; b[i] = (uint32_t)(v * 255.f + 0.5f); }
    return b[2] | b[1] << 8 | b[0] << 16 | b[3] << 24;
}

static void unpack_color(uint32_t c, float *o) {
    o[0] = ((c >> 16) & 255) / 255.f; o[1] = ((c >> 8) & 255) / 255.f; o[2] = (c & 255) / 255.f; o[3] = (c >> 24) / 255.f;
}

/* ------------------------------------------------------------------ textures */

static uint32_t sampler_key(const uint32_t *tss) {
    uint32_t mag = tss[16] >= 2, min = tss[17] >= 2, mip = tss[18];
    uint32_t au = tss[13] & 7, av = tss[14] & 7;
    return mag | min << 1 | (mip & 3) << 2 | au << 4 | av << 7;   /* < 1024 */
}

/* send a texture's contents if they changed since the last upload */
/* DXT textures go to the GPU as BC blocks when it can sample them: 4-8x less GPU memory than RGBA8 (a match
   needs hundreds of MB uncompressed, more than some GPUs/browsers give a page). WebGPU wants whole blocks,
   so the base level must be a multiple of 4; other textures are converted. */
static uint32_t bc_format(const Texture *t) {
    if (!g_gpu_bc || !format_is_dxt(t->format) || t->lw[0] % 4 || t->lh[0] % 4) return TEXFMT_RGBA8;
    return t->format == FMT_DXT1 ? TEXFMT_BC1 : t->format <= FMT_DXT3 ? TEXFMT_BC2 : TEXFMT_BC3;
}

static void sync_texture(Device *d, Texture *t) {
    if (t->sent_version == t->version) return;
    uint32_t fmt = bc_format(t), bs = fmt == TEXFMT_BC1 ? 8 : 16;
    size_t total = 0;
    for (uint32_t l = 0; l < t->levels && l < 14; l++)
        total += fmt ? (size_t)((t->lw[l] + 3) / 4) * ((t->lh[l] + 3) / 4) * bs : (size_t)t->lw[l] * t->lh[l] * 4;
    CmdUploadTex *c = cmd_alloc(CMD_UPLOAD_TEX, sizeof *c + total);
    c->id = t->gpu_id;
    c->levels = t->levels < 14 ? t->levels : 14;
    c->fmt = fmt;
    if (fmt) {
        uint8_t *out = (uint8_t *)(c + 1);
        for (uint32_t l = 0; l < c->levels; l++) {
            uint32_t bw = (t->lw[l] + 3) / 4, bh = (t->lh[l] + 3) / 4;
            c->w[l] = t->lw[l]; c->h_[l] = t->lh[l];
            for (uint32_t by = 0; by < bh; by++) memcpy(out + (size_t)by * bw * bs, HP(t->mem[0][l] + by * t->pitch[l]), (size_t)bw * bs);
            out += (size_t)bw * bh * bs;
        }
        cmd_end();
        t->sent_version = t->version;
        return;
    }
    uint8_t *out = (uint8_t *)(c + 1);
    const uint8_t *pal = d->st.palette_current < 1024 ? g_palettes[d->st.palette_current] : NULL;
    for (uint32_t l = 0; l < c->levels; l++) {
        uint32_t w = t->lw[l], h = t->lh[l];
        c->w[l] = w; c->h_[l] = h;
        if (!texture_to_rgba8(t->format, HP(t->mem[0][l]), t->pitch[l], w, h, out, pal)) {
            static int warned;
            if (!warned++) fprintf(stderr, "[render] unsupported texture format %x\n", t->format);
            memset(out, 255, (size_t)w * h * 4);
        }
        out += (size_t)w * h * 4;
    }
    cmd_end();
    t->sent_version = t->version;
}

/* ------------------------------------------------------------------ clears */

static void clear_quad(Device *d, float x1, float y1, float x2, float y2, uint32_t flags, uint32_t color, float z) {
    if (x2 <= x1 || y2 <= y1 || !(flags & 3)) return;
    CmdDraw *c = cmd_alloc(CMD_DRAW, sizeof *c + 6 * sizeof(CVert));
    c->key = (PKey){ 0, 2, 1, 1, 1, (flags & 2) ? 1u : 0u, 8, 1, (flags & 1) ? 0xFu : 0u, TOPO_TRIANGLES, 0 };
    c->full_viewport = 1;
    c->minz = 0.f; c->maxz = 1.f;
    c->capture_index = -1;
    for (int i = 0; i < 4; i++) c->samp_key[i] = sampler_key(d->st.tss[i]);
    c->u.vp[2] = (float)g_tgt_lw; c->u.vp[3] = (float)g_tgt_lh;
    c->u.flags[0] = 1;   /* pre-transformed */
    c->u.st0[0] = 1;     /* stage disabled: output = diffuse */
    c->nverts = 6;
    CVert *v = (CVert *)(c + 1);
    const float px[6] = { x1, x2, x1, x1, x2, x2 }, py[6] = { y1, y1, y2, y2, y1, y2 };
    for (int i = 0; i < 6; i++) { v[i].x = px[i] - 0.5f; v[i].y = py[i] - 0.5f; v[i].z = z; v[i].w = 1.f; v[i].diffuse = color; }
    cmd_end();
}

static void rec_clear_impl(Device *d, uint32_t count, uint32_t rects, uint32_t flags, uint32_t color, float z,
                      uint32_t stencil) {
    select_target(d);
    const DevState *st = &d->st;
    float vx1 = (float)st->viewport.x, vy1 = (float)st->viewport.y;
    float vx2 = vx1 + (float)(st->viewport.w ? st->viewport.w : g_tgt_lw);
    float vy2 = vy1 + (float)(st->viewport.h ? st->viewport.h : g_tgt_lh);
    int full = !count && vx1 <= 0 && vy1 <= 0 && vx2 >= (float)g_tgt_lw && vy2 >= (float)g_tgt_lh;
    if (full) {
        CmdClear *c = cmd_alloc(CMD_CLEAR, sizeof *c);
        c->flags = flags & 7; c->color = color; c->z = z; c->stencil = stencil;
        cmd_end();
        return;
    }
    /* Direct3D clears only the viewport (or the given rects): draw quads instead of a pass clear */
    for (uint32_t i = 0; i < (count ? count : 1); i++) {
        float x1 = vx1, y1 = vy1, x2 = vx2, y2 = vy2;
        if (count && rects) {
            int32_t r[4];
            memcpy(r, HP(rects + 16 * i), 16);
            if (r[0] > x1) x1 = (float)r[0];
            if (r[1] > y1) y1 = (float)r[1];
            if (r[2] < x2) x2 = (float)r[2];
            if (r[3] < y2) y2 = (float)r[3];
        }
        clear_quad(d, x1, y1, x2, y2, flags, color, z);
    }
}

/* ------------------------------------------------------------------ draw */

static void rec_draw_impl(Device *d, uint32_t prim, uint32_t prim_count, uint32_t start_vertex, uint32_t num_vertices,
                     const uint8_t *vertices_up, uint32_t up_stride, const void *indices, int index32,
                     uint32_t start_index) {
    DevState *st = &d->st;
    (void)num_vertices;
    if (!prim_count) return;
    Shader *sh = (st->vs & 1) ? shader_get(st->vs) : NULL;   /* vertex shader handle (FVFs have bit 0 clear) */
    if ((st->vs & 1) && !sh) return;
    g_f_drawn++;
    select_target(d);
    if (g_snap_detail) {
        Texture *t0 = com_data(st->texture[0]), *t1 = com_data(st->texture[1]);
        fprintf(stderr, "[draw] #%04u vs %x ps %x prim %u n %u | tex0 %s fmt %x tex1 %s fmt %x | tss0 op %u a %u,%u aop %u | "
                "tss1 op %u | blend %u %u/%u atest %u\n", g_f_drawn - 1, st->vs, st->ps, prim, prim_count,
                t0 ? (t0->type == RT_TEXTURE ? "2d" : "cube") : "-", t0 ? t0->format : 0,
                t1 ? (t1->type == RT_TEXTURE ? "2d" : "cube") : "-", t1 ? t1->format : 0,
                st->tss[0][1], st->tss[0][2], st->tss[0][3], st->tss[0][4], st->tss[1][1], st->rs[27], st->rs[19],
                st->rs[20], st->rs[15]);
    }

    FvfLayout L;
    fvf_layout(sh ? 0x2 /* XYZ: transformed by the shader */ : st->vs, &L);
    const uint8_t *vb = NULL;
    uint32_t stride;
    if (vertices_up) { vb = vertices_up; stride = up_stride; }
    else {
        Buffer *b = com_data(st->stream_vb[0]);
        if (!b && !sh) return;
        if (b) vb = HP(b->mem);
        stride = st->stream_stride[0];
    }
    if (!stride && !sh) stride = L.stride;
    uint32_t base = indices && !vertices_up ? st->base_vertex : 0;

    /* Native retained buffers use original indices/topology. Attribute offsets
       implement BaseVertex even on ES 3.0. UP and capture keep the reference path. */
    Buffer *native_ib = NULL;
    uint32_t native_count = geometry_count(prim, prim_count);
#ifdef __ANDROID__
    if (sh && g_gpu_vs && !g_snap_detail && !vertices_up && indices &&
        native_count && vs_gpu_capable(sh) && gles_retained_geometry()) {
        Buffer *ib = com_data(st->ib);
        if (ib && indices == HP(ib->mem) &&
            geometry_fits(ib->size, start_index, native_count, index32 ? 4 : 2)) {
            int valid = num_vertices && (uint64_t)base + start_vertex + num_vertices <= UINT32_MAX;
            for (int i = 0; i < 16 && valid; i++) {
                int stream, type, offset;
                if (!vs_input(sh, i, &stream, &type, &offset)) continue;
                Buffer *sb = com_data(st->stream_vb[stream]);
                if (sb && st->stream_stride[stream] &&
                    !geometry_fits(sb->size, base + start_vertex, num_vertices, st->stream_stride[stream])) valid = 0;
            }
            if (valid) native_ib = ib;
        }
    }
#endif
    /* expand to a list topology for the reference path */
    uint32_t topo, n = 0;
    uint32_t cap = prim_count * 3 + 4;
    uint32_t *idx = native_ib ? NULL : malloc(4 * cap);
    if (native_ib) { n = native_count; topo = TOPO_TRIANGLES; }
    else {
#define IDX(i) (indices ? (index32 ? ((const uint32_t *)indices)[start_index + (i)] : ((const uint16_t *)indices)[start_index + (i)]) + base : start_vertex + (i))
    switch (prim) {
    case 1: topo = TOPO_POINTS; for (uint32_t i = 0; i < prim_count; i++) idx[n++] = IDX(i); break;
    case 2: topo = TOPO_LINES; for (uint32_t i = 0; i < 2 * prim_count; i++) idx[n++] = IDX(i); break;
    case 3: topo = TOPO_LINES;
        for (uint32_t i = 0; i < prim_count; i++) { idx[n++] = IDX(i); idx[n++] = IDX(i + 1); } break;
    case 4: topo = TOPO_TRIANGLES; for (uint32_t i = 0; i < 3 * prim_count; i++) idx[n++] = IDX(i); break;
    case 5: topo = TOPO_TRIANGLES;
        for (uint32_t i = 0; i < prim_count; i++) {
            if (i & 1) { idx[n++] = IDX(i + 1); idx[n++] = IDX(i); idx[n++] = IDX(i + 2); }
            else { idx[n++] = IDX(i); idx[n++] = IDX(i + 1); idx[n++] = IDX(i + 2); }
        }
        break;
    case 6: topo = TOPO_TRIANGLES;
        for (uint32_t i = 0; i < prim_count; i++) { idx[n++] = IDX(0); idx[n++] = IDX(i + 1); idx[n++] = IDX(i + 2); }
        break;
    default: free(idx); return;
    }
#undef IDX
    }

    /* textures first: an upload is its own command and must precede the draw */
    for (int s = 0; s < 4; s++) {
        Texture *t = com_data(st->texture[s]);
        if (t && t->type == RT_TEXTURE && !(t->usage & 1)) sync_texture(d, t);
    }

    CmdDraw *c;
    if (sh && g_gpu_vs && !g_snap_detail && vs_gpu_capable(sh)) {
        /* the executor runs the vertex shader: hand it the raw vertex range and the indices */
        uint32_t lo = 0xFFFFFFFFu, hi = 0;
        if (native_ib) { lo = base + start_vertex; hi = lo + num_vertices - 1; }
        else for (uint32_t i = 0; i < n; i++) { if (idx[i] < lo) lo = idx[i]; if (idx[i] > hi) hi = idx[i]; }
        if (!n) lo = 0;
        CmdDrawVs *cx = cmd_alloc(CMD_DRAW_VS, sizeof *cx + (native_ib ? 0 : (size_t)n * 4));
        c = &cx->d;
        c->nverts = 0;
        c->capture_index = -1;
        cx->vs = st->vs; cx->lo = lo; cx->hi = hi; cx->nidx = n;
        if (vertices_up) { cx->stream_ptr[0] = (uint64_t)(uintptr_t)vertices_up; cx->stream_stride[0] = up_stride; }
        else
            for (int s = 0; s < 16; s++) {
                Buffer *sb = com_data(st->stream_vb[s]);
                if (sb) { cx->stream_ptr[s] = (uint64_t)(uintptr_t)HP(sb->mem); cx->stream_stride[s] = st->stream_stride[s]; }
            }
        if (native_ib) {
            cx->native_prim = prim; cx->base_vertex = base; cx->start_index = start_index;
            cx->index32 = index32; cx->index_id = native_ib->gpu_id;
            cx->index_version = native_ib->version; cx->index_size = native_ib->size;
            cx->index_ptr = (uint64_t)(uintptr_t)indices;
            for (int s = 0; s < 16; s++) {
                Buffer *sb = com_data(st->stream_vb[s]);
                if (sb) { cx->stream_id[s] = sb->gpu_id; cx->stream_version[s] = sb->version; cx->stream_size[s] = sb->size; }
            }
        }
        float cbuf[96][4];
        memcpy(cx->consts, vs_constants(sh, (const float (*)[4])st->vs_const, cbuf), sizeof cx->consts);
        uint32_t *ix = (uint32_t *)(cx + 1);
        if (!native_ib) for (uint32_t i = 0; i < n; i++) ix[i] = idx[i] - lo;
        goto state;
    }
    c = cmd_alloc(CMD_DRAW, sizeof *c + (size_t)n * sizeof(CVert));
    CVert *cv = (CVert *)(c + 1);
    c->nverts = n;
    c->capture_index = g_snap_detail ? (int32_t)(g_f_drawn - 1) : -1;
    if (sh) {
        VsStreams vss;
        memset(&vss, 0, sizeof vss);
        if (vertices_up) { vss.data[0] = vertices_up; vss.stride[0] = up_stride; }
        else
            for (int s = 0; s < 16; s++) {
                Buffer *sb = com_data(st->stream_vb[s]);
                if (sb) { vss.data[s] = HP(sb->mem); vss.stride[s] = st->stream_stride[s]; }
            }
        float wv[16], ff_mvp[16];
        mat_mul(st->transform[256], st->transform[2], wv);
        mat_mul(wv, st->transform[3], ff_mvp);
        vss.ff_mvp = ff_mvp;
        /* run the shader once per distinct vertex: over the referenced range when it is compact */
        uint32_t lo = 0xFFFFFFFFu, hi = 0;
        for (uint32_t i = 0; i < n; i++) { if (idx[i] < lo) lo = idx[i]; if (idx[i] > hi) hi = idx[i]; }
        uint32_t range = n ? hi - lo + 1 : 0;
        int use_range = range <= 2 * n + 64;
        CVert *tmp = use_range ? malloc(sizeof(CVert) * (range ? range : 1)) : NULL;
        float cbuf[96][4];
        const float (*vc)[4] = vs_constants(sh, (const float (*)[4])st->vs_const, cbuf);
        uint32_t nrun = use_range ? range : n;
        uint32_t *run_idx = use_range ? malloc(sizeof(uint32_t) * (nrun ? nrun : 1)) : idx;
        if (use_range) for (uint32_t i = 0; i < nrun; i++) run_idx[i] = lo + i;
        VsOut *outs = malloc(sizeof(VsOut) * (nrun ? nrun : 1));
        extern int vs_trace;
        if (g_snap_detail && st->vs == g_trace_vs && nrun) {   /* trace the first vertex the slow way */
            vs_trace = 1;
            vs_run(sh, vc, &vss, run_idx[0], &outs[0]);
            vs_trace = 0;
        }
        vs_run_batch(sh, vc, &vss, run_idx, nrun, outs);
        for (uint32_t i = 0; i < nrun; i++) {
            const VsOut *o = &outs[i];
            CVert *v = use_range ? &tmp[i] : &cv[i];
            v->x = o->pos[0]; v->y = o->pos[1]; v->z = o->pos[2]; v->w = o->pos[3];
            v->diffuse = pack_color(o->d0); v->specular = pack_color(o->d1);
            memcpy(v->tc, o->tex, sizeof v->tc);
        }
        free(outs);
        if (use_range) free(run_idx);
        if (use_range) { for (uint32_t i = 0; i < n; i++) cv[i] = tmp[idx[i] - lo]; free(tmp); }
    } else {
        for (uint32_t i = 0; i < n; i++) convert_vertex(vb + (size_t)idx[i] * stride, &L, &cv[i]);
    }
state:
    free(idx);

    for (int s = 0; s < 4; s++) {
        Texture *t = com_data(st->texture[s]);
        c->samp_key[s] = sampler_key(st->tss[s]);
        if (t && t->type == RT_TEXTURE && (t->usage & 1)) {
            Surface *s0 = t->surfaces[0][0] ? com_data(t->surfaces[0][0]) : NULL;
            if (s0) { c->slot_kind[s] = TS_RTSURF; c->slot_id[s] = s0->gpu_id; }
        } else if (t && t->type == RT_TEXTURE) {
            c->slot_kind[s] = TS_TEX; c->slot_id[s] = t->gpu_id;
        }
    }
    c->pixel_shader = st->ps;

    Uniforms *u = &c->u;
    if (!sh && L.pos_type != 0x4) {
        float wv[16];
        mat_mul(st->transform[256], st->transform[2], wv);    /* WORLD * VIEW */
        mat_mul(wv, st->transform[3], u->mvp);                /* * PROJECTION */
    }
    u->vp[0] = (float)st->viewport.x; u->vp[1] = (float)st->viewport.y;
    u->vp[2] = (float)(st->viewport.w ? st->viewport.w : g_tgt_lw);
    u->vp[3] = (float)(st->viewport.h ? st->viewport.h : g_tgt_lh);
    u->flags[0] = sh ? 2 : L.pos_type == 0x4;
    u->flags[1] = st->rs[15] ? st->rs[25] : 0;                 /* ALPHATESTENABLE ? ALPHAFUNC */
    u->flags[2] = st->rs[29] != 0;                             /* SPECULARENABLE */
    u->flags[3] = !sh && L.pos_type != 0x4 && st->rs[137] && !L.has_normal;  /* LIGHTING without normals: ambient */
    for (int s = 0; s < 2; s++) {
        const uint32_t *t = st->tss[s];
        uint32_t *a = s ? u->st1 : u->st0, *b = s ? u->st1b : u->st0b;
        a[0] = t[1]; a[1] = t[2]; a[2] = t[3]; a[3] = t[4];
        b[0] = t[5]; b[1] = t[6]; b[2] = sh ? (uint32_t)s : t[11] & 7; b[3] = (t[26] & 255) | (t[27] & 255) << 8;
    }
    unpack_color(st->rs[60], u->tfactor);
    u->misc[0] = (st->rs[24] & 255) / 255.f;
    for (int i = 0; i < 4; i++) u->mat_diffuse[i] = 1.f;
    if (u->flags[3]) {
        /* no normals: lit color is emissive + ambient * material ambient (diffuse lighting needs a normal) */
        float amb[4];
        unpack_color(st->rs[139], amb);
        for (int i = 0; i < 3; i++) { u->mat_diffuse[i] = 0.f; u->ambient[i] = amb[i] * st->material[8 + i] + st->material[12 + i]; }
        u->mat_diffuse[3] = 1.f;
        if (st->rs[141] && L.has_diffuse && st->rs[147] == 1) {  /* COLORVERTEX + AMBIENTMATERIALSOURCE=COLOR1 */
            for (int i = 0; i < 3; i++) { u->mat_diffuse[i] = amb[i]; u->ambient[i] = st->material[12 + i]; }
        }
    }
    memcpy(u->psc, st->ps_const, sizeof u->psc);
    for (int s = 0; s < 4; s++) {
        memcpy(u->bem[s], &st->tss[s][7], 16);        /* BUMPENVMAT00, 01, 10, 11 (float bits) */
        memcpy(&u->bel[s][0], &st->tss[s][22], 4);    /* BUMPENVLSCALE */
        memcpy(&u->bel[s][1], &st->tss[s][23], 4);    /* BUMPENVLOFFSET */
    }

    PKey k = { st->rs[27] != 0, st->rs[19], st->rs[20], st->rs[171] ? st->rs[171] : 1, st->rs[7] != 0 && st->depth_stencil,
               st->rs[14], st->rs[23], st->rs[22], st->rs[168] & 0xF, topo, st->ps };
    if (L.pos_type == 0x4) k.cull = 1;  /* keep 2D simple: no culling for pre-transformed vertices */
    else if (k.cull == 2) k.cull = 3; else if (k.cull == 3) k.cull = 2;  /* D3D CW/CCW culls back/front with CW front */
    c->key = k;
    c->vp[0] = (float)st->viewport.x; c->vp[1] = (float)st->viewport.y;
    c->vp[2] = (float)(st->viewport.w ? st->viewport.w : g_tgt_lw);
    c->vp[3] = (float)(st->viewport.h ? st->viewport.h : g_tgt_lh);
    c->minz = st->viewport.minz;
    c->maxz = st->viewport.maxz > st->viewport.minz ? st->viewport.maxz : 1.f;
    cmd_end();
}

/* ------------------------------------------------------------------ frames, readback, resources */

static int rec_init(Device *d) {
    (void)d;
#ifdef __EMSCRIPTEN__
    while (!web_gpu_ready()) usleep(1000);   /* the page creates the WebGPU device before starting the game */
    return 1;
#elif defined(__ANDROID__)
    return render_init_android();
#else
    return gpu_init_native();
#endif
}

static void rec_present_impl(Device *d) {
    CmdPresent *c = cmd_alloc(CMD_PRESENT, sizeof *c);
    c->frame = d->frame;
    c->screenshot = (uint32_t)want_screenshot(d->frame);
    cmd_end();
    cmd_flush(1);
    g_target_sent = 0;   /* the executor ends every frame on the back buffer */
    g_f_drawn = 0;
#ifdef __EMSCRIPTEN__
    /* Don't run ahead of the display: two frames queued (a slow frame doesn't skip a vsync). Online every
       queued frame is a frame of input latency on top of the lockstep delay, so RC_QUEUE=1 (?queue=1 on
       the page) allows one there, for a machine that simulates a frame well within 16 ms. */
    static int depth = -1;
    if (depth < 0) {
        const char *q = getenv("RC_QUEUE");
        depth = q ? atoi(q) : 2;
        if (depth < 1) depth = 1;
    }
    while (web_queued_frames() >= depth) usleep(1000);
#endif
}

static void rec_readback_impl(Device *d, Surface *s) {
    int is_bb = com_data(d->backbuffer) == s;
    if (!is_bb && !s->is_rt) return;
    if (!s->mem) s->mem = heap_alloc(s->pitch * s->height + 16, 1);
    volatile int done = 0;
    CmdReadback *c = cmd_alloc(CMD_READBACK, sizeof *c);
    c->id = is_bb ? 0 : s->gpu_id;
    c->w = s->width; c->h_ = s->height; c->fmt = s->format; c->pitch = s->pitch; c->guest_mem = s->mem;
    c->done_ptr = (uint64_t)(uintptr_t)&done;
    cmd_end();
    cmd_flush(0);
    while (!__atomic_load_n(&done, __ATOMIC_ACQUIRE)) usleep(200);   /* natively it already ran */
}

static void rec_upload_surface_impl(Device *d, Surface *s) {
    if (!s->mem || s->is_depth || com_data(d->backbuffer) == s) return;
    CmdUploadSurf *c = cmd_alloc(CMD_UPLOAD_SURF, sizeof *c + (size_t)s->width * s->height * 4);
    c->id = s->gpu_id; c->w = s->width; c->h_ = s->height;
    if (!texture_to_rgba8(s->format, HP(s->mem), s->pitch, s->width, s->height, (uint8_t *)(c + 1), NULL))
        memset(c + 1, 0, (size_t)s->width * s->height * 4);
    cmd_end();
}

static void rec_destroy_texture_impl(Texture *t) {
    if (t->sent_version == 0xFFFFFFFFu) return;   /* never reached the GPU */
    CmdDestroy *c = cmd_alloc(CMD_DESTROY_TEX, sizeof *c);
    c->id = t->gpu_id;
    cmd_end();
}

static void rec_destroy_surface_impl(Surface *s) {
    CmdDestroy *c = cmd_alloc(CMD_DESTROY_SURF, sizeof *c);
    c->id = s->gpu_id;
    cmd_end();
}

/* ------------------------------------------------------------------ locked entry points */

static void rec_clear(Device *d, uint32_t count, uint32_t rects, uint32_t flags, uint32_t color, float z, uint32_t stencil) {
    rec_enter(); rec_clear_impl(d, count, rects, flags, color, z, stencil); rec_leave();
}
static void rec_draw(Device *d, uint32_t prim, uint32_t prim_count, uint32_t start_vertex, uint32_t num_vertices,
                     const uint8_t *vertices_up, uint32_t up_stride, const void *indices, int index32, uint32_t start_index) {
    rec_enter();
    rec_draw_impl(d, prim, prim_count, start_vertex, num_vertices, vertices_up, up_stride, indices, index32, start_index);
    rec_leave();
}
static void rec_present(Device *d) { rec_enter(); rec_present_impl(d); rec_leave(); }
static void rec_readback(Device *d, Surface *s) { rec_enter(); rec_readback_impl(d, s); rec_leave(); }
static void rec_upload_surface(Device *d, Surface *s) { rec_enter(); rec_upload_surface_impl(d, s); rec_leave(); }
static void rec_destroy_texture(Texture *t) { rec_enter(); rec_destroy_texture_impl(t); rec_leave(); }
static void rec_destroy_surface(Surface *s) { rec_enter(); rec_destroy_surface_impl(s); rec_leave(); }

RenderBackend g_render_gpu = { "webgpu", rec_init, rec_clear, rec_draw, rec_present, rec_destroy_texture,
                               rec_readback, rec_upload_surface, rec_destroy_surface };
