/* The host window on Android (SDL2) and input: runs on the thread SDLActivity calls SDL_main on.
 *
 * The renderer needs an ANativeWindow for VK_KHR_android_surface, which SDL hands us through
 * SDL_GetWindowWMInfo. Keyboard events become DirectInput scan codes (g_dik), Windows virtual-key
 * state (g_keys) and WM_KEYDOWN/WM_KEYUP messages, exactly as on the desktop: host/input.c keys off
 * USB HID usage IDs, and SDL scancodes are those usage IDs.
 *
 * On-screen controls are a Java overlay View on top of SDL's SurfaceView (the same arrangement the
 * browser build uses, where a DOM overlay sits over the canvas). It injects keys through
 * Java_com_micky_games_CricketActivity_nativeKey below, so the engine needs no touch-specific code.
 * That class is app code and lives with the app that loads this library (game-room-public,
 * com.micky.games.CricketActivity); only the symbol name below is a contract with it.
 *
 * The pad handling mirrors host/window.c; it is duplicated rather than shared so that the macOS
 * backend (Metal, Objective-C App Nap opt-out) stays untouched.
 *
 * Android TV additions (the TV app is android-tv/ in this repository):
 *   - one-player mode follows the controller in your hand: a button press on any pad moves it into
 *     slot 0, the only pad the game sees with RC_PADS=1. TV remotes, HDMI-CEC bridges and phone
 *     "virtual gamepads" enumerate as joysticks too, and whichever came first used to own slot 0.
 *   - a radial dead zone on both sticks; worn Xbox sticks rest well off centre, which the game read
 *     as a held direction (a fielder walking off on his own, a batsman shuffling).
 *   - remote keys: D-pad centre selects (S), Play/Pause opens the pause menu (Escape).
 *   - pointer mode, L3 + R3 together: the left stick steers the mouse cursor, A clicks, B right-clicks,
 *     for the few PC-only screens that want a mouse. A TV has no touchscreen to fall back on.
 *   - Home / input switch: the game is parked and its surface rebuilt on return (render_wgpu.c). */
#include "win32.h"

#include <SDL2/SDL.h>
#include <SDL2/SDL_syswm.h>
#include <jni.h>
#include <math.h>
#include <android/native_window.h>

void *g_android_window;                    /* ANativeWindow * the renderer draws into */
void *android_current_window(void);
static uint32_t g_drawable_size = (1280u << 16) | 720u;
void android_drawable_size(int *w, int *h) {
    uint32_t size=__atomic_load_n(&g_drawable_size,__ATOMIC_ACQUIRE);
    *w=(int)(size>>16);*h=(int)(size&65535);
}
int g_window_w = 1280, g_window_h = 720;   /* drawable size in pixels; replaced at create time */
static SDL_Window *g_window;

void input_key_hid(int usage, int down);   /* input.c */
void input_mouse_button(int b, int down);
void dinput_mouse_move(int dx, int dy);
void input_gamepad(int idx, int connected, uint32_t buttons, int lx, int ly, int rx, int ry);

/* Game controllers (bluetooth pads are common on Android). Pads SDL has a GameController mapping for
   are read in that layout (= the W3C standard layout input_gamepad() takes); others are read as raw
   joysticks, as DirectInput presented them and as the game's controltypes.csv expects. */
/* More slots than the game has pads: a TV lists its IR remote and phone-remote apps as controllers
   too (a JioSTB shows two "ir_keypad"s and two "MobileRemote"s before anything is plugged in), and
   with 4 slots a real Xbox 360 pad arriving fifth was dropped without a word. */
#define PAD_SLOTS 8
static SDL_GameController *g_pad[PAD_SLOTS];
static SDL_Joystick *g_joy[PAD_SLOTS];

/* raw button n -> standard-layout bit that host/dinput.c turns back into DirectInput button n */
static const int g_std_for_raw[12] = { 2, 0, 1, 3, 4, 5, 6, 7, 9, 8, 10, 11 };

