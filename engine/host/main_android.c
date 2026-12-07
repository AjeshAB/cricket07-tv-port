/* Android entry point. SDLActivity starts a thread and calls SDL_main on it, so unlike the desktop
 * build there is no process main(): host/main.c's main() is compiled out on Android and its boot
 * sequence is reached through rc_boot() instead.
 *
 * The game folder arrives as argv[1], which the Activity supplies by overriding
 * SDLActivity.getArguments(). With no argument we fall back to <external storage>/cricket07/game,
 * where the app's downloader puts the 1.17 GB of game data.
 *
 * Everything else — the window, the renderer, audio, input — is the same code the desktop build
 * runs; see host/window_android.c for the ANativeWindow the Vulkan surface is made from. */
#include "win32.h"

#include <SDL2/SDL.h>
#include <SDL2/SDL_main.h>
#include <android/log.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>

int rc_boot(const char *game);   /* host/main.c */

/* stderr/stdout are discarded on Android, so mirror the engine's logging into logcat. */
static int log_pipe[2];
static void *log_pump(void *arg) {
    (void)arg;
    char line[512];
    ssize_t n;
    size_t used = 0;
    while ((n = read(log_pipe[0], line + used, sizeof line - used - 1)) > 0) {
        used += (size_t)n;
        line[used] = 0;
        char *start = line, *nl;
        while ((nl = strchr(start, '\n'))) {
            *nl = 0;
            __android_log_write(ANDROID_LOG_INFO, "cricket07", start);
            start = nl + 1;
        }
        used = strlen(start);
        memmove(line, start, used);
    }
    return NULL;
}
static void redirect_output_to_logcat(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    if (pipe(log_pipe)) return;
    dup2(log_pipe[1], STDOUT_FILENO);
    dup2(log_pipe[1], STDERR_FILENO);
    pthread_t t;
    if (!pthread_create(&t, NULL, log_pump, NULL)) pthread_detach(t);
}

/* The launcher reads this out of getFilesDir() after a failed launch. One short token, overwritten
 * each time: the file is truncated first so a longer token cannot leave a tail of the previous one.
 * No stdio anywhere in here -- a buffered byte that never reaches the disk is the whole failure we
 * are trying to avoid. Repeats are dropped, so the per-frame call at the end costs one fsync once. */
static char g_rung_path[1024];

void rc_rung(const char *token) {
    static char last[32];
    if (!g_rung_path[0] || !strcmp(last, token)) return;
    snprintf(last, sizeof last, "%s", token);
    int fd = open(g_rung_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return;
    size_t n = strlen(token);
    if (write(fd, token, n) == (ssize_t)n) fsync(fd);
    close(fd);
}

int SDL_main(int argc, char *argv[]) {
    redirect_output_to_logcat();

    const char *internal = SDL_AndroidGetInternalStoragePath();
    if (internal) snprintf(g_rung_path, sizeof g_rung_path, "%s/engine-progress.txt", internal);

    /* Options after the game folder, from the app's settings (android-tv/ CricketActivity):
         --pads=N  how many controllers the game is offered (RC_PADS; 2 = local two-player)
         --fill    stretch the 4:3 picture across the screen
         --mute    no audio          --log  host log to logcat (RC_LOG)
         --fps     on-screen FPS meter
         --render-height=N  render at most N lines and scale up to the screen
         --renderer=gles|vulkan  OpenGL ES straight through EGL (default, render_gles.c) or wgpu
         --backend=gl  with --renderer=vulkan: wgpu's own GL backend instead (slow; diagnostics) */
    const char *game = NULL;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strncmp(a, "--pads=", 7)) setenv("RC_PADS", a + 7, 1);
        else if (!strcmp(a, "--fill")) { extern int g_fill_screen; g_fill_screen = 1; }
        else if (!strcmp(a, "--mute")) setenv("RC_NO_AUDIO", "1", 1);
        else if (!strcmp(a, "--log")) setenv("RC_LOG", "1", 1);
        else if (!strcmp(a, "--fps")) { extern int g_show_fps; g_show_fps = 1; setenv("RC_LOG_FPS", "1", 1); }
        else if (!strncmp(a, "--render-height=", 16)) setenv("RC_RENDER_HEIGHT", a + 16, 1);
        else if (!strncmp(a, "--backend=", 10)) setenv("RC_WGPU_BACKEND", a + 10, 1);
        else if (!strncmp(a, "--renderer=", 11)) setenv("RC_RENDERER", a + 11, 1);
        else if (a[0] != '-' && !game) game = a;
        else fprintf(stderr, "ignoring argument %s\n", a);
    }
    char fallback[1024];
    if (!game) {
        const char *base = SDL_AndroidGetExternalStoragePath();
        if (!base) base = SDL_AndroidGetInternalStoragePath();
        if (!base) { fprintf(stderr, "no storage path from SDL\n"); return 1; }
        snprintf(fallback, sizeof fallback, "%s/cricket07/game", base);
        game = fallback;
    }
    fprintf(stderr, "game folder: %s\n", game);
    return rc_boot(game);
}
