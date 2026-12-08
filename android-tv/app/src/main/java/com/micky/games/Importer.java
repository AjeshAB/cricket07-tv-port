package com.micky.games;

import android.content.ContentResolver;
import android.content.Context;
import android.database.Cursor;
import android.net.Uri;
import android.provider.DocumentsContract;
import android.provider.DocumentsContract.Document;

import java.io.File;
import java.io.FileOutputStream;
import java.io.FilterInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/** Copies the game from a folder the player picked (a USB drive, usually) into GameFiles.gameDir().
 *
 *  Accepts either layout, at any depth below the picked folder:
 *   - an installed game: Data/data.gob, Data/..., Audio/... next to each other; or
 *   - the original disc: *_compressed.zip archives (Windows paths inside, "Data\\data.gob"), which
 *     are unpacked straight from the drive without a temporary copy.
 *  The executable is taken from any Cricket07.exe / Cricket07.cracked.exe; one of the expected size
 *  (GameFiles.EXE_SIZE, e.g. the disc's Crack/cricket07.exe) wins over the others.
 *  Game code files (libgame-<abi>.so, from scripts/build_apk.sh) anywhere in the folder are copied
 *  too; with none there, the ones already imported are kept.
 *
 *  Runs on the caller's thread: start it from a worker thread. */
final class Importer {
    interface Listener {
        void progress(long done, long total, String what);
    }

    private static final class Doc {
        final String id, rel, nameLc; final long size; final boolean dir;
        Doc(String id, String rel, long size, boolean dir) {
            this.id = id; this.rel = rel; this.size = size; this.dir = dir;
            int s = rel.lastIndexOf('/');
            this.nameLc = (s < 0 ? rel : rel.substring(s + 1)).toLowerCase(Locale.ROOT);
        }
    }

    private final Context ctx;
    private final ContentResolver cr;
    private final Uri tree;
    private final Listener listener;
    private long done, total;
    private String what = "";
    private long lastReport;

    Importer(Context ctx, Uri tree, Listener listener) {
        this.ctx = ctx; this.cr = ctx.getContentResolver(); this.tree = tree; this.listener = listener;
    }

    /** Returns a short summary; throws with a message fit for the setup screen. */
    String run() throws IOException {
        report("Reading the folder…", true);
        List<Doc> docs = new ArrayList<>();
        list(DocumentsContract.getTreeDocumentId(tree), "", 0, docs);

        Doc exe = pickExe(docs);
        if (exe == null)
            throw new IOException("No Cricket07.exe in that folder. Copy the game's unprotected Cricket07.exe "
                    + "(on the disc: Crack/cricket07.exe) onto the drive too.");

        // installed layout?
        String root = null;
        for (Doc d : docs)
            if (!d.dir && d.rel.toLowerCase(Locale.ROOT).endsWith("data/data.gob")) {
                root = d.rel.substring(0, d.rel.length() - "data/data.gob".length());
                break;
            }
        List<Doc> files = new ArrayList<>();
        List<Doc> zips = new ArrayList<>();
        if (root != null) {
            String rootLc = root.toLowerCase(Locale.ROOT);
            for (Doc d : docs) {
                if (d.dir) continue;
                String lc = d.rel.toLowerCase(Locale.ROOT);
                if (lc.startsWith(rootLc + "data/") || lc.startsWith(rootLc + "audio/")) files.add(d);
            }
        } else {
            for (Doc d : docs) if (!d.dir && d.nameLc.endsWith("_compressed.zip")) zips.add(d);
            if (zips.isEmpty())
                throw new IOException("Found Cricket07.exe but no game data: the folder needs Data/ and Audio/ "
                        + "from an installed game, or the disc's *_compressed.zip files.");
        }

        List<Doc> code = new ArrayList<>();
        for (Doc d : docs)
            if (!d.dir && d.nameLc.startsWith("libgame-") && d.nameLc.endsWith(".so")) code.add(d);

        total = exe.size;
        for (Doc d : code) total += d.size;
        for (Doc d : files) total += d.size;
        for (Doc d : zips) total += d.size;

        File game = GameFiles.gameDir(ctx);
        File parent = game.getParentFile();
        //noinspection ResultOfMethodCallIgnored
        parent.mkdirs();
        long need = (long) (total * (zips.isEmpty() ? 1.0 : 1.15));   // unpacked archives grow a little
        long free = parent.getUsableSpace() + GameFiles.sizeOf(game);
        if (free < need)
            throw new IOException(String.format(Locale.ROOT, "Not enough space: need %.1f GB, %.1f GB free.",
                    need / 1e9, free / 1e9));

        // Replace, never merge: a half-old Data folder is worse than none.
        File staging = new File(parent, "game.importing");
        GameFiles.deleteTree(staging);
        if (!staging.mkdirs()) throw new IOException("Cannot create " + staging);

        copyDoc(exe, new File(staging, GameFiles.EXE));
        int n = 1;
        for (Doc d : code) {
            String name = d.rel.substring(d.rel.lastIndexOf('/') + 1).toLowerCase(Locale.ROOT);
            copyDoc(d, new File(staging, name));
            n++;
        }
        if (code.isEmpty()) {   // keep the game code from an earlier import
            File[] old = game.listFiles();
            if (old != null) for (File f : old) {
                String lc = f.getName().toLowerCase(Locale.ROOT);
                if (f.isFile() && lc.startsWith("libgame-") && lc.endsWith(".so"))
                    java.nio.file.Files.copy(f.toPath(), new File(staging, lc).toPath());
            }
        }
        String rootLen = root == null ? "" : root;
        for (Doc d : files) {
            copyDoc(d, new File(staging, d.rel.substring(rootLen.length())));
            n++;
        }
        for (Doc z : zips) n += unzip(z, staging);

        GameFiles.deleteTree(game);
        if (!staging.renameTo(game)) throw new IOException("Cannot move the files into place.");
        report("Done", true);
        return n + " files imported";
    }