/* The shoulder buttons are the loft modifier, matching the on-screen LOFT button and Shift on a
   keyboard. Cricket takes a lofted shot from Shift and the pad layout has no button of its own for
   it, so L1 and L2 are mirrored onto the key; the game's own Controller Reassign screen still maps
   every pad button as before, this only adds the modifier on top.

   Held per slot so two pads cannot cancel each other, and sent only when the combined state
   changes -- otherwise every poll while L2 is held would re-send the key. */
static uint32_t g_loft_pads;
static int one_player(void) { const char *e = getenv("RC_PADS"); return !e || atoi(e) <= 1; }
static void pad_loft(int slot, int down) {
    uint32_t before = g_loft_pads;
    if (down) g_loft_pads |= 1u << slot; else g_loft_pads &= ~(1u << slot);
    if (!before != !g_loft_pads) input_key_hid(225 /* USB HID usage: Left Shift */, g_loft_pads != 0);
}

/* Standard-gamepad bits (see input.c): 4 = LB / L1, 6 = LT / L2. */
#define PAD_LOFT_BITS ((1u << 4) | (1u << 6))

/* Radial dead zone, then rescaled so a full deflection still reads full. 7849 is XInput's own
   left-stick figure (XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE). */
#define STICK_DEAD 7849
static void stick_dead_zone(int *x, int *y) {
    double fx = *x, fy = *y, m = sqrt(fx * fx + fy * fy);
    if (m <= STICK_DEAD) { *x = *y = 0; return; }
    double out = m > 32767 ? 32767 : m;   /* corners of a square stick report past full */
    double k = (out - STICK_DEAD) * 32767.0 / (32767 - STICK_DEAD) / m;
    fx *= k; fy *= k;
    *x = fx > 32767 ? 32767 : fx < -32768 ? -32768 : (int)fx;
    *y = fy > 32767 ? 32767 : fy < -32768 ? -32768 : (int)fy;
}

/* ---- pointer mode (L3 + R3): the left stick is the mouse, A / B the buttons */
static int g_pointer_slot = -1;           /* pad in pointer mode, -1 = none */
static int g_pointer_lx, g_pointer_ly;    /* its left stick, after the dead zone */
static uint32_t g_pointer_btn;            /* mouse buttons it holds: bit 0 left, bit 1 right */
static uint32_t g_pad_prev[PAD_SLOTS];    /* last reported buttons, for edge detection */
static double g_pointer_frac_x, g_pointer_frac_y;

/* FPS meter: render_wgpu.c calls this once a second on the game thread (SDL attaches it to the VM).
   CricketActivity.onFps(fps, worst ms, game-thread CPU %, all-cores CPU %, GPU % or -1) draws the overlay. */
void android_show_fps(int fps, int worst_ms, int cpu_game, int cpu_all, int gpu) {
    JNIEnv *env = (JNIEnv *)SDL_AndroidGetJNIEnv();
    jobject act = (jobject)SDL_AndroidGetActivity();
    if (!env || !act) return;
    jclass cls = (*env)->GetObjectClass(env, act);
    jmethodID m = (*env)->GetMethodID(env, cls, "onFps", "(IIIII)V");
    if (m) (*env)->CallVoidMethod(env, act, m, (jint)fps, (jint)worst_ms, (jint)cpu_game, (jint)cpu_all, (jint)gpu);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    (*env)->DeleteLocalRef(env, cls);
    (*env)->DeleteLocalRef(env, act);
}

