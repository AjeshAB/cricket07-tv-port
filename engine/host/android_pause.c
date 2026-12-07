#if defined(__ANDROID__) || defined(RC_PAUSE_TEST)
#include "android_pause.h"
#include <pthread.h>
extern double host_seconds(void);
static pthread_mutex_t pause_lock=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pause_cond=PTHREAD_COND_INITIALIZER;
static int paused;
static double pause_start, paused_seconds;
void android_guest_pause(int background) {
    pthread_mutex_lock(&pause_lock);
    double now=host_seconds();
    if(background && !paused) { paused=1;pause_start=now; }
    else if(!background && paused) { paused_seconds+=now-pause_start;paused=0;pthread_cond_broadcast(&pause_cond); }
    pthread_mutex_unlock(&pause_lock);
}
double android_guest_seconds(void) {
    pthread_mutex_lock(&pause_lock);
    double now=(paused?pause_start:host_seconds())-paused_seconds;
    pthread_mutex_unlock(&pause_lock);
    return now;
}
int android_guest_paused(void) {
    pthread_mutex_lock(&pause_lock);
    int result=paused;
    pthread_mutex_unlock(&pause_lock);
    return result;
}
void android_guest_wait_active(void) {
    pthread_mutex_lock(&pause_lock);
    while(paused) pthread_cond_wait(&pause_cond,&pause_lock);
    pthread_mutex_unlock(&pause_lock);
}
#endif
