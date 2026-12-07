#ifndef RC_RENDER_GEOMETRY_H
#define RC_RENDER_GEOMETRY_H
#include <stdint.h>
static inline uint32_t geometry_count(uint32_t prim, uint32_t count) {
    uint64_t n;
    switch (prim) {
    case 1: n=count; break;
    case 2: n=(uint64_t)count*2; break;
    case 3: n=(uint64_t)count+1; break;
    case 4: n=(uint64_t)count*3; break;
    case 5: case 6: n=(uint64_t)count+2; break;
    default: return 0;
    }
    return count && n <= 0x7fffffff ? (uint32_t)n : 0;
}
static inline int geometry_fits(uint32_t bytes, uint32_t first, uint32_t count, uint32_t stride) {
    return stride && ((uint64_t)first + count)*stride <= bytes;
}
#endif