/* Tell the app so it can show a hint; CricketActivity.onPointerMode(boolean) is optional. */
static void notify_pointer_mode(int on) {
    JNIEnv *env = (JNIEnv *)SDL_AndroidGetJNIEnv();
    jobject act = (jobject)SDL_AndroidGetActivity();
    if (!env || !act) return;
    jclass cls = (*env)->GetObjectClass(env, act);
    jmethodID m = (*env)->GetMethodID(env, cls, "onPointerMode", "(Z)V");
    if (m) (*env)->CallVoidMethod(env, act, m, (jboolean)(on != 0));
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    (*env)->DeleteLocalRef(env, cls);
    (*env)->DeleteLocalRef(env, act);
}
static void pointer_buttons(uint32_t want) {
    for (int b = 0; b < 2; b++)
        if ((want ^ g_pointer_btn) >> b & 1) input_mouse_button(b, want >> b & 1);
    g_pointer_btn = want;
}
static void pointer_set(int slot) {
    if (slot == g_pointer_slot) return;
    pointer_buttons(0);
    g_pointer_slot = slot;
    g_pointer_lx = g_pointer_ly = 0;
    fprintf(stderr, "pointer mode %s\n", slot >= 0 ? "on" : "off");
    notify_pointer_mode(slot >= 0);
}
/* Called every pass of the event loop (at least every 10 ms): moves the cursor while the stick is
   held, not only when it changes. Speed is proportional to deflection, up to ~1.2 screens a second. */
static void pointer_tick(void) {
    static Uint64 last;
    Uint64 now = SDL_GetPerformanceCounter();
    double dt = last ? (double)(now - last) / SDL_GetPerformanceFrequency() : 0;
    last = now;
    if (g_pointer_slot < 0 || dt <= 0 || dt > 0.1) return;
    double speed = 1.2 * g_window_h;   /* pixels per second at full deflection */
    double fx = g_pointer_lx / 32767.0, fy = g_pointer_ly / 32767.0;
    g_pointer_frac_x += fx * fabs(fx) * speed * dt;   /* squared response: fine aim near centre */
    g_pointer_frac_y += fy * fabs(fy) * speed * dt;
    int dx = (int)g_pointer_frac_x, dy = (int)g_pointer_frac_y;
    g_pointer_frac_x -= dx; g_pointer_frac_y -= dy;
    if (dx || dy) dinput_mouse_move(dx, dy);
}

/* Standard-layout bits: 0 A, 1 B, 10 L3, 11 R3. */
#define BIT_A (1u << 0)
#define BIT_B (1u << 1)
#define BIT_L3R3 ((1u << 10) | (1u << 11))

/* Last stage for every report: pointer-mode toggling and filtering, then the game. */
static void pad_deliver(int slot, uint32_t b, int lx, int ly, int rx, int ry) {
    uint32_t prev = g_pad_prev[slot];
    g_pad_prev[slot] = b;
    if ((b & BIT_L3R3) == BIT_L3R3 && (prev & BIT_L3R3) != BIT_L3R3)
        pointer_set(g_pointer_slot == slot ? -1 : slot);
    if ((b & BIT_L3R3) == BIT_L3R3) b &= ~BIT_L3R3;   /* the chord is ours, not a stick click */
    if (slot == g_pointer_slot) {
        g_pointer_lx = lx; g_pointer_ly = ly;
        pointer_buttons((b & BIT_A ? 1u : 0) | (b & BIT_B ? 2u : 0));
        b &= ~(BIT_A | BIT_B);
        lx = ly = 0;
    }
    pad_loft(slot, (b & PAD_LOFT_BITS) != 0);
    input_gamepad(slot, 1, b, lx, ly, rx, ry);
}