    // ---------------------------------------------------------------- tree walking

    private void list(String parentId, String prefix, int depth, List<Doc> out) throws IOException {
        if (depth > 6) return;
        Uri kids = DocumentsContract.buildChildDocumentsUriUsingTree(tree, parentId);
        String[] cols = { Document.COLUMN_DOCUMENT_ID, Document.COLUMN_DISPLAY_NAME, Document.COLUMN_MIME_TYPE,
                Document.COLUMN_SIZE };
        try (Cursor c = cr.query(kids, cols, null, null, null)) {
            if (c == null) throw new IOException("Cannot read that folder.");
            List<Doc> dirs = new ArrayList<>();
            while (c.moveToNext()) {
                String id = c.getString(0), name = c.getString(1), mime = c.getString(2);
                long size = c.isNull(3) ? 0 : c.getLong(3);
                boolean dir = Document.MIME_TYPE_DIR.equals(mime);
                Doc d = new Doc(id, prefix + name, size, dir);
                out.add(d);
                if (dir) dirs.add(d);
            }
            for (Doc d : dirs) list(d.id, d.rel + "/", depth + 1, out);
        }
    }

    private static Doc pickExe(List<Doc> docs) {
        Doc any = null;
        for (Doc d : docs) {
            if (d.dir || !(d.nameLc.equals("cricket07.exe") || d.nameLc.equals("cricket07.cracked.exe"))) continue;
            if (d.size == GameFiles.EXE_SIZE) return d;
            if (any == null) any = d;
        }
        return any;
    }

    // ---------------------------------------------------------------- copying

    private void copyDoc(Doc d, File dest) throws IOException {
        what = d.rel;
        Uri u = DocumentsContract.buildDocumentUriUsingTree(tree, d.id);
        try (InputStream in = cr.openInputStream(u)) {
            if (in == null) throw new IOException("Cannot open " + d.rel);
            write(in, dest, true);
        }
    }

    /** Disc archives: keep Data\ and Audio\ entries, with Windows separators turned around. */
    private int unzip(Doc z, File staging) throws IOException {
        Uri u = DocumentsContract.buildDocumentUriUsingTree(tree, z.id);
        int n = 0;
        try (InputStream raw = cr.openInputStream(u)) {
            if (raw == null) throw new IOException("Cannot open " + z.rel);
            CountingStream counted = new CountingStream(raw);
            ZipInputStream zin = new ZipInputStream(counted);
            ZipEntry e;
            while ((e = zin.getNextEntry()) != null) {
                String name = e.getName().replace('\\', '/');
                while (name.startsWith("/")) name = name.substring(1);
                String lc = name.toLowerCase(Locale.ROOT);
                if (e.isDirectory() || name.contains("..") || !(lc.startsWith("data/") || lc.startsWith("audio/")))
                    continue;
                what = name;
                write(zin, new File(staging, name), false);   // progress comes from `counted`
                n++;
            }
        }
        return n;
    }

    private final byte[] buf = new byte[1 << 20];

    private void write(InputStream in, File dest, boolean count) throws IOException {
        File dir = dest.getParentFile();
        if (dir != null && !dir.isDirectory() && !dir.mkdirs()) throw new IOException("Cannot create " + dir);
        try (OutputStream out = new FileOutputStream(dest)) {
            int r;
            while ((r = in.read(buf)) > 0) {
                out.write(buf, 0, r);
                if (count) done += r;
                report(what, false);
            }
            ((FileOutputStream) out).getFD().sync();
        }
    }

    private final class CountingStream extends FilterInputStream {
        CountingStream(InputStream in) { super(in); }
        @Override public int read() throws IOException {
            int b = super.read();
            if (b >= 0) done++;
            return b;
        }
        @Override public int read(byte[] b, int off, int len) throws IOException {
            int r = super.read(b, off, len);
            if (r > 0) done += r;
            return r;
        }
        @Override public long skip(long n) throws IOException {
            long s = super.skip(n);
            done += s;
            return s;
        }
    }

    private void report(String w, boolean force) {
        long now = System.nanoTime();
        if (!force && now - lastReport < 100_000_000L) return;   // 10 updates a second is plenty
        lastReport = now;
        listener.progress(done, total, w);
    }
}
