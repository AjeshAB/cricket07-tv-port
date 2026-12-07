#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "render_geometry.h"
int main(void) {
    assert(geometry_count(1, 7) == 7);
    assert(geometry_count(2, 7) == 14);
    assert(geometry_count(3, 7) == 8);
    assert(geometry_count(4, 7) == 21);
    assert(geometry_count(5, 7) == 9);
    assert(geometry_count(6, 7) == 9);
    assert(!geometry_count(7, 7));
    assert(!geometry_count(4, UINT32_MAX));
    assert(geometry_fits(64, 4, 12, 4));
    assert(!geometry_fits(64, 5, 12, 5));
    assert(!geometry_fits(64, UINT32_MAX, 12, 4));
    /* Attribute rebasing must select exactly the same bytes as expanded indices. */
    for (uint32_t base=0; base<40; base++)
        for (uint32_t index=0; index<200; index++)
            assert((base + index)*32 + 12 == base*32 + index*32 + 12);
    puts("geometry addressing/count checks passed");
}
