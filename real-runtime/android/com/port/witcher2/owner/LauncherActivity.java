package com.port.witcher2.owner;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Intent;
import android.database.Cursor;
import android.net.Uri;
import android.os.Bundle;
import android.os.StatFs;
import android.provider.DocumentsContract;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.TextView;
import android.view.WindowManager;
import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.security.MessageDigest;
import java.util.Locale;

/** User-selected local import only. No network or broad storage permission. */
public final class LauncherActivity extends Activity {
    private static final int PICK_GAME = 7;
    private static final String HASH = "7da90ffd5f2097c590d8bdd43530605c280259f22bc968aeacd72f812821ccb0";
    private TextView status;
    private Button choose, start;
    private File root;
    private volatile boolean busy;
    private volatile boolean cancelled;
    private Button cancel, recovery;
    private long copiedBytes, expectedBytes, lastProgressAt;

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        root = getExternalFilesDir(null);
        LinearLayout layout = new LinearLayout(this);
        layout.setOrientation(LinearLayout.VERTICAL);
        int pad = Math.round(16 * getResources().getDisplayMetrics().density);
        layout.setPadding(pad, pad, pad, pad);
        status = new TextView(this);
        status.setText("Experimental Witcher 2 real-runtime build. No gameplay verified.\n\nChoose your extracted game folder containing default.xex. Files are copied locally into this app; originals are not changed or uploaded. Keep enough free space for a second copy. Import may take a long time. An ISO is not an extracted folder.");
        choose = new Button(this); choose.setText("Choose local game folder");
        choose.setOnClickListener(v -> new AlertDialog.Builder(this)
            .setMessage("Import creates a local copy and may use many GB. Original files stay untouched. Continue?")
            .setPositiveButton("Choose folder", (d,w) -> {
                Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
                intent.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
                startActivityForResult(intent, PICK_GAME);
            }).setNegativeButton("Cancel", null).show());
        cancel = new Button(this); cancel.setText("Cancel import"); cancel.setEnabled(false);
        cancel.setOnClickListener(v -> cancelled = true);
        recovery = new Button(this); recovery.setText("Remove incomplete private copy");
        recovery.setOnClickListener(v -> {
            if (busy) return;
            new AlertDialog.Builder(this)
                .setMessage("Delete only this app's incomplete import copy? Your original folder and completed game copy will not be touched.")
                .setPositiveButton("Remove incomplete copy", (d,w) -> clearIncomplete())
                .setNegativeButton("Cancel",null).show();
        });
        start = new Button(this); start.setText("Start experimental game");
        start.setEnabled(root != null && new File(root,"game/.import-complete").isFile());
        start.setOnClickListener(v -> startActivity(new Intent(this, GameActivity.class)));
        layout.addView(status); layout.addView(choose); layout.addView(cancel); layout.addView(recovery); layout.addView(start);
        setContentView(layout);
        if (root == null) { recovery.setEnabled(false); choose.setEnabled(false); status.setText("App-owned storage is unavailable. Nothing imported."); }
    }

    @Override protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (request != PICK_GAME || result != RESULT_OK || data == null || data.getData() == null || busy) return;
        Uri tree = data.getData();
        File game = new File(root,"game");
        if (game.exists()) { status.setText("A game import already exists. It was not overwritten. This prototype does not replace imports."); return; }
        busy = true; cancelled = false; copiedBytes = 0; expectedBytes = 0;
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        recovery.setEnabled(false);
        choose.setEnabled(false); cancel.setEnabled(true); start.setEnabled(false);
        new Thread(() -> {
            File staging = new File(root,"game-import-incomplete");
            try {
                if (staging.exists()) throw new IllegalStateException("An incomplete import exists. No existing files were changed. Restart/recovery support is still needed.");
                if (!staging.mkdirs()) throw new IllegalStateException("Cannot create private import folder");
                Uri document = DocumentsContract.buildDocumentUriUsingTree(tree, DocumentsContract.getTreeDocumentId(tree));
                runOnUiThread(() -> status.setText("Checking folder size before copying. No upload. You can cancel."));
                long bytes = measure(tree, document, 0);
                expectedBytes = bytes;
                if (bytes > new StatFs(root.getPath()).getAvailableBytes() - 268435456L)
                    throw new IllegalStateException("Not enough free space for this folder plus256MiB reserve");
                copyFolder(tree, document, staging, 0);
                File xex = new File(staging,"default.xex");
                if (!xex.isFile()) throw new IllegalStateException("Selected folder must directly contain default.xex");
                String hash = hash(xex);
                if (!HASH.equals(hash)) throw new IllegalStateException("This default.xex is not the exact supported input. Launch blocked.");
                if (!new File(staging,".import-complete").createNewFile()) throw new IllegalStateException("Cannot mark completed import");
                if (!staging.renameTo(game)) throw new IllegalStateException("Cannot finish private import");
                runOnUiThread(() -> { status.setText("Local import complete, exact XEX hash verified. Game execution is still experimental. Original files were not changed."); start.setEnabled(true); });
            } catch (Exception error) {
                runOnUiThread(() -> status.setText("Import stopped: " + error.getMessage() + "\nNo game launched. Incomplete copy stays private; original files are unchanged."));
            } finally {
                busy = false;
                runOnUiThread(() -> {
                    choose.setEnabled(true); cancel.setEnabled(false); recovery.setEnabled(true);
                    getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
                });
            }
        }, "tw2-local-import").start();
    }

    private void copyFolder(Uri tree, Uri folder, File destination, int depth) throws Exception {
        if (cancelled || Thread.currentThread().isInterrupted()) throw new IllegalStateException("Import cancelled");
        if (depth > 64) throw new IllegalStateException("Folder nesting too deep");
        Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, DocumentsContract.getDocumentId(folder));
        String[] columns = {DocumentsContract.Document.COLUMN_DOCUMENT_ID, DocumentsContract.Document.COLUMN_DISPLAY_NAME, DocumentsContract.Document.COLUMN_MIME_TYPE};
        try (Cursor cursor = getContentResolver().query(children, columns, null, null, null)) {
            if (cursor == null) throw new IllegalStateException("Cannot read selected folder");
            while (cursor.moveToNext()) {
                String name = cursor.getString(1);
                if (name == null || name.isEmpty() || name.equals(".") || name.equals("..") || name.indexOf('/') >= 0 || name.indexOf('\\') >= 0 || name.indexOf('\0') >= 0)
                    throw new IllegalStateException("Unsafe local filename");
                if (name.equals(".import-complete")) throw new IllegalStateException("Reserved import marker in selected folder");
                File child = new File(destination, name);
                if (!child.getCanonicalPath().startsWith(destination.getCanonicalPath() + File.separator)) throw new IllegalStateException("Invalid destination path");
                Uri source = DocumentsContract.buildDocumentUriUsingTree(tree, cursor.getString(0));
                if (DocumentsContract.Document.MIME_TYPE_DIR.equals(cursor.getString(2))) {
                    if (!child.mkdir()) throw new IllegalStateException("Duplicate or unwritable directory");
                    copyFolder(tree, source, child, depth + 1);
                } else {
                    if (!child.createNewFile()) throw new IllegalStateException("Duplicate destination file");

                    try (InputStream input = getContentResolver().openInputStream(source); FileOutputStream output = new FileOutputStream(child)) {
                        if (input == null) throw new IllegalStateException("Cannot open source file");
                        byte[] buffer = new byte[262144]; int count;
                        while ((count = input.read(buffer)) != -1) {
                            if (cancelled) throw new IllegalStateException("Import cancelled");
                            if (new StatFs(root.getPath()).getAvailableBytes() < count + 67108864L) throw new IllegalStateException("Low free storage, import stopped to leave64MiB free");
                            output.write(buffer, 0, count);
                            copiedBytes += count;
                            long now = android.os.SystemClock.elapsedRealtime();
                            if (now - lastProgressAt > 750) {
                                lastProgressAt = now;
                                final String progress = String.format(Locale.ROOT,"Copying locally: %.1f / %.1f GiB\n%s\nNo upload. Keep app open. Cancel leaves a removable private copy.",copiedBytes/1073741824.0,expectedBytes/1073741824.0,name);
                                runOnUiThread(() -> status.setText(progress));
                            }
                        }
                        output.getFD().sync();
                    }
                }
            }
        }
    }
    private void clearIncomplete() {
        busy = true; choose.setEnabled(false); recovery.setEnabled(false); start.setEnabled(false);
        new Thread(() -> {
            String message;
            try {
                File staging = new File(root,"game-import-incomplete");
                if (!staging.getCanonicalFile().getParentFile().equals(root.getCanonicalFile()))
                    throw new IllegalStateException("Invalid private import path");
                removePrivateCopy(staging, staging.getCanonicalPath());
                message = "Incomplete private copy removed. Original files and completed game copy unchanged.";
            } catch (Exception error) { message = "Could not remove private copy: " + error.getMessage(); }
            final String text = message;
            runOnUiThread(() -> {
                busy = false; status.setText(text); choose.setEnabled(true); recovery.setEnabled(true);
                start.setEnabled(new File(root,"game/.import-complete").isFile());
            });
        },"tw2-import-cleanup").start();
    }
    private void removePrivateCopy(File file, String boundary) throws Exception {
        if (!file.exists()) return;
        String path = file.getCanonicalPath();
        if (!path.equals(boundary) && !path.startsWith(boundary + File.separator))
            throw new IllegalStateException("Refusing path outside incomplete private copy");
        if (file.isDirectory()) {
            File[] children = file.listFiles();
            if (children == null) throw new IllegalStateException("Cannot inspect incomplete copy");
            for (File child : children) removePrivateCopy(child,boundary);
        }
        if (!file.delete()) throw new IllegalStateException("Cannot remove incomplete file");
    }
    private long measure(Uri tree, Uri folder, int depth) throws Exception {
        if (cancelled) throw new IllegalStateException("Import cancelled");
        if (depth > 64) throw new IllegalStateException("Folder nesting too deep");
        Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, DocumentsContract.getDocumentId(folder));
        String[] columns = {DocumentsContract.Document.COLUMN_DOCUMENT_ID, DocumentsContract.Document.COLUMN_MIME_TYPE, DocumentsContract.Document.COLUMN_SIZE};
        long total = 0;
        try (Cursor cursor = getContentResolver().query(children, columns, null, null, null)) {
            if (cursor == null) throw new IllegalStateException("Cannot measure selected folder");
            while (cursor.moveToNext()) {
                long size;
                if (DocumentsContract.Document.MIME_TYPE_DIR.equals(cursor.getString(1)))
                    size = measure(tree, DocumentsContract.buildDocumentUriUsingTree(tree, cursor.getString(0)), depth + 1);
                else {
                    if (cursor.isNull(2)) throw new IllegalStateException("Storage provider does not report file sizes, safe preflight unavailable");
                    size = cursor.getLong(2);
                    if (size < 0) throw new IllegalStateException("Storage provider returned unknown file size");
                }
                total = Math.addExact(total, size);
            }
        }
        return total;
    }
    @Override protected void onDestroy() {
        cancelled = true; // Stop safely rather than keep an orphan Activity import.
        super.onDestroy();
    }
    @Override public void onBackPressed() {
        if (busy) {
            new AlertDialog.Builder(this).setMessage("Cancel the import and leave? Original files stay unchanged.")
                .setPositiveButton("Cancel import",(d,w) -> { cancelled = true; finish(); })
                .setNegativeButton("Stay",null).show();
        } else super.onBackPressed();
    }
    private static String hash(File file) throws Exception {
        MessageDigest digest = MessageDigest.getInstance("SHA-256");
        try (InputStream input = new java.io.FileInputStream(file)) {
            byte[] buffer = new byte[65536]; int count;
            while ((count = input.read(buffer)) != -1) digest.update(buffer,0,count);
        }
        StringBuilder result = new StringBuilder();
        for (byte value : digest.digest()) result.append(String.format(Locale.ROOT,"%02x",value & 255));
        return result.toString();
    }
}
