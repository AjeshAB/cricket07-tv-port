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
#define _GNU_SOURCE   /* cpu_set_t, sched_setaffinity */
#include "win32.h"

#include <SDL2/SDL.h>
#include <SDL2/SDL_main.h>
#include <android/log.h>
#include <dlfcn.h>
#include <sched.h>
#include <sys/system_properties.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>

int rc_boot(const char *game);   /* host/main.c */

/* big.LITTLE TV chips (e.g. a TCL's Realtek RTD6748: 2 x A75 + 2 x A55, capacity 1024 vs 472)
 * let the scheduler park the game thread and the GL worker on the little cores, where measured
 * they spent most of their time. Each of the two calls this from its own thread to restrict
 * itself to the highest-capacity cores. Symmetric CPUs (a JioSTB's 4 x A55) are left alone.
 * adb shell setprop debug.cricket07.bigcores 0 turns it off (read at thread start). */
/* Threads the game thread starts inherit its big-core mask; they call this to get every core back. */
void android_unpin_cores(void) {
    cpu_set_t set;
    CPU_ZERO(&set);
    int n = (int)sysconf(_SC_NPROCESSORS_CONF);
    for (int i = 0; i < n && i < CPU_SETSIZE; i++) CPU_SET(i, &set);
    sched_setaffinity(0, sizeof set, &set);
}

void android_pin_big_cores(const char *who) {
    char v[92] = "";
    __system_property_get("debug.cricket07.bigcores", v);
    if (v[0] == '0') return;
    long cap[32];
    int n = (int)sysconf(_SC_NPROCESSORS_CONF);
    if (n > 32) n = 32;
    long hi = 0, lo = -1;
    for (int i = 0; i < n; i++) {
        char path[96];
        cap[i] = 0;
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpu_capacity", i);
        FILE *f = fopen(path, "r");
        if (!f) {
            snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);
            f = fopen(path, "r");
        }
        if (f) { if (fscanf(f, "%ld", &cap[i]) != 1) cap[i] = 0; fclose(f); }
        if (cap[i] > hi) hi = cap[i];
        if (cap[i] > 0 && (lo < 0 || cap[i] < lo)) lo = cap[i];
    }
    if (hi <= 0 || lo == hi) return;   /* symmetric, or unknown */
    cpu_set_t set;
    CPU_ZERO(&set);
    char list[64] = "";
    for (int i = 0; i < n; i++)
        if (cap[i] == hi) {
            CPU_SET(i, &set);
            size_t l = strlen(list);
            snprintf(list + l, sizeof list - l, "%s%d", l ? "," : "", i);
        }
    if (sched_setaffinity(0, sizeof set, &set) == 0)
        fprintf(stderr, "[cpu] %s thread on big cores %s (capacity %ld vs %ld)\n", who, list, hi, lo);
    else
        fprintf(stderr, "[cpu] %s thread: sched_setaffinity failed\n", who);
}

#ifdef RC_GAME_DYNAMIC
/* The translated game code (engine/out_all, made from the player's own Cricket07.exe) is not part of
 * the app: build_android.sh links it into libgame.so, which travels with the game files. The app
 * copies it to its private storage (external storage is mounted noexec) and passes --game-lib=PATH.
 * libgame.so has libcricket.so as DT_NEEDED for the runtime symbols it calls (g_mem, call_indirect,
 * guest_trap, ...), so the one function the engine needs back is looked up here.
 * rc_game_engine_id guards against a libgame.so built against a different runtime.h. */
static int game_code_error(const char *msg) {
    fprintf(stderr, "game code: %s\n", msg);
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Cricket 07: game code", msg, NULL);
    return 1;
}

int rc_load_game_code(void) {
    char msg[600];
    const char *path = getenv("RC_GAME_LIB");
    char first[300] = "";
    void *h = NULL;
    if (path && *path) {
        h = dlopen(path, RTLD_NOW);
        if (!h) snprintf(first, sizeof first, "%s", dlerror());   /* the real reason, kept */
    }
    if (!h) h = dlopen("libgame.so", RTLD_NOW);   /* bundled into the APK (BUILD: BUNDLE_GAME=1) */
    if (!h) {
        snprintf(msg, sizeof msg, "Cannot load the game code (libgame-*.so) from the game files: %s",
                 first[0] ? first : path && *path ? dlerror() : "the app passed no game code path");
        return game_code_error(msg);
    }
    const char *id = dlsym(h, "rc_game_engine_id");
    if (!id || strcmp(id, RC_ENGINE_ID)) {
        snprintf(msg, sizeof msg, "The game code (libgame-*.so) was built for a different version of this app "
                 "(engine %s, game code %s). Rebuild it with android-tv/scripts/build_apk.sh and import "
                 "it again.", RC_ENGINE_ID, id ? id : "unknown");
        return game_code_error(msg);
    }
    void (*reg)(void) = (void (*)(void))dlsym(h, "register_all_functions");
    if (!reg) return game_code_error("libgame.so has no register_all_functions");
    reg();
    fprintf(stderr, "game code: %s\n", path && *path ? path : "libgame.so (bundled)");
    return 0;
}
#endif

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
    {   /* adb shell setprop debug.cricket07.log 1: host log to logcat without a launcher option */
        char v[92] = "";
        __system_property_get("debug.cricket07.log", v);
        if (v[0] == '1') setenv("RC_LOG", "1", 1);
    }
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
        else if (!strncmp(a, "--game-lib=", 11)) setenv("RC_GAME_LIB", a + 11, 1);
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
