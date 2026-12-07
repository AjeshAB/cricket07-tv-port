/* Direct3D 8 vertex shaders on the CPU (see vshader.c). */
#ifndef RC_VSHADER_H
#define RC_VSHADER_H

#include "d3d8.h"

typedef struct {
    const uint8_t *data[16];   /* per stream: host pointer to vertex 0 */
    uint32_t stride[16];
    const float *ff_mvp;       /* world*view*projection, for declaration-only (fixed-function) shaders */
} VsStreams;

typedef struct { float pos[4], d0[4], d1[4], tex[4][4]; } VsOut;

void vs_run(Shader *sh, const float consts[96][4], const VsStreams *st, uint32_t index, VsOut *out);
int vs_is_fixed_function(Shader *sh);
/* vs_run over n vertices (index[i] -> out[i]); much faster for programmable shaders */
void vs_run_batch(Shader *sh, const float consts[96][4], const VsStreams *st, const uint32_t *index, uint32_t n,
                  VsOut *out);
/* the constants vs_run expects for this shader: consts with its def values merged in (into buf when
   it has any). Call once per draw. */
const float (*vs_constants(Shader *sh, const float consts[96][4], float buf[96][4]))[4];

/* GPU vertex shaders (render_gles.c): the program as GLSL ES 3.00 (body of main left open; NULL with a
   reason when it can't be), the declaration's input for register v#, and whether the program can
   run on the GPU at all (programmable and decoded) */
char *vs_to_glsl(Shader *sh, char *why, size_t why_n);
int vs_input(Shader *sh, int reg, int *stream, int *type, int *offset);
int vs_gpu_capable(Shader *sh);

#endif
