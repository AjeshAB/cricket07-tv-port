package com.micky.games;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.ActivityNotFoundException;
import android.content.Intent;
import android.content.SharedPreferences;
import android.net.Uri;
import android.os.Bundle;
import android.text.Html;
import android.view.View;
import android.widget.Button;
import android.widget.ProgressBar;
import android.widget.TextView;

import java.io.File;
import java.util.List;
import java.util.Locale;

/** The TV setup screen: everything here is reachable with a remote's D-pad or a controller
 *  (A = select, B = back), since a TV has no touchscreen. */
public class LauncherActivity extends Activity {
    static final String PREFS = "settings";
    static final String K_PADS = "pads", K_FILL = "fill", K_RES = "res", K_MUTE = "mute", K_FPS = "fps", K_RENDERER = "renderer";
    private static final int REQ_TREE = 1;

    private SharedPreferences prefs;
    private TextView status, help;
    private Button play, importBtn, players, picture, resolution, audio, fps, renderer, remove;
    private ProgressBar progress;
    private volatile boolean importing;

    @Override
    protected void onCreate(Bundle b) {
        super.onCreate(b);
        setContentView(R.layout.launcher);
        prefs = getSharedPreferences(PREFS, MODE_PRIVATE);
        status = findViewById(R.id.status);
        help = findViewById(R.id.help);
        play = findViewById(R.id.play);
        importBtn = findViewById(R.id.import_folder);
        players = findViewById(R.id.opt_players);
        picture = findViewById(R.id.opt_picture);
        resolution = findViewById(R.id.opt_resolution);
        audio = findViewById(R.id.opt_audio);
        fps = findViewById(R.id.opt_fps);
        renderer = findViewById(R.id.opt_renderer);
        remove = findViewById(R.id.remove_files);
        progress = findViewById(R.id.progress);

        play.setOnClickListener(v -> startGame());
        importBtn.setOnClickListener(v -> pickFolder());
        // commit(), not apply(): the game runs in its own process and reads these when it starts
        players.setOnClickListener(v -> { prefs.edit().putInt(K_PADS, pads() == 1 ? 2 : 1).commit(); refresh(); });
        picture.setOnClickListener(v -> { prefs.edit().putBoolean(K_FILL, !prefs.getBoolean(K_FILL, false)).commit(); refresh(); });
        resolution.setOnClickListener(v -> {
            String[] order = { "720", "900", "1080", "native", "540" };
            String cur = prefs.getString(K_RES, "720");
            int i = 0;
            while (i < order.length && !order[i].equals(cur)) i++;
            prefs.edit().putString(K_RES, order[(i + 1) % order.length]).commit();
            refresh();
        });
        audio.setOnClickListener(v -> { prefs.edit().putBoolean(K_MUTE, !prefs.getBoolean(K_MUTE, false)).commit(); refresh(); });
        fps.setOnClickListener(v -> { prefs.edit().putBoolean(K_FPS, !prefs.getBoolean(K_FPS, true)).commit(); refresh(); });
        renderer.setOnClickListener(v -> {
            prefs.edit().putString(K_RENDERER, "vulkan".equals(prefs.getString(K_RENDERER, "gles")) ? "gles" : "vulkan").commit();
            refresh();
        });
        remove.setOnClickListener(v -> confirmRemove());
        help.setText(Html.fromHtml(helpHtml(), Html.FROM_HTML_MODE_COMPACT));
    }

    @Override
    protected void onResume() {
        super.onResume();
        refresh();
        (play.isEnabled() ? play : importBtn).requestFocus();
    }

    private int pads() { return prefs.getInt(K_PADS, 1); }

    private void refresh() {
        List<String> missing = GameFiles.missing(this);
        boolean ready = missing.isEmpty();
        if (importing) {
            // status is driven by the import
        } else if (ready) {
            String warn = GameFiles.exeWarning(this);
            status.setText(warn != null ? "⚠ " + warn : "Game files installed. Ready to play.");
            status.setTextColor(getColor(warn != null ? R.color.bad : R.color.ok));
        } else {
            String codeHint = missing.contains(GameFiles.gameCodeName())
                    ? "\nThe game code (" + GameFiles.gameCodeName() + ") is built from your Cricket07.exe with "
                      + "android-tv/scripts/build_apk.sh; put it on the drive next to Cricket07.exe."
                    : "";
            status.setText("Game files needed (missing: " + String.join(", ", missing) + ").\n"
                    + "Import them from a USB drive below, or push them over the network: see the right-hand panel."
                    + codeHint);
            status.setTextColor(getColor(R.color.bad));
        }
        play.setEnabled(ready && !importing);
        importBtn.setEnabled(!importing);
        remove.setEnabled(!importing && GameFiles.gameDir(this).exists());
        players.setText("Controllers:  " + (pads() == 1
                ? "1 player (the controller you press a button on)"
                : "2 players, local (two controllers)"));
        picture.setText("Picture:  " + (prefs.getBoolean(K_FILL, false) ? "Stretch to 16:9" : "Original 4:3"));
        String res = prefs.getString(K_RES, "720");
        resolution.setText("Render resolution:  " + ("720".equals(res) ? "720p (recommended)"
                : "900".equals(res) ? "900p (sharper, near 1080p; slower GPUs)"
                : "540p".equals(res) || "540".equals(res) ? "540p (fastest, for slow TV boxes)"
                : "native".equals(res) ? "TV's native (4K TVs: slow)" : "1080p (fast GPUs only)"));
        audio.setText("Sound:  " + (prefs.getBoolean(K_MUTE, false) ? "Off" : "On"));
        fps.setText("FPS meter:  " + (prefs.getBoolean(K_FPS, true) ? "On" : "Off"));
        renderer.setText("Renderer:  " + ("vulkan".equals(prefs.getString(K_RENDERER, "gles"))
                ? "Vulkan (wgpu)" : "OpenGL ES (native, recommended)"));
    }

