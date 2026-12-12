package furia.lwp;

import android.content.ContentResolver;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.UriPermission;
import android.content.pm.PackageManager;
import android.database.Cursor;
import android.net.Uri;
import android.os.Handler;
import android.os.Looper;
import android.os.storage.StorageManager;
import android.os.storage.StorageVolume;
import android.provider.DocumentsContract;
import android.provider.DocumentsContract.Document;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.io.OutputStreamWriter;
import java.io.Writer;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * The model root the wallpaper reads (by plain paths, natively), and the folder the user
 * picked (Storage Access Framework only: no permission in the manifest).
 *
 * The picked tree (its URI in SharedPreferences "furia", key model_tree) is mirrored into
 * {@code <files>/models/}: its .points2 files at the same relative paths, each copied
 * again when its size or last-modified time changes (the index {@code <files>/models.idx}),
 * files gone from the tree removed. A tree that cannot be read (permission revoked, volume
 * gone) leaves the mirror as it is.
 *
 * The root, in this order: a folder is stored: the mirror when it holds a model; no folder
 * stored: the old {@code <external files>/models/} when it holds a model; else the APK's
 * examples (assets/examples/), copied to {@code <files>/examples/Examples/}.
 *
 * Syncs run one at a time on a background thread: at the service's creation, each time
 * the settings screen shows, and when a folder is confirmed; one that changed a file or the
 * root tells the wallpaper (nativeModelsChanged, applied before its next frame).
 */
final class ModelFolder {
    static final String PREFS = "furia", KEY_TREE = "model_tree";
    /** assets/examples/: models/User/CC0/ of the repository (build-apk.sh). */
    static final String[] EXAMPLES = { "3dbenchy.points2", "spot.points2", "suzanne.points2" };
    static final String EXAMPLES_FOLDER = "Examples";
    static final int ROOT_MIRROR = 0, ROOT_LEGACY = 1, ROOT_EXAMPLES = 2;

