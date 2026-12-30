package com.port.witcher2;

import android.app.Activity;
import android.app.AlertDialog;
import android.app.PendingIntent;  // tw2de (2026-12-16): the restart that applies a driver change
import android.content.Intent;
import android.database.Cursor;
import android.provider.OpenableColumns;
import android.widget.Toast;
import android.graphics.Color;
import android.graphics.drawable.GradientDrawable;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.os.Handler;
import android.os.Looper;
import android.provider.Settings;
import android.util.Log;
import android.view.Gravity;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.TextView;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileReader;
import java.io.FileWriter;
import java.io.IOException;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.PrintWriter;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;
import java.io.StringWriter;

public class MainActivity extends Activity implements SurfaceHolder.Callback {

    static {
        System.loadLibrary("witcher2_port");
    }

    public native void nativeInit(String filesDir);
    public native String nativeDriverProbe(String filesDir);
    // tw2de (2026-12-16): what the loader actually did on this boot (system driver, or Turnip with the reason it was
    // not used). The button used to decide its own label from the probe alone.
    public native String nativeDriverStatus();
    public native void nativeOnSurfaceCreated(Surface surface, String xexPath);
    public native void nativeSetAllFilesAccess(boolean granted);
    public native void nativeOnSurfaceDestroyed();
    public native void nativeUpdateInput(int buttons, float lx, float ly, float rx, float ry, float lt, float rt);
    public native String nativeGetStatusReport();
    // tw2de (2026-12-11, v89): true once the native side is writing the public log itself.
    public native boolean nativeOwnsPublicLog();

    // The native log lives in the app's own files directory, which needs no
    // permission at all, and is copied to public storage whenever that is
    // possible. The public copy is the one that can be sent back to us.
    private static final String LOG_NAME = "tw2-renut.log";
    private static final String PUBLIC_LOG = "/storage/emulated/0/Download/tw2-renut.log";
    // tw2de (2026-12-11, v90): the run's own log is unreadable at the sizes a fault loop produces. The v89 run left
    // 169 MB, which he cannot send. This side reads the log as it grows and writes a small digest next to it: the
    // first lines of the run verbatim, then every distinct line once with a count. The digest is what gets sent.
    private static final String DIGEST_NAME = "tw2-digest.log";
    // tw2de (2026-12-16): the previous launch's logcat, saved by the native side when it cannot trap a death itself.
    // It lives in the app's private files directory, which no file manager on the phone can open, so it is copied here.
    private static final String PUBLIC_LOGCAT = "/storage/emulated/0/Download/tw2-logcat-last.txt";
    private static final String LOGCAT_NAME = "tw2-logcat-last.txt";
    // Batch 7 (audit I): essentials cap 32 KiB -> 128 KiB and the whole digest bounded at
    // 256 KiB of body (crash block, capped separately at 180 KiB, is written first).
    private static final long DIGEST_MAX_BYTES = 256L * 1024L;
    private static final long DIGEST_ESSENTIAL_MAX_BYTES = 128L * 1024L;
    private static final long DIGEST_MAX_READ_PER_CYCLE = 8L * 1024L * 1024L;
    // tw2de (2026-12-11, v92): the raw log has to stay small on the phone. The v90 run reached 600 MB because the
    // runtime's own error lines are not written by our capped logger. The raw file is now rolled at this size: the
    // digest reads what is there, the file is emptied, and the writers append from the start again. What gets sent is
    // still the digest, so nothing is lost except raw repeats we already counted.
    // tw2de (2026-12-12, v103): 12 MB rolled a session away mid-run: v102's raw log rolled at 12,588,554 bytes and the
    // digest kept only what had been read before the roll, which was the tail of the previous launch. 64 MB fits a whole
    // session with the SDK's own lines in it, and the port's own budget (32 MB, src/tw2_log.cpp) is separate.
    private static final long RAW_LOG_ROLL_BYTES = 64L * 1024L * 1024L;
    // If the file jumps by more than this between two looks, treat the gap as a hole (a writer holding an old offset
    // after the roll) and skip it instead of reading hundreds of megabytes of zeros.
    private static final long RAW_LOG_HOLE_BYTES = 64L * 1024L * 1024L;
    private int digestRolls = 0;
    // tw2de (2026-12-17): the digest is a report, not a copy of the log. The 04:4x run produced 33.6 MB of raw log
    // and a 180 KB digest for what was really four facts: the counters, the one stop, the callback and the repeats.
    // He will not send that twice. The head is the run's start only, the essentials are matched by pattern and counted
    // once each, and the rest of the log is represented by the most repeated distinct lines with their counts.
    private static final int DIGEST_HEAD_LINES = 40;
    private static final int DIGEST_MAX_DISTINCT = 600;
    private static final int DIGEST_TOP_REPEATS = 60;
    // tw2de (2026-12-11, v96): how many of the port's own lines the digest keeps regardless of anything else.
    private static final int DIGEST_KEEP_LINES = 600;
    // tw2de (2026-12-11, v98): nothing longer than this is kept or counted, so one bad write cannot spend the budget.
    private static final int DIGEST_MAX_LINE = 400;
    // tw2de (2026-12-16): how much of the crash report the digest keeps. The report is a header, the fault registers,
    // the frame chain, the whole module map and the guest context - a few hundred lines, and the module map alone is
    // most of it. Everything else in the digest can be cut; this cannot.
    private static final int DIGEST_CRASH_MAX = 180 * 1024;
    // tw2de (2026-12-17): how many of the newest distinct lines the digest always keeps, written before the cap.
    private static final int DIGEST_TAIL_LINES = 200;
    private volatile boolean digestStarted = false;
    // Where the last copy actually landed. Without all-files access the public path cannot be written,
    // and this app-specific directory needs no permission at all, so a log is always reachable.
    private static volatile String lastLogTarget = "";

    private String fallbackLogPath() {
        File dir = getExternalFilesDir(null);
        if (dir == null) {
            return new File(getFilesDir(), LOG_NAME).getAbsolutePath();
        }
        return new File(dir, LOG_NAME).getAbsolutePath();
    }

    private TextView hudOverlay;
    // tw2de (2026-12-26): status overlay off for diagnostic build; it covered top half of frame.
    // Set true to bring back. Tick/log-copy and driver button untouched.
    private static final boolean HUD_OVERLAY = false;
    // tw2de (2026-12-14, Turnip import): the driver this boot uses. No driver.cfg (or "bundled")
    // is the bundled Turnip; a version name is an imported driver under <files>/drivers/<name>.
    // The legacy "system" value from the old Driver button is migrated to bundled automatically
    // in onCreate (migrateLegacySystemDriverCfg) and natively; the phone's system driver is only
    // the last resort if the bundled driver itself fails. The choice is a file the native side
    // reads once at startup, so switching it needs a restart.
    private Button driverButton;
    private static final String DRIVER_CFG = "driver.cfg";
    // Settings panel (2026-12-30): every option writes/deletes the same flag
    // files the native side already reads beside default.xex or in Download,
    // so nothing here is decorative. Changes apply on the next launch; the
    // panel says so and offers the restart. The old Driver toggle is gone:
    // it could write an external-driver choice with no way back to the
    // bundled Turnip, so the driver is shown read-only in the panel instead.
    private FrameLayout settingsPanel;
    // Launcher (2026-12-30): the guest does not boot until Play is tapped.
    // nativeInit (driver choice) and nativeOnSurfaceCreated (renderer +
    // guest boot) are both deferred to startGame(), so every setting and
    // the driver picked in the launcher apply to this boot, no restart.
    // Escape: Settings > Launcher > Off restores the old auto-boot.
    private FrameLayout launcherPanel;
    private boolean gameStarted;
    private SurfaceHolder pendingHolder;
    private LinearLayout settingsBody;
    private ScrollView settingsScroll;
    private Button settingsRestartButton;
    private LinearLayout driverCardView;
    private boolean pendingDriverScroll;
    private volatile boolean importingDriver;
    // One all-files-access Settings launch at a time (deferredStartup
    // asks pre-boot only; see checkStoragePermission).
    private boolean storageAskInFlight;
    private boolean flagWriteFailed;
    private int cacheClearFailed;
    private volatile File[] flagDirsCache;
    private volatile long flagDirsCacheMs;
    // 695: one flag-presence snapshot per settings refresh (main thread
    // only; see refreshSettingsPanel). Null outside a refresh, so every
    // other caller still reads storage directly.
    private java.util.Map<String, Boolean> flagSnapshot;
    private java.util.Map<String, Boolean> legacyFlagSnapshot;
    private java.util.Map<String, String> flagTextSnapshot;
    // 695: settings-write log batching. A preset/Reset tap writes ~35-60
    // flags and each write used to append its own log line to two files
    // (private + PUBLIC_LOG over FUSE) on the main thread. Batched taps
    // log one summary line naming every flag; failures still log at once.
    private int settingsLogBatchDepth;
    private int settingsLogBatchWrites;
    private StringBuilder settingsLogBatchNames;
    // Filled by importedDriverVersions() so the driver rows do not
    // re-list every root per version just to show a size.
    private final java.util.Map<String, File> importedDriverLibs =
            new java.util.HashMap<>();
    private TextView launcherStatus;
    private TextView fpsOverlay;
    private long fpsLastPresents = -1;
    private long fpsLastMs = 0;
    private final Runnable fpsTick = new Runnable() {
        @Override public void run() {
            updateFpsOverlay();
            if (fpsOverlay != null && fpsOverlay.getVisibility() == View.VISIBLE) {
                hudHandler.postDelayed(this, 1000);
            }
        }
    };

    // tw2de (2026-12-11, v88): every lifecycle callback now leaves a line in the log, because the last two runs ended
    // three seconds after the launch with a surface destroyed line and nothing saying who asked for it. These lines
    // answer that from the Java side, which is the only side that knows whether the activity was finishing, being
    // recreated for a configuration change, or simply stopped because something else came to the front.
    private void logEvent(String message) {
        String stamp = new java.text.SimpleDateFormat("yyyy-MM-dd HH:mm:ss.SSS", java.util.Locale.US)
                .format(new java.util.Date());
        String line = "[" + stamp + "] [java] " + message + "\n";
        appendTo(new File(getFilesDir(), LOG_NAME), line);
        appendTo(new File(PUBLIC_LOG), line);
        Log.i("Witcher2Bridge", message);
    }

    private static void appendTo(File file, String text) {
        FileWriter writer = null;
        try {
            writer = new FileWriter(file, true);
            writer.write(text);
        } catch (Throwable ignored) {
        } finally {
            try {
                if (writer != null) {
                    writer.close();
                }
            } catch (Throwable ignored) {
            }
        }
    }

    private String lifecycleState() {
        return "finishing=" + isFinishing() + " destroyed=" + isDestroyed()
                + " changingConfig=" + isChangingConfigurations();
    }
    private volatile String crashTail = "";
    private volatile long lastCopiedSize = -1;
    private volatile long lastLogcatCopiedSize = -1;
    private volatile boolean copying = false;

    private final Handler hudHandler = new Handler(Looper.getMainLooper());
    private final Runnable hudTick = new Runnable() {
        @Override
        public void run() {
            updateHud();
            copyLogToPublic();
            copyPreviousLogcatAsync();
            hudHandler.postDelayed(this, 2000);
        }
    };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        logEvent("onCreate: " + lifecycleState());