static void pad_report(int slot) {
    SDL_GameController *gc = g_pad[slot];
    SDL_Joystick *js = g_joy[slot];
    if (!js) {
        if (g_pointer_slot == slot) pointer_set(-1);
        g_pad_prev[slot] = 0;
        pad_loft(slot, 0);
        input_gamepad(slot, 0, 0, 0, 0, 0, 0);
        return;
    }
    uint32_t b = 0;
    if (!gc) {
        int nb = SDL_JoystickNumButtons(js), na = SDL_JoystickNumAxes(js);
        for (int i = 0; i < nb && i < 12; i++)
            if (SDL_JoystickGetButton(js, i)) b |= 1u << g_std_for_raw[i];
        for (int h = 0; h < SDL_JoystickNumHats(js); h++) {
            Uint8 v = SDL_JoystickGetHat(js, h);
            if (v & SDL_HAT_UP) b |= 1u << 12;
            if (v & SDL_HAT_DOWN) b |= 1u << 13;
            if (v & SDL_HAT_LEFT) b |= 1u << 14;
            if (v & SDL_HAT_RIGHT) b |= 1u << 15;
        }
        int ax[4] = { 0, 0, 0, 0 };
        for (int i = 0; i < na && i < 4; i++) ax[i] = SDL_JoystickGetAxis(js, i);
        stick_dead_zone(&ax[0], &ax[1]);
        stick_dead_zone(&ax[2], &ax[3]);
        pad_deliver(slot, b, ax[0], ax[1], ax[2], ax[3]);
        return;
    }
    static const SDL_GameControllerButton order[17] = {
        SDL_CONTROLLER_BUTTON_A, SDL_CONTROLLER_BUTTON_B, SDL_CONTROLLER_BUTTON_X, SDL_CONTROLLER_BUTTON_Y,
        SDL_CONTROLLER_BUTTON_LEFTSHOULDER, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, SDL_CONTROLLER_BUTTON_INVALID,
        SDL_CONTROLLER_BUTTON_INVALID, SDL_CONTROLLER_BUTTON_BACK, SDL_CONTROLLER_BUTTON_START,
        SDL_CONTROLLER_BUTTON_LEFTSTICK, SDL_CONTROLLER_BUTTON_RIGHTSTICK, SDL_CONTROLLER_BUTTON_DPAD_UP,
        SDL_CONTROLLER_BUTTON_DPAD_DOWN, SDL_CONTROLLER_BUTTON_DPAD_LEFT, SDL_CONTROLLER_BUTTON_DPAD_RIGHT,
        SDL_CONTROLLER_BUTTON_GUIDE,
    };
    for (int i = 0; i < 17; i++)
        if (order[i] != SDL_CONTROLLER_BUTTON_INVALID && SDL_GameControllerGetButton(gc, order[i])) b |= 1u << i;
    if (SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 10000) b |= 1u << 6;
    if (SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 10000) b |= 1u << 7;
    int lx = SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_LEFTX);
    int ly = SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_LEFTY);
    int rx = SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_RIGHTX);
    int ry = SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_RIGHTY);
    stick_dead_zone(&lx, &ly);
    stick_dead_zone(&rx, &ry);
    pad_deliver(slot, b, lx, ly, rx, ry);
}
static int pad_slot_of(SDL_JoystickID id) {
    for (int i = 0; i < PAD_SLOTS; i++)
        if (g_joy[i] && SDL_JoystickInstanceID(g_joy[i]) == id) return i;
    return -1;
}
/* One-player mode: the pad that just pressed a button becomes pad 0. Both slots are re-reported so
   the game sees the old pad 0 let go of everything at the same moment the new one takes over. */
/* How much a device looks like a game controller someone is holding:
     3  a type SDL recognises (Xbox 360 / One / Series, PlayStation, Switch Pro, ...)
     2  mapped, with two sticks' worth of axes (generic Bluetooth pads, and phone-remote apps'
        virtual gamepads such as "MobileRemote", which is why they rank below real hardware)
     1  anything with sticks
     0  buttons only: TV remotes and keyboards ("ir_keypad", the emulator's "qwerty2")
   Slots are kept sorted by rank, so the game's pad 0 (and pad 1 in two-player mode) is the best
   controller present, whatever order Android enumerated things in. */
static int pad_rank(int slot) {
    if (!g_joy[slot]) return -1;
    int axes = SDL_JoystickNumAxes(g_joy[slot]);
    if (g_pad[slot]) {
        SDL_GameControllerType t = SDL_GameControllerGetType(g_pad[slot]);
        if (t != SDL_CONTROLLER_TYPE_UNKNOWN && t != SDL_CONTROLLER_TYPE_VIRTUAL && axes >= 4) return 3;
        if (axes >= 4) return 2;
    }
    return axes >= 2 ? 1 : 0;
}