    private static final ExecutorService IO = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "furia-models");
        t.setDaemon(true);
        return t;
    });
    private static final Handler MAIN = new Handler(Looper.getMainLooper());
    private static volatile String sent;              // the root last given to the native side
    private static volatile boolean readable = true;  // the last sync could read the stored tree

    interface Done { void run(boolean differs); }
    interface Message { void show(int text); }

    // ---- the stored folder ----------------------------------------------------------

    static Uri tree(Context c) {
        String u = c.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getString(KEY_TREE, null);
        return u == null ? null : Uri.parse(u);
    }

    static void setTree(Context c, Uri u) {
        SharedPreferences.Editor e = c.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit();
        e.putString(KEY_TREE, u.toString());
        e.commit();
    }

    /** Readable: our persisted read grant still there and the last sync could list it. */
    static boolean available(Context c, Uri u) {
        if (u == null) return false;
        boolean granted = false;
        for (UriPermission p : c.getContentResolver().getPersistedUriPermissions())
            if (p.getUri().equals(u) && p.isReadPermission()) granted = true;
        return granted && (!u.equals(tree(c)) || readable);
    }

    /** Takes the picker's grant for good: read and write if given, else read. */
    static void keep(Context c, Uri u, int resultFlags) {
        int f = resultFlags & (Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_WRITE_URI_PERMISSION);
        ContentResolver cr = c.getContentResolver();
        try {
            cr.takePersistableUriPermission(u, f);
        } catch (SecurityException e) {
            try { cr.takePersistableUriPermission(u, Intent.FLAG_GRANT_READ_URI_PERMISSION); } catch (SecurityException e2) { /* session grant only */ }
        }
    }

    /** Lets a grant go (a folder picked, then not confirmed, or replaced). */
    static void release(Context c, Uri u) {
        if (u == null) return;
        for (UriPermission p : c.getContentResolver().getPersistedUriPermissions()) {
            if (!p.getUri().equals(u)) continue;
            int f = (p.isReadPermission() ? Intent.FLAG_GRANT_READ_URI_PERMISSION : 0) | (p.isWritePermission() ? Intent.FLAG_GRANT_WRITE_URI_PERMISSION : 0);
            try { c.getContentResolver().releasePersistableUriPermission(u, f); } catch (SecurityException e) { /* gone */ }
        }
    }

    /** The tree as a person reads it: "Internal storage/Pictures/Furia" (the volume's own
     *  name), else the folder's display name, else the URI. */
    static String describe(Context c, Uri u) {
        try {
            String id = DocumentsContract.getTreeDocumentId(u);
            if ("com.android.externalstorage.documents".equals(u.getAuthority())) {
                int k = id.indexOf(':');
                String vol = k < 0 ? id : id.substring(0, k), path = k < 0 ? "" : id.substring(k + 1);
                String name = vol;
                StorageManager sm = (StorageManager) c.getSystemService(Context.STORAGE_SERVICE);
                if (sm != null)
                    for (StorageVolume v : sm.getStorageVolumes())
                        if ("primary".equalsIgnoreCase(vol) ? v.isPrimary() : vol.equalsIgnoreCase(v.getUuid())) { name = v.getDescription(c); break; }
                return path.isEmpty() ? name : name + "/" + path;
            }
            try (Cursor q = c.getContentResolver().query(DocumentsContract.buildDocumentUriUsingTree(u, id),
                    new String[] { Document.COLUMN_DISPLAY_NAME }, null, null, null)) {
                if (q != null && q.moveToFirst() && q.getString(0) != null) return q.getString(0);
            }
        } catch (RuntimeException e) { /* below */ }
        return u.toString();
    }

    // ---- the root -------------------------------------------------------------------

    static File mirror(Context c) { return new File(c.getFilesDir(), "models"); }
    static File examples(Context c) { return new File(c.getFilesDir(), "examples"); }
    static File legacy(Context c) {
        File ext = c.getExternalFilesDir(null);
        return ext == null ? null : new File(ext, "models");
    }

    static boolean hasModels(File root) {
        return root != null && !SettingsActivity.scan(root).isEmpty();
    }

    static int kind(Context c) {
        if (tree(c) != null) return hasModels(mirror(c)) ? ROOT_MIRROR : ROOT_EXAMPLES;
        return hasModels(legacy(c)) ? ROOT_LEGACY : ROOT_EXAMPLES;
    }

    /** The root (the order above); `extract`: the examples copied out of the APK if it
     *  comes to them (not on the main thread). */
    static File root(Context c, boolean extract) {
        switch (kind(c)) {
            case ROOT_MIRROR: return mirror(c);
            case ROOT_LEGACY: return legacy(c);
            default:
                if (extract) extractExamples(c);
                return examples(c);
        }
    }

    static void rootSent(String root) { sent = root; }

    /** assets/examples/ into <files>/examples/Examples/, again when the APK changed. */
    private static void extractExamples(Context c) {
        try { extractAssets(c, "models", examples(c)); } catch (IOException e) { /* examples below */ }
        File dir = new File(examples(c), EXAMPLES_FOLDER), stamp = new File(examples(c), ".stamp");
        String want = "0";
        try {
            want = Long.toString(c.getPackageManager().getPackageInfo(c.getPackageName(), 0).lastUpdateTime);
        } catch (PackageManager.NameNotFoundException e) { /* "0" */ }
        boolean all = true;
        for (String n : EXAMPLES) all &= new File(dir, n).isFile();
        if (all && want.equals(readText(stamp))) return;
        dir.mkdirs();
        for (String n : EXAMPLES) {
            File f = new File(dir, n), tmp = new File(dir, n + ".part");
            try (InputStream in = c.getAssets().open("examples/" + n); OutputStream out = new FileOutputStream(tmp)) {
                copy(in, out);
            } catch (IOException e) {
                tmp.delete();
                return;
            }
            if (!tmp.renameTo(f)) { tmp.delete(); return; }
        }
        writeText(stamp, want);
    }

    // Verified model assets are supplied by build-apk.sh, never a runtime network request.
    private static void extractAssets(Context c, String asset, File destination) throws IOException {
        String[] children = c.getAssets().list(asset);
        if (children == null) return;
        for (String name : children) {
            File target = new File(destination, name);
            if (name.endsWith(".points2")) {
                if (target.exists()) continue;
                destination.mkdirs();
                File temporary = File.createTempFile(".furia-", ".part", destination);
                try {
                    try (InputStream in = c.getAssets().open(asset + "/" + name); OutputStream out = new FileOutputStream(temporary)) {
                        copy(in, out);
                    }
                    if (!temporary.renameTo(target)) throw new IOException("Cannot install bundled model");
                } finally { temporary.delete(); }
            } else extractAssets(c, asset + "/" + name, target);
        }
    }

    private static void seedAssets(Context c, Uri tree, Uri parent, String asset) throws IOException {
        String[] children = c.getAssets().list(asset);
        if (children == null) return;
        ContentResolver cr = c.getContentResolver();
        for (String name : children) {
            boolean model = name.endsWith(".points2");
            // Preserve every pre-existing provider document, including empty directories.
            Uri existing = null;
            boolean found = false;
            String id = DocumentsContract.getDocumentId(parent);
            try (Cursor q = cr.query(DocumentsContract.buildChildDocumentsUriUsingTree(tree, id), COLS, null, null, null)) {
                if (q == null) throw new IOException("Cannot list model folder");
                while (q.moveToNext()) if (name.equals(q.getString(1))) {
                    found = true;
                    if (model || !Document.MIME_TYPE_DIR.equals(q.getString(2))) break;
                    existing = DocumentsContract.buildDocumentUriUsingTree(tree, q.getString(0));
                    break;
                }
                // Existing file: never open it for writing.
                if (found && (model || existing == null)) continue;
            }
            Uri child = existing != null ? existing : DocumentsContract.createDocument(cr, parent,
                    model ? "application/octet-stream" : Document.MIME_TYPE_DIR, name);
            if (child == null) throw new IOException("Cannot create model document");
            if (model) {
                try (InputStream in = c.getAssets().open(asset + "/" + name); OutputStream out = cr.openOutputStream(child)) {
                    if (out == null) throw new IOException("Cannot write model document");
                    copy(in, out);
                } catch (IOException e) {
                    DocumentsContract.deleteDocument(cr, child);
                    throw e;
                }
            } else seedAssets(c, tree, child, asset + "/" + name);
        }
    }

    // ---- syncs ----------------------------------------------------------------------

    /** Mirrors the stored tree (if any), resolves the root, tells the wallpaper if anything
     *  changed; `done` (may be null) on the main thread with whether anything differs. */
    static void sync(Context ctx, Done done) {
        final Context c = ctx.getApplicationContext();
        IO.execute(() -> syncNow(c, done));
    }

    /** A folder confirmed: when the tree holds no model anywhere, an Examples folder made in
     *  it and the examples copied there (nothing made otherwise); then a sync. */
    static void confirm(Context ctx, final Uri u, final Message msg, Done done) {
        final Context c = ctx.getApplicationContext();
        IO.execute(() -> {
            int err = seed(c, u);
            if (err != 0 && msg != null) MAIN.post(() -> msg.show(err));
            syncNow(c, done);
        });
    }

    private static void syncNow(Context c, Done done) {
        boolean changed = false, wasReadable = readable;
        Uri u = tree(c);
        if (u != null) changed = mirrorTree(c, u);
        String root = root(c, true).getAbsolutePath();
        boolean differs = changed || !root.equals(sent) || wasReadable != readable;
        if (changed || !root.equals(sent)) {
            sent = root;
            try {
                FuriaWallpaperService.nativeModelsChanged(root, changed);
            } catch (Throwable t) { /* no library: nothing to tell */ }
        }
        if (done != null) {
            final boolean d = differs;
            MAIN.post(() -> done.run(d));
        }
    }

    static final class Entry {
        String rel, id;
        long size, mtime;
    }

    private static final String[] COLS = { Document.COLUMN_DOCUMENT_ID, Document.COLUMN_DISPLAY_NAME, Document.COLUMN_MIME_TYPE,
            Document.COLUMN_SIZE, Document.COLUMN_LAST_MODIFIED };

    /** The tree's .points2 files by relative path (first of a duplicate name wins); null if
     *  any folder of it could not be listed. */
    static LinkedHashMap<String, Entry> list(Context c, Uri u) {
        LinkedHashMap<String, Entry> out = new LinkedHashMap<>();
        try {
            return walk(c.getContentResolver(), u, DocumentsContract.getTreeDocumentId(u), "", out, 0) ? out : null;
        } catch (RuntimeException e) {
            return null;
        }
    }

    private static boolean walk(ContentResolver cr, Uri u, String id, String rel, Map<String, Entry> out, int depth) {
        if (depth > 32) return true;   // as fury_models_scan
        List<String[]> dirs = new ArrayList<>();
        try (Cursor q = cr.query(DocumentsContract.buildChildDocumentsUriUsingTree(u, id), COLS, null, null, null)) {
            if (q == null) return false;
            while (q.moveToNext()) {
                String did = q.getString(0), name = q.getString(1), mime = q.getString(2);
                if (did == null || name == null || name.isEmpty() || name.equals(".") || name.equals("..") || name.contains("/")) continue;
                String r = rel.isEmpty() ? name : rel + "/" + name;
                if (Document.MIME_TYPE_DIR.equals(mime)) dirs.add(new String[] { did, r });
                else if (name.toLowerCase(Locale.ROOT).endsWith(".points2") && !out.containsKey(r)) {
                    Entry e = new Entry();
                    e.rel = r;
                    e.id = did;
                    e.size = q.isNull(3) ? -1 : q.getLong(3);
                    e.mtime = q.isNull(4) ? 0 : q.getLong(4);
                    out.put(r, e);
                }
            }
        } catch (RuntimeException e) {   // SecurityException (grant revoked), IllegalArgumentException, provider gone
            return false;
        }
        for (String[] d : dirs) if (!walk(cr, u, d[0], d[1], out, depth + 1)) return false;
        return true;
    }

    /** The mirror brought to the tree; true if a file was copied or removed. */
    private static boolean mirrorTree(Context c, Uri u) {
        LinkedHashMap<String, Entry> src = list(c, u);   // null: grant revoked, volume gone, provider failing
        if (src == null) { readable = false; return false; }
        readable = true;
        File m = mirror(c), idxFile = new File(c.getFilesDir(), "models.idx");
        Map<String, String> idx = readIndex(idxFile), next = new HashMap<>();
        boolean changed = false;
        ContentResolver cr = c.getContentResolver();
        for (Entry e : src.values()) {
            File f = new File(m, e.rel);
            String key = e.size + " " + e.mtime;
            if (key.equals(idx.get(e.rel)) && f.isFile() && (e.size < 0 || f.length() == e.size)) { next.put(e.rel, key); continue; }
            File tmp = new File(f.getPath() + ".part");
            f.getParentFile().mkdirs();
            boolean ok = false;
            try (InputStream in = cr.openInputStream(DocumentsContract.buildDocumentUriUsingTree(u, e.id));
                 OutputStream out = new FileOutputStream(tmp)) {
                if (in != null) { copy(in, out); ok = true; }
            } catch (IOException | RuntimeException x) { /* below */ }
            if (ok && tmp.renameTo(f)) {
                next.put(e.rel, key);
                changed = true;
            } else {
                tmp.delete();
                if (f.isFile()) next.put(e.rel, "? ?");   // the old copy kept; tried again next time
            }
        }
        changed |= prune(m, "", next);
        writeIndex(idxFile, next);
        return changed;
    }

    /** Removes from the mirror every file not in `keep` and the folders left empty; true if a
     *  model file went. */
    private static boolean prune(File dir, String rel, Map<String, String> keep) {
        File[] all = dir.listFiles();
        if (all == null) return false;
        boolean gone = false;
        for (File f : all) {
            String r = rel.isEmpty() ? f.getName() : rel + "/" + f.getName();
            if (f.isDirectory()) {
                gone |= prune(f, r, keep);
                String[] left = f.list();
                if (left != null && left.length == 0) f.delete();
            } else if (!keep.containsKey(r)) {
                gone |= f.getName().toLowerCase(Locale.ROOT).endsWith(".points2");
                f.delete();
            }
        }
        return gone;
    }

    /** No model anywhere in the tree: an Examples folder (made if not there) and the
     *  examples copied into it. 0, or the message's text. */
    private static int seed(Context c, Uri u) {
        LinkedHashMap<String, Entry> src = list(c, u);
        if (src == null) return R.string.model_folder_unreadable;
        if (!src.isEmpty()) return 0;
        ContentResolver cr = c.getContentResolver();
        try {
            String rootId = DocumentsContract.getTreeDocumentId(u);
            String[] bundled = c.getAssets().list("models");
            if (bundled != null && bundled.length > 0) {
                seedAssets(c, u, DocumentsContract.buildDocumentUriUsingTree(u, rootId), "models");
                return 0;
            }
            String dirId = null;
            try (Cursor q = cr.query(DocumentsContract.buildChildDocumentsUriUsingTree(u, rootId), COLS, null, null, null)) {
                while (q != null && q.moveToNext())
                    if (EXAMPLES_FOLDER.equals(q.getString(1)) && Document.MIME_TYPE_DIR.equals(q.getString(2))) { dirId = q.getString(0); break; }
            }
            Uri dir = dirId != null ? DocumentsContract.buildDocumentUriUsingTree(u, dirId)
                    : DocumentsContract.createDocument(cr, DocumentsContract.buildDocumentUriUsingTree(u, rootId), Document.MIME_TYPE_DIR, EXAMPLES_FOLDER);
            if (dir == null) return R.string.model_folder_no_create;
            for (String n : EXAMPLES) {
                Uri f = DocumentsContract.createDocument(cr, dir, "application/octet-stream", n);
                if (f == null) return R.string.model_folder_no_create;
                try (InputStream in = c.getAssets().open("examples/" + n); OutputStream out = cr.openOutputStream(f)) {
                    if (out == null) return R.string.model_folder_no_create;
                    copy(in, out);
                }
            }
        } catch (IOException | RuntimeException e) {   // no write grant, a provider without folders
            return R.string.model_folder_no_create;
        }
        return 0;
    }

    // ---- small files ----------------------------------------------------------------

    private static void copy(InputStream in, OutputStream out) throws IOException {
        byte[] b = new byte[1 << 16];
        for (int n; (n = in.read(b)) > 0; ) out.write(b, 0, n);
    }

    private static String readText(File f) {
        try (BufferedReader r = new BufferedReader(new InputStreamReader(new FileInputStream(f), StandardCharsets.UTF_8))) {
            String l = r.readLine();
            return l == null ? "" : l.trim();
        } catch (IOException e) {
            return "";
        }
    }

    private static void writeText(File f, String s) {
        try (Writer w = new OutputStreamWriter(new FileOutputStream(f), StandardCharsets.UTF_8)) {
            w.write(s + "\n");
        } catch (IOException e) { /* extracted again next time */ }
    }

    /** "<size> <mtime>\t<rel>" a line. */
    private static Map<String, String> readIndex(File f) {
        Map<String, String> m = new HashMap<>();
        try (BufferedReader r = new BufferedReader(new InputStreamReader(new FileInputStream(f), StandardCharsets.UTF_8))) {
            for (String l; (l = r.readLine()) != null; ) {
                int t = l.indexOf('\t');
                if (t > 0) m.put(l.substring(t + 1), l.substring(0, t));
            }
        } catch (IOException e) { /* none: every file copied */ }
        return m;
    }

    private static void writeIndex(File f, Map<String, String> m) {
        File tmp = new File(f.getPath() + ".new");
        try (Writer w = new OutputStreamWriter(new FileOutputStream(tmp), StandardCharsets.UTF_8)) {
            for (Map.Entry<String, String> e : m.entrySet()) w.write(e.getValue() + "\t" + e.getKey() + "\n");
        } catch (IOException e) {
            tmp.delete();
            return;
        }
        if (!tmp.renameTo(f)) tmp.delete();
    }
}