        installCrashHandler();
        // Before the launcher/status line and long before nativeInit in startGame():
        // a legacy driver.cfg=system must never reach the native side as a choice.
        migrateLegacySystemDriverCfg();
        // nativeInit deferred to startGame() (launcher, above).
        // Everything that touches storage (previous-log copy, digest,
        // launcher flag scan, permission check) is deferred to
        // deferredStartup() after setContentView: none of it may sit
        // between process start and the first frame again.

        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);

        FrameLayout root = new FrameLayout(this);
        root.setBackgroundColor(Color.BLACK);

        SurfaceView surfaceView = new SurfaceView(this);
        // Explicit, though it is the default: the surface layer sits
        // below the activity window, never over the launcher/settings.
        surfaceView.setZOrderOnTop(false);
        surfaceView.getHolder().addCallback(this);
        root.addView(surfaceView, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));

        TouchOverlayView touchOverlay = new TouchOverlayView(this,
            (buttons, lx, ly, rx, ry, lt, rt) -> {
                nativeUpdateInput(buttons, lx, ly, rx, ry, lt, rt);
                updateHud();
            }
        );
        root.addView(touchOverlay, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));

        if (HUD_OVERLAY) {
            hudOverlay = new TextView(this);
        hudOverlay.setTextColor(Color.GREEN);
        hudOverlay.setTextSize(12f);
        hudOverlay.setPadding(20, 12, 20, 12);
        hudOverlay.setBackgroundColor(Color.argb(150, 0, 0, 0));
        FrameLayout.LayoutParams params = new FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.WRAP_CONTENT,
            FrameLayout.LayoutParams.WRAP_CONTENT,
            Gravity.TOP | Gravity.CENTER_HORIZONTAL
        );
            root.addView(hudOverlay, params);
        }

        Button settingsButton = new Button(this);
        settingsButton.setText("Settings");
        settingsButton.setTextSize(12f);
        settingsButton.setAlpha(0.8f);
        settingsButton.setTextColor(Color.WHITE);
        settingsButton.setBackground(roundedBg(Color.argb(170, 16, 24, 34),
                Color.argb(120, 190, 40, 55)));
        settingsButton.setPadding(dp(14), dp(6), dp(14), dp(6));
        FrameLayout.LayoutParams settingsParams = new FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.WRAP_CONTENT,
            FrameLayout.LayoutParams.WRAP_CONTENT,
            Gravity.BOTTOM | Gravity.START
        );
        settingsButton.setOnClickListener(v -> openSettingsPanel());
        root.addView(settingsButton, settingsParams);

        fpsOverlay = new TextView(this);
        fpsOverlay.setTextColor(Color.WHITE);
        fpsOverlay.setTextSize(14f);
        fpsOverlay.setPadding(18, 8, 18, 8);
        fpsOverlay.setBackgroundColor(Color.argb(150, 0, 0, 0));
        fpsOverlay.setVisibility(fpsMeterOn() ? View.VISIBLE : View.GONE);
        FrameLayout.LayoutParams fpsParams = new FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.WRAP_CONTENT,
            FrameLayout.LayoutParams.WRAP_CONTENT,
            Gravity.TOP | Gravity.END
        );
        root.addView(fpsOverlay, fpsParams);
        if (fpsMeterOn()) {
            hudHandler.postDelayed(fpsTick, 500);
        }

        settingsPanel = buildSettingsPanel();
        root.addView(settingsPanel, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));

        launcherPanel = buildLauncherPanel();
        boolean launcher = launcherOn();
        launcherPanel.setVisibility(launcher ? View.VISIBLE : View.GONE);
        root.addView(launcherPanel, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));

        setContentView(root);
        if (launcher) {
            launcherPanel.bringToFront();
            logEvent("launcher: setContentView done, panel VISIBLE and front");
            launcherPanel.post(() -> logEvent("launcher: laid out "
                    + launcherPanel.getWidth() + "x" + launcherPanel.getHeight()
                    + " visibility=" + launcherPanel.getVisibility()));
        } else {
            startGame(null);
        }
        updateHud();
        // The status line has to keep moving while the guest boots: a frozen HUD
        // cannot tell a hang from a slow first frame.
        hudHandler.postDelayed(hudTick, 500);
        // After the first frame: storage work that used to block it.
        // 685: deferredStartup must not run on the main thread. 684 only
        // moved it 250 ms later, still on the UI thread: the flag-directory
        // scan behind launcherStatusLine() lists Download and every folder
        // in it over FUSE, which froze the launcher on "Loading settings"
        // until Android raised the ANR dialog (no touch, no scroll).
        Thread deferred = new Thread(() -> deferredStartup(), "tw2-deferred-startup");
        deferred.setDaemon(true);
        hudHandler.postDelayed(deferred::start, 250);
    }

    // Storage-touching startup, run once the launcher (or the game) is on
    // screen. Order preserved from the old onCreate except the log copy,
    // which is now asynchronous: copyLogToPublicNow copies the whole
    // private log with no size bound, and that log is rolled at 64 MB.
    private void deferredStartup() {
        long startedMs = System.currentTimeMillis();
        crashTail = lastRunReport(new File(getFilesDir(), LOG_NAME));
        // Publish the previous run's private log. The native side now
        // writes the public file line by line as well, but this covers a
        // run that ended before that file could be opened.
        copyLogToPublicNowAsync();
        startLogDigest();
        // Computed here, on the background thread; only the setText and
        // the permission intent go back to the main thread.
        final String statusLine = launcherStatusLine();
        hudHandler.post(() -> {
            if (launcherStatus != null) {
                launcherStatus.setText(statusLine);
            }
            if (!gameStarted) {
                checkStoragePermission();
            }
        });
        logEvent("launcher: deferred startup done in "
                + (System.currentTimeMillis() - startedMs)
                + " ms (log copy running async)");
    }

    private void copyLogToPublicNowAsync() {
        if (copying) {
            return;
        }
        copying = true;
        Thread worker = new Thread(() -> {
            try {
                copyLogToPublicNow();
            } finally {
                copying = false;
            }
        }, "tw2-log-copy");
        worker.setDaemon(true);
        worker.start();
    }


    // ---- Launcher -------------------------------------------------------
    private boolean launcherOn() {
        return getSharedPreferences("tw2_settings", MODE_PRIVATE)
                .getBoolean("launcher", true);
    }

    private GradientDrawable roundedBg(int fill, int stroke) {
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(fill);
        bg.setCornerRadius(dp(12));
        if (stroke != 0) {
            bg.setStroke(Math.max(1, dp(1)), stroke);
        }
        return bg;
    }

    private Button launcherButton(String text, int bg, View.OnClickListener click) {
        Button button = new Button(this);
        button.setText(text);
        button.setAllCaps(false);
        button.setTextSize(17f);
        button.setTextColor(Color.WHITE);
        button.setMinHeight(dp(56));
        button.setBackground(roundedBg(bg, Color.rgb(52, 68, 86)));
        button.setOnClickListener(click);
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        params.bottomMargin = dp(10);
        button.setLayoutParams(params);
        return button;
    }

    private String presetName() {
        switch (currentPreset()) {
            case 0: return "Minimum";
            case 1: return "Low";
            case 2: return "Medium";
            case 3: return "Balanced";
            default: return "Custom";
        }
    }

    private String filterName() {
        // 691 FSR downscale guard: below 0.97x scan-out scale (the
        // Minimum 854x400 tier) EASU/RCAS fall back to Lanczos-2
        // natively; the status line must not promise FSR there.
        boolean fsrGuarded = "854x400".equals(bufferChoice())
                && !flagPresent("tw2-present-fsr-downscale.txt");
        if (flagPresent("tw2-present-rcas.txt")
                && !flagPresent("tw2-no-present-rcas.txt")
                && !flagPresent("tw2-no-present-fsr1.txt")) {
            return fsrGuarded ? "FSR 1 (EASU+RCAS) -> Lanczos at 360p"
                    : "FSR 1 (EASU+RCAS)";
        }
        if (flagPresent("tw2-present-fsr1.txt")
                && !flagPresent("tw2-no-present-fsr1.txt")) {
            return fsrGuarded ? "FSR 1 (EASU) -> Lanczos at 360p"
                    : "FSR 1 (EASU)";
        }
        if (flagPresent("tw2-no-present-lanczos.txt")) {
            return "Bilinear";
        }
        // No explicit flag: Lanczos is only the default and the boot-menu
        // Upscaler cvar can still override it; say so in the status line.
        return flagPresent("tw2-present-lanczos.txt")
                ? "Lanczos-2" : "Lanczos-2 (default)";
    }

    private String launcherStatusLine() {
        String driver = readDriverChoiceRaw();
        String driverLabel = (driver == null || driver.isEmpty()
                || "bundled".equalsIgnoreCase(driver)
                || "system".equalsIgnoreCase(driver))
                ? "Bundled Turnip" : driver;
        String line = presetName() + "  \u00b7  " + bufferChoice() + "  \u00b7  "
                + filterName() + "  \u00b7  " + driverLabel;
        int scene = sceneChoiceIndex();
        if (scene > 0) {
            line += "  \u00b7  scene " + new String[]{"", "504p", "720p", "900p"}[scene];
        }
        int gpu = gpuChoiceIndex();
        if (gpu == 1) {
            line += "  \u00b7  GPU sysmem";
        } else if (gpu == 2) {
            line += "  \u00b7  GPU by-region";
        } else if (gpu < 0) {
            line += "  \u00b7  GPU custom";
        }
        return line;
    }

    // launcherStatusLine() reads flag files and driver.cfg from storage;
    // computing it in the Close tap put that FUSE work back on the main
    // thread (the 684 freeze shape, smaller). Same pattern as
    // deferredStartup: compute on a worker, setText on the main thread.
    private void refreshLauncherStatusAsync() {
        if (launcherStatus == null) {
            return;
        }
        Thread worker = new Thread(() -> {
            final String line = launcherStatusLine();
            hudHandler.post(() -> {
                if (launcherStatus != null) {
                    launcherStatus.setText(line);
                }
            });
        }, "tw2-launcher-status");
        worker.setDaemon(true);
        worker.start();
    }

    private FrameLayout buildLauncherPanel() {
        FrameLayout panel = new FrameLayout(this);
        GradientDrawable hero = new GradientDrawable(
                GradientDrawable.Orientation.TOP_BOTTOM,
                new int[]{Color.rgb(34, 20, 24), Color.rgb(8, 12, 17)});
        panel.setBackground(hero);
        panel.setVisibility(View.VISIBLE);
        ScrollView scroll = new ScrollView(this);
        scroll.setFillViewport(true);
        LinearLayout body = new LinearLayout(this);
        body.setOrientation(LinearLayout.VERTICAL);
        int pad = dp(20);
        body.setPadding(pad, pad, pad, pad);
        scroll.addView(body, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.WRAP_CONTENT));
        panel.addView(scroll, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));
        TextView eyebrow = settingsText("ANDROID PORT", 12f,
                Color.rgb(230, 90, 100), true);
        eyebrow.setLetterSpacing(0.25f);
        body.addView(eyebrow);
        body.addView(settingsText("The Witcher 2", 38f, Color.WHITE, true));
        View rule = new View(this);
        rule.setBackgroundColor(Color.rgb(190, 40, 55));
        LinearLayout.LayoutParams ruleParams = new LinearLayout.LayoutParams(dp(72), dp(3));
        ruleParams.topMargin = dp(8);
        ruleParams.bottomMargin = dp(12);
        body.addView(rule, ruleParams);
        TextView sub = settingsText(
                "Pick how shaders compile, then play. "
                        + "Settings and the driver chosen here apply to this boot.",
                14f, Color.rgb(168, 182, 196), false);
        sub.setPadding(0, 0, 0, dp(10));
        body.addView(sub);
        // Placeholder only: launcherStatusLine() scans flag directories
        // on storage, so deferredStartup() fills this in after the
        // first frame instead of blocking it.
        TextView status = settingsText("Loading settings\u2026", 13f,
                Color.rgb(230, 236, 242), true);
        status.setBackground(roundedBg(Color.rgb(19, 28, 39), Color.rgb(52, 68, 86)));
        status.setPadding(dp(12), dp(8), dp(12), dp(8));
        LinearLayout.LayoutParams statusParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        statusParams.bottomMargin = dp(18);
        launcherStatus = status;
        body.addView(status, statusParams);
        body.addView(launcherButton("Play now", Color.rgb(190, 40, 55),
                v -> startGame(false)));
        TextView playNote = settingsText(
                "Pipelines compile on worker threads while you play; a draw whose "
                        + "pipeline is not ready is skipped for a frame or two (pop-in).",
                13f, Color.rgb(168, 182, 196), false);
        playNote.setPadding(0, 0, 0, dp(14));
        body.addView(playNote);
        body.addView(launcherButton("Wait for compile, then play", Color.rgb(38, 54, 72),
                v -> startGame(true)));
        TextView waitNote = settingsText(
                "Waits at boot (up to 180 s) while worker threads compile "
                        + "every cached pipeline whose shaders are in the cache, "
                        + "so entering a known area does not compile. Warm cache "
                        + "only: on a cold cache there is nothing listed yet and "
                        + "it starts at once; pipelines for new areas still "
                        + "compile on workers when you reach them (brief pop-in, "
                        + "no freeze). The screen may sit still while it waits - "
                        + "progress is in the log ([compile-wait]).",
                13f, Color.rgb(168, 182, 196), false);
        waitNote.setPadding(0, 0, 0, dp(18));
        body.addView(waitNote);
        LinearLayout launcherRow = new LinearLayout(this);
        launcherRow.setOrientation(LinearLayout.HORIZONTAL);
        Button graphics = launcherButton("Settings / Graphics", Color.rgb(24, 34, 46),
                v -> openSettingsPanel(false));
        Button drivers = launcherButton("Drivers (Turnip)", Color.rgb(24, 34, 46),
                v -> openSettingsPanel(true));
        LinearLayout.LayoutParams half = new LinearLayout.LayoutParams(
                0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f);
        half.setMarginEnd(dp(8));
        graphics.setLayoutParams(half);
        drivers.setLayoutParams(new LinearLayout.LayoutParams(
                0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f));
        launcherRow.addView(graphics);
        launcherRow.addView(drivers);
        body.addView(launcherRow);
        return panel;
    }

    // waitForCompile writes tw2-compile-wait.txt only (boot prewarm+drain
    // of the cached pipeline list, pipeline.cpp), before nativeInit/
    // surface attach read any flag. Build 691: it no longer also sets
    // tw2-sync-pipelines.txt -- sync first-use compile is the entry
    // freeze Wait exists to avoid (render thread compiles inline, the
    // build-620 wedge shape); new-area pipelines stay on workers
    // (pop-in, no freeze). Play now clears both. The compile card
    // toggles the same shapes.
    // waitForCompile null = auto-boot (launcher off): keep the compile
    // card's saved choice instead of overwriting it.
    private void startGame(Boolean waitForCompile) {
        if (gameStarted) {
            return;
        }
        // Audit 696 #3: do NOT gate boot on all-files access. The 695
        // Play gate made boot impossible in a state this code boots in
        // natively (game data in app-specific storage; flagDirs comment:
        // the panel then only sees fewer flags, the game still boots),
        // so a lost/revoked grant turned a working install into a
        // launcher that would never Play. The real hazard was the
        // deferred permission prompt launching the system Settings
        // screen over a running boot, stopping this activity and
        // dropping its surface mid-boot; that is gated where it belongs,
        // inside checkStoragePermission() (pre-boot only, gameStarted
        // guard), not by blocking Play. Here: warn once, boot anyway,
        // exactly as before 695. The toast cannot stop the activity or
        // drop the surface. Granting later is still offered pre-boot by
        // deferredStartup on the next launcher launch.
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R
                && !Environment.isExternalStorageManager()) {
            Toast.makeText(this,
                    "All-files access not granted - starting anyway. "
                            + "If game data or settings are not found, "
                            + "grant it and relaunch.",
                    Toast.LENGTH_LONG).show();
            logEvent("launcher: starting without all-files access "
                    + "(boot not gated; permission prompt suppressed "
                    + "once boot starts)");
        }
        gameStarted = true;
        if (waitForCompile != null) {
            setFlag("tw2-compile-wait.txt", waitForCompile);
            setFlag("tw2-sync-pipelines.txt", false);
            toastIfFlagWriteFailed();
        }
        logEvent("launcher: starting game (waitForCompile=" + waitForCompile + ")");
        // Belt to onCreate's braces: idempotent, and covers a driver.cfg written
        // after onCreate. Must stay immediately before nativeInit reads the file.
        migrateLegacySystemDriverCfg();
        nativeInit(getFilesDir().getAbsolutePath());
        if (launcherPanel != null) {
            launcherPanel.setVisibility(View.GONE);
        }
        if (pendingHolder != null) {
            SurfaceHolder holder = pendingHolder;
            pendingHolder = null;
            surfaceCreated(holder);
        }
    }

    // ---- Settings panel -------------------------------------------------
    // Flag files live beside default.xex and/or in Download; the native
    // TW2_FlagFilePresent checks both, TW2_FlagFileRead prefers beside the
    // game. Writes/deletes therefore go to both places, or a stale copy
    // beside the game would silently win over the panel.
    private void addFlagDir(java.util.List<File> dirs, File dir) {
        for (File existing : dirs) {
            if (existing.getAbsolutePath().equals(dir.getAbsolutePath())) {
                return;
            }
        }
        dirs.add(dir);
    }

    private File[] flagDirs() {
        // 685: NO directory listing here, ever. The old scan listed
        // Download, then listed every folder inside it looking for
        // default.xex (and two levels down when none was found). On this
        // phone Download is huge and FUSE-backed, so that scan froze the
        // launcher (ANR on "Loading settings", 684) and would freeze
        // every settings refresh the same way. Only the known candidate
        // folders are checked, with exists() on the xex itself: Download
        // (the native fallback read), the known game roots, and the
        // historical folder unconditionally so flags can be written
        // before the xex is visible. A game folder outside these roots
        // still boots natively; the panel then only sees Download flags.
        long now = System.currentTimeMillis();
        if (flagDirsCache != null && now - flagDirsCacheMs < 5000) {
            return flagDirsCache;
        }
        java.util.List<File> dirs = new java.util.ArrayList<>();
        addFlagDir(dirs, new File("/storage/emulated/0/Download"));
        String[] roots = {
            "/storage/emulated/0/Download/1/Witcher2",
            "/storage/emulated/0/Witcher2",
            "/storage/emulated/0/Download/Witcher2",
            "/storage/emulated/0/Download/1"
        };
        for (String root : roots) {
            File dir = new File(root);
            if (new File(dir, "default.xex").exists()
                    || new File(dir, "Default.xex").exists()) {
                addFlagDir(dirs, dir);
            }
        }
        addFlagDir(dirs, new File(roots[0]));
        flagDirsCache = dirs.toArray(new File[0]);
        flagDirsCacheMs = now;
        return flagDirsCache;
    }

    // Audio switches also read /data/local/tmp natively (legacy path in
    // renut_host_glue SwitchFilePresent). The panel cannot reliably
    // delete there, so it at least names the interference when visible.
    private boolean onMainThread() {
        return Looper.myLooper() == Looper.getMainLooper();
    }

    private boolean legacyFlagPresent(String name) {
        if (legacyFlagSnapshot != null && onMainThread()) {
            Boolean cached = legacyFlagSnapshot.get(name);
            if (cached != null) {
                return cached;
            }
            boolean present = new File("/data/local/tmp", name).exists();
            legacyFlagSnapshot.put(name, present);
            return present;
        }
        return new File("/data/local/tmp", name).exists();
    }

    private boolean flagPresent(String name) {
        if (flagSnapshot != null && onMainThread()) {
            Boolean cached = flagSnapshot.get(name);
            if (cached != null) {
                return cached;
            }
            boolean present = false;
            for (File dir : flagDirs()) {
                if (new File(dir, name).exists()) {
                    present = true;
                    break;
                }
            }
            flagSnapshot.put(name, present);
            return present;
        }
        for (File dir : flagDirs()) {
            if (new File(dir, name).exists()) {
                return true;
            }
        }
        return false;
    }

    private String readFlagText(String name) {
        if (flagTextSnapshot != null && onMainThread()
                && flagTextSnapshot.containsKey(name)) {
            return flagTextSnapshot.get(name);
        }
        String text = readFlagTextUncached(name);
        if (flagTextSnapshot != null && onMainThread()) {
            flagTextSnapshot.put(name, text);
        }
        return text;
    }

    private String readFlagTextUncached(String name) {
        // Beside the game first, matching TW2_FlagFileRead.
        File[] dirs = flagDirs();
        for (int i = dirs.length - 1; i >= 0; i--) {
            File f = new File(dirs[i], name);
            try (BufferedReader reader = new BufferedReader(new FileReader(f))) {
                String line = reader.readLine();
                if (line != null) {
                    return line.trim();
                }
            } catch (IOException ignored) {
            }
        }
        return null;
    }

    private boolean setFlag(String name, boolean on) {
        return writeFlagText(name, on ? "" : null);
    }

    // text == null deletes the flag everywhere; otherwise writes it.
    // Success means every flag dir that exists took the change: the native
    // read prefers the copy beside the game, so "Download worked" alone can
    // still leave a stale beside-game copy winning while the panel claims
    // the new value. A missing dir is skipped (the game is not there), not
    // a failure; a failed existing dir sets flagWriteFailed so the tap that
    // caused it can tell the user instead of silently showing the old state.
    private boolean writeFlagText(String name, String text) {
        boolean ok = true;
        boolean touched = false;
        for (File dir : flagDirs()) {
            if (!dir.isDirectory()) {
                continue;
            }
            touched = true;
            File f = new File(dir, name);
            try {
                if (text == null) {
                    if (f.exists() && !f.delete()) {
                        ok = false;
                    }
                } else {
                    try (FileWriter writer = new FileWriter(f, false)) {
                        writer.write(text);
                        if (!text.isEmpty() && !text.endsWith("\n")) {
                            writer.write("\n");
                        }
                    }
                }
            } catch (Throwable t) {
                ok = false;
                logEvent("settings: could not " + (text == null ? "delete " : "write ")
                        + f.getAbsolutePath() + ": " + t);
            }
        }
        ok = ok && touched;
        if (!ok) {
            flagWriteFailed = true;
        }
        // A write during a refresh must not leave the snapshot stale.
        if (flagSnapshot != null && onMainThread()) {
            flagSnapshot.remove(name);
        }
        if (flagTextSnapshot != null && onMainThread()) {
            flagTextSnapshot.remove(name);
        }
        if (settingsLogBatchDepth > 0 && ok) {
            settingsLogBatchWrites++;
            if (settingsLogBatchNames.length() < 2000) {
                if (settingsLogBatchWrites > 1) {
                    settingsLogBatchNames.append(", ");
                }
                settingsLogBatchNames.append(name)
                        .append(text == null ? "=off" : "=" + text);
            }
        } else {
            logEvent("settings: " + name + (text == null ? " removed" : " = \"" + text + "\"")
                    + (ok ? "" : " (WRITE FAILED - all-files access?)"));
        }
        return ok;
    }

    private void beginSettingsLogBatch() {
        if (settingsLogBatchDepth == 0) {
            settingsLogBatchWrites = 0;
            settingsLogBatchNames = new StringBuilder();
        }
        settingsLogBatchDepth++;
    }

    private void endSettingsLogBatch(String what) {
        settingsLogBatchDepth--;
        if (settingsLogBatchDepth == 0 && settingsLogBatchWrites > 0) {
            logEvent("settings: " + what + " wrote " + settingsLogBatchWrites
                    + " flags (" + settingsLogBatchNames + ")");
        }
    }

    private void toastIfFlagWriteFailed() {
        if (flagWriteFailed) {
            flagWriteFailed = false;
            Toast.makeText(this,
                    "Could not save that setting - grant all-files access, then try again",
                    Toast.LENGTH_LONG).show();
        }
    }

    private int readIntFlag(String name, int fallback) {
        String text = readFlagText(name);
        if (text == null) {
            return fallback;
        }
        try {
            return Math.max(0, Math.min(100, Integer.parseInt(text)));
        } catch (NumberFormatException ignored) {
            return fallback;
        }
    }

    private boolean fpsMeterOn() {
        return getSharedPreferences("tw2_settings", MODE_PRIVATE).getBoolean("fps_meter", false);
    }

    private void updateFpsOverlay() {
        if (fpsOverlay == null || fpsOverlay.getVisibility() != View.VISIBLE) {
            return;
        }
        // Real presents counter from the native status report; FPS is its
        // rate over the last tick, not a guess.
        long presents = -1;
        try {
            String status = nativeGetStatusReport();
            int at = status == null ? -1 : status.indexOf("presents: ");
            if (at >= 0) {
                int start = at + "presents: ".length();
                int end = start;
                while (end < status.length() && Character.isDigit(status.charAt(end))) {
                    end++;
                }
                if (end > start) {
                    presents = Long.parseLong(status.substring(start, end));
                }
            }
        } catch (Throwable ignored) {
        }
        long now = System.currentTimeMillis();
        if (presents >= 0 && fpsLastPresents >= 0 && now > fpsLastMs) {
            long fps = Math.round((presents - fpsLastPresents) * 1000.0 / (now - fpsLastMs));
            fpsOverlay.setText(fps + " FPS");
        } else {
            fpsOverlay.setText("-- FPS");
        }
        if (presents >= 0) {
            fpsLastPresents = presents;
            fpsLastMs = now;
        }
    }

    private FrameLayout buildSettingsPanel() {
        FrameLayout panel = new FrameLayout(this);
        panel.setBackgroundColor(Color.rgb(8, 12, 17));
        panel.setVisibility(View.GONE);
        LinearLayout shell = new LinearLayout(this);
        shell.setOrientation(LinearLayout.VERTICAL);
        // Sticky header: Close/Restart stay reachable however far the
        // options list is scrolled (the list is long; they used to be
        // at the very top and very bottom only).
        LinearLayout header = new LinearLayout(this);
        header.setOrientation(LinearLayout.HORIZONTAL);
        header.setGravity(Gravity.CENTER_VERTICAL);
        header.setBackgroundColor(Color.rgb(13, 20, 29));
        header.setPadding(dp(18), dp(10), dp(18), dp(10));
        header.addView(settingsText("Graphics", 22f, Color.WHITE, true),
                new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f));
        settingsRestartButton = new Button(this);
        settingsRestartButton.setText("Restart to apply");
        settingsRestartButton.setAllCaps(false);
        settingsRestartButton.setTextColor(Color.WHITE);
        settingsRestartButton.setBackground(roundedBg(Color.rgb(190, 40, 55), 0));
        settingsRestartButton.setOnClickListener(v -> {
            logEvent("restarting to apply settings");
            restartToApplyDriver();
        });
        header.addView(settingsRestartButton);
        Button close = new Button(this);
        close.setText("Close");
        close.setAllCaps(false);
        close.setTextColor(Color.WHITE);
        close.setBackground(roundedBg(Color.rgb(38, 54, 72), 0));
        close.setOnClickListener(v -> {
            settingsPanel.setVisibility(View.GONE);
            refreshLauncherStatusAsync();
        });
        LinearLayout.LayoutParams closeParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        closeParams.setMarginStart(dp(8));
        header.addView(close, closeParams);
        shell.addView(header);
        settingsScroll = new ScrollView(this);
        settingsBody = new LinearLayout(this);
        settingsBody.setOrientation(LinearLayout.VERTICAL);
        int pad = dp(18);
        settingsBody.setPadding(pad, pad, pad, pad);
        settingsScroll.addView(settingsBody);
        shell.addView(settingsScroll, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f));
        panel.addView(shell, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));
        return panel;
    }

    private int dp(int value) {
        return Math.round(value * getResources().getDisplayMetrics().density);
    }

    private void openSettingsPanel() {
        openSettingsPanel(false);
    }

    private void openSettingsPanel(boolean toDrivers) {
        pendingDriverScroll = toDrivers;
        refreshSettingsPanel();
        if (!toDrivers && settingsScroll != null) {
            settingsScroll.post(() -> settingsScroll.scrollTo(0, 0));
        }
        settingsPanel.setVisibility(View.VISIBLE);
        settingsPanel.bringToFront();
    }

    private void sectionHeader(String title) {
        TextView header = settingsText(title, 12f, Color.rgb(230, 90, 100), true);
        header.setLetterSpacing(0.2f);
        header.setPadding(dp(2), dp(10), 0, dp(8));
        settingsBody.addView(header);
    }

    private TextView settingsText(String text, float size, int color, boolean bold) {
        TextView view = new TextView(this);
        view.setText(text);
        view.setTextSize(size);
        view.setTextColor(color);
        if (bold) {
            view.setTypeface(view.getTypeface(), android.graphics.Typeface.BOLD);
        }
        return view;
    }

    private LinearLayout settingsCard(String title, String description) {
        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setBackground(roundedBg(Color.rgb(19, 28, 39), Color.rgb(38, 52, 68)));
        int pad = dp(14);
        card.setPadding(pad, pad, pad, pad);
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        params.bottomMargin = dp(12);
        card.setLayoutParams(params);
        card.addView(settingsText(title, 17f, Color.WHITE, true));
        if (description != null && !description.isEmpty()) {
            TextView desc = settingsText(description, 13f, Color.rgb(168, 182, 196), false);
            desc.setPadding(0, dp(4), 0, dp(8));
            card.addView(desc);
        }
        settingsBody.addView(card);
        return card;
    }

    private interface ChoiceListener {
        void onChoice(int index);
    }

    private void addChoiceRow(LinearLayout card, String[] options, int selected,
                              ChoiceListener listener) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setBackground(roundedBg(Color.rgb(13, 20, 29), 0));
        row.setPadding(dp(4), dp(4), dp(4), dp(4));
        for (int i = 0; i < options.length; i++) {
            final int index = i;
            Button button = new Button(this);
            button.setText((i == selected ? "\u2713 " : "") + options[i]);
            button.setTextSize(13f);
            button.setAllCaps(false);
            button.setMinHeight(dp(48));
            button.setPadding(dp(4), dp(6), dp(4), dp(6));
            button.setTextColor(i == selected ? Color.WHITE : Color.rgb(190, 202, 214));
            if (i == selected) {
                button.setTypeface(button.getTypeface(), android.graphics.Typeface.BOLD);
            }
            button.setBackground(roundedBg(
                    i == selected ? Color.rgb(150, 32, 44) : Color.rgb(24, 34, 46),
                    i == selected ? Color.rgb(230, 90, 100) : 0));
            LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                    0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f);
            if (i < options.length - 1) {
                params.setMarginEnd(dp(6));
            }
            button.setLayoutParams(params);
            button.setOnClickListener(v -> {
                beginSettingsLogBatch();
                try {
                    listener.onChoice(index);
                } finally {
                    endSettingsLogBatch("choice");
                }
                toastIfFlagWriteFailed();
                refreshSettingsPanel();
            });
            row.addView(button);
        }
        card.addView(row);
    }

    // Preset cards (2x2, name + what it actually sets), MGR-style, instead
    // of four bare buttons whose effect had to be guessed.
    private void addPresetCards(LinearLayout card, int selected) {
        String[] names = {"Minimum", "Low", "Medium", "Balanced"};
        String[] specs = {
            "854x400 \u00b7 aniso+shadows/bloom off",
            "1280x720 \u00b7 aniso off",
            "1728x808 \u00b7 aniso 8x",
            "1920x898 \u00b7 default size"
        };
        for (int r = 0; r < 2; r++) {
            LinearLayout row = new LinearLayout(this);
            row.setOrientation(LinearLayout.HORIZONTAL);
            for (int c = 0; c < 2; c++) {
                final int index = r * 2 + c;
                LinearLayout tile = new LinearLayout(this);
                tile.setOrientation(LinearLayout.VERTICAL);
                tile.setPadding(dp(12), dp(10), dp(12), dp(10));
                tile.setBackground(roundedBg(
                        index == selected ? Color.rgb(52, 26, 32) : Color.rgb(24, 34, 46),
                        index == selected ? Color.rgb(230, 90, 100) : Color.rgb(38, 52, 68)));
                tile.addView(settingsText(
                        (index == selected ? "\u2713 " : "") + names[index],
                        16f, Color.WHITE, true));
                tile.addView(settingsText(specs[index], 12f,
                        Color.rgb(168, 182, 196), false));
                tile.setOnClickListener(v -> {
                    beginSettingsLogBatch();
                    try {
                        applyPreset(index);
                    } finally {
                        endSettingsLogBatch("preset");
                    }
                    toastIfFlagWriteFailed();
                    refreshSettingsPanel();
                });
                LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                        0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f);
                if (c == 0) {
                    params.setMarginEnd(dp(8));
                }
                if (r == 0) {
                    params.bottomMargin = dp(8);
                }
                row.addView(tile, params);
            }
            card.addView(row);
        }
        if (selected < 0) {
            TextView custom = settingsText(
                    "Custom: current settings do not match a preset.",
                    12f, Color.rgb(230, 90, 100), true);
            custom.setPadding(0, dp(8), 0, 0);
            card.addView(custom);
        }
    }

    // Current option state, read back from the flag files themselves so the
    // panel can never disagree with what the native side will read.
    private String bufferChoice() {
        if (flagPresent("tw2-no-swapchain-cap.txt")) {
            return "native";
        }
        String cap = readFlagText("tw2-swapchain-cap.txt");
        return cap == null ? "1920x898" : cap;
    }

    private void applyBuffer(String choice) {
        if ("native".equals(choice)) {
            setFlag("tw2-no-swapchain-cap.txt", true);
            writeFlagText("tw2-swapchain-cap.txt", null);
        } else {
            setFlag("tw2-no-swapchain-cap.txt", false);
            writeFlagText("tw2-swapchain-cap.txt", choice);
        }
    }

    private void applyPreset(int preset) {
        // 0 Minimum, 1 Low, 2 Medium, 3 Balanced (the proven default).
        // Only real levers: output buffer, Lanczos, aniso, compile, pinning,
        // and (Minimum only) the experimental shadow/bloom skips.
        if (preset == 0) {
            applyBuffer("854x400");
            setFlag("tw2-no-aniso-floor.txt", true);
            setFlag("tw2-sync-pipelines.txt", false);
            setFlag("tw2-compile-wait.txt", false);
            setFlag("tw2-no-shadows.txt", true);
            setFlag("tw2-no-bloom.txt", true);
        } else if (preset == 1) {
            applyBuffer("1280x720");
            setFlag("tw2-no-aniso-floor.txt", true);
            setFlag("tw2-sync-pipelines.txt", false);
            setFlag("tw2-compile-wait.txt", false);
            setFlag("tw2-no-shadows.txt", false);
            setFlag("tw2-no-bloom.txt", false);
        } else if (preset == 2) {
            applyBuffer("1728x808");
            setFlag("tw2-no-aniso-floor.txt", false);
            setFlag("tw2-sync-pipelines.txt", false);
            setFlag("tw2-compile-wait.txt", false);
            setFlag("tw2-no-shadows.txt", false);
            setFlag("tw2-no-bloom.txt", false);
        } else {
            applyBuffer("1920x898");
            setFlag("tw2-no-aniso-floor.txt", false);
            setFlag("tw2-sync-pipelines.txt", false);
            setFlag("tw2-compile-wait.txt", false);
            setFlag("tw2-no-shadows.txt", false);
            setFlag("tw2-no-bloom.txt", false);
        }
        setFlag("tw2-no-present-lanczos.txt", false);
        setFlag("tw2-present-lanczos.txt", true);
        setFlag("tw2-present-fsr1.txt", false);
        setFlag("tw2-no-present-fsr1.txt", false);
        setFlag("tw2-present-rcas.txt", false);
        setFlag("tw2-no-present-rcas.txt", false);
        setFlag("tw2-rcas-soft.txt", false);
        setFlag("tw2-rcas-sharp.txt", false);
        setFlag("tw2-no-thread-pin.txt", false);
        // Texture A/B opt-ins are not part of any preset: a preset tap
        // returns aniso to its stated level and mip/lighting to default.
        setFlag("tw2-aniso-16x.txt", false);
        setFlag("tw2-no-aniso-8x.txt", false);
        setFlag("tw2-mip-bias-plus.txt", false);
        setFlag("tw2-lighting-linear.txt", false);
        // 688: lighting-linear is default ON; the escape is what a
        // preset/reset must clear to return to baseline.
        setFlag("tw2-no-lighting-linear.txt", false);
        // 689: AO-chain linear is likewise a default-on texture
        // lever; a preset tap returns it to default too.
        setFlag("tw2-no-ao-chain-linear.txt", false);
        // 690/691 additions a preset tap must also return to default
        // (Reset already clears them; presets claim scene/filter/
        // texture, so DRS/no-trim/FSR-downscale/basemap escape
        // surviving a preset tap made the checkmark lie).
        setFlag("tw2-drs.txt", false);
        setFlag("tw2-no-drs.txt", false);
        setFlag("tw2-present-no-trim.txt", false);
        setFlag("tw2-present-fsr-downscale.txt", false);
        setFlag("tw2-no-gen-mips-basemap-single.txt", false);
        applyScene(0);
        logEvent("settings: preset " + preset + " applied (restart to take effect)");
    }

    private int currentPreset() {
        String buffer = bufferChoice();
        boolean anisoOff = flagPresent("tw2-no-aniso-floor.txt");
        boolean sync = flagPresent("tw2-sync-pipelines.txt")
                || flagPresent("tw2-compile-wait.txt");
        boolean lanczos = !flagPresent("tw2-no-present-lanczos.txt")
                && !(flagPresent("tw2-present-fsr1.txt")
                        && !flagPresent("tw2-no-present-fsr1.txt"))
                && !(flagPresent("tw2-present-rcas.txt")
                        && !flagPresent("tw2-no-present-rcas.txt")
                        && !flagPresent("tw2-no-present-fsr1.txt"));
        boolean pin = !flagPresent("tw2-no-thread-pin.txt");
        boolean rcasStrength = flagPresent("tw2-rcas-soft.txt")
                || flagPresent("tw2-rcas-sharp.txt");
        boolean textureAb = flagPresent("tw2-aniso-16x.txt")
                || flagPresent("tw2-no-aniso-8x.txt")
                || flagPresent("tw2-mip-bias-plus.txt")
                || flagPresent("tw2-lighting-linear.txt")
                || flagPresent("tw2-no-lighting-linear.txt")
                || flagPresent("tw2-no-ao-chain-linear.txt");
        boolean presetExtra = (flagPresent("tw2-drs.txt")
                        && !flagPresent("tw2-no-drs.txt"))
                || flagPresent("tw2-present-no-trim.txt")
                || flagPresent("tw2-present-fsr-downscale.txt")
                || flagPresent("tw2-no-gen-mips-basemap-single.txt");
        if (!lanczos || !pin || rcasStrength || textureAb || presetExtra
                || sceneChoiceIndex() != 0) {
            return -1;
        }
        boolean noShadows = flagPresent("tw2-no-shadows.txt");
        boolean noBloom = flagPresent("tw2-no-bloom.txt");
        if ("854x400".equals(buffer) && anisoOff && !sync && noShadows && noBloom) return 0;
        if ("1280x720".equals(buffer) && anisoOff && !sync && !noShadows && !noBloom) return 1;
        if ("1728x808".equals(buffer) && !anisoOff && !sync && !noShadows && !noBloom) return 2;
        if ("1920x898".equals(buffer) && !anisoOff && !sync && !noShadows && !noBloom) return 3;
        return -1;
    }

    // Internal scene resolution (experimental, opt-in flags from the
    // scene-res lane): 0 = default 1280x672, 1 = 960x504, 2 = 1280x720,
    // 3 = 1600x900. Detection follows the native precedence
    // (tw2-no-scene-scale escape wins, then 504 > 720 > 900 > the manual
    // 1080 flag, which has no row here and reads as -1/custom).
    private int sceneChoiceIndex() {
        if (flagPresent("tw2-no-scene-scale.txt")) {
            return 0;
        }
        if (flagPresent("tw2-scene-504.txt")) return 1;
        if (flagPresent("tw2-scene-720.txt")) return 2;
        if (flagPresent("tw2-scene-900.txt")) return 3;
        if (flagPresent("tw2-scene-1080.txt")) return -1;
        return 0;
    }

    private void applyScene(int index) {
        setFlag("tw2-scene-504.txt", index == 1);
        setFlag("tw2-scene-720.txt", index == 2);
        setFlag("tw2-scene-900.txt", index == 3);
        if (index == 0) {
            // Default means default: clear the manual 1080 flag too.
            setFlag("tw2-scene-1080.txt", false);
        }
        setFlag("tw2-no-scene-scale.txt", false);
    }

    // GPU tile mode (experimental opt-ins from the 680 GPU lane, until now
    // flag-file A/B only): 0 = Default (Turnip GMEM tiling), 1 = system
    // memory (tw2-gpu-sysmem.txt), 2 = by-region (tw2-gpu-by-region.txt).
    // Native precedence: tw2-no-gpu-sysmem.txt escape wins over both, and
    // sysmem+by-region can combine by hand - that, or the softer
    // tw2-gpu-prefer-sysmem.txt, reads as -1/custom here; tapping Default
    // clears every one of them.
    private int gpuChoiceIndex() {
        if (flagPresent("tw2-no-gpu-sysmem.txt")) {
            return 0;
        }
        boolean sysmem = flagPresent("tw2-gpu-sysmem.txt");
        boolean byRegion = flagPresent("tw2-gpu-by-region.txt");
        if (flagPresent("tw2-gpu-prefer-sysmem.txt") || (sysmem && byRegion)) {
            return -1;
        }
        if (sysmem) return 1;
        if (byRegion) return 2;
        return 0;
    }

    private void applyGpu(int index) {
        setFlag("tw2-gpu-sysmem.txt", index == 1);
        setFlag("tw2-gpu-by-region.txt", index == 2);
        setFlag("tw2-gpu-prefer-sysmem.txt", false);
        setFlag("tw2-no-gpu-sysmem.txt", false);
    }

    private String cacheStatusText() {
        // Exact locations (tw2de_renut_tuning.cpp ShaderDataPath +
        // BeforeDeviceCreated): shader store and pipeline list under
        // <files>/shaders/, the Vulkan pipeline cache under <files>/cache/.
        StringBuilder out = new StringBuilder();
        File[] files = {
            new File(getFilesDir(), "shaders/tw2de_shaders.dat"),
            new File(getFilesDir(), "shaders/tw2de_shaders.idx"),
            new File(getFilesDir(), "shaders/pipeline_list.txt"),
            new File(getFilesDir(), "cache/renut_pipelines.bin")
        };
        for (File found : files) {
            if (out.length() > 0) out.append("\n");
            if (!found.exists()) {
                out.append(found.getName()).append(": not created yet (cold cache)");
            } else {
                out.append(found.getName()).append(": ")
                   .append(String.format(java.util.Locale.US, "%.1f MB",
                           found.length() / 1048576.0));
            }
        }
        try {
            String status = nativeGetStatusReport();
            int at = status == null ? -1 : status.indexOf("SHADERS: ");
            if (at >= 0) {
                int end = status.indexOf('\n', at);
                out.append("\n").append(status.substring(at, end < 0 ? status.length() : end));
            }
        } catch (Throwable ignored) {
        }
        return out.toString();
    }

    // Deletes exactly the files cacheStatusText lists, nothing else.
    // Only called pre-boot (the button is not offered once the game has
    // started), so no renderer thread can be writing them.
    private int clearShaderCache() {
        // The 4 status files plus their sidecars: the shader store's
        // .idx.end record-end marker and the pipeline cache's .tag.
        // Leaving them is harmless (both are rewritten), but "cache
        // cleared" should mean the whole cache is gone.
        File[] files = {
            new File(getFilesDir(), "shaders/tw2de_shaders.dat"),
            new File(getFilesDir(), "shaders/tw2de_shaders.idx"),
            new File(getFilesDir(), "shaders/tw2de_shaders.idx.end"),
            new File(getFilesDir(), "shaders/pipeline_list.txt"),
            new File(getFilesDir(), "cache/renut_pipelines.bin"),
            new File(getFilesDir(), "cache/renut_pipelines.bin.tag")
        };
        int removed = 0;
        cacheClearFailed = 0;
        for (File file : files) {
            if (file.exists()) {
                if (file.delete()) {
                    removed++;
                } else {
                    cacheClearFailed++;
                }
            }
        }
        return removed;
    }

    // One refresh reads the same flags many times (currentPreset,
    // scene/gpu index, filter, audio, texture rows each re-stat the
    // same names in up to three FUSE folders on the main thread).
    // Snapshot each name once per refresh; writes invalidate their
    // entry, and the snapshot dies with the refresh, so the panel can
    // never show state older than the tap that rebuilt it.
    private void refreshSettingsPanel() {
        flagSnapshot = new java.util.HashMap<>();
        legacyFlagSnapshot = new java.util.HashMap<>();
        flagTextSnapshot = new java.util.HashMap<>();
        try {
            refreshSettingsPanelBody();
        } finally {
            flagSnapshot = null;
            legacyFlagSnapshot = null;
            flagTextSnapshot = null;
        }
    }

    private void refreshSettingsPanelBody() {
        // Rebuilding the list used to reset the scroll to the top on every
        // tap, so changing a bottom option meant scrolling back down.
        final int keepScroll = settingsScroll == null ? 0 : settingsScroll.getScrollY();
        settingsBody.removeAllViews();
        if (settingsRestartButton != null) {
            settingsRestartButton.setVisibility(gameStarted ? View.VISIBLE : View.GONE);
        }
        TextView note = settingsText(gameStarted
                ? "Settings are saved right away and applied on the next boot "
                        + "(Restart above). Every graphics/audio option here "
                        + "switches a real flag the renderer reads."
                : "Settings are saved right away and apply to this boot when "
                        + "you press Play. Every graphics/audio option here "
                        + "switches a real flag the renderer reads.",
                13f, Color.rgb(168, 182, 196), false);
        note.setPadding(0, 0, 0, dp(6));
        settingsBody.addView(note);
        sectionHeader("GRAPHICS");

        LinearLayout presetCard = settingsCard("Graphics preset",
                "Sets output buffer, filter (Lanczos-2), aniso, shadows/bloom, "
                        + "compile mode, CPU pinning, texture detail and scene "
                        + "resolution at once. "
                        + "Aspect, GPU tile mode, audio, volume and driver are untouched.");
        addPresetCards(presetCard, currentPreset());

        boolean compileWait = flagPresent("tw2-compile-wait.txt");
        boolean compileSync = flagPresent("tw2-sync-pipelines.txt");
        LinearLayout compileCard = settingsCard("Shader / pipeline compile",
                "Play now: pipelines compile on worker threads while you play; a draw whose "
                        + "pipeline is not ready yet is skipped for a frame or two (pop-in). "
                        + "Wait for compile: boot waits (up to 180 s, [compile-wait] in the log) "
                        + "while workers compile every cached pipeline whose shaders are "
                        + "in the cache. Warm cache only - a cold cache has nothing "
                        + "listed yet, and new-area pipelines still compile on workers "
                        + "on entry (pop-in, no freeze). "
                        + "First use only: no boot wait, compile inline on first use - "
                        + "nothing skipped, but entry can freeze while it compiles. "
                        + "With the launcher on, its Play now / Wait buttons override "
                        + "this card for that boot; this card applies on auto-boot "
                        + "(launcher off).");
        addChoiceRow(compileCard,
                new String[]{"Play now", "Wait for compile", "First use only"},
                compileWait && !compileSync ? 1
                        : !compileWait && compileSync ? 2
                        : !compileWait ? 0 : -1,
                index -> {
                    setFlag("tw2-compile-wait.txt", index == 1);
                    setFlag("tw2-sync-pipelines.txt", index == 2);
                });
        if (compileWait && compileSync) {
            TextView manualCompile = settingsText(
                    "tw2-compile-wait.txt + tw2-sync-pipelines.txt are both set "
                            + "(the old Wait pair: boot wait, then inline compile "
                            + "that can freeze on entry) - tap a mode above to "
                            + "replace it.",
                    12f, Color.rgb(230, 90, 100), true);
            manualCompile.setPadding(0, dp(8), 0, 0);
            compileCard.addView(manualCompile);
        }

        String[] buffers = {"854x400", "1280x720", "1728x808", "1920x898", "2048x958", "native"};
        String[] bufferLabels = {"360p", "540p", "720p", "900p", "1080p", "Native"};
        String currentBuffer = bufferChoice();
        int bufferIndex = -1;
        for (int i = 0; i < buffers.length; i++) {
            if (buffers[i].equals(currentBuffer)) bufferIndex = i;
        }
        LinearLayout bufferCard = settingsCard("Output resolution",
                "The buffer the picture is scanned out from, by size tier "
                        + "(854x400 / 1280x720 / 1728x808 / 1920x898 / 2048x958 fit sizes; "
                        + "Native = uncapped panel size, the heaviest). Smaller is "
                        + "lighter on the GPU; larger is sharper. 900p is the default. "
                        + "The scene itself is the next card.");
        addChoiceRow(bufferCard, bufferLabels, bufferIndex, index -> applyBuffer(buffers[index]));
        if (bufferIndex < 0) {
            TextView manual = settingsText(
                    "tw2-swapchain-cap.txt currently says \"" + currentBuffer
                            + "\" (set by hand) - tap a size above to replace it.",
                    12f, Color.rgb(230, 90, 100), true);
            manual.setPadding(0, dp(8), 0, 0);
            bufferCard.addView(manual);
        }

        LinearLayout sceneCard = settingsCard("Internal scene resolution (experimental)",
                "The size the game itself renders at. Default 1280x672; "
                        + "504p = 960x504 (lighter, softer), 720p = 1280x720, "
                        + "900p = 1600x900 (sharper, heavier). 720p was "
                        + "proven a no-op on device (build 687: targets "
                        + "stayed 1280x672); 504p/900p are not yet proven "
                        + "that the game follows - the log's [scene-proof] "
                        + "lines say so. Default clears it.");
        addChoiceRow(sceneCard,
                new String[]{"Default", "504p", "720p (no-op)", "900p"},
                sceneChoiceIndex(), this::applyScene);
        // Round690: host-side dynamic resolution (the guest-hook sizes
        // above are proven dead in this image). The renderer shrinks
        // only the scene's host targets toward 70% when GPU time
        // misses the 33.3 ms frame; output/HUD stay 1280x720.
        // Experimental and unproven on this GPU - the log's [drs]
        // lines say whether it engaged and where it settled.
        TextView drsText = settingsText(
                "Dynamic resolution (experimental): lowers the scene's "
                        + "render size only while the GPU misses 30 fps, "
                        + "down to 70%. Softer picture when it drops; "
                        + "HUD stays full size. Off is the proven path.",
                12f, Color.rgb(190, 202, 214), false);
        drsText.setPadding(0, dp(8), 0, 0);
        sceneCard.addView(drsText);
        addChoiceRow(sceneCard,
                new String[]{"DRS Off", "DRS On"},
                flagPresent("tw2-drs.txt")
                                && !flagPresent("tw2-no-drs.txt") ? 1 : 0,
                index -> {
                    setFlag("tw2-drs.txt", index == 1);
                    setFlag("tw2-no-drs.txt", false);
                });
        if (sceneChoiceIndex() < 0) {
            TextView manualScene = settingsText(
                    "tw2-scene-1080.txt is present (set by hand, no row here) "
                            + "- tap Default to clear it.",
                    12f, Color.rgb(230, 90, 100), true);
            manualScene.setPadding(0, dp(8), 0, 0);
            sceneCard.addView(manualScene);
        }

        LinearLayout filterCard = settingsCard("Upscaling filter",
                "How the image is scaled to the screen. FSR 1 (EASU) is "
                        + "its upscale pass; FSR 1 (EASU+RCAS) adds its RCAS "
                        + "sharpening pass on top (sharper edges and text, "
                        + "at some GPU cost). Both are sharpest with a larger "
                        + "output buffer. Movies never use FSR (Lanczos-2, unless "
                        + "Bilinear is chosen). An explicit "
                        + "choice here engages at any scale; FSR at the "
                        + "smallest (360p) output falls back to Lanczos-2 "
                        + "(downscale guard). Restart to take effect.");
        addChoiceRow(filterCard,
                new String[]{"Lanczos-2", "Bilinear", "FSR 1 (EASU)", "FSR 1 (EASU+RCAS)"},
                flagPresent("tw2-present-rcas.txt")
                        && !flagPresent("tw2-no-present-rcas.txt")
                        && !flagPresent("tw2-no-present-fsr1.txt") ? 3
                        : flagPresent("tw2-present-fsr1.txt")
                        && !flagPresent("tw2-no-present-fsr1.txt") ? 2
                        : flagPresent("tw2-no-present-lanczos.txt") ? 1 : 0,
                index -> {
                    setFlag("tw2-no-present-lanczos.txt", index == 1);
                    setFlag("tw2-present-lanczos.txt", index == 0);
                    setFlag("tw2-present-fsr1.txt", index >= 2);
                    setFlag("tw2-present-rcas.txt", index == 3);
                    setFlag("tw2-no-present-fsr1.txt", false);
                    setFlag("tw2-no-present-rcas.txt", false);
                });

        LinearLayout rcasCard = settingsCard("RCAS sharpness",
                "Sharpening strength for FSR 1 (EASU+RCAS) only; it does "
                        + "nothing under the other filters. Sharp is FSR 1's "
                        + "maximum and can ring on HUD text; Default is half "
                        + "a step below it. Restart to take effect.");
        addChoiceRow(rcasCard,
                new String[]{"Soft", "Default", "Sharp"},
                flagPresent("tw2-rcas-sharp.txt") ? 2
                        : flagPresent("tw2-rcas-soft.txt") ? 0 : 1,
                index -> {
                    setFlag("tw2-rcas-soft.txt", index == 0);
                    setFlag("tw2-rcas-sharp.txt", index == 2);
                });
        if (flagPresent("tw2-rcas-soft.txt")
                && flagPresent("tw2-rcas-sharp.txt")) {
            TextView rcasBoth = settingsText(
                    "Both RCAS strength flags are set by hand; Sharp wins "
                            + "natively - tap a strength above to replace them.",
                    12f, Color.rgb(230, 90, 100), true);
            rcasBoth.setPadding(0, dp(8), 0, 0);
            rcasCard.addView(rcasBoth);
        }

        sectionHeader("DISPLAY");
        LinearLayout aspectCard = settingsCard("Aspect ratio",
                "Original (16:9) keeps the game's shape, trimming a little "
                        + "top/bottom to fill. Stretch fills the "
                        + "screen and distorts. Ultrawide fills the screen by cropping "
                        + "top/bottom, no distortion.");
        addChoiceRow(aspectCard,
                new String[]{"16:9", "Stretch", "Ultrawide"},
                flagPresent("tw2-present-stretch.txt") ? 1
                        : flagPresent("tw2-present-ultrawide.txt") ? 2 : 0,
                index -> {
                    setFlag("tw2-present-stretch.txt", index == 1);
                    setFlag("tw2-present-ultrawide.txt", index == 2);
                });
        if (flagPresent("tw2-present-no-trim.txt")) {
            TextView noTrim = settingsText(
                    "tw2-present-no-trim.txt is set by hand: 16:9 keeps "
                            + "the whole picture with bars instead of "
                            + "trimming. A preset tap or Reset clears it.",
                    12f, Color.rgb(230, 90, 100), true);
            noTrim.setPadding(0, dp(8), 0, dp(8));
            aspectCard.addView(noTrim);
        }
        if (flagPresent("tw2-present-stretch.txt")
                && flagPresent("tw2-present-ultrawide.txt")) {
            TextView aspectBoth = settingsText(
                    "Both aspect flags are set by hand; Stretch wins "
                            + "natively - tap a mode above to replace them.",
                    12f, Color.rgb(230, 90, 100), true);
            aspectBoth.setPadding(0, dp(8), 0, dp(8));
            aspectCard.addView(aspectBoth);
        }

        LinearLayout anisoCard = settingsCard("Anisotropic filtering (floor)",
                "Forces an anisotropy floor on large textures against "
                        + "fence/tree/rock shimmer. 8x is the default; 16x "
                        + "(experimental) may calm grazing-angle shimmer "
                        + "further at some GPU cost. Restart to take effect.");
        boolean anisoFloorOff = flagPresent("tw2-no-aniso-floor.txt");
        boolean aniso16 = flagPresent("tw2-aniso-16x.txt");
        addChoiceRow(anisoCard,
                new String[]{"Off", "8x (default)", "16x"},
                anisoFloorOff ? 0 : aniso16 ? 2 : 1,
                index -> {
                    setFlag("tw2-no-aniso-floor.txt", index == 0);
                    setFlag("tw2-aniso-16x.txt", index == 2);
                    setFlag("tw2-no-aniso-8x.txt", false);
                });
        if (flagPresent("tw2-no-aniso-8x.txt")) {
            TextView anisoCap = settingsText(
                    "tw2-no-aniso-8x.txt is set by hand and caps the floor "
                            + "at 4x, overriding 16x - tap a level above to "
                            + "clear it.",
                    12f, Color.rgb(230, 90, 100), true);
            anisoCap.setPadding(0, dp(8), 0, 0);
            anisoCard.addView(anisoCap);
        } else if (anisoFloorOff && aniso16) {
            TextView anisoBoth = settingsText(
                    "Both tw2-no-aniso-floor.txt and tw2-aniso-16x.txt are "
                            + "set by hand - tap a level above to replace them.",
                    12f, Color.rgb(230, 90, 100), true);
            anisoBoth.setPadding(0, dp(8), 0, 0);
            anisoCard.addView(anisoBoth);
        }

        // Texture-detail A/Bs (checker lanes, until now hand-set flag
        // files only - a phone-only user could not reach them). Both are
        // real opt-in levers, default off, restart to change; the log
        // lines named here are the proof they engaged.
        LinearLayout textureCard = settingsCard("Texture detail (experimental)",
                "Mip bias +0.5 softens generated texture chains a step, "
                        + "which may calm checkerboard shimmer at some "
                        + "sharpness cost ([mip-bias-plus] in the log). "
                        + "Lighting linear (the default since 688) forces linear "
                        + "filtering on the lighting/AO fetch, which may smooth "
                        + "its blocks ([lighting-linear] in the log); Lighting: "
                        + "point is the escape back. Try one at a "
                        + "time, restart, compare the same spot; the left "
                        + "option of each row is the default.");
        addChoiceRow(textureCard,
                new String[]{"Mip bias: default", "Mip bias: +0.5"},
                flagPresent("tw2-mip-bias-plus.txt") ? 1 : 0,
                index -> setFlag("tw2-mip-bias-plus.txt", index == 1));
        addChoiceRow(textureCard,
                new String[]{"Lighting: linear (default)", "Lighting: point"},
                flagPresent("tw2-no-lighting-linear.txt") ? 1 : 0,
                index -> {
                    setFlag("tw2-lighting-linear.txt", false);
                    setFlag("tw2-no-lighting-linear.txt", index == 1);
                });
        if (flagPresent("tw2-no-ao-chain-linear.txt")
                || flagPresent("tw2-no-gen-mips-basemap-single.txt")) {
            TextView textureEscape = settingsText(
                    "A hand-set texture escape is present "
                            + "(tw2-no-ao-chain-linear.txt and/or "
                            + "tw2-no-gen-mips-basemap-single.txt): those "
                            + "default-on texture levers are off, so this "
                            + "card is not the whole texture state. A preset "
                            + "tap or Reset clears them.",
                    12f, Color.rgb(230, 90, 100), true);
            textureEscape.setPadding(0, dp(8), 0, 0);
            textureCard.addView(textureEscape);
        }

        LinearLayout shadowCard = settingsCard("Shadows (experimental)",
                "Off skips the shadow-map draws (single-channel square targets with "
                        + "depth). Experimental: the predicate is by target shape, so "
                        + "check the log's [settings-skip] lines if the picture breaks.");
        addChoiceRow(shadowCard,
                new String[]{"On", "Off"},
                flagPresent("tw2-no-shadows.txt") ? 1 : 0,
                index -> setFlag("tw2-no-shadows.txt", index == 1));

        LinearLayout bloomCard = settingsCard("Bloom (experimental)",
                "Off skips draws into the 640x336 bloom chain target. Experimental: "
                        + "other half-size post passes share that size and may go too. "
                        + "That size is the default scene's half; at 504p/720p/900p "
                        + "scene resolution it may miss the bloom chain entirely.");
        addChoiceRow(bloomCard,
                new String[]{"On", "Off"},
                flagPresent("tw2-no-bloom.txt") ? 1 : 0,
                index -> setFlag("tw2-no-bloom.txt", index == 1));

        LinearLayout fpsCard = settingsCard("FPS meter",
                "Simple: presents per second, counted from the renderer itself. Applies now.");
        addChoiceRow(fpsCard,
                new String[]{"Off", "Simple"},
                fpsMeterOn() ? 1 : 0,
                index -> {
                    getSharedPreferences("tw2_settings", MODE_PRIVATE)
                            .edit().putBoolean("fps_meter", index == 1).apply();
                    fpsOverlay.setVisibility(index == 1 ? View.VISIBLE : View.GONE);
                    fpsLastPresents = -1;
                    hudHandler.removeCallbacks(fpsTick);
                    if (index == 1) {
                        hudHandler.postDelayed(fpsTick, 100);
                    }
                });

        sectionHeader("AUDIO");
        // On means the output clock will actually run: the no-virtual and
        // audio-off escapes override the opt-in, so they count here too
        // (the panel used to say On while a stale escape kept it silent).
        boolean audioOn = flagPresent("tw2-audio-output.txt")
                && flagPresent("tw2-xma-on.txt")
                && !flagPresent("tw2-audio-no-virtual.txt")
                && !flagPresent("tw2-audio-off.txt")
                && !flagPresent("tw2-xma-off.txt")
                && !legacyFlagPresent("tw2-audio-no-virtual.txt")
                && !legacyFlagPresent("tw2-audio-off.txt")
                && !legacyFlagPresent("tw2-xma-off.txt");
        boolean legacyAudio = legacyFlagPresent("tw2-audio-output.txt")
                || legacyFlagPresent("tw2-xma-on.txt")
                || legacyFlagPresent("tw2-xma-off.txt")
                || legacyFlagPresent("tw2-audio-no-virtual.txt")
                || legacyFlagPresent("tw2-audio-off.txt")
                || legacyFlagPresent("tw2-audio-virtual.txt");
        LinearLayout audioCard = settingsCard("Audio output",
                "AAudio output + XMA decode. Still being proven on device; if the game "
                        + "does not open, turn this off and restart."
                        + (legacyAudio
                                ? " A hand-set audio flag in /data/local/tmp also counts "
                                        + "natively and this panel cannot remove it - delete "
                                        + "it there if On/Off here seems ignored."
                                : ""));
        boolean silentClock = !audioOn
                && !flagPresent("tw2-audio-no-virtual.txt")
                && (flagPresent("tw2-audio-virtual.txt")
                        || flagPresent("tw2-audio-output.txt"));
        if (silentClock) {
            TextView silent = settingsText(
                    "A hand-set flag runs an audio clock without proven "
                            + "sound (virtual, or output with an escape) "
                            + "while this "
                            + "reads Off - tap Off to clear it, On for sound.",
                    12f, Color.rgb(230, 90, 100), true);
            silent.setPadding(0, 0, 0, dp(8));
            audioCard.addView(silent);
        }
        addChoiceRow(audioCard,
                new String[]{"On", "Off"},
                audioOn ? 0 : 1,
                index -> {
                    if (index == 0) {
                        setFlag("tw2-audio-output.txt", true);
                        setFlag("tw2-xma-on.txt", true);
                        setFlag("tw2-audio-no-virtual.txt", false);
                        setFlag("tw2-audio-off.txt", false);
                        setFlag("tw2-xma-off.txt", false);
                        setFlag("tw2-audio-virtual.txt", false);
                    } else {
                        // Off = no opt-in flags; refusal is already the
                        // native default. Writing the no-virtual escape
                        // here (pre-688) persisted a veto that silently
                        // killed a later hand-added output+xma test
                        // (687 log: no-virtual present, sound untested).
                        setFlag("tw2-audio-output.txt", false);
                        setFlag("tw2-xma-on.txt", false);
                        setFlag("tw2-audio-virtual.txt", false);
                        setFlag("tw2-audio-off.txt", false);
                        setFlag("tw2-xma-off.txt", false);
                        setFlag("tw2-audio-no-virtual.txt", false);
                    }
                });

        int volume = 90;
        String volumeText = readFlagText("tw2-volume.txt");
        if (volumeText != null) {
            try {
                volume = Math.max(0, Math.min(100, Integer.parseInt(volumeText)));
            } catch (NumberFormatException ignored) {
            }
        }
        boolean volumeOverridden = flagPresent("tw2-audio-quiet.txt")
                || flagPresent("tw2-audio-loud.txt")
                || legacyFlagPresent("tw2-audio-quiet.txt")
                || legacyFlagPresent("tw2-audio-loud.txt");
        LinearLayout volumeCard = settingsCard("Volume",
                volumeOverridden
                        ? "A hand-set tw2-audio-quiet/loud flag overrides this "
                                + "slider until it is removed. 90% is the default level."
                        : "90% is the default level; with audio output on it "
                                + "applies live within about 10 seconds, "
                                + "otherwise on the next boot.");
        TextView volumeLabel = settingsText("Volume  " + volume + "%", 15f,
                Color.rgb(230, 90, 100), true);
        volumeCard.addView(volumeLabel);
        SeekBar volumeBar = new SeekBar(this);
        volumeBar.setMax(100);
        volumeBar.setProgress(volume);
        volumeBar.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar bar, int progress, boolean fromUser) {
                volumeLabel.setText("Volume  " + progress + "%");
            }
            @Override public void onStartTrackingTouch(SeekBar bar) { }
            @Override public void onStopTrackingTouch(SeekBar bar) {
                writeFlagText("tw2-volume.txt", Integer.toString(bar.getProgress()));
                toastIfFlagWriteFailed();
            }
        });
        volumeCard.addView(volumeBar);

        sectionHeader("SYSTEM");
        LinearLayout launcherCard = settingsCard("Launcher",
                "On: Play / Wait-for-compile screen before the game boots. "
                        + "Off: the game boots straight away, as before. "
                        + "Keep it On while testing a custom driver: with "
                        + "it Off, a driver that crashes while opening "
                        + "crashes every launch before this panel can be "
                        + "reached to switch back to Bundled Turnip.");
        addChoiceRow(launcherCard,
                new String[]{"On", "Off"},
                launcherOn() ? 0 : 1,
                index -> getSharedPreferences("tw2_settings", MODE_PRIVATE)
                        .edit().putBoolean("launcher", index == 0).apply());

        LinearLayout cpuCard = settingsCard("CPU optimization",
                "Pins the render thread and its helpers to the big cores, "
                        + "pipeline compile workers to the big cores demoted, "
                        + "and other background work to the small ones. "
                        + "Applies the next time the game starts.");
        addChoiceRow(cpuCard,
                new String[]{"On", "Off"},
                flagPresent("tw2-no-thread-pin.txt") ? 1 : 0,
                index -> setFlag("tw2-no-thread-pin.txt", index == 1));

        LinearLayout gpuCard = settingsCard("GPU tile mode (experimental)",
                "Default keeps Turnip's tile (GMEM) rendering. System memory "
                        + "turns tile binning off: it may smooth this many-pass "
                        + "frame or may be slower. By-region relaxes render-pass "
                        + "dependencies: it may help or may glitch. Try one at a "
                        + "time, restart, compare the same spot; the log's "
                        + "[gpu-sysmem] / [gpu-passes] lines name what ran. "
                        + "Default clears both.");
        addChoiceRow(gpuCard,
                new String[]{"Default", "System memory", "By-region"},
                gpuChoiceIndex(), this::applyGpu);
        if (gpuChoiceIndex() < 0) {
            TextView manualGpu = settingsText(
                    "Hand-set GPU flags are combined (sysmem + by-region, or "
                            + "prefer-sysmem) - tap Default to clear them all.",
                    12f, Color.rgb(230, 90, 100), true);
            manualGpu.setPadding(0, dp(8), 0, 0);
            gpuCard.addView(manualGpu);
        }

        LinearLayout cacheCard = settingsCard("Shader / pipeline cache",
                gameStarted
                        ? "Clearing is only offered before the game boots, "
                                + "so nothing deletes files the renderer is "
                                + "using. Close the game and reopen settings."
                        : "Clearing forces a cold recompile on the next boot "
                                + "(Wait for compile has nothing listed to "
                                + "wait for that first time). Worth trying "
                                + "after switching drivers if the picture "
                                + "glitches.");
        cacheCard.addView(settingsText(cacheStatusText(), 13f,
                Color.rgb(190, 202, 214), false));
        if (!gameStarted) {
            Button clearCache = new Button(this);
            clearCache.setText("Clear shader / pipeline cache");
            clearCache.setAllCaps(false);
            clearCache.setTextColor(Color.rgb(230, 90, 100));
            clearCache.setBackground(roundedBg(Color.rgb(24, 34, 46),
                    Color.rgb(38, 52, 68)));
            clearCache.setMinHeight(dp(52));
            clearCache.setOnClickListener(v ->
                    new AlertDialog.Builder(this)
                            .setTitle("Clear cache?")
                            .setMessage("The shader store, pipeline list and "
                                    + "Vulkan pipeline cache are deleted. "
                                    + "The next boot recompiles from cold "
                                    + "and may stutter or pop in more "
                                    + "until the cache warms up again.")
                            .setPositiveButton("Clear", (dialog, which) -> {
                                int removed = clearShaderCache();
                                logEvent("settings: shader/pipeline cache "
                                        + "cleared (" + removed + " files)");
                                Toast.makeText(this, cacheClearFailed > 0
                                                ? "Cache only partly cleared ("
                                                        + cacheClearFailed
                                                        + " files could not be deleted)"
                                                : removed > 0
                                                ? "Cache cleared - next boot "
                                                        + "recompiles from cold"
                                                : "Nothing to clear",
                                        Toast.LENGTH_LONG).show();
                                refreshSettingsPanel();
                            })
                            .setNegativeButton("Keep", null)
                            .show());
            LinearLayout.LayoutParams clearParams = new LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.MATCH_PARENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT);
            clearParams.topMargin = dp(8);
            cacheCard.addView(clearCache, clearParams);
        }

        LinearLayout driverCard = settingsCard("Drivers",
                "Bundled Turnip is the safe default. Import a custom Turnip .so or .zip "
                        + "(libvulkan_freedreno.so or vulkan.adreno.so inside); it is "
                        + "selected for you, tap any version to switch"
                        + (gameStarted ? " and restart." : "; it applies when you press Play.")
                        + " If a custom driver fails to open cleanly, "
                        + "the bundled Turnip is used automatically; one that opens "
                        + "but crashes while opening or faults in the renderer is NOT auto-replaced (687: "
                        + "no probe instance) - reopen the app and tap Bundled "
                        + "Turnip before Play. The system driver "
                        + "is only the last resort if the bundled one itself fails, "
                        + "and the This boot line then says so. "
                        + "There is no system-driver option here on purpose. "
                        + "Selecting or importing a custom driver turns the "
                        + "launcher back On, so a driver that crashes while "
                        + "opening can always be switched back here.");
        driverCardView = driverCard;
        // One listing per refresh: this used to list every driver root
        // twice on the main thread (unknown-choice check + row loop).
        java.util.List<String> importedVersions = importedDriverVersions();
        String driverChoice = readDriverChoiceRaw();
        String driverStatus;
        try {
            driverStatus = nativeDriverStatus();
        } catch (Throwable t) {
            driverStatus = "unknown";
        }
        // Before Play nothing has loaded a driver yet; the native
        // status is its not-initialised placeholder, not a boot fact.
        driverCard.addView(settingsText(!gameStarted
                        && driverStatus.startsWith("driver not initialised yet")
                        ? "Not booted yet: the selected driver loads when "
                                + "you press Play."
                        : "This boot: " + driverStatus, 13f,
                Color.rgb(190, 202, 214), false));
        if (driverChoice != null && !driverChoice.isEmpty()
                && !"system".equalsIgnoreCase(driverChoice)
                && !"bundled".equalsIgnoreCase(driverChoice)
                && !importedVersions.contains(driverChoice)) {
            TextView unknown = settingsText(
                    "driver.cfg currently says \"" + driverChoice + "\", which is "
                            + "not an imported version below. The native search may "
                            + "still find a stray libvulkan_freedreno.so in the game "
                            + "folder or Download root and load that instead; if none "
                            + "is found the bundled Turnip takes over. Tap Bundled "
                            + "Turnip to clear it.",
                    13f, Color.rgb(230, 90, 100), true);
            unknown.setPadding(0, dp(6), 0, dp(6));
            driverCard.addView(unknown);
        }
        if ("system".equalsIgnoreCase(driverChoice)) {
            // Only reachable if the onCreate migration could not delete or rewrite
            // the file; the native side still treats "system" as bundled, so no
            // tap is needed (on the system driver there would be no UI to tap).
            TextView warn = settingsText(
                    "driver.cfg still says \"system\" (old Driver button) and could "
                            + "not be rewritten; it is migrated to the bundled Turnip "
                            + "automatically, and the system driver is only the last "
                            + "resort if the bundled one itself fails.",
                    13f, Color.rgb(230, 90, 100), true);
            warn.setPadding(0, dp(6), 0, dp(6));
            driverCard.addView(warn);
        }
        addDriverRow(driverCard, "Bundled Turnip (recommended)",
                driverChoice == null || driverChoice.isEmpty()
                        || "bundled".equalsIgnoreCase(driverChoice)
                        || "system".equalsIgnoreCase(driverChoice),
                () -> {
                    File cfg = new File(getFilesDir(), DRIVER_CFG);
                    if (cfg.exists() && !cfg.delete()) {
                        Toast.makeText(this, "Could not save the driver choice",
                                Toast.LENGTH_LONG).show();
                        return;
                    }
                    logEvent("settings: driver = bundled Turnip (driver.cfg removed)");
                    toastDriverSaved();
                }, null);
        for (String version : importedVersions) {
            File lib = importedDriverLibs.get(version);
            String label = version + (lib == null ? ""
                    : String.format(java.util.Locale.US, "  (%.1f MB)", lib.length() / 1048576.0));
            addDriverRow(driverCard, label, version.equals(driverChoice),
                    () -> {
                        if (writeDriverChoice(version)) {
                            boolean launcherFlipped = ensureLauncherOnForCustomDriver();
                            logEvent("settings: driver = " + version
                                    + (gameStarted ? " (restart to apply)"
                                            : " (applies on Play)"));
                            if (launcherFlipped) {
                                Toast.makeText(this,
                                        "Driver saved - launcher turned On so a bad "
                                                + "driver cannot lock you out",
                                        Toast.LENGTH_LONG).show();
                            } else {
                                toastDriverSaved();
                            }
                        } else {
                            Toast.makeText(this, "Could not save the driver choice",
                                    Toast.LENGTH_LONG).show();
                        }
                    },
                    () -> confirmDeleteDriver(version));
        }
        Button importDriver = new Button(this);
        importDriver.setText("Import custom Turnip driver (.so / .zip)");
        importDriver.setAllCaps(false);
        importDriver.setTextColor(Color.WHITE);
        importDriver.setBackground(roundedBg(Color.rgb(190, 40, 55), 0));
        importDriver.setMinHeight(dp(52));
        importDriver.setOnClickListener(v -> {
            Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
            intent.addCategory(Intent.CATEGORY_OPENABLE);
            intent.setType("*/*");
            try {
                startActivityForResult(intent, 4101);
            } catch (Throwable t) {
                Toast.makeText(this, "No file picker available", Toast.LENGTH_LONG).show();
                logEvent("settings: driver import picker failed: " + t);
            }
        });
        LinearLayout.LayoutParams importParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        importParams.topMargin = dp(8);
        driverCard.addView(importDriver, importParams);

        // Reset to the proven baseline in one tap. Presets alone do not
        // clear aspect/GPU/audio/volume/driver, so a persisted experiment
        // (687: 854x400 + aniso off + scene-720 + audio refusal escape)
        // silently became the test baseline. Audio ends OFF with no
        // escape flag written; turn it On above for the sound test.
        LinearLayout resetCard = settingsCard("Reset to baseline",
                "Balanced preset (1920x898, Lanczos-2, aniso 8x, shadows/bloom "
                        + "on, scene Default, Play now) plus aspect 16:9, GPU "
                        + "tile Default, audio Off (no escape flag), volume "
                        + "default, bundled Turnip, launcher On, FPS meter Off. "
                        + "Imported drivers and the shader cache are kept. "
                        + "Hand-set flags in /data/local/tmp and other hand "
                        + "escapes are not removed.");
        Button resetBaseline = new Button(this);
        resetBaseline.setText("Reset all settings to baseline");
        resetBaseline.setAllCaps(false);
        resetBaseline.setTextColor(Color.WHITE);
        resetBaseline.setBackground(roundedBg(Color.rgb(190, 40, 55), 0));
        resetBaseline.setMinHeight(dp(52));
        resetBaseline.setOnClickListener(v -> new AlertDialog.Builder(this)
                .setTitle("Reset to baseline?")
                .setMessage("Every setting above returns to the proven "
                        + "default for the next boot. Imported drivers "
                        + "and the shader cache are kept; hand-set flags "
                        + "in /data/local/tmp are not removed.")
                .setPositiveButton("Reset", (dialog, which) -> {
                    beginSettingsLogBatch();
                    try {
                    applyPreset(3);
                    // 688 hand escapes that would otherwise survive a
                    // "baseline" reset and silently change the test.
                    setFlag("tw2-frames-ahead-0.txt", false);
                    setFlag("tw2-frames-ahead-1.txt", false);
                    setFlag("tw2-no-async-wait-budget.txt", false);
                    // 689 escapes likewise (AO-chain linear, NONE
                    // load/store, host-thread XMA construction).
                    setFlag("tw2-no-ao-chain-linear.txt", false);
                    setFlag("tw2-no-depth-words-none.txt", false);
                    setFlag("tw2-xma-construct-on-register.txt", false);
                    // 690: DRS is opt-in (baseline Off) and the cpu
                    // slices are default-on; Reset clears both shapes.
                    setFlag("tw2-drs.txt", false);
                    setFlag("tw2-no-drs.txt", false);
                    setFlag("tw2-no-callback-resolve-cache.txt", false);
                    setFlag("tw2-no-callback-idle-sleep.txt", false);
                    setFlag("tw2-no-job-help-decay.txt", false);
                    // 691: present no-trim is opt-in, FSR-downscale
                    // restores the old selection, and BC4/R8 BaseMap
                    // gen-mips is default-on; Reset clears all three
                    // so the baseline is whole-picture trim as before,
                    // FSR guard on, and basemap-single gen-mips on.
                    // 693: pump generation guard and held-present
                    // skip are default-on; Reset clears both escapes.
                    setFlag("tw2-audio-no-generation-guard.txt", false);
                    // work694: AllocateContext Setup wait is
                    // default-on; Reset clears its escape.
                    setFlag("tw2-xma-no-alloc-wait.txt", false);
                    // work695: early XMA construction after first
                    // present is default-on; Reset clears its escape.
                    setFlag("tw2-xma-no-early-construct.txt", false);
                    // work696: late-callback resync-to-now is
                    // default-on; Reset clears its escape.
                    setFlag("tw2-audio-legacy-resync.txt", false);
                    setFlag("tw2-no-held-present-skip.txt", false);
                    // work697 movement: Ensure-before-acquire is
                    // default-on; Reset clears its escape.
                    setFlag("tw2-no-ensure-before-acquire.txt", false);
                    // work695 movement: vblank late-wake debt credit
                    // and acquire-slot fix are default-on; Reset
                    // clears both escapes (integrator).
                    setFlag("tw2-no-vblank-debt.txt", false);
                    setFlag("tw2-no-acquire-slot-fix.txt", false);
                    setFlag("tw2-present-no-trim.txt", false);
                    setFlag("tw2-present-fsr-downscale.txt", false);
                    setFlag("tw2-no-gen-mips-basemap-single.txt", false);
                    // work690 audit: known contaminated / forbidden /
                    // boot-breaking hand flags a baseline reset must
                    // not leave behind (no-boot-gate can re-deadlock
                    // boot; alpha-cutout/MSAA must stay opt-in and
                    // off; the rest silently change the test picture
                    // or pacing). Other hand escapes are still kept,
                    // as the card discloses; the boot log's flag
                    // inventory present list is the proof.
                    setFlag("tw2-audio-no-boot-gate.txt", false);
                    // work695 audit: every remaining audio/XMA hand
                    // escape also survives Reset today, so a baseline
                    // Reset -> Audio On test can silently run a
                    // clock-breaking experiment: 60hz runs the guest
                    // dialogue clock at 32% speed, allow-duplicate
                    // halves it, stall-give-up kills it permanently
                    // after a >10 s loading stretch, and the xma-no-*
                    // escapes stub voices (no write replay / no Setup
                    // retry / no pump Setup backstop). Clear them all
                    // so Reset really is the audio baseline; a hand
                    // A/B is re-set after Reset, before Play (flags
                    // are read at launch). /data/local/tmp copies are
                    // still not removed, as the card discloses.
                    setFlag("tw2-audio-60hz.txt", false);
                    setFlag("tw2-audio-allow-duplicate-client.txt", false);
                    setFlag("tw2-audio-hard-clamp.txt", false);
                    setFlag("tw2-audio-no-callback-cache.txt", false);
                    setFlag("tw2-audio-no-client-refcount.txt", false);
                    setFlag("tw2-audio-no-live-volume.txt", false);
                    setFlag("tw2-audio-no-pump-priority.txt", false);
                    setFlag("tw2-audio-no-quantum-floor.txt", false);
                    setFlag("tw2-audio-no-register-log-cadence.txt", false);
                    setFlag("tw2-audio-no-restart.txt", false);
                    setFlag("tw2-audio-no-volume-ramp.txt", false);
                    setFlag("tw2-audio-no-wrapped-cell-reuse.txt", false);
                    setFlag("tw2-audio-on.txt", false);
                    setFlag("tw2-audio-stall-give-up.txt", false);
                    setFlag("tw2-audio-submit-index-guard.txt", false);
                    setFlag("tw2-audio-usage-game.txt", false);
                    setFlag("tw2-xma-no-invalid-context-guard.txt", false);
                    setFlag("tw2-xma-no-pump-setup.txt", false);
                    setFlag("tw2-xma-no-setup-retry.txt", false);
                    setFlag("tw2-xma-no-write-replay.txt", false);
                    setFlag("tw2-no-black-frame-guard.txt", false);
                    setFlag("tw2-no-gen-mips.txt", false);
                    setFlag("tw2-no-light-swap-hold.txt", false);
                    setFlag("tw2-no-light-release.txt", false);
                    setFlag("tw2-no-world-hold.txt", false);
                    setFlag("tw2-frame-pacing.txt", false);
                    setFlag("tw2-no-async-wait.txt", false);
                    setFlag("tw2-census2.txt", false);
                    setFlag("tw2-alpha-cutout.txt", false);
                    setFlag("tw2-msaa-on.txt", false);
                    setFlag("tw2-msaa-4x.txt", false);
                    setFlag("tw2-ao-force-one.txt", false);
                    setFlag("tw2-no-ao-resolve-floor.txt", false);
                    setFlag("tw2-present-poison.txt", false);
                    setFlag("tw2-present-checker.txt", false);
                    setFlag("tw2-present-stretch.txt", false);
                    setFlag("tw2-present-ultrawide.txt", false);
                    applyGpu(0);
                    setFlag("tw2-audio-output.txt", false);
                    setFlag("tw2-xma-on.txt", false);
                    setFlag("tw2-audio-virtual.txt", false);
                    setFlag("tw2-audio-off.txt", false);
                    setFlag("tw2-xma-off.txt", false);
                    setFlag("tw2-audio-no-virtual.txt", false);
                    setFlag("tw2-audio-quiet.txt", false);
                    setFlag("tw2-audio-loud.txt", false);
                    writeFlagText("tw2-volume.txt", null);
                    File cfg = new File(getFilesDir(), DRIVER_CFG);
                    if (cfg.exists() && !cfg.delete()) {
                        Toast.makeText(this, "Could not clear the driver choice",
                                Toast.LENGTH_LONG).show();
                    }
                    getSharedPreferences("tw2_settings", MODE_PRIVATE).edit()
                            .putBoolean("launcher", true)
                            .putBoolean("fps_meter", false).apply();
                    if (fpsOverlay != null) {
                        fpsOverlay.setVisibility(View.GONE);
                    }
                    logEvent("settings: reset to baseline (Balanced + "
                            + "aspect/GPU/audio/volume/driver/launcher/FPS default)");
                    } finally {
                        endSettingsLogBatch("reset");
                    }
                    toastIfFlagWriteFailed();
                    refreshSettingsPanel();
                })
                .setNegativeButton("Keep", null)
                .show());
        resetCard.addView(resetBaseline);

        if (gameStarted) {
            Button restart = new Button(this);
            restart.setText("Restart game to apply");
            restart.setAllCaps(false);
            restart.setTextSize(16f);
            restart.setTextColor(Color.WHITE);
            restart.setMinHeight(dp(56));
            restart.setBackground(roundedBg(Color.rgb(190, 40, 55), 0));
            restart.setOnClickListener(v -> {
                logEvent("restarting to apply settings");
                restartToApplyDriver();
            });
            settingsBody.addView(restart);
        } else {
            TextView playHint = settingsText(
                    "Close this panel and press Play - everything above "
                            + "applies to this boot, no restart needed.",
                    13f, Color.rgb(168, 182, 196), true);
            playHint.setPadding(0, dp(6), 0, dp(6));
            settingsBody.addView(playHint);
        }
        if (settingsScroll != null) {
            if (pendingDriverScroll) {
                pendingDriverScroll = false;
                settingsScroll.post(() -> {
                    if (driverCardView != null) {
                        settingsScroll.scrollTo(0, Math.max(0, driverCardView.getTop() - dp(12)));
                    }
                });
            } else {
                settingsScroll.post(() -> settingsScroll.scrollTo(0, keepScroll));
            }
        }
    }

    // Selecting a custom driver while the launcher is Off is the boot
    // loop with no exit: a driver that crashes while opening kills
    // every launch before this panel can be reached. The launcher card
    // warns about turning it Off by hand, but import auto-selects and
    // a row tap selects - neither may silently arm that trap, so a
    // custom selection turns the launcher back On (toast/log say so).
    // Returns true when it had to flip the preference.
    private boolean ensureLauncherOnForCustomDriver() {
        if (launcherOn()) {
            return false;
        }
        getSharedPreferences("tw2_settings", MODE_PRIVATE)
                .edit().putBoolean("launcher", true).apply();
        logEvent("settings: launcher turned On - custom driver selected");
        return true;
    }

    private void toastDriverSaved() {
        Toast.makeText(this, gameStarted
                ? "Driver saved - restart to apply"
                : "Driver saved - applies when you press Play",
                Toast.LENGTH_SHORT).show();
    }

    private void confirmDeleteDriver(String version) {
        new AlertDialog.Builder(this)
                .setTitle("Delete driver?")
                .setMessage(version + " will be removed. If it is the selected "
                        + "driver, the bundled Turnip takes over.")
                .setPositiveButton("Delete", (dialog, which) -> {
                    Thread worker = new Thread(() -> {
                        deleteImportedDriver(version);
                        hudHandler.post(this::refreshSettingsPanel);
                    }, "tw2-driver-delete");
                    worker.setDaemon(true);
                    worker.start();
                })
                .setNegativeButton("Keep", null)
                .show();
    }


    // ---- Drivers UI -----------------------------------------------------
    // Legacy migration (2026-12-30): driver.cfg saying "system" is a leftover of
    // the old Driver button. On the system driver the screen is black with no
    // UI, so telling the user to tap Bundled Turnip cannot work; the file is
    // removed here, in onCreate before nativeInit, which makes the bundled
    // Turnip the choice. If the delete fails, the file is rewritten as
    // "bundled". If both fail, the native side still treats "system" as
    // bundled, so this method failing can never resurrect the system driver
    // while a working bundled driver exists.
    private void migrateLegacySystemDriverCfg() {
        String choice = readDriverChoiceRaw();
        if (choice == null || !"system".equalsIgnoreCase(choice)) {
            return;
        }
        File cfg = new File(getFilesDir(), DRIVER_CFG);
        if (!cfg.exists() || cfg.delete()) {
            logEvent("driver.cfg: migrated legacy \"system\" -> bundled Turnip "
                    + "(driver.cfg removed)");
            return;
        }
        if (writeDriverChoice("bundled")) {
            logEvent("driver.cfg: migrated legacy \"system\" -> bundled Turnip "
                    + "(driver.cfg rewritten as bundled; delete failed)");
            return;
        }
        logEvent("driver.cfg: legacy \"system\" could not be deleted or rewritten; "
                + "native side treats it as bundled Turnip anyway");
    }

    private String readDriverChoiceRaw() {
        File cfg = new File(getFilesDir(), DRIVER_CFG);
        try (BufferedReader reader = new BufferedReader(new FileReader(cfg))) {
            String line = reader.readLine();
            return line == null ? null : line.trim();
        } catch (IOException ignored) {
            return null;
        }
    }

    // Every root a version folder may sit in: the app's own drivers folder
    // (imports land there) plus drivers/ under each folder the flag search
    // found the game in - a hand-placed driver beside a nested/renamed
    // game folder is listed, selectable and deletable, not invisible.
    private java.util.List<File> driverRoots() {
        java.util.List<File> roots = new java.util.ArrayList<>();
        roots.add(new File(getFilesDir(), "drivers"));
        for (File dir : flagDirs()) {
            File root = new File(dir, "drivers");
            boolean seen = false;
            for (File existing : roots) {
                if (existing.getAbsolutePath().equals(root.getAbsolutePath())) {
                    seen = true;
                    break;
                }
            }
            if (!seen) {
                roots.add(root);
            }
        }
        return roots;
    }

    private File driverLibFile(String version) {
        for (File root : driverRoots()) {
            File candidate = new File(root, version + "/libvulkan_freedreno.so");
            // A directory or empty file with that name is not a driver:
            // native FindDriver already searches past it, so listing it
            // here would checkmark a row that can never load.
            if (candidate.isFile() && candidate.length() > 0) {
                return candidate;
            }
        }
        return null;
    }

    private java.util.List<String> importedDriverVersions() {
        java.util.TreeSet<String> versions = new java.util.TreeSet<>();
        importedDriverLibs.clear();
        java.util.List<File> roots = driverRoots();
        for (File root : roots) {
            File[] children = root.listFiles();
            if (children == null) continue;
            for (File child : children) {
                File lib = new File(child, "libvulkan_freedreno.so");
                if (child.isDirectory() && lib.isFile() && lib.length() > 0) {
                    versions.add(child.getName());
                    // Roots are searched internal-first, the same order
                    // driverLibFile used; first root holding the lib wins.
                    if (!importedDriverLibs.containsKey(child.getName())) {
                        importedDriverLibs.put(child.getName(), lib);
                    }
                }
            }
        }
        return new java.util.ArrayList<>(versions);
    }

    private interface DriverAction {
        void run();
    }

    private void addDriverRow(LinearLayout card, String label, boolean selected,
                              DriverAction select, DriverAction delete) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        Button button = new Button(this);
        button.setText((selected ? "\u2713 " : "") + label
                + (selected ? (gameStarted ? "  (next boot)" : "  (applies on Play)") : ""));
        button.setAllCaps(false);
        button.setTextSize(13f);
        button.setMinHeight(dp(52));
        button.setGravity(Gravity.CENTER_VERTICAL | Gravity.START);
        button.setPadding(dp(14), dp(8), dp(14), dp(8));
        button.setTextColor(selected ? Color.WHITE : Color.rgb(190, 202, 214));
        if (selected) {
            button.setTypeface(button.getTypeface(), android.graphics.Typeface.BOLD);
        }
        button.setBackground(roundedBg(
                selected ? Color.rgb(52, 26, 32) : Color.rgb(24, 34, 46),
                selected ? Color.rgb(230, 90, 100) : Color.rgb(38, 52, 68)));
        button.setOnClickListener(v -> {
            select.run();
            refreshSettingsPanel();
        });
        LinearLayout.LayoutParams selectParams = new LinearLayout.LayoutParams(
                0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f);
        if (delete != null) {
            selectParams.setMarginEnd(dp(8));
        }
        row.addView(button, selectParams);
        if (delete != null) {
            Button deleteButton = new Button(this);
            deleteButton.setText("Delete");
            deleteButton.setAllCaps(false);
            deleteButton.setTextSize(13f);
            deleteButton.setTextColor(Color.rgb(230, 90, 100));
            deleteButton.setMinHeight(dp(52));
            deleteButton.setBackground(roundedBg(Color.rgb(24, 34, 46),
                    Color.rgb(38, 52, 68)));
            deleteButton.setOnClickListener(v -> delete.run());
            row.addView(deleteButton);
        }
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        params.topMargin = dp(6);
        card.addView(row, params);
    }

    private void deleteImportedDriver(String version) {
        // Rows are listed from both driver roots, so delete from both or
        // an external-only driver reappears after refresh. The canonical
        // check keeps a crafted version name ("..") from deleting outside
        // the drivers folder.
        for (File root : driverRoots()) {
            try {
                File dir = new File(root, version);
                String rootPath = root.getCanonicalPath();
                if (dir.getCanonicalPath().startsWith(rootPath + File.separator)) {
                    deleteTree(dir);
                }
            } catch (IOException ignored) {
            }
        }
        if (version.equals(readDriverChoiceRaw())) {
            new File(getFilesDir(), DRIVER_CFG).delete();
        }
        logEvent("settings: imported driver " + version + " deleted");
    }

    // Deletes a driver folder without following symlinks out of it:
    // listFiles() happily recurses through a symlinked directory, so a
    // hand-placed driver folder containing a link to the game folder
    // would delete the game's contents when the driver row is deleted.
    // Only directories whose canonical path stays inside the canonical
    // root are recursed into; a link itself is deleted, its target is not.
    private static void deleteTree(File file) {
        try {
            // Expected path is parent-canonical + own name, NOT the
            // file's own canonical path: for a top-level symlinked
            // driver folder those differ, and using its own canonical
            // path made the link look like a real folder and recursed
            // into the target (e.g. a sibling imported driver).
            File parent = file.getAbsoluteFile().getParentFile();
            String expected = parent == null ? file.getCanonicalPath()
                    : parent.getCanonicalPath() + File.separator + file.getName();
            deleteTreeInside(file, expected);
        } catch (IOException ignored) {
            file.delete();
        }
    }

    // expectedPath is where this entry must canonically live (parent
    // canonical path + its own name). A symlinked directory canonicalises
    // somewhere else, so it is deleted as a link and never recursed into,
    // even when its target is a sibling inside the same drivers root.
    private static void deleteTreeInside(File file, String expectedPath)
            throws IOException {
        String canonical = file.getCanonicalPath();
        if (canonical.equals(expectedPath) && file.isDirectory()) {
            File[] children = file.listFiles();
            if (children != null) {
                for (File child : children) {
                    deleteTreeInside(child,
                            canonical + File.separator + child.getName());
                }
            }
        }
        file.delete();
    }

    private static boolean isArm64Elf(File file) {
        try (InputStream in = new FileInputStream(file)) {
            byte[] head = new byte[20];
            int read = in.read(head);
            return read == 20
                    && head[0] == 0x7f && head[1] == 'E' && head[2] == 'L' && head[3] == 'F'
                    && head[4] == 2  // ELFCLASS64
                    && head[5] == 1  // ELFDATA2LSB: Android arm64 is little-endian
                    && head[16] == 3 && head[17] == 0  // ET_DYN: a shared object, not an executable
                    && (head[18] & 0xff) == 183 && head[19] == 0;  // EM_AARCH64
        } catch (IOException ignored) {
            return false;
        }
    }

    // Copies at most cap bytes; returns bytes copied, or -1 if the source
    // is larger than the cap (the partial file is left for the caller's
    // rejection cleanup to delete).
    private static long copyCapped(InputStream in, File out, long cap)
            throws IOException {
        long total = 0;
        byte[] buffer = new byte[65536];
        try (OutputStream stream = new FileOutputStream(out)) {
            int n;
            while ((n = in.read(buffer)) > 0) {
                total += n;
                if (total > cap) {
                    return -1;
                }
                stream.write(buffer, 0, n);
            }
        }
        return total;
    }

    // Driver import copies/decompresses up to 64 MB; on the main thread
    // (onActivityResult) that is the 684 ANR shape again. It runs on a
    // worker; only toasts and the panel refresh come back to the UI.
    private void toastOnUi(String text) {
        hudHandler.post(() -> Toast.makeText(this, text, Toast.LENGTH_LONG).show());
    }

    private void importDriver(Uri uri) {
        String displayName = "custom-turnip";
        try (Cursor cursor = getContentResolver().query(uri, null, null, null, null)) {
            if (cursor != null && cursor.moveToFirst()) {
                int index = cursor.getColumnIndex(OpenableColumns.DISPLAY_NAME);
                if (index >= 0 && cursor.getString(index) != null) {
                    displayName = cursor.getString(index);
                }
            }
        } catch (Throwable ignored) {
        }
        String base = displayName.replaceAll("(?i)\\.(so|zip)$", "")
                .replaceAll("[^A-Za-z0-9._-]", "-")
                .replaceAll("^[.-]+", "");
        // Reserved names are matched case-insensitively natively, so
        // "System.so"/"Bundled.zip" must not import under that name: the
        // row would checkmark a driver the loader treats as bundled.
        // A very long display name cannot be a folder component
        // (>255 bytes fails mkdirs and the import dies as a generic
        // failure); cap it well below that, then re-check reserved.
        if (base.length() > 64) {
            base = base.substring(0, 64).replaceAll("[.-]+$", "");
        }
        if (base.isEmpty() || ".".equals(base) || "..".equals(base)
                || "system".equalsIgnoreCase(base)
                || "bundled".equalsIgnoreCase(base)) {
            base = "custom-turnip";
        }
        String version = base;
        for (int i = 2; driverLibFile(version) != null
                || new File(getFilesDir(), "drivers/" + version).exists(); i++) {
            version = base + "-" + i;
        }
        File dir = new File(getFilesDir(), "drivers/" + version);
        try {
            String driversPath = new File(getFilesDir(), "drivers").getCanonicalPath();
            if (!dir.getCanonicalPath().startsWith(driversPath + File.separator)) {
                toastOnUi("Import rejected: bad driver name");
                return;
            }
        } catch (IOException e) {
            toastOnUi("Import failed: " + e.getMessage());
            return;
        }
        if (!dir.mkdirs() && !dir.isDirectory()) {
            toastOnUi("Import failed: cannot create driver folder");
            return;
        }
        boolean isZip = displayName.toLowerCase(java.util.Locale.ROOT).endsWith(".zip");
        boolean wroteDriver = false;
        // A Turnip .so is ~13 MB; cap the whole import well above that so
        // a zip bomb or a wrong huge file cannot fill the phone first and
        // be rejected afterwards.
        final long importCap = 64L * 1024L * 1024L;
        long copied = 0;
        try (InputStream in = getContentResolver().openInputStream(uri)) {
            if (in == null) {
                throw new IOException("picker returned no stream");
            }
            if (isZip) {
                ZipInputStream zip = new ZipInputStream(in);
                ZipEntry entry;
                java.util.List<String> soNames = new java.util.ArrayList<>();
                int copiedEntries = 0;
                while ((entry = zip.getNextEntry()) != null) {
                    // Basename only: a zip entry must never escape the folder.
                    // Lower-cased: Turnip zips in the wild carry
                    // vulkan.adreno.so (the adrenotools name), sometimes
                    // upper-case extensions; both are the same driver.
                    String name = new File(entry.getName()).getName()
                            .toLowerCase(java.util.Locale.ROOT);
                    // Versioned dependencies (libdrm.so.2 and kin) are
                    // part of the driver: the native missing-dependency
                    // log tells the user to put exactly that file beside
                    // the driver, so import must not drop it for not
                    // ending in plain .so. Only a plain .so can be the
                    // payload renamed below.
                    boolean versionedSo = name.matches(".*\\.so(\\.[0-9]+)+");
                    if (entry.isDirectory()
                            || !(name.endsWith(".so") || versionedSo
                                    || name.endsWith(".json"))) {
                        continue;
                    }
                    if (++copiedEntries > 256) {
                        throw new IOException("import has too many files");
                    }
                    long n = copyCapped(zip, new File(dir, name), importCap - copied);
                    if (n < 0) {
                        throw new IOException("import exceeds 64 MB cap");
                    }
                    copied += n;
                    // A zip may carry the same entry twice (last copy
                    // wins on disk); counting it twice made the
                    // sole-.so payload rule reject a valid driver.
                    if (name.endsWith(".so") && !soNames.contains(name)) {
                        soNames.add(name);
                    }
                    if ("libvulkan_freedreno.so".equals(name)) {
                        wroteDriver = true;
                    }
                }
                if (!wroteDriver) {
                    // vulkan.adreno.so is the standard Turnip zip payload;
                    // a sole .so is unambiguous too. Anything else stays
                    // rejected rather than guessing among dependencies.
                    String payload = soNames.contains("vulkan.adreno.so")
                            ? "vulkan.adreno.so"
                            : soNames.size() == 1 ? soNames.get(0) : null;
                    if (payload != null && new File(dir, payload)
                            .renameTo(new File(dir, "libvulkan_freedreno.so"))) {
                        wroteDriver = true;
                    }
                }
            } else {
                long n = copyCapped(in, new File(dir, "libvulkan_freedreno.so"),
                        importCap);
                if (n < 0) {
                    throw new IOException("import exceeds 64 MB cap");
                }
                copied = n;
                wroteDriver = true;
            }
        } catch (Throwable t) {
            logEvent("settings: driver import failed: " + t);
        }
        File lib = new File(dir, "libvulkan_freedreno.so");
        if (!wroteDriver || !lib.exists() || lib.length() < 1048576 || !isArm64Elf(lib)) {
            // Only the folder this import just created. deleteImportedDriver
            // would also delete a same-named folder in every external root
            // and clear a pre-existing driver.cfg naming it.
            deleteTree(dir);
            toastOnUi("Import rejected: not an arm64 Turnip driver (.so, or .zip containing "
                    + "libvulkan_freedreno.so)");
            logEvent("settings: driver import rejected (wrote=" + wroteDriver
                    + ", size=" + (lib.exists() ? lib.length() : -1) + ")");
            hudHandler.post(this::refreshSettingsPanel);
            return;
        }
        boolean selected = writeDriverChoice(version);
        boolean launcherFlipped = selected && ensureLauncherOnForCustomDriver();
        toastOnUi("Imported " + version + (selected
                ? (gameStarted ? " and selected - restart to apply"
                        : " and selected - applies when you press Play")
                : " - tap it below to select it")
                + (launcherFlipped
                        ? "; launcher turned On so a bad driver cannot lock you out"
                        : ""));
        logEvent("settings: imported driver " + version + " (" + lib.length()
                + " bytes) from " + displayName
                + (selected ? ", selected" : ", NOT selected (cfg write failed)"));
        hudHandler.post(this::refreshSettingsPanel);
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode == 4101 && resultCode == RESULT_OK && data != null
                && data.getData() != null) {
            if (importingDriver) {
                Toast.makeText(this, "Driver import already running",
                        Toast.LENGTH_SHORT).show();
                return;
            }
            importingDriver = true;
            final Uri picked = data.getData();
            Toast.makeText(this, "Importing driver...", Toast.LENGTH_SHORT).show();
            Thread worker = new Thread(() -> {
                try {
                    importDriver(picked);
                } finally {
                    importingDriver = false;
                }
            }, "tw2-driver-import");
            worker.setDaemon(true);
            worker.start();
        }
    }

    private void checkStoragePermission() {
        // Never launch the Settings screen over a running boot/surface:
        // starting another activity stops this one and a stopped
        // activity loses its surface (683-685 lesson). Every caller is
        // on the main thread and startGame() sets gameStarted
        // synchronously before nativeInit, so this check cannot race a
        // Play tap: either the prompt goes first (pre-boot, launcher
        // still up, Play impossible until return) or boot goes first
        // and the prompt is suppressed for this run.
        if (gameStarted) {
            logEvent("all-files access: prompt suppressed, boot already started");
            return;
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            if (!Environment.isExternalStorageManager()) {
                if (storageAskInFlight) {
                    return;
                }
                storageAskInFlight = true;
                // tw2de (2026-12-11, v88): starting another activity stops this one, and a stopped activity loses its
                // surface. If the runs that die at three seconds are dying because of this line, this is the line that
                // says so.
                logEvent("all-files access NOT granted: starting the Settings screen, which stops this activity");
                try {
                    Intent intent = new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION);
                    intent.setData(Uri.parse("package:" + getPackageName()));
                    startActivity(intent);
                } catch (Exception e) {
                    try {
                        Intent intent = new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION);
                        startActivity(intent);
                    } catch (Exception e2) {
                        logEvent("all-files access: no Settings screen could be opened: " + e2);
                    }
                }
                return;
            }
        }
        logEvent("all-files access granted (SDK " + Build.VERSION.SDK_INT + "): not leaving this activity");
    }

    // tw2de (2026-12-16): the button said "restart the app to apply" and left the restart to him, so a tap wrote
    // driver.cfg while the run kept the driver it booted with: the label said Turnip and the guest was still on the
    // system driver. The switch now restarts the process itself, from an alarm, so the process really goes and comes
    // back instead of being killed from inside its own click.
    private void restartToApplyDriver() {
        try {
            Intent intent = new Intent(this, MainActivity.class);
            intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK);
            int flags = PendingIntent.FLAG_CANCEL_CURRENT;
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
                flags |= PendingIntent.FLAG_IMMUTABLE;
            }
            PendingIntent pending = PendingIntent.getActivity(this, 0, intent, flags);
            android.app.AlarmManager alarm =
                    (android.app.AlarmManager) getSystemService(android.content.Context.ALARM_SERVICE);
            if (alarm != null && pending != null) {
                alarm.set(android.app.AlarmManager.RTC, System.currentTimeMillis() + 400L, pending);
                logEvent("restarting now to apply the driver change");
                android.os.Process.killProcess(android.os.Process.myPid());
                return;
            }
        } catch (Throwable t) {
            logEvent("restart failed: " + t);
        }
        logEvent("restart the app by hand to apply the driver change");
        Toast.makeText(this, "Restart the app by hand to apply",
                Toast.LENGTH_LONG).show();
    }

    // tw2de (2026-12-14, Turnip import): the driver choice lives in one line of a file the native side reads
    // before it touches Vulkan. Nothing here can break a boot: no file, an unreadable file, and the
    // legacy "system" value all mean the bundled Turnip; the system driver is only the last resort
    // if the bundled driver itself fails to load.
    private String readDriverChoice() {
        File cfg = new File(getFilesDir(), DRIVER_CFG);
        try (BufferedReader reader = new BufferedReader(new FileReader(cfg))) {
            String line = reader.readLine();
            if (line != null) {
                line = line.trim();
                if ("turnip".equals(line)) {
                    return "turnip";
                }
            }
        } catch (IOException ignored) {
            // No file yet, or unreadable: the bundled Turnip.
        }
        return "bundled";
    }

    private boolean writeDriverChoice(String choice) {
        if (choice != null && "system".equalsIgnoreCase(choice.trim())) {
            // Never write the legacy trap back: there is no system-driver option.
            logEvent("refused to write \"system\" to " + DRIVER_CFG
                    + " (bundled Turnip is the default)");
            return false;
        }
        File cfg = new File(getFilesDir(), DRIVER_CFG);
        try (FileWriter writer = new FileWriter(cfg, false)) {
            writer.write(choice);
            writer.write("\n");
            return true;
        } catch (IOException e) {
            logEvent("could not write " + DRIVER_CFG + ": " + e.getMessage());
            return false;
        }
    }

    private String driverButtonLabel(String choice) {
        // tw2de (2026-12-23, external Turnip shadowing): no driver.cfg reads as "system" here, but
        // the native side then falls back to the bundled Turnip - the old short-circuit returned
        // "Driver: System" without ever asking, while Turnip was in fact loaded. The native status
        // is consulted first whatever the cfg says; it also starts lowercase ("turnip driver: ..."),
        // which the old startsWith("Turnip") check never matched.
        try {
            String actual = nativeDriverStatus();
            if (actual != null && !actual.isEmpty()
                    && !actual.startsWith("driver not initialised yet")
                    && !actual.startsWith("system driver (no driver.cfg, or it names no driver)")) {
                String lower = actual.toLowerCase(java.util.Locale.ROOT);
                if (lower.startsWith("turnip driver:") || lower.startsWith("turnip:")) {
                    return "Driver: Turnip";
                }
                if (lower.startsWith("system driver")) {
                    return "Driver: System (" + shorten(actual) + ")";
                }
            }
        } catch (Throwable ignored) {
            // Fall through to the probe below.
        }
        if ("system".equalsIgnoreCase(choice) || "bundled".equalsIgnoreCase(choice)) {
            // Legacy "system" is migrated to the bundled Turnip; if the bundled
            // driver had failed, the native status above already said so.
            return "Driver: Turnip (bundled)";
        }
        // Ask the native side, which runs the same search the loader will run at startup, so the label and the
        // boot decision cannot disagree about whether the file is there.
        String probe;
        try {
            probe = nativeDriverProbe(getFilesDir().getAbsolutePath());
        } catch (Throwable t) {
            probe = "probe failed: " + t;
        }
        logEvent("driver probe: " + probe);
        return probe.startsWith("Turnip:") ? "Driver: Turnip" : "Driver: Turnip (no file)";
    }

    // One short line for the button: the native status is a sentence, and the button has room for a few words.
    private static String shorten(String text) {
        if (text == null) {
            return "";
        }
        String one = text.replace('\n', ' ');
        if (one.startsWith("system driver (")) {
            one = one.substring("system driver (".length());
            if (one.endsWith(")")) {
                one = one.substring(0, one.length() - 1);
            }
        }
        return one.length() > 60 ? one.substring(0, 60) + "..." : one;
    }

    private void updateHud() {
        if (!HUD_OVERLAY || hudOverlay == null) {
            return;
        }
        String status = nativeGetStatusReport();
        String logLine = "\nLOG: " + (lastLogTarget.isEmpty() ? fallbackLogPath() : lastLogTarget);
        status = status + logLine;
        hudOverlay.setText(crashTail.isEmpty() ? status : crashTail + "\n" + status);
    }

    // A Java-side crash gets written to the same log before the process goes, so
    // the next launch can show it. Without this a failure before the native code
    // is reached would leave nothing behind at all.
    private void installCrashHandler() {
        final Thread.UncaughtExceptionHandler previous = Thread.getDefaultUncaughtExceptionHandler();
        Thread.setDefaultUncaughtExceptionHandler(new Thread.UncaughtExceptionHandler() {
            @Override
            public void uncaughtException(Thread t, Throwable e) {
                try {
                    FileWriter fw = new FileWriter(new File(getFilesDir(), LOG_NAME), true);
                    fw.write("\n*** JAVA CRASH in " + t.getName() + ": " + e + " ***\n");
                    StringWriter sw = new StringWriter();
                    e.printStackTrace(new PrintWriter(sw));
                    fw.write(sw.toString());
                    fw.write("\n");
                    fw.flush();
                    fw.close();
                } catch (Throwable ignored) {
                    // Nothing useful left to do on this path.
                }
                copyLogToPublic();
                if (previous != null) {
                    previous.uncaughtException(t, e);
                } else {
                    android.os.Process.killProcess(android.os.Process.myPid());
                }
            }
        });
    }

    // What the previous run left behind, shown at the top of the status line on
    // the next launch: the crash marker if it wrote one, otherwise the last
    // lines it managed to log. Either way the screen carries the reason, which
    // matters because this phone has no adb and the file may not be reachable.
    private String lastRunReport(File logFile) {
        if (!logFile.isFile()) {
            return "";
        }
        FileInputStream in = null;
        try {
            long len = logFile.length();
            long from = Math.max(0L, len - 16384L);
            in = new FileInputStream(logFile);
            long skipped = 0;
            while (skipped < from) {
                long n = in.skip(from - skipped);
                if (n <= 0) {
                    break;
                }
                skipped += n;
            }
            byte[] buf = new byte[(int) (len - from)];
            int read = 0;
            while (read < buf.length) {
                int n = in.read(buf, read, buf.length - read);
                if (n <= 0) {
                    break;
                }
                read += n;
            }
            String text = new String(buf, 0, read, "UTF-8");
            int runStart = text.lastIndexOf("===== run start =====");
            String previous = runStart > 0 ? text.substring(0, runStart) : "";
            if (previous.trim().isEmpty()) {
                return "";
            }
            int crash = Math.max(previous.lastIndexOf("*** NATIVE CRASH"),
                                 previous.lastIndexOf("*** JAVA CRASH"));
            if (crash >= 0) {
                return clip("LAST RUN DIED:\n" + previous.substring(crash).trim(), 500);
            }
            String[] lines = previous.trim().split("\n");
            StringBuilder sb = new StringBuilder("LAST RUN TAIL:\n");
            for (int i = Math.max(0, lines.length - 6); i < lines.length; i++) {
                sb.append(lines[i]).append('\n');
            }
            return clip(sb.toString(), 600);
        } catch (Throwable e) {
            return "";
        } finally {
            try {
                if (in != null) {
                    in.close();
                }
            } catch (Throwable ignored) {
            }
        }
    }

    private static String clip(String text, int max) {
        return text.length() <= max ? text : text.substring(0, max);
    }

    // tw2de (2026-12-16): a death the signal handler never saw (a kill, or a fault on a driver thread) leaves its only
    // record in the previous launch's logcat, which the native side writes to the app's private files directory. Copy
    // it next to the log in Download, so the evidence is one small named file he can send.
    private volatile boolean copyingLogcat = false;

    // 685: hudTick runs on the main thread every 2 s; copying the whole
    // previous logcat there synchronously is the same ANR shape as the
    // launcher freeze, just later. Copy on a worker, once at a time.
    private void copyPreviousLogcatAsync() {
        if (copyingLogcat) {
            return;
        }
        copyingLogcat = true;
        Thread worker = new Thread(() -> {
            try {
                copyPreviousLogcat();
            } finally {
                copyingLogcat = false;
            }
        }, "tw2-logcat-copy");
        worker.setDaemon(true);
        worker.start();
    }

    private void copyPreviousLogcat() {
        File src = new File(getFilesDir(), LOGCAT_NAME);
        if (!src.isFile()) {
            return;
        }
        long size = src.length();
        if (size <= 0 || size == lastLogcatCopiedSize) {
            return;
        }
        InputStream in = null;
        OutputStream out = null;
        try {
            in = new FileInputStream(src);
            try {
                out = new FileOutputStream(PUBLIC_LOGCAT, false);
            } catch (Throwable noPublic) {
                File dir = getExternalFilesDir(null);
                if (dir == null) {
                    return;
                }
                out = new FileOutputStream(new File(dir, LOGCAT_NAME), false);
            }
            byte[] buf = new byte[8192];
            int n;
            while ((n = in.read(buf)) > 0) {
                out.write(buf, 0, n);
            }
            out.flush();
            lastLogcatCopiedSize = size;
            logEvent("previous logcat copied to " + PUBLIC_LOGCAT);
        } catch (Throwable ignored) {
        } finally {
            try {
                if (in != null) {
                    in.close();
                }
            } catch (Throwable ignored) {
            }
            try {
                if (out != null) {
                    out.close();
                }
            } catch (Throwable ignored) {
            }
        }
    }

    // Synchronous variant, used once at startup where the file is small and the
    // process may not live long enough to finish an asynchronous copy.
    private void copyLogToPublicNow() {
        File src = new File(getFilesDir(), LOG_NAME);
        if (!src.isFile()) {
            return;
        }
        lastCopiedSize = src.length();
        InputStream in = null;
        OutputStream out = null;
        try {
            in = new FileInputStream(src);
            try {
                out = new FileOutputStream(PUBLIC_LOG, false);
                lastLogTarget = PUBLIC_LOG;
            } catch (Throwable noPublic) {
                out = new FileOutputStream(fallbackLogPath(), false);
                lastLogTarget = fallbackLogPath();
            }
            byte[] buf = new byte[8192];
            int n;
            while ((n = in.read(buf)) > 0) {
                out.write(buf, 0, n);
            }
            out.flush();
            lastCopiedSize = src.length();
        } catch (Throwable ignored) {
            lastCopiedSize = -1;
        } finally {
            try {
                if (in != null) {
                    in.close();
                }
            } catch (Throwable ignored) {
            }
            try {
                if (out != null) {
                    out.close();
                }
            } catch (Throwable ignored) {
            }
        }
    }

    private void copyLogToPublic() {
        if (copying) {
            return;
        }
        // tw2de (2026-12-11, v89): the native side writes the public file line by line, and this copy truncates it
        // first. Two writers on one file is how the v88 log arrived as a tail with its first five minutes gone.
        if (nativeOwnsPublicLog()) {
            lastLogTarget = PUBLIC_LOG;
            return;
        }
        final File src = new File(getFilesDir(), LOG_NAME);
        if (!src.isFile()) {
            return;
        }
        final long size = src.length();
        if (size == lastCopiedSize) {
            return;
        }
        lastCopiedSize = size;
        copying = true;
        new Thread(new Runnable() {
            @Override
            public void run() {
                InputStream in = null;
                OutputStream out = null;
                try {
                    in = new FileInputStream(src);
                    try {
                        out = new FileOutputStream(PUBLIC_LOG, false);
                        lastLogTarget = PUBLIC_LOG;
                    } catch (Throwable noPublic) {
                        out = new FileOutputStream(fallbackLogPath(), false);
                        lastLogTarget = fallbackLogPath();
                    }
                    byte[] buf = new byte[8192];
                    int n;
                    while ((n = in.read(buf)) > 0) {
                        out.write(buf, 0, n);
                    }
                    out.flush();
                } catch (Throwable ignored) {
                    lastCopiedSize = -1;
                } finally {
                    try {
                        if (in != null) {
                            in.close();
                        }
                    } catch (Throwable ignored) {
                    }
                    try {
                        if (out != null) {
                            out.close();
                        }
                    } catch (Throwable ignored) {
                    }
                    copying = false;
                }
            }
        }).start();
    }

    @Override
    protected void onDestroy() {
        logEvent("onDestroy: " + lifecycleState() + "\n" + Log.getStackTraceString(new Throwable()));
        hudHandler.removeCallbacks(hudTick);
        hudHandler.removeCallbacks(fpsTick);
        super.onDestroy();
    }

    @Override
    protected void onStart() {
        super.onStart();
        logEvent("onStart: " + lifecycleState());
    }

    @Override
    protected void onPause() {
        logEvent("onPause: " + lifecycleState());
        super.onPause();
    }

    @Override
    protected void onStop() {
        logEvent("onStop: " + lifecycleState() + "\n" + Log.getStackTraceString(new Throwable()));
        super.onStop();
    }

    @Override
    protected void onResume() {
        super.onResume();
        logEvent("onResume: " + lifecycleState());
        storageAskInFlight = false;
        updateHud();
        if (!gameStarted) {
            // Returning from the all-files-access Settings screen (or a
            // file manager where flags/drivers changed): the cached
            // flag dirs and the launcher status line were computed
            // before the grant and would keep describing the old state.
            flagDirsCache = null;
            Thread refresh = new Thread(() -> {
                final String statusLine = launcherStatusLine();
                hudHandler.post(() -> {
                    if (launcherStatus != null && !gameStarted) {
                        launcherStatus.setText(statusLine);
                    }
                });
            }, "tw2-resume-status");
            refresh.setDaemon(true);
            refresh.start();
        }
    }

    @Override
    public void onBackPressed() {
        // Back in Settings used to exit the app instead of closing the
        // panel (settings are saved per tap, so nothing was lost, but
        // relaunching to press Play is a trap on a phone-only flow).
        if (settingsPanel != null
                && settingsPanel.getVisibility() == View.VISIBLE) {
            settingsPanel.setVisibility(View.GONE);
            refreshLauncherStatusAsync();
            return;
        }
        super.onBackPressed();
    }

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        logEvent("surfaceCreated: " + lifecycleState());
        try {
            boolean granted = Build.VERSION.SDK_INT < Build.VERSION_CODES.R
                    || Environment.isExternalStorageManager();
            nativeSetAllFilesAccess(granted);
        } catch (Throwable ignored) {
        }
        if (!gameStarted) {
            pendingHolder = holder;
            logEvent("surfaceCreated held by launcher until Play");
            return;
        }
        nativeOnSurfaceCreated(holder.getSurface(), null);
        updateHud();
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        logEvent("surfaceChanged: " + width + "x" + height + ", " + lifecycleState());
        updateHud();
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        // tw2de (2026-12-11, v88): the stack here is the whole point of this build. surfaceDestroyed is called by the
        // framework, so the frames above this call name the path that dropped the window: a stop, a destroy, or a
        // relayout that removed the surface.
        logEvent("surfaceDestroyed: " + lifecycleState() + "\n" + Log.getStackTraceString(new Throwable()));
        if (!gameStarted) {
            pendingHolder = null;
            return;
        }
        nativeOnSurfaceDestroyed();
    }

    // tw2de (2026-12-11, v90): the log digest. The v89 run produced 169 MB in a few minutes, almost all of it one
    // access violation repeated about two thousand times a second, and nothing that size can be sent from a phone.
    // This reads whichever log is growing, keeps the first lines of the run verbatim, collapses every repeated line
    // into one line with a count, and writes the result to tw2-digest.log next to the log. It starts at offset zero,
    // so on the first launch of this build it also digests the run that is already sitting on the phone.
    private void startLogDigest() {
        if (digestStarted) {
            return;
        }
        digestStarted = true;
        Thread worker = new Thread(new Runnable() {
            @Override
            public void run() {
                digestLoop();
            }
        }, "tw2-log-digest");
        worker.setDaemon(true);
        worker.start();
    }

    private File digestTarget() {
        File publicDir = new File(PUBLIC_LOG).getParentFile();
        if (publicDir != null && publicDir.isDirectory()) {
            return new File(publicDir, DIGEST_NAME);
        }
        File external = getExternalFilesDir(null);
        File dir = external != null ? external : getFilesDir();
        return new File(dir, DIGEST_NAME);
    }

    // The file to follow: the public one when it can be read, otherwise the app-private one.
    private File digestSource() {
        File pub = new File(PUBLIC_LOG);
        if (pub.isFile() && pub.canRead()) {
            return pub;
        }
        File priv = new File(getFilesDir(), LOG_NAME);
        return priv.isFile() ? priv : null;
    }

    private void digestLoop() {
        long offset = 0;
        java.util.LinkedHashMap<String, Integer> distinct = new java.util.LinkedHashMap<>();
        // tw2de (2026-12-11, v96): the v95 digest came back with zero REXPROOF lines out of 113,175 raw ones. The storm
        // repeats one fault with a different timestamp every time, so keying the map on the whole line made every
        // repeat distinct: 4,000 entries filled, every later line became one placeholder, and the 400 KB cap was spent
        // before the port's own lines were reached. Keys are normalised now, and our own lines are kept separately so
        // no cap can ever drop them again.
        java.util.LinkedHashMap<String, Integer> kept = new java.util.LinkedHashMap<>();
        int keptDropped = 0;
        // tw2de (2026-12-16): the crash report is the one part of a run that must never be lost to the cap - the
        // 23:3x digest had the crash's frames and no header, no thread and no module map, which made the download
        // useless. It is collected separately here, kept whole (up to DIGEST_CRASH_MAX) and written first.
        StringBuilder crash = new StringBuilder();
        boolean inCrash = false;
        int crashTail = 0;
        StringBuilder head = new StringBuilder();
        int headLines = 0;
        // Batch 7 (audit I): the tail section DIGEST_TAIL_LINES always promised. The last
        // distinct lines, in order: the end of a hang is where the answer is. Bounded by
        // DIGEST_TAIL_LINES sanitised lines, cleared with the rest on a new run.
        java.util.LinkedHashMap<String, Integer> tail = new java.util.LinkedHashMap<>();
        StringBuilder partial = new StringBuilder();
        byte[] buffer = new byte[256 * 1024];

        while (true) {
            try {
                File source = digestSource();
                if (source == null) {
                    Thread.sleep(4000);
                    continue;
                }
                long length = source.length();
                // The file was emptied under us, by the roll below or by anything else: start again from the top.
                if (length < offset) {
                    offset = 0;
                    partial.setLength(0);
                    distinct.put("<the raw log was emptied here; the digest continues from its new start>", 1);
                    Thread.sleep(500);
                    continue;
                }
                // A writer holding an offset from before a roll leaves a hole of zeros. Skip it, do not read it.
                if (length - offset > RAW_LOG_HOLE_BYTES) {
                    final long skipped = length - offset;
                    offset = length;
                    distinct.put("<skipped " + skipped + " bytes of a hole left by a writer that kept its old offset>", 1);
                    writeDigest(head, distinct, kept, keptDropped, offset, length, 0, crash, tail);
                    continue;
                }
                if (length <= offset) {
                    Thread.sleep(2000);
                    continue;
                }
                FileInputStream in = new FileInputStream(source);
                long budget = DIGEST_MAX_READ_PER_CYCLE;
                try {
                    in.getChannel().position(offset);
                    int read;
                    while (budget > 0 && (read = in.read(buffer, 0, (int) Math.min(buffer.length, budget))) > 0) {
                        budget -= read;
                        offset += read;
                        partial.append(new String(buffer, 0, read, "UTF-8"));
                        int start = 0;
                        int newline;
                        while ((newline = partial.indexOf("\n", start)) >= 0) {
                            String line = partial.substring(start, newline);
                            start = newline + 1;
                            if (line.contains("*** NATIVE CRASH")) {
                                inCrash = true;
                                crashTail = 0;
                                crash.setLength(0);
                            }
                            if (inCrash) {
                                if (crash.length() < DIGEST_CRASH_MAX) {
                                    crash.append(digestSanitize(line)).append('\n');
                                }
                                // The module map ends the block; the guest context and the HLE lines follow it, so
                                // keep a little past the end marker and then go back to the normal digest.
                                if (line.contains("--- end modules ---")) {
                                    crashTail = 1;
                                } else if (crashTail > 0 && ++crashTail > 60) {
                                    inCrash = false;
                                }
                                continue;
                            }
                            if (isBinaryNoise(line)) {
                                distinct.put("<binary run in the raw log, " + line.length() + " characters>", 1);
                                continue;
                            }
                            // tw2de (2026-12-19): a launch starts a new digest. The raw log is opened in append mode,
                            // so the file carries every launch, and the keep limit was spent on the oldest run in it:
                            // the 18:42 digest came back holding the 12:06 run's give-up lines and none of its own,
                            // which read as "the fix did not take". Clearing here means a digest always describes the
                            // launch that just happened, whatever is older in the file.
                            if (line.contains("===== run start =====")) {
                                kept.clear();
                                distinct.clear();
                                tail.clear();
                                keptDropped = 0;
                                head.setLength(0);
                                headLines = 0;
                            }
                            {
                                String tailKey = digestSanitize(digestKey(line));
                                Integer tailSeen = tail.remove(tailKey);
                                tail.put(tailKey, tailSeen == null ? 1 : tailSeen + 1);
                                while (tail.size() > DIGEST_TAIL_LINES) {
                                    java.util.Iterator<String> it = tail.keySet().iterator();
                                    it.next();
                                    it.remove();
                                }
                            }
                            if (headLines < DIGEST_HEAD_LINES) {
                                head.append(line).append('\n');
                                headLines++;
                            } else if (isDigestEssential(line)) {
                                // The lines a diagnosis is actually read from: counted, not repeated. Each distinct
                                // essential line appears once with the number of times it happened.
                                String key = digestSanitize(digestKey(line));
                                Integer seen = kept.get(key);
                                if (seen == null && kept.size() >= DIGEST_KEEP_LINES) {
                                    keptDropped++;
                                } else {
                                    kept.put(key, seen == null ? 1 : seen + 1);
                                }
                            } else if (distinct.size() < DIGEST_MAX_DISTINCT) {
                                String key = digestKey(line);
                                Integer seen = distinct.get(key);
                                distinct.put(key, seen == null ? 1 : seen + 1);
                            } else {
                                distinct.put("<more lines after the digest filled up>", 1);
                            }
                        }
                        partial.delete(0, start);
                        if (partial.length() > 65536) {
                            partial.setLength(0);
                        }
                    }
                } finally {
                    in.close();
                }
                writeDigest(head, distinct, kept, keptDropped, offset, length, partial.length(), crash, tail);
                // tw2de (2026-12-15): breathe between productive cycles. With no sleep on this path the loop reads up to
                // 8 MB, writes the digest and starts again immediately, so during the boot - when the raw log is growing
                // fastest - this thread was the busiest thing on the phone: the 04:25 log names tw2-log-digest as the
                // hottest thread at t=2s while the guest was at 252% of a core. 200 ms is far below the rate at which
                // the file can grow and takes this thread off the guest's critical path.
                try {
                    Thread.sleep(200);
                } catch (Throwable ignored) {
                }
                // tw2de (2026-12-11, v92): roll the raw log once it passes the limit, so it cannot fill the phone.
                if (length > RAW_LOG_ROLL_BYTES) {
                    try {
                        new FileOutputStream(source, false).close();
                        digestRolls++;
                        distinct.put("<raw log rolled here at " + length + " bytes (roll " + digestRolls
                                + "); the digest keeps what was read before this line>", 1);
                        offset = 0;
                        partial.setLength(0);
                        writeDigest(head, distinct, kept, keptDropped, offset, 0, 0, crash, tail);
                    } catch (Throwable ignored) {
                    }
                }
            } catch (Throwable e) {
                try {
                    Thread.sleep(5000);
                } catch (Throwable ignored) {
                }
            }
        }
    }

    // tw2de (2026-12-11, v98): the v97 digest came back with a single 173 KB "line" of NUL bytes in it, right after the
    // port started its missing-function thread. It is a hole in the raw log, not text, and it ate the whole port-line
    // budget by itself, so every line we actually wanted was dropped. Nothing that arrives here is allowed to be big or
    // binary: control bytes are replaced and a line is cut to DIGEST_MAX_LINE characters before it is kept or counted.
    private static String digestSanitize(String line) {
        StringBuilder sb = null;
        final int n = Math.min(line.length(), DIGEST_MAX_LINE);
        for (int i = 0; i < n; ++i) {
            final char c = line.charAt(i);
            final boolean bad = (c < 0x20 && c != '\t') || c == 0x7f;
            if (bad && sb == null) {
                sb = new StringBuilder(line.substring(0, i));
            }
            if (sb != null) {
                sb.append(bad ? '.' : c);
            }
        }
        if (sb == null) {
            return line.length() > DIGEST_MAX_LINE ? line.substring(0, DIGEST_MAX_LINE) + " ...(cut)" : line;
        }
        if (line.length() > DIGEST_MAX_LINE) {
            sb.append(" ...(cut)");
        }
        return sb.toString();
    }

    // A line that is almost entirely control bytes is a hole in the raw log, not a message. Counting it as a line was
    // what pushed the port's own output out of the digest.
    private static boolean isBinaryNoise(String line) {
        if (line.length() < 8) {
            return false;
        }
        final int n = Math.min(line.length(), 4096);
        int bad = 0;
        for (int i = 0; i < n; ++i) {
            final char c = line.charAt(i);
            if ((c < 0x20 && c != '\t') || c == 0x7f) {
                ++bad;
            }
        }
        return bad * 4 > n;
    }

    // tw2de (2026-12-17): what a diagnosis is actually read from. A line that matches one of these is kept once with
    // its count; everything else in the log only contributes to the repeat counts.
    private static boolean isDigestEssential(String line) {
        // Batch 7 (audit I): per-hash shader lines flood the keep limit on exactly the
        // first run after a translator-tag change, when every shader retranslates. They
        // are counted in the repeat pool instead; the compile-progress milestones
        // ("shader compile progress:") and "Shader store" lines carry the same fact.
        if (line.contains("stored shader") || line.contains("translated at run time")) {
            return false;
        }
        return line.contains("last 5 s:")
                || line.contains("counters live")
                || line.contains("uncompiled call")
                || line.contains("unclassified")
                || line.contains("given up")
                || line.contains("not a registered guest function")
                || line.contains("indirect call")
                || line.contains("[vblank]")
                || line.contains("STACK FAULT")
                || line.contains("[wait] created thread")
                || line.contains("[swap]")
                || line.contains("NATIVE CRASH")
                || line.contains("signal=")
                || line.contains("chain #")
                || line.contains("run start")
                || line.contains("build Dec")
                || line.contains("build Jan")
                || line.contains("build Nov")
                // tw2de (2026-12-17): the renderer's own lines. The 15:00 digest dropped every one of them - the store
                // opening, its shader count, the SPIR-V decode failures, the pipeline work - because none of the
                // patterns above matched, and the engine's output then looked absent when it was only unfiltered.
                || line.contains("Shader store")
                || line.contains("Creating shader")
                || line.contains("shader")
                || line.contains("pipeline")
                || line.contains("Pipeline")
                || line.contains("TW2Probe")
                || line.contains("renderer:")
                || line.contains("device: ")
                // Batch 7 (audit I): every proof line batches 1-6 added. TW2Port: alone
                // re-admits the capped PortLog lines (ps glsl, vs input locations,
                // sampler word, translator tag, texture alpha mask, game gamma,
                // present tally, flag inventory); the rest name the stderr/logcat
                // prefixes PortLog does not carry.
                || line.contains("TW2Port:")
                || line.contains("Witcher2Audio:")
                || line.contains("Witcher2Imp:")
                || line.contains("TW2Device:")
                || line.contains("[descriptor]")
                || line.contains("[ssbo]")
                || line.contains("[input]")
                || line.contains("[xam]")
                || line.contains("[audio]")
                || line.contains("memory report:")
                || line.contains("failed with error code");
    }

    private static boolean isPortLine(String line) {
        return line.contains("REXPROOF") || line.contains("Witcher2Bridge") || line.contains("Witcher2Indirect")
                || line.contains("Witcher2Log") || line.contains("tw2-digest");
    }

    // Everything that makes two copies of the same storm line differ: the wall clock and the writer's thread id.
    private static String digestKey(String line) {
        String out = line;
        if (out.startsWith("[")) {
            int close = out.indexOf("] ");
            if (close > 0 && close < 40) {
                out = out.substring(close + 2);
            }
        }
        int thread = out.indexOf("[t");
        if (thread >= 0 && thread < 12) {
            int close = out.indexOf("] ", thread);
            if (close > 0 && close < thread + 16) {
                out = out.substring(0, thread) + out.substring(close + 2);
            }
        }
        return out;
    }

    private void writeDigest(StringBuilder head, java.util.LinkedHashMap<String, Integer> distinct,
                             java.util.LinkedHashMap<String, Integer> kept, int keptDropped, long offset,
                             long length, int partialChars, StringBuilder crash,
                             java.util.LinkedHashMap<String, Integer> tail) throws Exception {
        File target = digestTarget();
        FileOutputStream out = new FileOutputStream(target, false);
        try {
            StringBuilder text = new StringBuilder(256 * 1024);
            text.append("# tw2 log digest (essentials, and repeat counts instead of lines)\n");
            text.append("# source bytes read: ").append(offset).append(" of ").append(length)
                    .append(", pending partial line: ").append(partialChars).append(" chars\n");
            // tw2de (2026-12-16): the crash report first and whole. Everything below it is what gets cut when the
            // budget runs out, never this.
            if (crash != null && crash.length() > 0) {
                text.append("# the crash report, kept whole:\n");
                text.append(crash);
            }
            text.append("# first ").append(DIGEST_HEAD_LINES).append(" lines of the run, verbatim:\n");
            text.append(head);
            text.append("# the lines a diagnosis is read from, once each with how often they happened:\n");
            // Caps are per-section: the crash block above must not eat the essentials budget.
            final int essentialsStart = text.length();
            for (java.util.Map.Entry<String, Integer> entry : kept.entrySet()) {
                text.append('x').append(entry.getValue()).append(' ').append(entry.getKey()).append('\n');
                if (text.length() - essentialsStart > DIGEST_ESSENTIAL_MAX_BYTES) {
                    text.append("# essentials truncated here\n");
                    break;
                }
            }
            if (keptDropped > 0) {
                text.append("# ").append(keptDropped).append(" more distinct essential lines past the keep limit\n");
            }
            // tw2de (2026-12-17): counts, not lines. The most repeated distinct lines come first with their counts,
            // and the digest says how many it did not list, so the file is a few tens of KB whatever the run did.
            java.util.ArrayList<java.util.Map.Entry<String, Integer>> entries =
                    new java.util.ArrayList<>(distinct.entrySet());
            java.util.Collections.sort(entries, new java.util.Comparator<java.util.Map.Entry<String, Integer>>() {
                @Override
                public int compare(java.util.Map.Entry<String, Integer> a,
                                   java.util.Map.Entry<String, Integer> b) {
                    return b.getValue().compareTo(a.getValue());
                }
            });
            text.append("# ").append(entries.size()).append(" distinct lines in the rest of the log; the most repeated ")
                    .append(Math.min(entries.size(), DIGEST_TOP_REPEATS)).append(" follow, then the count left out:\n");
            int shown = 0;
            for (java.util.Map.Entry<String, Integer> entry : entries) {
                if (shown >= DIGEST_TOP_REPEATS) {
                    break;
                }
                shown++;
                String line = entry.getKey();
                if (line.length() > 400) {
                    line = line.substring(0, 400) + " ...(cut)";
                }
                text.append('x').append(entry.getValue()).append(' ').append(line).append('\n');
                if (text.length() > DIGEST_MAX_BYTES) {
                    break;
                }
            }
            if (entries.size() > shown) {
                text.append("# ").append(entries.size() - shown)
                        .append(" further distinct lines are not listed; the counts above cover the rest of the log\n");
            }
            // Batch 7 (audit I): the tail, last distinct lines in order, inside the same
            // overall bound (DIGEST_MAX_BYTES of body; the crash block above is separate).
            if (tail != null && !tail.isEmpty()) {
                text.append("# the last ").append(tail.size())
                        .append(" distinct lines of the run, in order (the tail):\n");
                for (java.util.Map.Entry<String, Integer> entry : tail.entrySet()) {
                    text.append('x').append(entry.getValue()).append(' ').append(entry.getKey()).append('\n');
                    if (text.length() > DIGEST_MAX_BYTES) {
                        text.append("# tail truncated here\n");
                        break;
                    }
                }
            }
            out.write(text.toString().getBytes("UTF-8"));
            out.flush();
        } finally {
            out.close();
        }
    }
}
