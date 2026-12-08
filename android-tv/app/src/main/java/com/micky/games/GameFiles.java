package com.micky.games;

import android.content.Context;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.ArrayList;
import java.util.List;

/** Where the game lives on the device, and whether it is all there.
 *
 *  Layout (the native fallback in engine/host/main_android.c uses the same place):
 *    <external files>/cricket07/game/Cricket07.exe, Data/..., Audio/...
 *    <external files>/cricket07/userdata/   saves and settings (engine: game/../userdata)
 *  On a TV that is /sdcard/Android/data/com.cricket07.tvport/files/cricket07/, which adb can
 *  write to directly (scripts/push_game.sh). The engine resolves names case-insensitively, so the
 *  checks here do too.
 *
 *  The translated game code is not in the app either: it is libgame-<abi>.so (scripts/build_apk.sh),
 *  imported with the game files and copied to private storage before each start, since external
 *  storage is mounted noexec (engine: host/main_android.c, --game-lib). */
final class GameFiles {
    static final String EXE = "Cricket07.exe";
    /** The unprotected executable libcricket.so was translated from. */
    static final long EXE_SIZE = 4_354_048L;

    /** What must be present before the engine is started. */
    static final String[] REQUIRED = { EXE, "Data/data.gob", "Data/motion/script.big", "Audio/pbp.big" };

    private GameFiles() {}

    /** The ABI this process runs as: the APK carries both and Android picks one per device. */
    static String abi() { return android.os.Process.is64Bit() ? "arm64-v8a" : "armeabi-v7a"; }

    /** The game code file for this device, in the game folder. */
    static String gameCodeName() { return "libgame-" + abi() + ".so"; }

    /** A private all-in-one build (BUNDLE_GAME=1) carries the game code inside the APK. */
    static boolean gameCodeBundled(Context ctx) {
        return new File(ctx.getApplicationInfo().nativeLibraryDir, "libgame.so").isFile();
    }

    /** Copies the game code to private storage (read-only, as Android 14+ requires for loaded code)
     *  and returns its path, or null when the APK bundles it. Copies again only when it changed. */
    static String prepareGameCode(Context ctx) throws IOException {
        if (gameCodeBundled(ctx)) return null;
        File src = findCi(gameDir(ctx), gameCodeName());
        if (src == null || !src.isFile()) throw new IOException("missing " + gameCodeName());
        File dir = new File(ctx.getCodeCacheDir(), "game-code");
        //noinspection ResultOfMethodCallIgnored
        dir.mkdirs();
        File dst = new File(dir, "libgame.so");
        if (dst.isFile() && dst.length() == src.length() && dst.lastModified() == src.lastModified())
            return dst.getAbsolutePath();
        File tmp = new File(dir, "libgame.so.tmp");
        //noinspection ResultOfMethodCallIgnored
        tmp.delete();
        try (InputStream in = new FileInputStream(src); OutputStream out = new FileOutputStream(tmp)) {
            byte[] buf = new byte[1 << 20];
            for (int n; (n = in.read(buf)) > 0; ) out.write(buf, 0, n);
        }
        //noinspection ResultOfMethodCallIgnored
        tmp.setLastModified(src.lastModified());
        //noinspection ResultOfMethodCallIgnored
        tmp.setReadOnly();
        //noinspection ResultOfMethodCallIgnored
        dst.delete();
        if (!tmp.renameTo(dst)) throw new IOException("cannot place the game code");
        return dst.getAbsolutePath();
    }

    static File base(Context ctx) {
        File ext = ctx.getExternalFilesDir(null);
        if (ext == null) ext = ctx.getFilesDir();   // no external storage mounted
        return new File(ext, "cricket07");
    }

    static File gameDir(Context ctx) { return new File(base(ctx), "game"); }

    /** Resolve a relative path one segment at a time, ignoring case. */
    static File findCi(File root, String rel) {
        File cur = root;
        for (String seg : rel.split("/")) {
            File exact = new File(cur, seg);
            if (exact.exists()) { cur = exact; continue; }
            File[] kids = cur.listFiles();
            File hit = null;
            if (kids != null) for (File k : kids) if (k.getName().equalsIgnoreCase(seg)) { hit = k; break; }
            if (hit == null) return null;
            cur = hit;
        }
        return cur;
    }

    static List<String> missing(Context ctx) {
        List<String> out = new ArrayList<>();
        File g = gameDir(ctx);
        for (String r : REQUIRED) {
            File f = findCi(g, r);
            if (f == null || !f.isFile() || f.length() == 0) out.add(r);
        }
        if (!gameCodeBundled(ctx)) {
            File f = findCi(g, gameCodeName());
            if (f == null || !f.isFile() || f.length() == 0) out.add(gameCodeName());
        }
        return out;
    }

    /** null if the executable is the expected build, else a warning for the setup screen. */
    static String exeWarning(Context ctx) {
        File f = findCi(gameDir(ctx), EXE);
        if (f == null) return null;
        if (f.length() != EXE_SIZE)
            return EXE + " is " + f.length() + " bytes, not the " + EXE_SIZE
                    + "-byte build this app was compiled from. The game will probably not start.";
        return null;
    }

    static long sizeOf(File f) {
        if (f.isFile()) return f.length();
        long n = 0;
        File[] kids = f.listFiles();
        if (kids != null) for (File k : kids) n += sizeOf(k);
        return n;
    }

    static void deleteTree(File f) {
        File[] kids = f.listFiles();
        if (kids != null) for (File k : kids) deleteTree(k);
        //noinspection ResultOfMethodCallIgnored
        f.delete();
    }
}
