#ifndef RC_ANDROID_PAUSE_H
#define RC_ANDROID_PAUSE_H
void android_guest_pause(int background);
double android_guest_seconds(void);
int android_guest_paused(void);
void android_guest_wait_active(void);
#endif