static void pad_swap(int a, int b) {
    if (a == b) return;
    SDL_GameController *gc = g_pad[a]; SDL_Joystick *js = g_joy[a];
    if (g_pointer_slot == a || g_pointer_slot == b) pointer_set(-1);
    g_pad[a] = g_pad[b]; g_joy[a] = g_joy[b];
    g_pad[b] = gc; g_joy[b] = js;
    g_pad_prev[a] = g_pad_prev[b] = 0;
    pad_loft(a, 0); pad_loft(b, 0);
    /* the game sees both let go of everything the moment they change places */
    pad_report(b);
    pad_report(a);
}

/* One-player mode: the pad that just pressed a button becomes pad 0, unless it ranks below the
   current one -- a remote's D-pad press must not take the game away from the pad in your hands.
   With no real controller at all (pad 0 has no sticks either), any button-only device takes over:
   phone-remote apps such as Google TV's "virtual-remote" have buttons and a D-pad but no axes. */
static void pad_take_slot0(int slot) {
    if (slot <= 0 || !one_player() || pad_rank(slot) < pad_rank(0)) return;
    pad_swap(0, slot);
    fprintf(stderr, "controller %s now drives the game (was slot %d)\n", SDL_JoystickName(g_joy[0]), slot);
}

static void pad_close(int i) {
    if (g_pad[i]) SDL_GameControllerClose(g_pad[i]); else if (g_joy[i]) SDL_JoystickClose(g_joy[i]);
    g_pad[i] = NULL;
    g_joy[i] = NULL;
}

static void pad_added(int device_index) {
    if (pad_slot_of(SDL_JoystickGetDeviceInstanceID(device_index)) >= 0) return;
    int i = 0;
    while (i < PAD_SLOTS && g_joy[i]) i++;
    if (i == PAD_SLOTS) i = PAD_SLOTS - 1;   /* full: open into the last slot, keep it only if it outranks */
    SDL_GameController *old_gc = g_pad[i]; SDL_Joystick *old_js = g_joy[i];
    if (SDL_IsGameController(device_index)) {
        g_pad[i] = SDL_GameControllerOpen(device_index);
        g_joy[i] = g_pad[i] ? SDL_GameControllerGetJoystick(g_pad[i]) : NULL;
    } else {
        g_pad[i] = NULL;
        g_joy[i] = SDL_JoystickOpen(device_index);
    }
    if (!g_joy[i]) {
        fprintf(stderr, "controller: open failed: %s\n", SDL_GetError());
        g_pad[i] = old_gc; g_joy[i] = old_js;
        return;
    }
    if (old_js) {   /* the table was full: the lower-ranked of the two goes */
        SDL_GameController *new_gc = g_pad[i]; SDL_Joystick *new_js = g_joy[i];
        int new_rank = pad_rank(i);
        g_pad[i] = old_gc; g_joy[i] = old_js;
        int old_rank = pad_rank(i);
        if (new_rank <= old_rank) {
            if (new_gc) SDL_GameControllerClose(new_gc); else SDL_JoystickClose(new_js);
            fprintf(stderr, "controller ignored (all %d slots hold better devices)\n", PAD_SLOTS);
            return;
        }
        fprintf(stderr, "controller %s dropped to make room\n", SDL_JoystickName(old_js));
        pad_close(i);
        g_pad[i] = new_gc; g_joy[i] = new_js;
    }
    fprintf(stderr, "controller %d: %s (%s, type %d, rank %d, %d buttons, %d axes, %d hats)\n", i,
            SDL_JoystickName(g_joy[i]), g_pad[i] ? "mapped" : "raw joystick",
            g_pad[i] ? (int)SDL_GameControllerGetType(g_pad[i]) : -1, pad_rank(i),
            SDL_JoystickNumButtons(g_joy[i]), SDL_JoystickNumAxes(g_joy[i]), SDL_JoystickNumHats(g_joy[i]));
    pad_report(i);
    /* keep slots sorted by rank: a real controller moves ahead of remotes and virtual pads at once */
    while (i > 0 && pad_rank(i) > pad_rank(i - 1)) { pad_swap(i - 1, i); i--; }
    if (i < 2) fprintf(stderr, "controller %s is now pad %d\n", SDL_JoystickName(g_joy[i]), i);
}
static void pad_removed(SDL_JoystickID id) {
    int i = pad_slot_of(id);
    if (i < 0) return;
    fprintf(stderr, "controller %d disconnected: %s\n", i, SDL_JoystickName(g_joy[i]));
    pad_close(i);
    pad_report(i);
    /* close the gap so the next-best device becomes pad 0 */
    for (; i + 1 < PAD_SLOTS && g_joy[i + 1]; i++) pad_swap(i, i + 1);
}

