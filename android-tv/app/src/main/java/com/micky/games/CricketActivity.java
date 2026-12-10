package com.micky.games;

import android.content.SharedPreferences;
import android.os.Bundle;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.graphics.Color;
import android.graphics.Typeface;
import android.util.TypedValue;
import android.view.Gravity;
import android.widget.FrameLayout;
import android.widget.RelativeLayout;
import android.widget.TextView;
import android.widget.Toast;

import org.libsdl.app.SDLActivity;

import java.util.ArrayList;
import java.util.List;

/** The game: SDL's Activity running libcricket.so (engine/build_android.sh).
 *
 *  The class name is a contract with the native library: window_android.c exports
 *  Java_com_micky_games_CricketActivity_nativeKey / _nativeSetFill and calls onPointerMode(boolean)
 *  on this object, so it must stay com.micky.games.CricketActivity. */
public class CricketActivity extends SDLActivity {

    // ---- native (libcricket.so, window_android.c). Not used by the TV UI, kept for the phone overlay.
    public static native void nativeKey(int usbHidUsage, int down);
    public static native void nativeSetFill(int on);

    private SharedPreferences prefs;
    private TextView fpsView;

    @Override
    protected String[] getLibraries() {
        return new String[] { "SDL2", "cricket" };
    }

    /** argv for SDL_main (engine/host/main_android.c): game folder, then options. */
    @Override
    protected String[] getArguments() {
        SharedPreferences p = getSharedPreferences(LauncherActivity.PREFS, MODE_PRIVATE);
        List<String> a = new ArrayList<>();
        a.add(GameFiles.gameDir(this).getAbsolutePath());
        try {
            String code = GameFiles.prepareGameCode(this);
            android.util.Log.i("Cricket07", "game code: " + (code != null ? code : "bundled in the APK"));
            if (code != null) a.add("--game-lib=" + code);
        } catch (java.io.IOException e) {
            // the engine reports a missing library on screen; the launcher normally prevents this
            android.util.Log.e("Cricket07", "game code: " + e.getMessage());
        }
        a.add("--pads=" + p.getInt(LauncherActivity.K_PADS, 1));
        if (p.getBoolean(LauncherActivity.K_FILL, false)) a.add("--fill");
        if (p.getBoolean(LauncherActivity.K_MUTE, false)) a.add("--mute");
        if (p.getBoolean(LauncherActivity.K_FPS, true)) a.add("--fps");
        a.add("--renderer=" + ("vulkan".equals(p.getString(LauncherActivity.K_RENDERER, "gles")) ? "vulkan" : "gles"));
        String res = p.getString(LauncherActivity.K_RES, "720");
        if (!"native".equals(res)) a.add("--render-height=" + ("540".equals(res) ? 540 : "900".equals(res) ? 900 : "1080".equals(res) ? 1080 : 720));
        return a.toArray(new String[0]);
    }

    /** The game runs in its own process (":game"); end it with the activity so the next start gets
     *  a fresh engine and address space instead of the old native state. */
    @Override
    protected void onDestroy() {
        super.onDestroy();
        if (isFinishing()) android.os.Process.killProcess(android.os.Process.myPid());
    }

    @Override
    protected void onCreate(Bundle b) {
        super.onCreate(b);
        prefs = getSharedPreferences(LauncherActivity.PREFS, MODE_PRIVATE);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        hideSystemBars();
        if (prefs.getBoolean(LauncherActivity.K_FPS, true)) addFpsView();
    }

    /** Top-left corner, inside the overscan-safe area, over SDL's surface. */
    private void addFpsView() {
        if (mLayout == null) return;
        fpsView = new TextView(this);
        fpsView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16);
        fpsView.setTypeface(Typeface.MONOSPACE, Typeface.BOLD);
        fpsView.setTextColor(Color.WHITE);
        fpsView.setBackgroundColor(0x99000000);
        fpsView.setPadding(14, 6, 14, 6);
        fpsView.setText("-- fps");
        fpsView.setFocusable(false);
        RelativeLayout.LayoutParams lp = new RelativeLayout.LayoutParams(
                RelativeLayout.LayoutParams.WRAP_CONTENT, RelativeLayout.LayoutParams.WRAP_CONTENT);
        lp.addRule(RelativeLayout.ALIGN_PARENT_TOP);
        lp.addRule(RelativeLayout.ALIGN_PARENT_LEFT);
        int m = Math.round(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, 28, getResources().getDisplayMetrics()));
        lp.setMargins(m * 2, m, 0, 0);
        mLayout.addView(fpsView, lp);
    }

    /** Called by the engine (render_wgpu.c) once a second from the game thread. cpuGame is the game
     *  thread's share of one core (the game runs on one thread, so 100% means CPU-bound), cpuAll the
     *  whole app over all cores, gpu the share of the second the GPU was busy; -1 = not measured. */
    @SuppressWarnings("unused")
    public void onFps(int fps, int worstMs, int cpuGame, int cpuAll, int gpu) {
        final TextView v = fpsView;
        if (v == null) return;
        final int color = fps >= 55 ? 0xFF7BD88F : fps >= 28 ? 0xFFE8C547 : 0xFFFF8A7A;
        StringBuilder t = new StringBuilder();
        t.append(fps).append(" fps");
        if (cpuGame >= 0) t.append("  ·  CPU ").append(cpuGame).append("% game thread, ").append(cpuAll).append("% all cores");
        if (gpu >= 0) t.append("  ·  GPU ").append(gpu).append('%');
        final String text = t.toString();
        runOnUiThread(() -> {
            v.setText(text);
            v.setTextColor(color);
        });
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) hideSystemBars();
    }

    /* Render resolution is applied inside the engine (--render-height: it renders smaller and scales
       up with a filtered blit). Shrinking the SurfaceView buffer with setFixedSize would be cheaper,
       but the Mali Vulkan driver on Amlogic TV boxes doesn't scale such a buffer to the screen: a
       1280x720 buffer showed in the top-left of a 1080p TV. */

    private void hideSystemBars() {
        View decor = getWindow().getDecorView();
        if (android.os.Build.VERSION.SDK_INT >= 30) {
            WindowInsetsController c = decor.getWindowInsetsController();
            if (c != null) {
                c.hide(WindowInsets.Type.systemBars());
                c.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            }
        } else {
            decor.setSystemUiVisibility(View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                    | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY | View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                    | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN);
        }
    }

    /** Called by the engine (window_android.c) on its thread when L3 + R3 toggles pointer mode. */
    @SuppressWarnings("unused")
    public void onPointerMode(boolean on) {
        runOnUiThread(() -> Toast.makeText(this,
                on ? "Pointer mode: left stick moves the cursor, A clicks, B right-clicks. L3 + R3 to leave."
                   : "Pointer mode off",
                Toast.LENGTH_SHORT).show());
    }
}
