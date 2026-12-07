#ifndef RC_RUNTIME_H
#define RC_RUNTIME_H

#include "cpu.h"
#include <ctype.h>
#include <setjmp.h>

extern jmp_buf *g_trap_jmp;
extern char g_trap_msg[256];

/* Guest address-space layout. The executable sits at its preferred base (usually 0x00400000), below
   the heap. */
#define GUEST_TIB              0x00010000u
#define GUEST_STACK_TOP        0x00300000u
#define GUEST_STACK_SIZE       0x00200000u
/* Natively the guest gets a full 4 GiB reservation. In the browser (wasm32) it must share a 4 GiB
   memory with everything else, so the heap and VirtualAlloc ranges are compacted: the game peaks at
   ~125 MB of heap and ~580 MB of virtual allocations (mostly mapped archives).
   32-bit native hosts are in the same position as wasm32 -- e.g. armeabi-v7a Android TV boxes, many
   of which run a 32-bit userspace on a 64-bit CPU -- so they take the compact layout too. */
#if defined(__EMSCRIPTEN__) || (defined(__SIZEOF_POINTER__) && __SIZEOF_POINTER__ == 4)
#define RC_GUEST_COMPACT 1
#endif
#if defined(RC_GUEST_COMPACT) && !defined(__EMSCRIPTEN__)
/* 32-bit native (armeabi-v7a TV boxes): the guest window has to fit in whatever contiguous space an
   Android app process has left, which on a 2 GB JioSTB is well under the browser's 1.25 GB. So the
   heap starts right above the executable (Cricket07.exe ends at 0x00A4CE6E) instead of at 256 MB,
   and the top of the VirtualAlloc range is decided at start-up: runtime_init() reserves the largest
   window it can get. Heap addresses therefore differ from the other builds, which only matters for
   netplay against a desktop or browser peer (its memory hashes would not match). */
/* Heap and VirtualAlloc share the window: the heap grows up from GUEST_HEAP_BASE, VirtualAlloc and
   file views grow down from the top (host/core.c, RC_SHARED_POOL), and only meeting is fatal. A
   fixed split was tried first; 192 MB of heap ran out in the front end ("guest heap exhausted"). */
#define RC_SHARED_POOL 1
#define GUEST_HEAP_BASE        0x01000000u
#define GUEST_HEAP_HI          g_guest_valloc_hi   /* bounds only; the live limit is the pool */
#define GUEST_VALLOC_LO        GUEST_HEAP_BASE
extern uint32_t g_guest_valloc_hi;
#define GUEST_VALLOC_HI        g_guest_valloc_hi
#define GUEST_SPACE            ((uint64_t)g_guest_valloc_hi)
#elif defined(__EMSCRIPTEN__)
#define GUEST_HEAP_BASE        0x10000000u
#define GUEST_SPACE            0x50000000ull
#define GUEST_HEAP_HI          0x20000000u
#define GUEST_VALLOC_LO        0x20000000u
#define GUEST_VALLOC_HI        0x50000000u
#else
#define GUEST_HEAP_BASE        0x10000000u
#define GUEST_SPACE            0x100000000ull
#define GUEST_HEAP_HI          0x60000000u
#define GUEST_VALLOC_LO        0x60000000u
#define GUEST_VALLOC_HI        0xE0000000u
#endif
#define GUEST_RETURN_SENTINEL  0xDEADBEEFu

typedef struct { const char *name; GuestFn fn; } ImportHandler;  /* name like "KERNEL32.DLL!GetTickCount" */
typedef struct { uint32_t image_base, entry, num_imports; } LoadedImage;
extern uint32_t g_image_lo, g_image_hi;   /* the loaded executable's address range */
extern uint32_t g_state_lo, g_state_hi;   /* its writable sections (global data): what determinism checks hash */

void runtime_init(CPU *c);
void set_import_handlers(ImportHandler *h, uint32_t n);  /* call before load_image */
int load_image(const char *path, LoadedImage *out);
GuestFn lookup_function(uint32_t addr);
const char *import_name(uint32_t addr);
uint32_t add_dynamic_import(const char *name, GuestFn fn);   /* for GetProcAddress */
GuestFn find_import_handler(const char *name);
extern __thread uint32_t g_import_target;  /* address of the host slot being called (set by call_indirect) */
uint32_t guest_alloc(uint32_t size);
void guest_call(CPU *c, GuestFn fn, int nargs, const uint32_t *args);
void register_all_functions(void);  /* generated */

/* Code created at run time (e.g. sound-engine plug-ins loaded from data files): interpreted, see interp.c */
void dyncode_register(uint32_t addr, uint32_t len);
int dyncode_contains(uint32_t addr);
void interp_call(CPU *c, uint32_t eip);   /* return address already pushed */

typedef struct { uint32_t addr; uint32_t regs[8]; double st0; uint32_t top; } TraceRec;
extern TraceRec *g_trace;          /* set by a test harness to record every instruction */
extern uint32_t g_trace_len, g_trace_cap;

#endif