/* ---------------------------------------------------------------- the on-screen overlay (JNI)

   The Java overlay passes USB HID usage IDs, the same numbers SDL reports as scancodes, so the
   values match the KeyboardEvent.code names the browser overlay dispatches:
     ArrowLeft/Right/Up/Down = 0x50/0x4F/0x52/0x51   KeyW/A/S/D = 0x1A/0x04/0x16/0x07
     Escape = 0x29                                   ShiftLeft  = 0xE1                        */
JNIEXPORT void JNICALL
Java_com_micky_games_CricketActivity_nativeKey(JNIEnv *env, jclass cls, jint usage, jint down) {
    (void)env; (void)cls;
    input_key_hid((int)usage, down ? 1 : 0);
}

/* Letterbox the 4:3 picture (0) or stretch it across the whole window (1). Only an int is written
   here; the render thread notices it in begin_frame() and reconfigures the surface itself. */
JNIEXPORT void JNICALL
Java_com_micky_games_CricketActivity_nativeSetFill(JNIEnv *env, jclass cls, jint on) {
    (void)env; (void)cls;
    extern int g_fill_screen;
    __atomic_store_n(&g_fill_screen, on ? 1 : 0, __ATOMIC_RELAXED);
}

/* ---------------------------------------------------------------- touch as mouse

   A finger on the surface itself acts as the mouse the menus expect (the overlay's own buttons are
   consumed by Java and never reach here). Two rules the first version got wrong, both of which made
   the front end activate widgets nobody touched:

     - Only the FIRST finger drives the mouse. Every finger used to press and release the same
       button and drag the cursor, so the other hand on the on-screen pad, or a thumb resting on the
       glass, clicked whatever the cursor happened to be over.
     - The click lands on LIFT, and only if the finger barely moved. Pressing on touch-down made it
       impossible to aim the cursor -- it is relative, as DirectInput reports it -- without clicking
       first: every attempt to move it was a press on the widget under the old position. A drag now
       aims, a tap clicks. The press and release go out back to back; dinput.c holds a click for
       MIN_HOLD so a frame cannot fall between them. */
#define TAP_SLOP_PX 24                     /* total motion still counted as a tap, not a drag */
static SDL_FingerID g_touch_id;
static int g_touch_down, g_touch_moved;

/* Back is trapped as a key (SDL_HINT_ANDROID_TRAP_BACK_BUTTON in window_create) and arrives as
   SDL_SCANCODE_AC_BACK -- a browser key, not a PC scancode, so host/input.c's table had nothing to
   map it onto and it did nothing at all. The game's menus go back on Escape, so that is what it
   becomes; without it the overlay's ESC button is the only way out of a menu. */
static int key_usage(SDL_Scancode sc) {
    switch (sc) {
    case SDL_SCANCODE_AC_BACK: return 41;      /* USB HID usage: Escape */
    /* TV remote: D-pad centre arrives as SELECT, which no PC keyboard has; the game selects on S.
       Play/Pause is the remote's natural pause key, and the game pauses on Escape. */
    case SDL_SCANCODE_SELECT: return 22;       /* S */
    case SDL_SCANCODE_AUDIOPLAY: return 41;
    default: return (int)sc;
    }
}

