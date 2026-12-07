#include <assert.h>
#include <stdio.h>
#include "android_pause.h"
static double now=60;
double host_seconds(void) { return now; }
int main(void) {
 assert(android_guest_seconds()==60);
 now=65;android_guest_pause(1);
 now=85;assert(android_guest_seconds()==65);
 assert(android_guest_paused());
 android_guest_pause(1); /* duplicate lifecycle notification */
 now=90;android_guest_pause(0);
 assert(!android_guest_paused());assert(android_guest_seconds()==65);
 now=92;assert(android_guest_seconds()==67);
 android_guest_pause(0);assert(android_guest_seconds()==67);
 android_guest_pause(1);now=100;android_guest_pause(0);
 assert(android_guest_seconds()==67);
 puts("pause clock: frozen timers, monotonic resume and duplicate notifications passed");
}
