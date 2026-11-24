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
import android.widget.ScrollView;
import android.view.WindowManager;
import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.util.Locale;
import java.util.concurrent.atomic.AtomicBoolean;

/** User-selected local import only. No network or broad storage permission. */
public final class LauncherActivity extends Activity {
    private static final int PICK_GAME = 7;
    private static final AtomicBoolean OPERATION_ACTIVE = new AtomicBoolean();
    private TextView status;
    private TextView lastStage;
    private Button choose, start;
    private File root;
    private volatile boolean busy;
    private volatile boolean cancelled;
    private Button cancel, recovery;
    private Button logs, build, compilerTest;
    private final AtomicBoolean buildCancelled = new AtomicBoolean();
    private volatile String buildStopReason;
    private android.os.PowerManager.OnThermalStatusChangedListener thermalListener;
    private long copiedBytes, expectedBytes, lastProgressAt;

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        root = getExternalFilesDir(null);
        LinearLayout layout = new LinearLayout(this);
        layout.setOrientation(LinearLayout.VERTICAL);
        int pad = Math.round(16 * getResources().getDisplayMetrics().density);
        layout.setPadding(pad, pad, pad, pad);
        status = new TextView(this);
        status.setTextSize(18);
        status.setPadding(0,0,0,pad);
        status.setText("نسخة تجريبية، تشغيل اللعبة لم يتم التحقق منه بعد.\n\nاختر مجلد اللعبة المستخرج الذي يحتوي على default.xex. سيتم عمل نسخة داخل التطبيق، بدون رفع الملفات أو تغيير الأصل. يلزم مساحة لنسخة ثانية. ملف ISO ليس مجلداً مستخرجاً.\n\nExperimental runtime. No gameplay verified. Local copy only, no upload.");
        choose = new Button(this); choose.setText("اختيار مجلد اللعبة / Choose folder");
        choose.setOnClickListener(v -> new AlertDialog.Builder(this)
            .setMessage("Import creates a local copy and may use many GB. Original files stay untouched. Continue?")
            .setPositiveButton("Choose folder", (d,w) -> {
                Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
                intent.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
                startActivityForResult(intent, PICK_GAME);
            }).setNegativeButton("Cancel", null).show());
        cancel = new Button(this); cancel.setText("إلغاء النسخ / Cancel import"); cancel.setEnabled(false);
        cancel.setOnClickListener(v -> { cancelled = true; buildCancelled.set(true); });
        recovery = new Button(this); recovery.setText("حذف النسخة غير المكتملة / Clean up");
        recovery.setOnClickListener(v -> {
            if (busy || OPERATION_ACTIVE.get()) return;
            new AlertDialog.Builder(this)
                .setMessage("Delete only this app's incomplete import, compiler-kit staging and unfinished local-build files? Original files, completed game import, installed compiler kit and completed local plugin stay untouched.")
                .setPositiveButton("Remove incomplete copy", (d,w) -> clearIncomplete())
                .setNegativeButton("Cancel",null).show();
        });
        start = new Button(this); start.setText("تشغيل تجريبي / Start game");
        start.setEnabled(localBuildReady());
        start.setOnClickListener(v -> startActivity(new Intent(this, GameActivity.class)));
        for (Button button : new Button[]{choose,cancel,recovery,start}) {
            button.setTextSize(16); button.setAllCaps(false);
            button.setMinHeight(Math.round(56 * getResources().getDisplayMetrics().density));
        }
        logs = new Button(this); logs.setText("عرض سجل التشغيل المحلي / View local log");
        logs.setAllCaps(false); logs.setOnClickListener(v -> showLocalLog());
        lastStage = new TextView(this);
        lastStage.setTextSize(16); lastStage.setPadding(0,pad,0,pad);
        layout.addView(status); layout.addView(choose); layout.addView(cancel); layout.addView(recovery); layout.addView(start); layout.addView(lastStage); layout.addView(logs);
        build = new Button(this); build.setAllCaps(false);
        build.setText("بناء محلي تجريبي / Build locally");
        build.setEnabled(root != null && new File(root,"game/.import-complete").isFile()&&!localBuildReady());
        build.setOnClickListener(v -> new AlertDialog.Builder(this)
            .setMessage("Experimental local build from your XEX. No upload. Requires at least 2 GiB free in addition to the game copy; actual peak/time are unmeasured. It may take a long time, use battery and heat the phone. Keep this screen open; leaving it cancels. Use Cancel to stop. Do not delete your original files. This does not guarantee game launch. Start?")
            .setPositiveButton("Build locally",(d,w)->beginLocalBuild(false)).setNegativeButton("Cancel",null).show());
        layout.addView(build);
        compilerTest = new Button(this);compilerTest.setAllCaps(false);
        compilerTest.setText("اختبار أداة البناء فقط / Test compiler only");
        compilerTest.setOnClickListener(v -> new AlertDialog.Builder(this)
            .setMessage("Test the bundled compiler and native loader with a fixed non-game function. No game folder needed and no upload. The compiler kit needs about164MB unpacked, plus test files. It may heat the phone. This is not a game test. Continue?")
            .setPositiveButton("Test compiler",(d,w)->beginLocalBuild(true)).setNegativeButton("Cancel",null).show());
        layout.addView(compilerTest);
        ScrollView scroll = new ScrollView(this);
        scroll.setFillViewport(true); scroll.addView(layout);
        setContentView(scroll);
        if (OPERATION_ACTIVE.get()) {
            choose.setEnabled(false); recovery.setEnabled(false); start.setEnabled(false); build.setEnabled(false); if(compilerTest!=null)compilerTest.setEnabled(false);
            status.setText("A prior import is stopping. Reopen this screen after it finishes. Original files remain unchanged.");
        }
        if (root == null) { recovery.setEnabled(false); choose.setEnabled(false); status.setText("App-owned storage is unavailable. Nothing imported."); }
    }

    @Override protected void onStop() {
        if(busy) { cancelled=true;buildCancelled.set(true); }
        super.onStop();
    }

    private boolean localBuildReady() {
        File local = new File(getFilesDir(),"local-build");
        return root != null && new File(root,"game/.import-complete").isFile()
            && new File(local,"libtw2_local_game.so").isFile() && new File(local,"local-build.sha256").isFile();
    }
    private void beginLocalBuild(boolean smokeOnly) {
        if(root==null||!OPERATION_ACTIVE.compareAndSet(false,true))return;
        android.os.PowerManager power=(android.os.PowerManager)getSystemService(POWER_SERVICE);
        if(power!=null && power.getCurrentThermalStatus()>=android.os.PowerManager.THERMAL_STATUS_SEVERE){OPERATION_ACTIVE.set(false);status.setText("Phone reports severe heat. Let it cool before local compilation. Nothing started.");return;}
        busy=true;buildCancelled.set(false);cancelled=false;buildStopReason=null;
        if(power!=null){thermalListener=level->{if(level>=android.os.PowerManager.THERMAL_STATUS_SEVERE){buildStopReason="Phone reports severe heat, local build cancelled. Let it cool before retrying.";buildCancelled.set(true);}};power.addThermalStatusListener(getMainExecutor(),thermalListener);}
        choose.setEnabled(false);recovery.setEnabled(false);build.setEnabled(false);compilerTest.setEnabled(false);start.setEnabled(false);cancel.setEnabled(true);
        cancel.setText("إلغاء العملية / Cancel operation");
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        new Thread(()->{
            try {
                File kit=new File(getFilesDir(),"compiler-kit");
                if(!kit.exists()){
                    runOnUiThread(()->status.setText("Preparing bundled local compiler headers. No upload."));
                    LocalKitInstaller.install(getAssets().open("local-build-kit.zip"),kit,buildCancelled);
                }
                File work=new File(getFilesDir(),"local-build");
                runOnUiThread(()->status.setText("Testing bundled compiler, linker and native loading with a fixed non-game function before game generation."));
                File smokeDirectory=new File(getFilesDir(),"compiler-smoke-"+System.currentTimeMillis());
                try{LocalBuildEngine.compilerSmoke(new File(getApplicationInfo().nativeLibraryDir),kit,smokeDirectory,new LocalBuildEngine.ProcessRunner(),buildCancelled);}
                finally{File smokeLog=new File(smokeDirectory,"local-build.log");if(smokeLog.isFile())java.nio.file.Files.copy(smokeLog.toPath(),new File(getFilesDir(),"compiler-test.log").toPath(),java.nio.file.StandardCopyOption.REPLACE_EXISTING);}
                if(smokeOnly){runOnUiThread(()->status.setText("Compiler, linker and native load self-test returned42. This tests no XEX, GPU or game code. No game execution verified."));return;}
                LocalBuildEngine engine=new LocalBuildEngine(new File(getApplicationInfo().nativeLibraryDir),kit,work,new File(root,"game/default.xex"),new LocalBuildEngine.ProcessRunner(),message->runOnUiThread(()->status.setText(message)),buildCancelled);
                engine.build();
                runOnUiThread(()->status.setText("Local plugin built. You can attempt Start. No gameplay verified."));
            }catch(Exception error){runOnUiThread(()->status.setText("Local build stopped: "+(buildStopReason!=null?buildStopReason:error.getMessage())+"\nOriginal game files unchanged. Partial build retained privately. No game launch claim."));}
            finally{if(power!=null&&thermalListener!=null){power.removeThermalStatusListener(thermalListener);thermalListener=null;}OPERATION_ACTIVE.set(false);busy=false;runOnUiThread(()->{
                getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
                choose.setEnabled(true);recovery.setEnabled(true);compilerTest.setEnabled(true);cancel.setEnabled(false);start.setEnabled(localBuildReady());build.setEnabled(new File(root,"game/.import-complete").isFile()&&!localBuildReady());
            });}
        },"tw2-local-build").start();
    }

    @Override protected void onResume() {
        super.onResume();
        if (root == null || lastStage == null) return;
        File stage = new File(root,"runtime-stage.txt");
        if (!stage.isFile()) { lastStage.setText(""); return; }
        try (InputStream input = new java.io.FileInputStream(stage)) {
            byte[] buffer = new byte[1024]; int count = input.read(buffer);
            String text = count > 0 ? new String(buffer,0,count,java.nio.charset.StandardCharsets.UTF_8) : "empty";
            lastStage.setText("Last native boundary, not gameplay proof:\n" + text + "\nLocal details: files/logs");
        } catch (Exception error) { lastStage.setText("Last native boundary could not be read. No gameplay conclusion."); }
    }

    private void showLocalLog() {
        if (root == null) return;
        String text = readLocalLogTail(new File(root,"logs"));
        File localLog = new File(getFilesDir(),"local-build/local-build.log");
        File smokeLog = new File(getFilesDir(),"compiler-test.log");
        if(smokeLog.isFile() && (!localLog.isFile()||smokeLog.lastModified()>localLog.lastModified()))localLog=smokeLog;
        if(localLog.isFile()) {
            try(java.io.RandomAccessFile in=new java.io.RandomAccessFile(localLog,"r")){
                in.seek(Math.max(0,in.length()-16384));byte[] bytes=new byte[(int)Math.min(16384,in.length())];in.readFully(bytes);
                text="Local build log, last 16 KiB. Not gameplay proof.\n"+new String(bytes,java.nio.charset.StandardCharsets.UTF_8)+"\n\n"+text;
            }catch(Exception error){text="Build log unreadable.\n"+text;}
        }
        TextView content = new TextView(this); content.setTextIsSelectable(true);
        content.setText(text); content.setTextSize(12); content.setPadding(20,20,20,20);
        ScrollView scroll = new ScrollView(this); scroll.addView(content);
        new AlertDialog.Builder(this).setTitle("Local runtime log, no upload").setView(scroll)
            .setPositiveButton("Close",null).show();
    }
    static String readLocalLogTail(File directory) {
        File[] files = directory.listFiles(); File newest = null;
        if (files != null) for (File file : files) {
            if (!file.isFile() || !file.getName().endsWith(".log")) continue;
            try { if (!file.getCanonicalFile().getParentFile().equals(directory.getCanonicalFile())) continue; }
            catch (java.io.IOException error) { continue; }
            if (newest == null || file.lastModified() > newest.lastModified()) newest = file;
        }
        if (newest == null) return "No local runtime log yet. No game execution conclusion.";
        try (java.io.RandomAccessFile input = new java.io.RandomAccessFile(newest,"r")) {
            long start = Math.max(0,input.length()-16384); input.seek(start);
            byte[] buffer = new byte[(int)(input.length()-start)]; input.readFully(buffer);
            String text = new String(buffer,java.nio.charset.StandardCharsets.UTF_8);
            if (start > 0) { int newline = text.indexOf('\n'); if (newline >= 0) text = text.substring(newline+1); }
            return newest.getName() + "\nLast 16 KiB maximum. Not gameplay proof.\n\n" + text;
        } catch (Exception error) { return "Could not read local runtime log."; }
    }

    @Override protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (root == null || request != PICK_GAME || result != RESULT_OK || data == null || data.getData() == null || busy) return;
        Uri tree = data.getData();
        File game = new File(root,"game");
        if (game.exists()) { status.setText("A game import already exists. It was not overwritten. This prototype does not replace imports."); return; }
        if (!OPERATION_ACTIVE.compareAndSet(false,true)) return;
        busy = true; cancelled = false; copiedBytes = 0; expectedBytes = 0;
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        recovery.setEnabled(false);
        choose.setEnabled(false); cancel.setEnabled(true); start.setEnabled(false); build.setEnabled(false); if(compilerTest!=null)compilerTest.setEnabled(false);
        new Thread(() -> {
            File staging = new File(root,"game-import-incomplete");
            try {
                if (staging.exists()) throw new IllegalStateException("An incomplete import exists. No existing files were changed. Use Remove incomplete private copy before trying again.");
                Uri document = DocumentsContract.buildDocumentUriUsingTree(tree, DocumentsContract.getTreeDocumentId(tree));
                runOnUiThread(() -> status.setText("Checking exact XEX before copying. No upload. You can cancel."));
                verifySourceXex(tree, document);
                verifySourceData(tree, document);
                runOnUiThread(() -> status.setText("Checking folder size before copying. No upload. You can cancel."));
                long bytes = measure(tree, document, 0);
                expectedBytes = bytes;
                if (bytes > new StatFs(root.getPath()).getAvailableBytes() - 268435456L)
                    throw new IllegalStateException("Not enough free space for this folder plus 256 MiB reserve");
                ImportChecks.checkCancelled(() -> cancelled);
                if (!staging.mkdirs()) throw new IllegalStateException("Cannot create private import folder");
                copyFolder(tree, document, staging, 0);
                File xex = new File(staging,"default.xex");
                if (!xex.isFile()) throw new IllegalStateException("Selected folder must directly contain default.xex");
                String hash = hash(xex);
                if (!ImportChecks.EXACT_HASH.equals(hash)) throw new IllegalStateException("This default.xex is not the exact supported input. Launch blocked.");
                ImportChecks.checkCancelled(() -> cancelled);
                if (!new File(staging,".import-complete").createNewFile()) throw new IllegalStateException("Cannot mark completed import");
                if (!staging.renameTo(game)) throw new IllegalStateException("Cannot finish private import");
                runOnUiThread(() -> { status.setText("Local import complete, exact XEX hash verified. Game execution is still experimental. Original files were not changed."); start.setEnabled(localBuildReady()); build.setEnabled(true); });
            } catch (Exception error) {
                runOnUiThread(() -> status.setText("Import stopped: " + error.getMessage() + "\nNo game launched. Incomplete copy stays private; original files are unchanged."));
            } finally {
                busy = false; OPERATION_ACTIVE.set(false);
                runOnUiThread(() -> {
                    choose.setEnabled(true); cancel.setEnabled(false); recovery.setEnabled(true); compilerTest.setEnabled(true);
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
                ImportChecks.checkCancelled(() -> cancelled);
                ImportChecks.checkName(name);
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
                            if (new StatFs(root.getPath()).getAvailableBytes() < count + 67108864L) throw new IllegalStateException("Low free storage, import stopped to leave 64 MiB free");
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
        if (root == null || !OPERATION_ACTIVE.compareAndSet(false,true)) return;
        busy = true; choose.setEnabled(false); recovery.setEnabled(false); start.setEnabled(false); build.setEnabled(false); if(compilerTest!=null)compilerTest.setEnabled(false);
        new Thread(() -> {
            String message;
            try {
                File staging = new File(root,"game-import-incomplete");
                if (!staging.getCanonicalFile().getParentFile().equals(root.getCanonicalFile()))
                    throw new IllegalStateException("Invalid private import path");
                removePrivateCopy(staging, staging.getCanonicalPath());
                File internal = getFilesDir().getCanonicalFile();
                File kitStaging = new File(internal,"compiler-kit-incomplete");
                if(!kitStaging.getCanonicalFile().getParentFile().equals(internal)) throw new IllegalStateException("Invalid compiler staging path");
                removePrivateCopy(kitStaging,kitStaging.getCanonicalPath());
                File failedBuild = new File(internal,"local-build");
                if(!failedBuild.getCanonicalFile().getParentFile().equals(internal)) throw new IllegalStateException("Invalid build staging path");
                if(!(new File(failedBuild,"local-build.sha256").isFile() && new File(failedBuild,"libtw2_local_game.so").isFile()))
                    removePrivateCopy(failedBuild,failedBuild.getCanonicalPath());
                message = "Incomplete private work removed. Original files, completed game import, compiler kit and completed plugin unchanged.";
            } catch (Exception error) { message = "Could not remove private copy: " + error.getMessage(); }
            final String text = message;
            OPERATION_ACTIVE.set(false);
            runOnUiThread(() -> {
                busy = false; status.setText(text); choose.setEnabled(true); recovery.setEnabled(true); compilerTest.setEnabled(true);
                start.setEnabled(localBuildReady()); build.setEnabled(new File(root,"game/.import-complete").isFile()&&!localBuildReady());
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
                ImportChecks.checkCancelled(() -> cancelled);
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
    private void verifySourceData(Uri tree, Uri folder) throws Exception {
        Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, DocumentsContract.getDocumentId(folder));
        String[] columns = {DocumentsContract.Document.COLUMN_DOCUMENT_ID, DocumentsContract.Document.COLUMN_DISPLAY_NAME, DocumentsContract.Document.COLUMN_MIME_TYPE};
        Uri data = null;
        try (Cursor cursor = getContentResolver().query(children, columns, null, null, null)) {
            if (cursor == null) throw new IllegalStateException("Cannot inspect local data folder");
            while (cursor.moveToNext()) {
                ImportChecks.checkCancelled(() -> cancelled);
                if (!"data".equals(cursor.getString(1))) continue;
                if (data != null || !DocumentsContract.Document.MIME_TYPE_DIR.equals(cursor.getString(2)))
                    throw new IllegalStateException("Ambiguous or invalid data folder. Nothing copied.");
                data = DocumentsContract.buildDocumentUriUsingTree(tree,cursor.getString(0));
            }
        }
        if (data == null) throw new IllegalStateException("Missing data folder beside default.xex. Select the extracted Disc 1 root, not an XEX-only folder. Nothing copied.");
        if (measure(tree,data,0) <= 0) throw new IllegalStateException("Data folder is empty. Nothing copied.");
    }

    private void verifySourceXex(Uri tree, Uri folder) throws Exception {
        Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, DocumentsContract.getDocumentId(folder));
        String[] columns = {DocumentsContract.Document.COLUMN_DOCUMENT_ID, DocumentsContract.Document.COLUMN_DISPLAY_NAME, DocumentsContract.Document.COLUMN_MIME_TYPE};
        Uri xex = null;
        try (Cursor cursor = getContentResolver().query(children, columns, null, null, null)) {
            if (cursor == null) throw new IllegalStateException("Cannot inspect selected folder");
            while (cursor.moveToNext()) {
                ImportChecks.checkCancelled(() -> cancelled);
                if ("default.xex".equals(cursor.getString(1))) {
                    if (xex != null || DocumentsContract.Document.MIME_TYPE_DIR.equals(cursor.getString(2)))
                        throw new IllegalStateException("Ambiguous or invalid default.xex");
                    xex = DocumentsContract.buildDocumentUriUsingTree(tree, cursor.getString(0));
                }
            }
        }
        if (xex == null) throw new IllegalStateException("Selected folder must directly contain default.xex");
        try (InputStream input = getContentResolver().openInputStream(xex)) {
            if (!ImportChecks.EXACT_HASH.equals(ImportChecks.hash(input, () -> cancelled)))
                throw new IllegalStateException("This default.xex is not the exact supported input. Nothing copied.");
        }
    }
    private String hash(File file) throws Exception {
        try (InputStream input = new java.io.FileInputStream(file)) {
            return ImportChecks.hash(input, () -> cancelled);
        }
    }
}