/* ---------------------------------------------------------------- app lifecycle */

#include "android_pause.h"
void gpu_android_set_background(int bg);   /* render_wgpu.c */

/* SDL's ANativeWindow right now: NULL from surfaceDestroyed until surfaceCreated. */
void *android_current_window(void) {
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!g_window || !SDL_GetWindowWMInfo(g_window, &info)) return NULL;
    return info.info.android.window;
}

/* Runs inside SDL's event pump on this thread, before SDL lets surfaceDestroyed go ahead. */
static int SDLCALL lifecycle_watch(void *u, SDL_Event *e) {
    (void)u;
    if (e->type == SDL_APP_WILLENTERBACKGROUND) {
        pointer_buttons(0);
        input_key_hid(225, 0);   /* nothing stays held across the pause */
        g_loft_pads = 0;
        android_guest_pause(1);
        gpu_android_set_background(1);
    } else if (e->type == SDL_APP_DIDENTERFOREGROUND) {
        android_guest_pause(0);
        gpu_android_set_background(0);
    }
    return 1;
}

/* ---------------------------------------------------------------- window */

/* The swap chain must match the ANativeWindow's buffer, not the display. They differ when the app
   caps the render resolution (CricketActivity: SurfaceHolder.setFixedSize(1280, 720) on a 1080p TV):
   SDL still reports 1920x1080, and a 1920x1080 swap chain on a 1280x720 buffer put the picture in
   the top-left two thirds of the screen. So ask the window itself, and fall back to SDL. */
static void read_drawable_size(void) {
    int w = 0, h = 0;
    ANativeWindow *nw = (ANativeWindow *)android_current_window();
    if (nw) { w = ANativeWindow_getWidth(nw); h = ANativeWindow_getHeight(nw); }
    if (w <= 0 || h <= 0) SDL_GetWindowSize(g_window, &w, &h);
    if (w > 0 && h > 0 && (w != g_window_w || h != g_window_h)) {
        g_window_w = w; g_window_h = h;
        __atomic_store_n(&g_drawable_size, ((uint32_t)w<<16)|(uint32_t)h, __ATOMIC_RELEASE);
        fprintf(stderr, "window buffer: %dx%d\n", w, h);
    }
}

int window_create(const char *title) {
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");   /* Back reaches us as a key, not a finish() */
    /* SDL presents Android's accelerometer as a joystick by default, and it enumerates first -- so
       pad 0, the only pad the game is handed (dinput.c's RC_PADS defaults to 1), was the tilt
       sensor. Two faults in one: a real Bluetooth pad opened into slot 1 where the game could never
       see it, and gravity held the left stick deflected, which this pad type reports to the game as
       a held direction for as long as the phone is in your hands. */
    SDL_SetHint(SDL_HINT_ACCELEROMETER_AS_JOYSTICK, "0");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_GAMECONTROLLER) != 0) {
        fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        return 0;
    }
    rc_rung("sdl-init");
    /* Android gives us one fullscreen surface; 0x0 means "whatever the display is".
       SDL_WINDOW_VULKAN is not optional here. With no graphics flag at all, SDL_CreateWindow adds
       SDL_WINDOW_OPENGL on Android (SDL_DefaultGraphicsBackends) and binds an EGL/GLES surface to
       the ANativeWindow -- which render_wgpu.c then hands to vkCreateAndroidSurfaceKHR as well.
       Two APIs on one surface segfaults inside the GL driver. SDL skips the EGL surface for a
       Vulkan window for exactly this reason; this is window.c's SDL_WINDOW_METAL on desktop. */
    g_window = SDL_CreateWindow(title, SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, 0, 0,
                                SDL_WINDOW_VULKAN | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_SHOWN);
    if (!g_window) { fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError()); return 0; }

    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(g_window, &info)) {
        fprintf(stderr, "SDL_GetWindowWMInfo failed: %s\n", SDL_GetError());
        return 0;
    }
    g_android_window = info.info.android.window;
    if (!g_android_window) { fprintf(stderr, "no ANativeWindow from SDL\n"); return 0; }

    read_drawable_size();
    fprintf(stderr, "window: %dx%d drawable (ANativeWindow %p)\n", g_window_w, g_window_h, g_android_window);
    rc_rung("window-ok");
    SDL_AddEventWatch(lifecycle_watch, NULL);
    for (int i = 0; i < SDL_NumJoysticks(); i++) pad_added(i);
    return 1;
}

