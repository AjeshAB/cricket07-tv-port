/* vs_run vs vs_run_batch on random vs.1.1 programs: outputs must be bit-identical.
   cc -O2 -ffp-contract=off -frounding-math -w -Iruntime -Ihost -o /tmp/vstest tests/vs_batch_equiv.c host/vshader.c && /tmp/vstest */
#include "vshader.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static uint32_t rnd(void){ return (uint32_t)rand() ^ ((uint32_t)rand() << 16); }
static float rf(void){ return (rand() % 2001 - 1000) / 250.f; }
static uint32_t src(void){
  uint32_t type, num, rel = 0; int t = rand()%10;
  if (t < 4) { type = 0; num = rand()%12; } else if (t < 7) { type = 1; num = rand()%6; } else { type = 2; num = rand()%90; rel = rand()%5==0; }
  uint32_t sw = rand()%2 ? 0xE4 : rnd()&0xFF, mod = rand()%5==0 ? 1 : 0;
  return 0x80000000u | (type<<28) | (mod<<24) | (sw<<16) | (rel<<13) | num; }
static uint32_t dst(int *is_addr){
  int t = rand()%12; uint32_t type, num; *is_addr = 0;
  if (t < 6) { type = 0; num = rand()%12; } else if (t == 6) { type = 3; num = 0; *is_addr = 1; } else if (t == 7) { type = 4; num = 0; }
  else if (t == 8) { type = 5; num = rand()%2; } else { type = 6; num = rand()%8; }
  return 0x80000000u | (type<<28) | ((rand()%3 ? 0xF : (rnd()&0xF))<<16) | num; }
int main(void){ srand(5); static const int ops[] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,78,79,81};
  static const int np[100] = {[1]=1,[6]=1,[7]=1,[14]=1,[15]=1,[16]=1,[19]=1,[78]=1,[79]=1,[2]=2,[3]=2,[5]=2,[8]=2,[9]=2,[10]=2,[11]=2,[12]=2,[13]=2,[17]=2,[20]=2,[21]=2,[22]=2,[23]=2,[24]=2,[4]=3,[18]=3};
  long verts = 0, progs = 0;
  for (int it = 0; it < 3000; it++) {
    uint32_t decl[16]; int nd = 0; decl[nd++] = 0x20000000u; /* stream 0 */
    for (int r = 0; r < 5; r++) decl[nd++] = 0x40000000u | ((r == 4 ? 4u : 3u) << 16) | r;
    decl[nd++] = 0xFFFFFFFFu;
    uint32_t code[400]; int n = 0; code[n++] = 0xFFFE0101u; int k = 1 + rand()%25;
    for (int j = 0; j < k; j++) { int op = ops[rand()%27];
      if (op == 81) { code[n++] = 81; code[n++] = 0x80000000u|(2u<<28)|(rand()%90); for (int q=0;q<4;q++){ float f=rf(); memcpy(&code[n++],&f,4);} continue; }
      int ia; uint32_t d = dst(&ia); if (ia && !(op == 1)) { d = 0x80000000u | (0u<<28) | (0xFu<<16) | (rand()%12); }
      if (op >= 20 && op <= 24 && ((d>>28)&7) == 3) d = 0x800F0000u;
      code[n++] = op; code[n++] = d; for (int q = 0; q < np[op]; q++) { uint32_t s = src(); if (op >= 20 && op <= 24 && q == 1) s = 0x80000000u|(2u<<28)|(0xE4u<<16)|(rand()%80); code[n++] = s; } }
    code[n++] = 0x0000FFFFu;
    Shader sh = { 0, decl, (uint32_t)nd, code, (uint32_t)n, NULL };
    uint32_t cnt = 1 + rand()%150; float *vb = malloc(cnt * 68); uint8_t *b = (uint8_t*)vb;
    for (uint32_t v = 0; v < cnt; v++) { float *f = (float*)(b + v*68); for (int q=0;q<16;q++) f[q]=rf(); uint32_t col=rnd(); memcpy(b+v*68+64,&col,4); }
    VsStreams st; memset(&st, 0, sizeof st); st.data[0] = b; st.stride[0] = 68;
    float cs[96][4]; for (int q=0;q<96;q++) for (int c=0;c<4;c++) cs[q][c] = rf();
    float buf[96][4]; const float (*cc)[4] = vs_constants(&sh, (const float (*)[4])cs, buf);
    uint32_t *idx = malloc(cnt*4); for (uint32_t v=0; v<cnt; v++) idx[v] = rand()%cnt;
    VsOut *a = calloc(cnt, sizeof *a), *bo = calloc(cnt, sizeof *bo);
    for (uint32_t v = 0; v < cnt; v++) vs_run(&sh, cc, &st, idx[v], &a[v]);
    vs_run_batch(&sh, cc, &st, idx, cnt, bo);
    for (uint32_t v = 0; v < cnt; v++) if (memcmp(&a[v], &bo[v], sizeof *a)) {
      float *x=(float*)&a[v], *y=(float*)&bo[v]; for (int q=0;q<sizeof *a/4;q++) if (memcmp(&x[q],&y[q],4)) { printf("MISMATCH prog %d vert %u field %d: %g vs %g\n", it, v, q, x[q], y[q]); break; } return 1; }
    verts += cnt; progs++; free(vb); free(idx); free(a); free(bo); }
  printf("identical outputs: %ld programs, %ld vertices\n", progs, verts); return 0; }
