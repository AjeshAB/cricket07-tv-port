package com.micky.games;

import android.content.Context;

import java.io.File;
import java.util.ArrayList;
import java.util.List;

/** Where the game lives on the device, and whether it is all there.
 *
 *  Layout (the native fallback in engine/host/main_android.c uses the same place):
 *    <external files>/cricket07/game/Cricket07.exe, Data/..., Audio/...
 *    <external files>/cricket07/userdata/   saves and settings (engine: game/../userdata)
 *  On a TV that is /sdcard/Android/data/com.micky.games.cricket07tv/files/cricket07/, which adb can
 *  write to directly (scripts/push_game.sh). The engine resolves names case-insensitively, so the
 *  checks here do too. */
final class GameFiles {
    static final String EXE = "Cricket07.exe";
    /** The unprotected executable libcricket.so was translated from. */
    static final long EXE_SIZE = 4_354_048L;

    /** What must be present before the engine is started. */
    static final String[] REQUIRED = { EXE, "Data/data.gob", "Data/motion/script.big", "Audio/pbp.big" };

    private GameFiles() {}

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