/* Runs forever on the thread that called window_create. */
void window_event_loop(void) {
    for (;;) {
        SDL_Event e;
        pointer_tick();
        if (!SDL_WaitEventTimeout(&e, 10)) continue;
        switch (e.type) {
        case SDL_QUIT:
            fprintf(stderr, "window closed\n");
            exit(0);
        case SDL_KEYDOWN: if (!e.key.repeat) input_key_hid(key_usage(e.key.keysym.scancode), 1); break;
        case SDL_KEYUP: input_key_hid(key_usage(e.key.keysym.scancode), 0); break;
        case SDL_FINGERDOWN:
            if (g_touch_down) break;                   /* a second finger is not a second mouse */
            g_touch_id = e.tfinger.fingerId;
            g_touch_down = 1;
            g_touch_moved = 0;
            break;
        case SDL_FINGERMOTION: {
            if (!g_touch_down || e.tfinger.fingerId != g_touch_id) break;
            int dx = (int)(e.tfinger.dx * g_window_w), dy = (int)(e.tfinger.dy * g_window_h);
            g_touch_moved += (dx < 0 ? -dx : dx) + (dy < 0 ? -dy : dy);
            dinput_mouse_move(dx, dy);
            break;
        }
        case SDL_FINGERUP:
            if (!g_touch_down || e.tfinger.fingerId != g_touch_id) break;
            g_touch_down = 0;
            if (g_touch_moved <= TAP_SLOP_PX) {        /* a tap clicks; a drag only aimed */
                input_mouse_button(0, 1);
                input_mouse_button(0, 0);
            }
            break;
        case SDL_JOYDEVICEADDED: pad_added(e.jdevice.which); break;
        case SDL_JOYDEVICEREMOVED: pad_removed(e.jdevice.which); break;
        case SDL_JOYAXISMOTION: case SDL_JOYBUTTONDOWN: case SDL_JOYBUTTONUP: case SDL_JOYHATMOTION:
        case SDL_CONTROLLERAXISMOTION: case SDL_CONTROLLERBUTTONDOWN: case SDL_CONTROLLERBUTTONUP: {
            SDL_JoystickID id = e.type == SDL_JOYAXISMOTION ? e.jaxis.which : e.type == SDL_JOYHATMOTION ? e.jhat.which
                              : e.type == SDL_CONTROLLERAXISMOTION ? e.caxis.which
                              : e.type == SDL_CONTROLLERBUTTONDOWN || e.type == SDL_CONTROLLERBUTTONUP ? e.cbutton.which
                              : e.jbutton.which;
            int i = pad_slot_of(id);
            if (i > 0 && (e.type == SDL_JOYBUTTONDOWN || e.type == SDL_CONTROLLERBUTTONDOWN)) {
                pad_take_slot0(i);
                i = pad_slot_of(id);
            }
            if (i >= 0) pad_report(i);
            break;
        }
        case SDL_WINDOWEVENT:
            if (e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED || e.window.event == SDL_WINDOWEVENT_RESIZED ||
                e.window.event == SDL_WINDOWEVENT_RESTORED || e.window.event == SDL_WINDOWEVENT_SHOWN)
                read_drawable_size();
            break;
        }
    }
}

/* watch.c (the write-watchpoint debugging aid d3d8.c reaches for under RC_WATCH_ARM) is built on mach
 * exception ports, so it is macOS-only. Stub it out here exactly as web.c does for the browser. */
void watch_arm(uint32_t addr) { (void)addr; }