    private void startGame() {
        startActivity(new Intent(this, CricketActivity.class));
    }

    // ---------------------------------------------------------------- import

    private void pickFolder() {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
        i.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        try {
            startActivityForResult(i, REQ_TREE);
        } catch (ActivityNotFoundException e) {
            // Several TV builds ship without a folder picker.
            new AlertDialog.Builder(this)
                    .setTitle("No folder picker on this TV")
                    .setMessage("This device cannot browse USB drives from apps. Copy the files over the "
                            + "network instead (adb), as described on the right:\n\n" + adbPath())
                    .setPositiveButton("OK", null)
                    .show();
        }
    }

    @Override
    protected void onActivityResult(int req, int res, Intent data) {
        super.onActivityResult(req, res, data);
        if (req != REQ_TREE || res != RESULT_OK || data == null || data.getData() == null) return;
        Uri tree = data.getData();
        importing = true;
        progress.setVisibility(View.VISIBLE);
        progress.setProgress(0);
        status.setTextColor(getColor(R.color.fg));
        refresh();
        new Thread(() -> {
            String msg;
            boolean ok;
            try {
                msg = new Importer(this, tree, (done, total, what) -> runOnUiThread(() -> {
                    progress.setProgress(total > 0 ? (int) (done * 1000 / total) : 0);
                    status.setText(String.format(Locale.ROOT, "Importing… %.2f / %.2f GB\n%s",
                            done / 1e9, total / 1e9, what));
                })).run();
                ok = true;
            } catch (Exception e) {
                msg = e.getMessage() != null ? e.getMessage() : e.toString();
                ok = false;
                GameFiles.deleteTree(new File(GameFiles.base(this), "game.importing"));
            }
            final String m = msg;
            final boolean good = ok;
            runOnUiThread(() -> {
                importing = false;
                progress.setVisibility(View.GONE);
                refresh();
                if (!good) {
                    status.setText("Import failed: " + m);
                    status.setTextColor(getColor(R.color.bad));
                }
                (play.isEnabled() ? play : importBtn).requestFocus();
            });
        }, "import").start();
    }

    private void confirmRemove() {
        new AlertDialog.Builder(this)
                .setTitle("Delete game files?")
                .setMessage("Removes the imported game (about 1.2 GB). Your saves are kept.")
                .setPositiveButton("Delete", (d, w) -> { GameFiles.deleteTree(GameFiles.gameDir(this)); refresh(); })
                .setNegativeButton("Cancel", null)
                .show();
    }

    // ---------------------------------------------------------------- help panel

    private String adbPath() {
        return GameFiles.gameDir(this).getAbsolutePath()
                .replaceFirst("^/storage/emulated/0", "/sdcard");
    }

    private String helpHtml() {
        return "<b><font color='#E8C547'>Xbox controller</font></b><br>"
                + "Pair it in TV Settings › Remotes &amp; accessories (hold the pair button on top until the "
                + "Xbox logo flashes fast).<br><br>"
                + "The game sees a PlayStation-style pad: <b>A</b> = ✕, <b>B</b> = ○, <b>X</b> = □, "
                + "<b>Y</b> = △, <b>LB/RB</b> = L1/R1, <b>LT/RT</b> = L2/R2. Shots and bowling follow the "
                + "game's own controller screen.<br>"
                + "<b>LB</b> / <b>LT</b> also hold the loft modifier (Shift) for lofted shots.<br>"
                + "<b>Left stick</b> / <b>D-pad</b> direction and menus<br>"
                + "<b>Menu</b> (≡) start / pause &nbsp; <b>View</b> (⧉) select<br>"
                + "<b>L3 + R3</b> together: pointer mode. The left stick moves the mouse cursor, A clicks, "
                + "B right-clicks. Press L3 + R3 again to leave it.<br>"
                + "Remap buttons in the game's own Controller settings.<br><br>"
                + "<b><font color='#E8C547'>TV remote</font></b><br>"
                + "D-pad moves through menus, centre selects, Back goes back, Play/Pause pauses. "
                + "Home leaves the game paused, and it resumes where you left it.<br><br>"
                + "<b><font color='#E8C547'>Getting the game files onto the TV</font></b><br>"
                + "You need your own Cricket 07: the unprotected <b>Cricket07.exe</b> (on the disc as "
                + "<i>Crack/cricket07.exe</i>) plus <i>Data/</i> and <i>Audio/</i> from an installed game, "
                + "<i>or</i> the disc's <i>0en-uk_compressed.zip</i> and <i>1en-uk_compressed.zip</i>.<br><br>"
                + "<b>USB drive:</b> copy them onto a drive, plug it into the TV and choose <i>Import</i>.<br><br>"
                + "<b>Network (adb):</b> turn on Developer options › Network debugging on the TV, then on a "
                + "computer run <i>android-tv/scripts/push_game.sh</i> from this project, or copy by hand to:<br>"
                + "<tt>" + adbPath() + "</tt><br><br>"
                + "Saves stay on the TV in <tt>" + new File(GameFiles.base(this), "userdata").getAbsolutePath()
                .replaceFirst("^/storage/emulated/0", "/sdcard") + "</tt>.";
    }
}
