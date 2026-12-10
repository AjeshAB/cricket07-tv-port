"""Run production snapshot/queue ownership code on host under ASan/UBSan."""
from pathlib import Path
import subprocess,tempfile
root=Path(__file__).resolve().parents[1]
s=(root/'host/render_rec.c').read_text()
queue=s[s.index('/* Opt-in wall-time counters;'):s.index('#endif\n\n#ifdef __EMSCRIPTEN__',s.index('/* Opt-in wall-time counters;'))]
queue=queue.replace('pthread_setname_np(pthread_self(), "CricketGL");','')
preamble=r'''
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "render_cmd.h"
#define PROP_VALUE_MAX 92
#define SYS_gettid 0
static long syscall(int n) { return 123; }
static int __system_property_get(const char *n,char *v) { strcpy(v,"1"); return 1; }
static unsigned thread_creates;
static int counted_create(pthread_t *t,const pthread_attr_t *a,void *(*f)(void *),void *p) {
 thread_creates++;return pthread_create(t,a,f,p);
}
#define pthread_create counted_create
static uint8_t *g_cb;
static size_t g_cb_len,g_cb_cap;
typedef struct {} Shader;
static Shader shader;
static Shader *shader_get(uint32_t id) { return &shader; }
static int vs_input(Shader *s,int i,int *stream,int *type,int *offset) {
 if(i>1)return 0;*stream=i;*type=3;*offset=0;return 1;
}
static int gpu_init_native(void); /* matches header declaration */
'''.replace('static int gpu_init_native(void); /* matches header declaration */','')
mocks=r'''
static unsigned executed;
static unsigned init_count;
int gpu_init_native(void) { init_count++;return 1; }
void gpu_exec(const CmdHdr *h) {
 const CmdDrawVs *c=(const CmdDrawVs *)h;
 assert(h->type==CMD_DRAW_VS);
 assert(*(uint8_t *)(uintptr_t)c->stream_ptr[0]==17);
 assert(*(uint8_t *)(uintptr_t)c->stream_ptr[1]==17);
 if(c->native_prim) assert(*(uint8_t *)(uintptr_t)c->index_ptr==17);
 else assert(c->lo==0 && c->hi==1);
 executed++;
}
'''
tests=r'''
static void drain(void) {
 pthread_mutex_lock(&g_queue_lock);
 while(g_queue_chunks) pthread_cond_wait(&g_queue_cond,&g_queue_lock);
 pthread_mutex_unlock(&g_queue_lock);
}
int main(void) {
 assert(render_init_android());
 assert(render_init_android());
 assert(thread_creates==1);
 assert(init_count==1); /* repeated CreateDevice must not spawn another consumer */
 uint8_t guest[64];
 for(int mode=0;mode<2;mode++) {
  for(int frame=0;frame<20;frame++) {
   memset(guest,17,sizeof guest);
   g_cb_len=g_cb_cap=sizeof(CmdDrawVs);g_cb=calloc(1,g_cb_len);
   CmdDrawVs *c=(CmdDrawVs *)g_cb;
   c->d.h.type=CMD_DRAW_VS;c->d.h.size=sizeof *c;c->nidx=3;
   c->lo=1;c->hi=2;c->native_prim=mode?5:0;
   c->index_id=9;c->index_size=sizeof guest;c->index_ptr=(uintptr_t)guest;
   for(int i=0;i<2;i++) { c->stream_ptr[i]=(uintptr_t)guest;c->stream_id[i]=i+1;c->stream_size[i]=64;c->stream_stride[i]=16; }
   snapshot_draw(c);
   assert(c->stream_ptr[0]!=(uintptr_t)guest);
   if(mode) {
    uint64_t copy=snapshot_buffer(1,0,64,(uintptr_t)guest);
    assert(copy==c->stream_ptr[0]);
    assert(snapshot_buffer(1,1,64,(uintptr_t)guest)!=copy);
   }
   memset(guest,99,sizeof guest); /* guest writes before worker consumes */
   queue_flush(1);
   pthread_mutex_lock(&g_queue_lock);
   assert(g_queue_frames<=2 && g_queue_chunks<=8);
   pthread_mutex_unlock(&g_queue_lock);
   assert(!g_cb && !g_snapshots && !g_snapshot_bytes && !g_snapshot_end);
  }
  drain();assert(executed==(unsigned)(mode+1)*20);
 }
 puts("queue ownership: native/UP snapshots, range rebasing, version deduplication, ordered worker drain passed");
}
'''
with tempfile.TemporaryDirectory() as d:
 c=Path(d)/'q.c';exe=Path(d)/'q'
 c.write_text(preamble+mocks+queue+tests)
 subprocess.run(['cc','-O1','-g','-pthread','-fsanitize=address,undefined','-I'+str(root/'host'),str(c),'-o',str(exe)],check=True)
 subprocess.run([str(exe)],check=True)
