"""Exercise the production cache on a host with a small fake GL storage backend.
Run: python3 engine/tests/retained_cache_test.py (no Android or GPU required).
"""
from pathlib import Path
import subprocess, tempfile
source = (Path(__file__).resolve().parents[1] / 'host/render_gles.c').read_text()
draw = source[source.index('static void exec_draw_vs('):source.index('/* ------------------------------------------------------------------ textures and surfaces */')]
cache = source[source.index('typedef struct GBuffer {'):source.index('static void exec_draw_vs(')]
stubs = r'''
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
typedef unsigned GLuint;
typedef unsigned GLenum;
#define GL_NO_ERROR 0
static unsigned injected_error;
static unsigned glGetError(void) { unsigned e=injected_error;injected_error=0;return e; }
#define GL_ARRAY_BUFFER 1
#define GL_ELEMENT_ARRAY_BUFFER 2
#define GL_STATIC_DRAW 3
#define GL_STREAM_DRAW 4
static int g_powervr;
#define GL_MAP_WRITE_BIT 1
#define GL_MAP_INVALIDATE_BUFFER_BIT 2
#define GL_MAP_UNSYNCHRONIZED_BIT 4
static GLuint g_cur_abuf, element, next_name=1;
static unsigned target_buffer[3], uploads, deletes;
static uint8_t *storage[100];
static int test_mode;
static int glmode(void) { return test_mode; }
static void bind_abuf(GLuint b) { g_cur_abuf=b; target_buffer[1]=b; }
static void glBindBuffer(GLenum t, GLuint b) { target_buffer[t]=b; element=b; }
static void glGenBuffers(int n, GLuint *p) { assert(n==1); *p=next_name++; }
static void glBufferData(GLenum t, uint32_t size, const void *data, int usage) {
    GLuint b=target_buffer[t]; free(storage[b]); storage[b]=malloc(size);
    if(data) memcpy(storage[b],data,size);
    uploads++;
}
static void *glMapBufferRange(GLenum t, unsigned off, unsigned size, unsigned flags) { return storage[target_buffer[t]]+off; }
static int glUnmapBuffer(GLenum t) { return 1; }
static void glDeleteBuffers(int n, GLuint *p) { deletes++; free(storage[*p]); storage[*p]=NULL; }
/* persistent rings (the real pr_alloc fences segments; here a plain bump allocator) */
typedef struct { GLuint buf; uint8_t *map; uint32_t size, pos, seg; uint64_t lap; } PRing;
static int g_persist;
static uint8_t ring_mem_vs[4096], ring_mem_idx[4096];
static PRing g_pr_vs={90,ring_mem_vs,4096}, g_pr_idx={91,ring_mem_idx,4096};
static unsigned pr_allocs, g_pr_waits;
static double g_pr_wait_ms;
static uint32_t pr_alloc(PRing *r, uint32_t bytes, uint32_t align) {
    uint32_t at=(r->pos+align-1)/align*align;
    if(at+bytes>r->size){r->lap++;at=0;}
    r->pos=at+bytes; pr_allocs++; return at;
}
'''
draw_stubs = r'''
#include "render_cmd.h"
typedef int GLint;
typedef int GLsizei;
typedef int GLboolean;
#define GL_FALSE 0
#define GL_FLOAT 4
#define GL_UNSIGNED_BYTE 5
#define GL_SHORT 6
#define GL_UNSIGNED_SHORT 7
#define GL_UNSIGNED_INT 8
#define GL_POINTS 10
#define GL_LINES 11
#define GL_LINE_STRIP 12
#define GL_TRIANGLES 13
#define GL_TRIANGLE_STRIP 14
#define GL_TRIANGLE_FAN 15
#define VRING_SIZE 4096
#define IRING_SIZE 4096
#define PB
#define PE(k)
typedef struct { int unused; } GProg;
typedef struct { GProg g; int loc_c, have_c; float last_c[96][4]; } VsProg;
typedef struct { int unused; } Shader;
static GProg ps;
static VsProg vp;
static Shader sh;
static GLuint g_vao_vs=1,g_vring=80,g_iring=81,g_vs_attr_on,g_vrpos,g_irpos;
static GLenum TOPO[6]={0,GL_POINTS,GL_LINES,0,GL_TRIANGLES,0};
static unsigned attr_buf[16], attr_off[16],draw_buf,draw_off,draw_n,draw_type,draw_topo;
static GProg *ps_program(uint32_t id) { return &ps; }
static VsProg *vs_program(uint32_t a,uint32_t b,int c) { return &vp; }
static Shader *shader_get(uint32_t id) { return &sh; }
static int draw_setup(const CmdDraw *c,GProg *p,int x) { return 1; }
static void glUniform4fv(int a,int b,const float *c) {}
static void bind_vao(GLuint v) {}
static int vs_input(Shader *s,int i,int *stream,int *type,int *offset) {
    if(i>2) return 0;
    *stream=i==1 ? 1:0; *type=2; *offset=i==2 ? 12:0; return 1;
}
static void attr_format(int t,GLint *s,GLenum *g,GLboolean *n) { *s=3;*g=GL_FLOAT;*n=0; }
static void glVertexAttribPointer(GLuint i,GLint s,GLenum t,GLboolean n,GLsizei st,const void *p) {
    attr_buf[i]=g_cur_abuf;attr_off[i]=(unsigned)(uintptr_t)p;
}
static void glEnableVertexAttribArray(GLuint i) {}
static void glDisableVertexAttribArray(GLuint i) {}
static void glVertexAttrib4f(GLuint i,float a,float b,float c,float d) {}
static uint32_t ring_put(GLenum target,GLuint buf,uint32_t *pos,uint32_t size,const void *data,uint32_t bytes) {
    assert(target_buffer[target]==buf);return 16;
}
static void glDrawElements(GLenum topo,GLsizei n,GLenum type,const void *p) {
    draw_buf=element;draw_off=(unsigned)(uintptr_t)p;draw_n=n;draw_type=type;draw_topo=topo;
}
static void glDrawRangeElements(GLenum t,unsigned a,unsigned b,GLsizei n,GLenum ty,const void *p) { glDrawElements(t,n,ty,p); }
static void drew(void) {}
'''
tests = r'''
static GLuint rb(GLenum t, uint32_t id, uint32_t v, uint32_t size, uint64_t p) {
    uint32_t base; GLuint b=retained_buffer(t,id,v,size,p,&base); assert(base==0 || g_persist); return b;
}
static void persistent_ring_test(void) {
    /* a buffer the game rewrites every frame moves into the ring, one copy per version */
    g_persist=1;
    uint8_t d[64]; uint64_t p=(uint64_t)(uintptr_t)d; uint32_t base;
    GLuint own=0;
    for(uint32_t v=0; v<4; v++) {
        memset(d, 40+v, sizeof d);
        GLuint b=retained_buffer(GL_ARRAY_BUFFER, 300, v, 64, p, &base);
        if(v<2) { assert(b!=g_pr_vs.buf && base==0); own=b; assert(storage[own][5]==40+v); }
        else { assert(b==g_pr_vs.buf && g_pr_vs.map[base+5]==40+v && base%16==0); }
        retained_end_frame();
    }
    unsigned allocs=pr_allocs;
    assert(retained_buffer(GL_ARRAY_BUFFER, 300, 3, 64, p, &base)==g_pr_vs.buf && pr_allocs==allocs); /* reused */
    /* stops changing for a while: back to its own buffer, which must be refreshed to version 3 */
    for(int i=0;i<4;i++) retained_end_frame();
    memset(d, 99, sizeof d);
    GLuint b=retained_buffer(GL_ARRAY_BUFFER, 300, 9, 64, p, &base);
    assert(b==own && base==0 && storage[own][5]==99);
    /* index buffers use the index ring */
    for(uint32_t v=0; v<4; v++) { retained_buffer(GL_ELEMENT_ARRAY_BUFFER, 301, v, 32, p, &base); retained_end_frame(); }
    assert(retained_buffer(GL_ELEMENT_ARRAY_BUFFER, 301, 3, 32, p, &base)==g_pr_idx.buf && element==g_pr_idx.buf);
    g_persist=0;
    puts("persistent rings: dynamic buffers move to the ring, reuse per version, own storage refreshed on return passed");
}
int main(int argc, char **argv) {
    g_powervr = argc > 1 ? atoi(argv[1]) : 0;
    test_mode = argc > 2 ? atoi(argv[2]) : 0;
    uint8_t data[64]; memset(data, 17, sizeof data);
    uint64_t ptr=(uint64_t)(uintptr_t)data;
    GLuint a=rb(GL_ARRAY_BUFFER, 1, 0, 64, ptr);
    assert(a && uploads==1 && g_buffer_bytes==64 && storage[a][10]==17);
    assert(rb(GL_ARRAY_BUFFER, 1, 0, 64, ptr)==a && uploads==1);
    memset(data,29,sizeof data);
    rb(GL_ARRAY_BUFFER,1,1,64,ptr);
    assert(uploads==2 && storage[a][10]==29 && g_buffer_bytes==64);
    injected_error=0x505;
    assert(!rb(GL_ARRAY_BUFFER,1,2,64,ptr));
    unsigned retry_uploads=uploads;
    assert(rb(GL_ARRAY_BUFFER,1,2,64,ptr)==a && uploads==retry_uploads+1);
    uploads=2; /* subsequent assertions count independent scenarios */
    GLuint b=rb(GL_ELEMENT_ARRAY_BUFFER,1025,0,64,ptr);
    assert(b!=a && uploads==3 && element==b); /* hash collision, same pointer */
    rb(GL_ARRAY_BUFFER,1,1,32,ptr);
    assert(uploads==4 && g_buffer_bytes==96); /* changed size */
    assert(!rb(GL_ARRAY_BUFFER,0,0,64,ptr));
    assert(!rb(GL_ARRAY_BUFFER,2,0,0,ptr));
    for(int i=0;i<123;i++) retained_end_frame();
    assert(g_buffer_bytes==0 && deletes==2 && !g_cur_abuf);
    struct { CmdDrawVs c; uint32_t indices[6]; } packet={0};
    CmdDrawVs *c=&packet.c;
    c->nidx=6;c->hi=2;c->lo=1;c->native_prim=5;c->base_vertex=1;c->start_index=3;
    c->index_id=8;c->index_size=64;c->index_ptr=ptr;
    for(int i=0;i<2;i++) {
        c->stream_id[i]=5+i;c->stream_size[i]=64;c->stream_stride[i]=16;c->stream_ptr[i]=ptr;
    }
    exec_draw_vs(c);
    assert(draw_topo==GL_TRIANGLE_STRIP && draw_off==6 && draw_type==GL_UNSIGNED_SHORT && draw_n==6);
    assert(attr_buf[0]!=attr_buf[1] && attr_buf[2]==attr_buf[0]);
    assert(attr_off[0]==16 && attr_off[2]==28);
    GLuint ib=draw_buf,vb=attr_buf[0];
    unsigned before=uploads;
    exec_draw_vs(c);assert(uploads==before && draw_buf==ib);
    c->native_prim=0;c->d.key.topo=4;
    exec_draw_vs(c);
    assert(draw_buf==g_iring && attr_buf[0]==g_vring && draw_off==16);
    c->native_prim=6;c->index32=1;
    exec_draw_vs(c);
    assert(draw_topo==GL_TRIANGLE_FAN && draw_off==12 && draw_type==GL_UNSIGNED_INT);
    assert(draw_buf==ib && attr_buf[0]==vb && uploads==before);
    c->stream_version[0]++;exec_draw_vs(c);assert(uploads==before+1);
    for(int i=0;i<130;i++) retained_end_frame();
    persistent_ring_test();
    puts("draw bindings: multi-stream, base/start offsets, 16/32-bit, strips/fans, retained-stream-retained passed");
    puts("retained cache: reuse, invalidation, identity, collision, resize and eviction passed");
}
'''
with tempfile.TemporaryDirectory() as d:
    c=Path(d)/'cache.c'; exe=Path(d)/'cache'
    c.write_text(stubs+draw_stubs+cache+draw+tests)
    subprocess.run(['cc','-I'+str(Path(__file__).resolve().parents[1]/'host'),'-O1','-g','-fsanitize=address,undefined',str(c),'-o',str(exe)],check=True)
    for vendor, mode in [(0,0), (0,8), (1,0), (1,8), (1,64)]:
        subprocess.run([str(exe),str(vendor),str(mode)],check=True)
