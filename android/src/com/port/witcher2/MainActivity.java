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
import android.os.SystemClock;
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
    // work806: static, not per-activity. A recreated activity (uiMode/
    // fontScale/density are not in configChanges) used to start a
    // second digest loop writing the same digest file.
    private static volatile boolean digestStarted = false;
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
    // work893: true while overlay reports are being dropped because
    // the launcher/settings panel is up (see the overlay callback).
    private boolean padInputGated;
    // work961: volatile - the driver-import worker reads this for
    // its toast wording; a plain field gave it no visibility
    // guarantee for the main thread's write in startGame.
    private volatile boolean gameStarted;
    // work961: when a panel/dialog last hid. The second tap of a
    // double-tap on Close/Play (or a dialog button) is dispatched
    // fresh to whatever is underneath once the panel is GONE - the
    // touch overlay in game, a launcher button pre-boot, a choice
    // row under a dialog. Clicks and non-zero pad reports inside
    // the gate window are dropped; a held finger resumes after it.
    private long panelHiddenAtMs;
    // work965: the newest non-zero pad report dropped by the hide
    // gate. A finger pressed inside the window and then held still
    // produces no further report, so dropping it outright swallowed
    // the press for as long as it was held (the gate comment promised
    // a held finger resumes). It is replayed when the window expires
    // unless a newer report (release = all-zero, a move, a panel-up
    // report) or onPause/openSettingsPanel supersedes it first; a
    // double-tap's second tap is released inside the window, so its
    // zero report clears this and nothing is replayed.
    private boolean pendingPadReport;
    private int pendingPadButtons;
    private float pendingPadLx, pendingPadLy, pendingPadRx, pendingPadRy;
    private float pendingPadLt, pendingPadRt;
    private final Runnable pendingPadReplay = new Runnable() {
        @Override public void run() {
        if (!pendingPadReport) {
            return;
        }
        if (panelHideGateActive()) {
            // Re-armed by a later hide: wait out the new window.
            hudHandler.postDelayed(this,
                    Math.max(1L, panelHiddenAtMs + 300L
                            - SystemClock.uptimeMillis()));
            return;
        }
        pendingPadReport = false;
        boolean panelUp =
                (settingsPanel != null
                        && settingsPanel.getVisibility() == View.VISIBLE)
                || (launcherPanel != null
                        && launcherPanel.getVisibility() == View.VISIBLE);
        if (panelUp) {
            return;
        }
        padInputGated = false;
        try {
            nativeUpdateInput(pendingPadButtons, pendingPadLx, pendingPadLy,
                    pendingPadRx, pendingPadRy, pendingPadLt, pendingPadRt);
        } catch (Throwable ignored) {
        }
        updateHud();
        }
    };
    // work806: the guest boots once per process, but gameStarted is
    // per-activity. An activity recreated while the game runs
    // (uiMode/fontScale/density/locale are not in the manifest's
    // configChanges) showed the launcher over the running guest and
    // Play called nativeInit a second time. Static survives the
    // recreation; onDestroy clears it only when finishing, so a
    // deliberate exit still relaunches through the launcher.
    private static boolean processGameStarted;
    // work882: processGameStarted is cleared on a finishing destroy,
    // but finishing an activity does not kill the process: Android
    // may relaunch into this same process, where the guest/native
    // state from the first boot still lives. Without a separate
    // ever-booted latch that relaunch showed the launcher and Play
    // called nativeInit a second time in one process, breaking the
    // boots-once-per-process invariant above (and offering pre-boot
    // actions - cache clear, driver select - against a live native
    // side). startGame restarts into a fresh process instead; only
    // process death clears this.
    private static boolean processEverBooted;
    // work806: audio flags must be on disk before the process
    // starts (694: toggling Audio On in the launcher and pressing
    // Play in the same process did not apply it). Set when the
    // audio row or Reset changes the audio opt-in state in this
    // process; startGame then restarts once instead of booting,
    // so the next Play is a fresh process with the flags on disk.
    // work869: static, like processGameStarted above - the contract is
    // per-process, but an instance field died with activity recreation
    // (uiMode/fontScale/density/locale, see above) or an exit/relaunch
    // into the same process, and Play then booted the old audio state
    // while the panel showed the new one. Deliberately NOT cleared in
    // onDestroy when finishing: the native caches it guards live for
    // the whole process, so only process death may clear it.
    private static boolean audioChangedThisProcess;
    private SurfaceHolder pendingHolder;
    private LinearLayout settingsBody;
    private ScrollView settingsScroll;
    private Button settingsRestartButton;
    private LinearLayout driverCardView;
    private boolean pendingDriverScroll;
    // work882: static - an import outlives activity recreation, and
    // a per-instance guard let the recreated activity start a
    // second concurrent import into the same version folder.
    private static volatile boolean importingDriver;
    // work961: static like importingDriver. A delete runs on a
    // worker while its row stays tappable: selecting the version
    // being deleted wrote driver.cfg, which the worker then either
    // deleted under the tap (selection silently lost) or had
    // already checked past (cfg naming a deleted driver). Import
    // starting during a delete raced the same folder. One delete
    // at a time, and select/delete/import all refuse while it runs.
    private static volatile boolean deletingDriver;
    // One all-files-access Settings launch at a time (deferredStartup
    // asks pre-boot only; see checkStoragePermission).
    // work882: static, like importingDriver - recreation must not
    // reset the one-Settings-launch-at-a-time guard.
    private static boolean storageAskInFlight;
    private boolean flagWriteFailed;
    private int cacheClearFailed;
    private volatile File[] flagDirsCache;
    private volatile long flagDirsCacheMs;
    // 695: one flag-presence snapshot per settings panel session
    // (main thread only; see refreshSettingsPanel, work806). Null
    // while the panel is closed, so every other caller still reads
    // storage directly.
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
    // work923: launcher status computations run on three different
    // workers (deferred startup, settings close, onResume) with no
    // ordering: a slow FUSE scan started before a settings change
    // could finish after the close-refresh and overwrite the fresh
    // line with the stale one. Latest-started computation wins.
    private final java.util.concurrent.atomic.AtomicInteger
            launcherStatusGen = new java.util.concurrent.atomic.AtomicInteger();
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

    private static boolean appendTo(File file, String text) {
        FileWriter writer = null;
        try {
            writer = new FileWriter(file, true);
            writer.write(text);
            writer.flush();
            return true;
        } catch (Throwable ignored) {
            return false;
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
    // work882: static - the copy guards/sizes guard process-wide
    // files (PUBLIC_LOG/PUBLIC_LOGCAT); per-instance copies let a
    // recreated activity truncate-copy the same file concurrently
    // with the previous instance's worker.
    private static volatile long lastCopiedSize = -1;
    private static volatile long lastLogcatCopiedSize = -1;
    private static volatile long lastLogcatCopiedMtime = -1;  // work965
    // Atomic: copyLogToPublicNowAsync claims it on the deferred
    // thread, copyLogToPublic on main/crash threads - a volatile
    // check-then-set let both claim it and truncate-copy at once.
    private static final java.util.concurrent.atomic.AtomicBoolean copying =
            new java.util.concurrent.atomic.AtomicBoolean(false);
    // work923: a copy claimed before Play must not keep writing after
    // nativeInit opens PUBLIC_LOG in append mode: the copy writes at
    // its own offset and overwrites the native banner/early lines it
    // races. startGame bumps this generation and waits (bounded) for
    // the claim to clear; copy loops abort on a generation change or
    // on native ownership appearing mid-copy. Copies claimed after
    // boot (native never opened the public file) capture the new
    // generation and still publish the private log.
    private static volatile int logCopyGeneration;
    private static boolean crashHandlerInstalled;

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
                // work893: the panels consume NEW touches (work882
                // setClickable), but Android keeps delivering MOVE/UP
                // for a pointer already down on the overlay to the
                // overlay even after a panel is brought to front. A
                // stick/button finger held while Settings opens (the
                // other finger taps Settings) therefore kept driving
                // the guest under the panel. Gate reports while either
                // panel is up: zero the pad once, drop the rest. The
                // first report after the panel closes forwards again,
                // so a finger still held resumes from its real state.
                boolean panelUp =
                        (settingsPanel != null
                                && settingsPanel.getVisibility() == View.VISIBLE)
                        || (launcherPanel != null
                                && launcherPanel.getVisibility() == View.VISIBLE);
                if (panelUp) {
                    pendingPadReport = false;
                    if (!padInputGated) {
                        padInputGated = true;
                        nativeUpdateInput(0, 0f, 0f, 0f, 0f, 0f, 0f);
                    }
                    return;
                }
                // work961: second half of a double-tap on Close/Play
                // lands here once the panel is GONE; drop non-zero
                // reports briefly (see panelHiddenAtMs).
                if (panelHideGateActive()
                        && (buttons != 0 || lx != 0f || ly != 0f
                                || rx != 0f || ry != 0f
                                || lt != 0f || rt != 0f)) {
                    if (!padInputGated) {
                        padInputGated = true;
                        nativeUpdateInput(0, 0f, 0f, 0f, 0f, 0f, 0f);
                    }
                    // work965: keep the newest gated state for replay
                    // at window expiry (see pendingPadReport).
                    pendingPadReport = true;
                    pendingPadButtons = buttons;
                    pendingPadLx = lx;
                    pendingPadLy = ly;
                    pendingPadRx = rx;
                    pendingPadRy = ry;
                    pendingPadLt = lt;
                    pendingPadRt = rt;
                    hudHandler.removeCallbacks(pendingPadReplay);
                    hudHandler.postDelayed(pendingPadReplay,
                            Math.max(1L, panelHiddenAtMs + 300L
                                    - SystemClock.uptimeMillis()));
                    return;
                }
                pendingPadReport = false;
                padInputGated = false;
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
        settingsButton.setOnClickListener(v -> {
            // work965: same double-tap fall-through as the other
            // gated clicks (second tap after Close/Play/dialog).
            if (!panelHideGateActive()) {
                openSettingsPanel();
            }
        });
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
        // work806: a custom driver may only boot through the
        // launcher. ensureLauncherOnForCustomDriver covers selecting
        // or importing one, but the Launcher row could be turned Off
        // afterwards, and a hand-written driver.cfg never went
        // through either path: both auto-booted a possibly-crashing
        // custom driver with no panel reachable to switch back.
        // Force the launcher (and persist it) whenever driver.cfg
        // names a custom driver, unless the game already booted in
        // this process (recreated activity over a running guest).
        boolean customDriver = customDriverSelected();
        boolean launcher = !processGameStarted
                && (launcherOn() || customDriver);
        if (customDriver && !launcherOn() && !processGameStarted) {
            getSharedPreferences("tw2_settings", MODE_PRIVATE)
                    .edit().putBoolean("launcher", true).commit();
            logEvent("launcher: forced On - custom driver selected "
                    + "in driver.cfg");
        }
        if (processGameStarted) {
            gameStarted = true;
            logEvent("launcher: activity recreated over a running "
                    + "guest; not booting again");
        }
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
        final int statusGen = launcherStatusGen.incrementAndGet();
        final String statusLine = launcherStatusLine();
        hudHandler.post(() -> {
            if (launcherStatus != null
                    && statusGen == launcherStatusGen.get()) {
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
        if (!copying.compareAndSet(false, true)) {
            return;
        }
        final int generation = logCopyGeneration;
        Thread worker = new Thread(() -> {
            try {
                copyLogToPublicNow(generation);
            } finally {
                copying.set(false);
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

    // work806: driver.cfg names an imported/custom driver (anything
    // but empty, the bundled default, or the legacy "system" value
    // that migrates to bundled). Such a choice may only boot
    // through the launcher; see onCreate and the Launcher row.
    private boolean customDriverSelected() {
        String choice = readDriverChoiceRaw();
        return choice != null && !choice.isEmpty()
                && !"bundled".equalsIgnoreCase(choice)
                && !"system".equalsIgnoreCase(choice);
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
        // work961: a double-tap on Settings Close can land its
        // second tap on Play/Wait underneath (see panelHiddenAtMs).
        button.setOnClickListener(v -> {
            if (!panelHideGateActive()) {
                click.onClick(v);
            }
        });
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
        // work806: guest scene-size flags are proven dead in this
        // image (targets stay 1280x672); never present one as the
        // effective scene size in the status line.
        if (sceneChoiceIndex() != 0) {
            line += "  \u00b7  dead scene flag";
        }
        int gpu = gpuChoiceIndex();
        if (gpu == 1) {
            line += "  \u00b7  GPU sysmem";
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
        // work961: closing Settings in game spawned a FUSE status
        // scan for a launcher that cannot reappear this process.
        if (launcherStatus == null || gameStarted) {
            return;
        }
        final int statusGen = launcherStatusGen.incrementAndGet();
        Thread worker = new Thread(() -> {
            final String line = launcherStatusLine();
            hudHandler.post(() -> {
                if (launcherStatus != null
                        && statusGen == launcherStatusGen.get()) {
                    launcherStatus.setText(line);
                }
            });
        }, "tw2-launcher-status");
        worker.setDaemon(true);
        worker.start();
    }

    private void armPanelHideGate() {
        // work965: monotonic, not wall clock. A backward wall-clock
        // step (NTP/manual) made the difference negative, i.e. < 300,
        // for the whole step: every non-zero pad report and gated
        // click was dropped until the clock caught up.
        panelHiddenAtMs = SystemClock.uptimeMillis();
    }

    private boolean panelHideGateActive() {
        return SystemClock.uptimeMillis() - panelHiddenAtMs < 300;
    }

    private FrameLayout buildLauncherPanel() {
        FrameLayout panel = new FrameLayout(this);
        GradientDrawable hero = new GradientDrawable(
                GradientDrawable.Orientation.TOP_BOTTOM,
                new int[]{Color.rgb(34, 20, 24), Color.rgb(8, 12, 17)});
        panel.setBackground(hero);
        // work882: consume touches the scroll/buttons do not, so
        // they cannot fall through to the TouchOverlayView below
        // this panel in the root FrameLayout and inject game input.
        panel.setClickable(true);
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
        // work806: audio opt-in changed in this process (audio row
        // or Reset). The flags are on disk now, but this process
        // started before they were, so booting here would run the
        // old audio state while the panel shows the new one.
        // Restart once; the relaunched process shows the launcher
        // with the flags already on disk and Play boots for real.
        if (audioChangedThisProcess || processEverBooted) {
            // processEverBooted here means a finishing exit relaunched
            // into the same process (recreation over a running guest
            // set gameStarted in onCreate and returned above): the
            // native side already booted once in this process, so
            // boot again only in a fresh one.
            logEvent("launcher: "
                    + (audioChangedThisProcess
                            ? "audio changed in this process"
                            : "guest already booted in this process")
                    + "; restarting so the flags are on disk before "
                    + "the process starts, then Play again");
            Toast.makeText(this,
                    (audioChangedThisProcess
                            ? "Audio changed - restarting so it applies. "
                            : "Restarting for a clean boot. ")
                            + "Press Play again after the restart.",
                    Toast.LENGTH_LONG).show();
            restartToApplyDriver();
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
        processGameStarted = true;
        processEverBooted = true;
        if (waitForCompile != null) {
            boolean compileSaved = setFlag("tw2-compile-wait.txt", waitForCompile);
            compileSaved = setFlag("tw2-sync-pipelines.txt", false) && compileSaved;
            if (!compileSaved) {
                // work961: boot proceeds (696: never gate boot on
                // storage), but the generic "could not save" toast
                // hid that this boot runs the PREVIOUS compile
                // mode: Wait tapped could boot with no wait, and
                // Play now could still sit in the 180 s wait.
                flagWriteFailed = false;
                Toast.makeText(this,
                        "Could not save the compile choice - starting "
                                + "with the previous compile setting. "
                                + "Grant all-files access to change it.",
                        Toast.LENGTH_LONG).show();
                logEvent("launcher: compile choice (waitForCompile="
                        + waitForCompile + ") could not be saved; "
                        + "booting with the previous compile flags");
            } else {
                toastIfFlagWriteFailed();
            }
        }
        logEvent("launcher: starting game (waitForCompile=" + waitForCompile + ")");
        // work923: stop any pre-boot log copy before the native side
        // opens PUBLIC_LOG (see logCopyGeneration). The wait is
        // bounded so a copy stuck in a FUSE write cannot hang Play;
        // such a worker still aborts at its next chunk check.
        logCopyGeneration++;
        for (int i = 0; i < 200 && copying.get(); i++) {
            try {
                Thread.sleep(5);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                break;
            }
        }
        // Belt to onCreate's braces: idempotent, and covers a driver.cfg written
        // after onCreate. Must stay immediately before nativeInit reads the file.
        migrateLegacySystemDriverCfg();
        nativeInit(getFilesDir().getAbsolutePath());
        if (launcherPanel != null) {
            launcherPanel.setVisibility(View.GONE);
            armPanelHideGate();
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

    // work965: flag/driver.cfg values are one short line, but
    // BufferedReader.readLine() allocated a whole line however large:
    // a huge or corrupt value file beside the game was read unbounded
    // on the main thread (panel refresh / onCreate migration), while
    // the native flag read is capped. Read a bounded prefix only.
    private static String readSmallTextFile(File f, int cap)
            throws IOException {
        try (InputStream in = new FileInputStream(f)) {
            byte[] buf = new byte[cap];
            int total = 0;
            int n;
            while (total < cap && (n = in.read(buf, total, cap - total)) > 0) {
                total += n;
            }
            return new String(buf, 0, total, "UTF-8");
        }
    }

    private String readFlagTextUncached(String name) {
        // Beside the game first, matching TW2_FlagFileRead.
        File[] dirs = flagDirs();
        for (int i = dirs.length - 1; i >= 0; i--) {
            File f = new File(dirs[i], name);
            try {
                // work893: a blank first line returned "" and shadowed a
                // real value in the next dir (and a value on a later line
                // of this file, which the native whole-file read parses).
                // Skip blank lines; an all-blank file falls through like
                // the empty file work806 already handled.
                for (String line : readSmallTextFile(f, 8192).split("\n")) {
                    if (!line.trim().isEmpty()) {
                        return line.trim();
                    }
                }
            } catch (IOException ignored) {
            }
        }
        return null;
    }

    private boolean setFlag(String name, boolean on) {
        return writeFlagText(name, on ? "" : null);
    }

    // work923: a value file (swapchain cap, volume, driver.cfg) written
    // by truncating it in place leaves an empty or partial value if the
    // process dies mid-write; the empty copy then falls through to a
    // stale copy in the next dir (or the default) while the panel had
    // already claimed the new value. Write a sibling temp file and
    // rename it over the target instead, so readers only ever see the
    // whole old value or the whole new one. Rename over an existing
    // file is not guaranteed on every FUSE mount, so a failed rename
    // falls back to the old direct write rather than failing the tap.
    // The temp name is not a flag name, so a leftover from a crash is
    // inert and the next write overwrites it.
    private static void writeTextFileAtomic(File target, String text)
            throws IOException {
        String name = target.getName();
        String tmpName = name.endsWith(".txt")
                ? name.substring(0, name.length() - 4) + ".tmp"
                : name + ".tmp";
        File tmp = new File(target.getParentFile(), tmpName);
        try (FileWriter writer = new FileWriter(tmp, false)) {
            writer.write(text);
            if (!text.isEmpty() && !text.endsWith("\n")) {
                writer.write("\n");
            }
        }
        if (tmp.renameTo(target)) {
            return;
        }
        try (FileWriter writer = new FileWriter(target, false)) {
            writer.write(text);
            if (!text.isEmpty() && !text.endsWith("\n")) {
                writer.write("\n");
            }
        } finally {
            tmp.delete();
        }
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
                } else if (text.isEmpty()) {
                    // Boolean flag: presence is the whole value, so
                    // creating/truncating the empty file is already
                    // atomic enough; no temp file needed.
                    try (FileWriter writer = new FileWriter(f, false)) {
                        // empty on purpose
                    }
                } else {
                    writeTextFileAtomic(f, text);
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
        // A write during a panel session must not leave the
        // snapshot stale. work806: on success the new state is
        // known exactly (every existing flag dir took the change),
        // so record it instead of removing the entry and paying a
        // FUSE re-stat of the same name on the refresh that follows
        // every tap. On failure the state is unknown: drop the
        // entry so the next read stats storage again.
        if (flagSnapshot != null && onMainThread()) {
            if (ok) {
                flagSnapshot.put(name, text != null);
            } else {
                flagSnapshot.remove(name);
            }
        }
        if (flagTextSnapshot != null && onMainThread()) {
            if (ok && text != null && !text.isEmpty()) {
                flagTextSnapshot.put(name, text);
            } else {
                // work893: "" (boolean flag on) is not a text value: the
                // uncached read falls through an empty file to the next
                // dir / null, so caching "" made the panel disagree with
                // storage for the rest of the session.
                flagTextSnapshot.remove(name);
            }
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
        // work961: a presents counter that went backwards (reset)
        // displayed a negative FPS; rebase and show -- instead.
        if (presents >= 0 && fpsLastPresents >= 0
                && presents >= fpsLastPresents && now > fpsLastMs) {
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
        // work882: same fall-through as the launcher panel - the
        // sticky header's gaps (title/padding between Restart and
        // Close) are not clickable, so a tap/drag there reached
        // the TouchOverlayView under this panel and moved the pad
        // while Settings was open over the game.
        panel.setClickable(true);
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
            if (panelHideGateActive()) {
                return;
            }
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
            if (panelHideGateActive()) {
                return;
            }
            settingsPanel.setVisibility(View.GONE);
            armPanelHideGate();
            clearFlagSnapshot();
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
        clearFlagSnapshot();
        refreshSettingsPanel();
        if (!toDrivers && settingsScroll != null) {
            settingsScroll.post(() -> settingsScroll.scrollTo(0, 0));
        }
        settingsPanel.setVisibility(View.VISIBLE);
        settingsPanel.bringToFront();
        // work893: clear the pad now, not on the next overlay report:
        // a held finger that does not move produces no MOVE, so the
        // callback gate alone would leave its stick/buttons latched
        // into the guest for as long as Settings stays open.
        padInputGated = true;
        pendingPadReport = false;
        hudHandler.removeCallbacks(pendingPadReplay);
        try {
            nativeUpdateInput(0, 0f, 0f, 0f, 0f, 0f, 0f);
        } catch (Throwable ignored) {
        }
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
                // work961: double-tap through a dismissed dialog.
                if (panelHideGateActive()) {
                    return;
                }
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
                    if (panelHideGateActive()) {
                        return;
                    }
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

    // work806: hand-set texture escapes beyond the three gen-mips
    // escapes applyPreset already cleared. A preset tap claims
    // texture detail, so these must return to default with it and
    // must read as Custom while present; Reset clears them too.
    private static final String[] TEXTURE_ESCAPES_806 = {
        "tw2-no-gen-mips.txt", "tw2-no-gen-mips-normal.txt",
        "tw2-no-gen-mips-bc2.txt", "tw2-no-gen-mips-small.txt",
        "tw2-no-gen-mips-large.txt", "tw2-no-gen-mips-clamp256.txt",
        "tw2-no-gen-mips-strip.txt", "tw2-no-gen-mips-deep.txt",
        "tw2-no-gen-mips-fast.txt", "tw2-no-gen-mips-linear.txt",
        "tw2-no-gen-mips-npot.txt", "tw2-no-gen-mips-point-guard.txt",
        "tw2-no-gen-mips-basemap.txt", "tw2-no-basemap-lod-open.txt",
        "tw2-no-mip-lod-open.txt",
        // work961: the two gen-mips escapes this list missed -
        // wide (textures.cpp no_wide_gen gates the post-654
        // widenings) and cap-guard (work872 sampler cap) are
        // default-on texture levers like the rest, so a hand-set
        // one must warn on the texture card, read Custom, and
        // clear on a preset tap / Reset instead of surviving all
        // three silently.
        "tw2-no-gen-mips-wide.txt", "tw2-no-gen-mips-cap-guard.txt",
        // work999: bc3_chain deep-cap escape, same rule as above.
        "tw2-no-gen-mips-bc3-deep.txt",
        // work1017c: bc3 strip-lift escape, same rule as above.
        "tw2-no-gen-mips-bc3-strip.txt",
    };

    private boolean anyTextureEscape806() {
        for (String name : TEXTURE_ESCAPES_806) {
            if (flagPresent(name)) return true;
        }
        return false;
    }

    private void clearTextureEscapes806() {
        for (String name : TEXTURE_ESCAPES_806) {
            setFlag(name, false);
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
        // work700 alpha-spec func7: default-on; preset returns to default.
        setFlag("tw2-no-alpha-spec-vulkan.txt", false);
        setFlag("tw2-present-fsr1.txt", false);
        setFlag("tw2-no-present-fsr1.txt", false);
        setFlag("tw2-present-rcas.txt", false);
        setFlag("tw2-no-present-rcas.txt", false);
        setFlag("tw2-rcas-soft.txt", false);
        setFlag("tw2-rcas-sharp.txt", false);
        setFlag("tw2-no-thread-pin.txt", false);
        // work882: prebuild-worker placement/count escapes are live
        // (tw2de_renut_tuning.cpp) and contradict the preset/CPU
        // cards' big-core worker claim; a preset returns them too.
        setFlag("tw2-prebuild-workers-little.txt", false);
        setFlag("tw2-prebuild-workers-2.txt", false);
        setFlag("tw2-prebuild-workers-4.txt", false);
        // work701 EDRAM clear-alias census (log-only): default-on; preset returns to default.
        setFlag("tw2-no-edram-clear-census.txt", false);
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
        setFlag("tw2-no-fxaa.txt", false);  // work872: preset = baseline FXAA on
        // 690/691 additions a preset tap must also return to default
        // (Reset already clears them; presets claim scene/filter/
        // texture, so DRS/no-trim/FSR-downscale/basemap escape
        // surviving a preset tap made the checkmark lie).
        setFlag("tw2-drs.txt", false);
        setFlag("tw2-no-drs.txt", false);
        setFlag("tw2-present-no-trim.txt", false);
        setFlag("tw2-present-fsr-downscale.txt", false);
        setFlag("tw2-no-gen-mips-basemap-single.txt", false);
        setFlag("tw2-no-gen-mips-bc3-chain.txt", false);
        // work733: semantic gen-mips admission is default-on; a
        // preset tap returns it to default like basemap-single.
        setFlag("tw2-no-gen-mips-semantic.txt", false);
        clearTextureEscapes806();
        // work806: diagnostic present overlays override the preset's
        // picture; a preset tap returns to the real picture (Reset
        // already cleared both).
        setFlag("tw2-present-poison.txt", false);
        setFlag("tw2-present-checker.txt", false);
        applyScene(0);
        logEvent("settings: preset " + preset + " applied (restart to take effect)");
    }

    private int currentPreset() {
        String buffer = bufferChoice();
        boolean anisoOff = flagPresent("tw2-no-aniso-floor.txt");
        boolean sync = flagPresent("tw2-sync-pipelines.txt")
                || flagPresent("tw2-compile-wait.txt")
                || flagPresent("tw2-no-alpha-spec-vulkan.txt");
        boolean lanczos = !flagPresent("tw2-no-present-lanczos.txt")
                && !(flagPresent("tw2-present-fsr1.txt")
                        && !flagPresent("tw2-no-present-fsr1.txt"))
                && !(flagPresent("tw2-present-rcas.txt")
                        && !flagPresent("tw2-no-present-rcas.txt")
                        && !flagPresent("tw2-no-present-fsr1.txt"));
        // work923: tw2-no-edram-clear-census.txt is log-only and
        // tw2-lighting-linear.txt is a proven native no-op (draw.cpp);
        // counting either here checkmarked Custom over a picture that
        // is exactly the preset. applyPreset still clears both.
        boolean pin = !flagPresent("tw2-no-thread-pin.txt")
                && !flagPresent("tw2-prebuild-workers-little.txt")
                && !flagPresent("tw2-prebuild-workers-2.txt")
                && !flagPresent("tw2-prebuild-workers-4.txt");
        // work961: RCAS strength is not counted here. While RCAS
        // is engaged lanczos above is already false (Custom); while
        // it is not, soft/sharp do nothing (the RCAS card says so),
        // so counting them checkmarked Custom over a picture that
        // is exactly the preset. applyPreset still clears both.
        // Likewise aniso-16x / no-aniso-8x only act inside the
        // aniso floor (textures.cpp): with the floor off
        // (Minimum/Low) both are inert and must not force Custom.
        boolean textureAb = (!anisoOff && (flagPresent("tw2-aniso-16x.txt")
                || flagPresent("tw2-no-aniso-8x.txt")))
                || flagPresent("tw2-mip-bias-plus.txt")
                || flagPresent("tw2-no-lighting-linear.txt")
                || flagPresent("tw2-no-ao-chain-linear.txt")
                // work882: applyPreset clears the FXAA-off escape
                // (live in draw.cpp); without this a hand-set
                // tw2-no-fxaa.txt still checkmarked a preset.
                || flagPresent("tw2-no-fxaa.txt");
        boolean presetExtra = (flagPresent("tw2-drs.txt")
                        && !flagPresent("tw2-no-drs.txt"))
                || flagPresent("tw2-present-no-trim.txt")
                || flagPresent("tw2-present-fsr-downscale.txt")
                || flagPresent("tw2-no-gen-mips-basemap-single.txt")
                || flagPresent("tw2-no-gen-mips-bc3-chain.txt")
                || flagPresent("tw2-no-gen-mips-semantic.txt")
                || flagPresent("tw2-present-poison.txt")
                || flagPresent("tw2-present-checker.txt")
                || anyTextureEscape806();
        if (!lanczos || !pin || textureAb || presetExtra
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

    // GPU tile mode: 0 = Default (Turnip GMEM tiling), 1 = system
    // memory (tw2-gpu-sysmem.txt). work882: there is no By-region
    // choice any more - by-region subpass dependencies are default
    // ON natively (plume_vulkan.cpp Tw2ByRegionOn, work733) and the
    // old tw2-gpu-by-region.txt opt-in is superseded/harmless, so
    // offering it as a choice and Default as its opposite was fake:
    // neither tap changed anything. The live escape is
    // tw2-no-by-region733.txt; while it is present (and sysmem is
    // not chosen) this reads -1/custom, and tapping Default clears
    // it along with every gpu-* flag. tw2-no-gpu-sysmem.txt escape
    // wins over sysmem; the softer tw2-gpu-prefer-sysmem.txt reads
    // as -1/custom.
    private int gpuChoiceIndex() {
        if (flagPresent("tw2-gpu-prefer-sysmem.txt")) {
            return -1;
        }
        if (flagPresent("tw2-gpu-sysmem.txt")
                && !flagPresent("tw2-no-gpu-sysmem.txt")) return 1;
        if (flagPresent("tw2-no-by-region733.txt")) {
            return -1;
        }
        return 0;
    }

    private void applyGpu(int index) {
        setFlag("tw2-gpu-sysmem.txt", index == 1);
        setFlag("tw2-gpu-by-region.txt", false);
        setFlag("tw2-gpu-prefer-sysmem.txt", false);
        setFlag("tw2-no-gpu-sysmem.txt", false);
        if (index == 0) {
            setFlag("tw2-no-by-region733.txt", false);
        }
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
    // work806: the snapshot now lives for the whole panel session,
    // not one refresh. Every choice tap ends in
    // refreshSettingsPanel(), and recreating the maps there meant
    // every tap re-statted all ~49 distinct flag names in up to
    // three FUSE folders on the main thread (the 684 freeze shape,
    // smaller, on every tap). Writes record their new state in the
    // snapshot (writeFlagText), so a tap's refresh stats nothing it
    // already knows. The snapshot is cleared when the panel opens
    // (fresh scan once), when it closes, and onResume (hand-set
    // flags may have changed while away), so it can never describe
    // state older than the panel session.
    private void clearFlagSnapshot() {
        flagSnapshot = null;
        legacyFlagSnapshot = null;
        flagTextSnapshot = null;
    }

    private void refreshSettingsPanel() {
        if (flagSnapshot == null) {
            flagSnapshot = new java.util.HashMap<>();
            legacyFlagSnapshot = new java.util.HashMap<>();
            flagTextSnapshot = new java.util.HashMap<>();
        }
        refreshSettingsPanelBody();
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
                        + "compile mode, CPU pinning and texture detail at "
                        + "once, turns dynamic resolution off, and clears "
                        + "the dead scene-size flags. Stretch/ultrawide, GPU "
                        + "tile mode, audio, volume and driver are untouched "
                        + "(16:9 trimming is restored).");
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
        } else if ("native".equals(currentBuffer)
                && readFlagText("tw2-swapchain-cap.txt") != null) {
            // work923: the no-cap escape masks a hand cap value; the
            // Native checkmark alone hid that the file is still there.
            TextView maskedCap = settingsText(
                    "A hand-set tw2-swapchain-cap.txt is present but "
                            + "tw2-no-swapchain-cap.txt overrides it - tap a "
                            + "size above (or Native) to clear both files.",
                    12f, Color.rgb(230, 90, 100), true);
            maskedCap.setPadding(0, dp(8), 0, 0);
            bufferCard.addView(maskedCap);
        }

        // work806: 504/720/900 guest scene-size hooks are proven
        // dead/fake in this image (record hook writes unknown guest
        // fields, targets stay 1280x672), so they are no longer
        // offered as choices. Default is the only row and clears
        // any hand-set size flag; DRS below is the real lever.
        LinearLayout sceneCard = settingsCard("Internal scene resolution",
                "Fixed at the game's own 1280x672. The old 504p/720p/900p "
                        + "scene-size flags are proven dead in this image "
                        + "(targets stayed 1280x672), so they are not "
                        + "offered here; tap Default to clear a hand-set "
                        + "one. Dynamic resolution below is the working "
                        + "way to lower the scene's render size.");
        addChoiceRow(sceneCard,
                new String[]{"Default 1280x672"},
                sceneChoiceIndex() == 0 ? 0 : -1,
                index -> applyScene(0));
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
                        + "HUD stays full size. WARNING: on build 694 "
                        + "DRS On broke the game (infinite loading, "
                        + "green/yellow menu) even before it lowered "
                        + "anything; a fix for that is in this build "
                        + "but is NOT proven on device yet, and a "
                        + "lowered level has never run on this phone. "
                        + "Off is the proven path; turn On only for a "
                        + "test run you will send the log from.",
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
        if (flagPresent("tw2-no-drs.txt")) {
            // work923: the escape wins natively (dynamic_resolution.cpp)
            // but the row above only read Off, hiding why a hand-set
            // tw2-drs.txt does nothing and that Off still has a file
            // to clear.
            TextView drsEscape = settingsText(
                    "tw2-no-drs.txt is set by hand and overrides "
                            + "tw2-drs.txt - tap DRS On or DRS Off above "
                            + "to clear it.",
                    12f, Color.rgb(230, 90, 100), true);
            drsEscape.setPadding(0, dp(8), 0, 0);
            sceneCard.addView(drsEscape);
        }
        // work923: test the size flags themselves, not sceneChoiceIndex:
        // tw2-no-scene-scale.txt masks them in that index, so a dead
        // size flag under the escape showed Default with no warning
        // and nothing told the user to tap Default to clear both.
        if (flagPresent("tw2-scene-504.txt")
                || flagPresent("tw2-scene-720.txt")
                || flagPresent("tw2-scene-900.txt")
                || flagPresent("tw2-scene-1080.txt")) {
            TextView manualScene = settingsText(
                    "A dead scene-size flag is present (set by hand; it "
                            + "does not change the 1280x672 targets) "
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
        if (flagPresent("tw2-no-present-fsr1.txt")
                || flagPresent("tw2-no-present-rcas.txt")) {
            // work923: the hand escapes above win in this panel's own
            // filter state (filterName/currentPreset), but no card
            // named them, so a hand FSR/RCAS flag silently read as
            // Lanczos/Bilinear with no reason given.
            TextView filterEscape = settingsText(
                    "A hand-set tw2-no-present-fsr1.txt / "
                            + "tw2-no-present-rcas.txt escape is present "
                            + "and overrides the FSR flags - tap a filter "
                            + "above to clear it.",
                    12f, Color.rgb(230, 90, 100), true);
            filterEscape.setPadding(0, dp(8), 0, 0);
            filterCard.addView(filterEscape);
        }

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
                        + "fence/tree/rock shimmer. Default floors chain "
                        + "binds at 8x and single-level binds at 4x; 16x "
                        + "(experimental) raises chain binds only, at some "
                        + "GPU cost. Restart to take effect.");
        boolean anisoFloorOff = flagPresent("tw2-no-aniso-floor.txt");
        boolean aniso16 = flagPresent("tw2-aniso-16x.txt");
        addChoiceRow(anisoCard,
                new String[]{"Off", "8x (default)", "16x"},
                // work923: tw2-no-aniso-8x.txt caps the native floor
                // at 4x (textures.cpp), so neither 8x nor 16x may
                // checkmark while it is present; the warning below
                // names the real level.
                flagPresent("tw2-no-aniso-8x.txt") && !anisoFloorOff ? -1
                        : anisoFloorOff ? 0 : aniso16 ? 2 : 1,
                index -> {
                    setFlag("tw2-no-aniso-floor.txt", index == 0);
                    setFlag("tw2-aniso-16x.txt", index == 2);
                    setFlag("tw2-no-aniso-8x.txt", false);
                });
        if (flagPresent("tw2-no-aniso-8x.txt")) {
            TextView anisoCap = settingsText(
                    anisoFloorOff
                            ? "tw2-no-aniso-8x.txt is also set by hand; the "
                                    + "floor is off entirely above - tap a "
                                    + "level above to clear both flags."
                            : "tw2-no-aniso-8x.txt is set by hand and caps "
                                    + "the floor at 4x, overriding 8x/16x - "
                                    + "tap a level above to clear it.",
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
        if (flagPresent("tw2-no-fxaa.txt")
                || flagPresent("tw2-no-ao-chain-linear.txt")
                || flagPresent("tw2-no-gen-mips-basemap-single.txt")
                || flagPresent("tw2-no-gen-mips-bc3-chain.txt")
                || flagPresent("tw2-no-gen-mips-semantic.txt")
                || anyTextureEscape806()) {
            TextView textureEscape = settingsText(
                    "A hand-set texture escape is present "
                            + "(tw2-no-ao-chain-linear.txt, a "
                            + "tw2-no-gen-mips-*.txt escape, and/or a "
                            + "LOD-open escape): those "
                            + "default-on texture levers are off, so this "
                            + "card is not the whole texture state. A preset "
                            + "tap or Reset clears them."
                            // work1017d: tw2-no-fxaa.txt was listed here as
                            // a live lever; on Vulkan it is dead (the
                            // bilinear host shader is deko3d-only,
                            // work1010e), so say that instead of letting
                            // a no-fxaa run be judged as an FXAA A/B.
                            + (flagPresent("tw2-no-fxaa.txt")
                                    ? " tw2-no-fxaa.txt is also present but "
                                            + "does nothing on this backend "
                                            + "(guest FXAA still draws; see "
                                            + "[fxaa-off] DEAD in the log) -- "
                                            + "remove it, it prices nothing."
                                    : ""),
                    12f, Color.rgb(230, 90, 100), true);
            textureEscape.setPadding(0, dp(8), 0, 0);
            textureCard.addView(textureEscape);
        }

        LinearLayout shadowCard = settingsCard("Shadows (experimental)",
                "Off skips square single-channel shadow-map draws with depth "
                        + "(>=256) and the 768x2304 sun cascade target. "
                        + "Other atlas shadow targets are not skipped. Experimental: the "
                        + "predicate is by target shape, so check the "
                        + "log's [settings-skip] lines if the picture breaks.");
        addChoiceRow(shadowCard,
                new String[]{"On", "Off"},
                flagPresent("tw2-no-shadows.txt") ? 1 : 0,
                index -> setFlag("tw2-no-shadows.txt", index == 1));

        LinearLayout bloomCard = settingsCard("Bloom (experimental)",
                "Off skips draws into the 640x336 bloom chain target, except "
                        + "the known AO/depth producers at that size. Experimental: "
                        + "unknown half-size post passes may still go too.");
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
                    // work882: commit - Restart kills the process
                    // before an async apply lands. work961: honour
                    // its result - a failed commit left the overlay
                    // showing the new state while the stored value
                    // (and the refreshed row) said the old one.
                    boolean saved = getSharedPreferences("tw2_settings", MODE_PRIVATE)
                            .edit().putBoolean("fps_meter", index == 1).commit();
                    if (!saved) {
                        Toast.makeText(this,
                                "Could not save the FPS meter setting",
                                Toast.LENGTH_LONG).show();
                    }
                    boolean fpsOn = saved ? index == 1 : fpsMeterOn();
                    fpsOverlay.setVisibility(fpsOn ? View.VISIBLE : View.GONE);
                    fpsLastPresents = -1;
                    hudHandler.removeCallbacks(fpsTick);
                    if (fpsOn) {
                        hudHandler.postDelayed(fpsTick, 100);
                    }
                });

        sectionHeader("AUDIO");
        // On means the output clock will actually run: the no-virtual and
        // audio-off escapes override the opt-in, so they count here too
        // (the panel used to say On while a stale escape kept it silent).
        // work806: native SwitchFilePresent also honours
        // /data/local/tmp opt-ins, so the row must too, or a
        // tmp-only On reads Off here while the next boot runs it.
        boolean audioOn = (flagPresent("tw2-audio-output.txt")
                        || legacyFlagPresent("tw2-audio-output.txt"))
                && (flagPresent("tw2-xma-on.txt")
                        || legacyFlagPresent("tw2-xma-on.txt"))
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
                        + "does not open, turn this off and restart. "
                        + "Changing On/Off here restarts the app once when "
                        + "you press Play, so the flags are on disk before "
                        + "the process starts; then press Play again."
                        + (legacyAudio
                                ? " A hand-set audio flag in /data/local/tmp also counts "
                                        + "natively and this panel cannot remove it: Off "
                                        + "vetoes it with an escape beside the game, but "
                                        + "On cannot clear a hand-set escape there - "
                                        + "delete it there if On seems ignored."
                                : ""));
        boolean audioFlagsPresent = flagPresent("tw2-audio-output.txt")
                || flagPresent("tw2-xma-on.txt")
                || flagPresent("tw2-audio-virtual.txt");
        boolean silentClock = !audioOn
                && !flagPresent("tw2-audio-no-virtual.txt")
                && !legacyFlagPresent("tw2-audio-no-virtual.txt")
                && (flagPresent("tw2-audio-virtual.txt")
                        || legacyFlagPresent("tw2-audio-virtual.txt")
                        || flagPresent("tw2-audio-output.txt")
                        || legacyFlagPresent("tw2-audio-output.txt"));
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
                    // work806: any real change to the opt-in state
                    // (including clearing a silent-clock hand flag
                    // while this reads Off) needs the restart in
                    // startGame; re-tapping the current state does not.
                    if ((index == 0) != audioOn
                            || (index == 1 && audioFlagsPresent)) {
                        audioChangedThisProcess = true;
                    }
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
                        // work918 slice C: an opt-in hand-set in
                        // /data/local/tmp cannot be deleted here, so
                        // deleting the escape flags beside the game
                        // would turn audio ON (or start the silent
                        // clock) on the next Play while this row
                        // reads Off - the silent-clock note above
                        // even told the user to tap Off to clear it.
                        // work953 slice C: keeping an existing
                        // escape was not enough - with a legacy-only
                        // opt-in and NO escape beside the game, Off
                        // changed nothing the native side reads, so
                        // the next Play still booted audible (or the
                        // silent clock) and the note's "tap Off to
                        // clear it" was false. While a legacy opt-in
                        // survives, write the escapes beside the
                        // game: they are the only veto this panel
                        // can apply, Audio On above deletes them,
                        // and with no legacy opt-in nothing is
                        // written (687 trap stays fixed). Writing
                        // one is an audio change in this process,
                        // so arm the restart latch too (the row's
                        // latch above misses the silent-clock shape,
                        // where this already read Off).
                        if (legacyFlagPresent("tw2-audio-output.txt")
                                || legacyFlagPresent("tw2-xma-on.txt")
                                || legacyFlagPresent(
                                        "tw2-audio-virtual.txt")) {
                            if (!flagPresent("tw2-audio-off.txt")
                                    || !flagPresent("tw2-xma-off.txt")
                                    || !flagPresent(
                                            "tw2-audio-no-virtual.txt")) {
                                audioChangedThisProcess = true;
                            }
                            setFlag("tw2-audio-off.txt", true);
                            setFlag("tw2-xma-off.txt", true);
                            setFlag("tw2-audio-no-virtual.txt", true);
                        } else {
                            setFlag("tw2-audio-off.txt", false);
                            setFlag("tw2-xma-off.txt", false);
                            setFlag("tw2-audio-no-virtual.txt", false);
                        }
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
        // work882: the live re-read has its own escape; promising
        // live application while it is present was false (native
        // checks it once at pump start, renut_host_glue.cpp).
        boolean volumeLiveOff = flagPresent("tw2-audio-no-live-volume.txt")
                || legacyFlagPresent("tw2-audio-no-live-volume.txt");
        LinearLayout volumeCard = settingsCard("Volume",
                volumeOverridden
                        ? "A hand-set tw2-audio-quiet/loud flag overrides this "
                                + "slider; it is latched when the audio pump "
                                + "starts, so removing it (or Reset) mid-game "
                                + "applies on the next boot. 90% is the default level."
                        : volumeLiveOff
                        ? "90% is the default level. A hand-set "
                                + "tw2-audio-no-live-volume.txt disables the live "
                                + "re-read, so this slider applies on the next "
                                + "boot; removing it mid-game (Reset clears it) "
                                + "also only takes effect on the next boot."
                        : "90% is the default level; while the game is running "
                                + "with audio output on it applies live within "
                                + "about 10 seconds, unless a quiet/loud or "
                                + "no-live-volume flag was set when this boot's "
                                + "audio started (clearing one mid-game applies "
                                + "on the next boot), otherwise on the next boot.");
        TextView volumeLabel = settingsText("Volume  " + volume + "%", 15f,
                Color.rgb(230, 90, 100), true);
        volumeCard.addView(volumeLabel);
        SeekBar volumeBar = new SeekBar(this);
        volumeBar.setMax(100);
        volumeBar.setProgress(volume);
        volumeBar.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            // work965: a gesture starting inside the hide gate is the
            // double-tap fall-through; ignore the whole gesture, not
            // just its first 300 ms.
            private boolean gatedGesture;
            @Override public void onProgressChanged(SeekBar bar, int progress, boolean fromUser) {
                volumeLabel.setText("Volume  " + progress + "%");
            }
            @Override public void onStartTrackingTouch(SeekBar bar) {
                gatedGesture = panelHideGateActive();
            }
            @Override public void onStopTrackingTouch(SeekBar bar) {
                if (gatedGesture) {
                    gatedGesture = false;
                    refreshSettingsPanel();
                    return;
                }
                // work923: a failed write left the slider/label
                // claiming the unsaved level (choice rows rebuild
                // from storage after every tap; this did not).
                boolean saved = writeFlagText("tw2-volume.txt",
                        Integer.toString(bar.getProgress()));
                toastIfFlagWriteFailed();
                if (!saved) {
                    refreshSettingsPanel();
                }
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
                index -> {
                    // work806: Off with a custom driver selected
                    // re-arms the crash loop ensureLauncherOnFor-
                    // CustomDriver exists to prevent (next launch
                    // auto-boots the custom driver, no panel
                    // reachable). Refuse it; Bundled Turnip first
                    // makes Off available again.
                    if (index == 1 && customDriverSelected()) {
                        Toast.makeText(this,
                                "Launcher stays On while a custom driver "
                                        + "is selected - tap Bundled Turnip "
                                        + "in Drivers first",
                                Toast.LENGTH_LONG).show();
                        logEvent("settings: launcher Off refused - "
                                + "custom driver selected");
                        return;
                    }
                    // commit, not apply: restartToApplyDriver kills
                    // the process, and an async apply may not have
                    // reached disk by then.
                    if (!getSharedPreferences("tw2_settings", MODE_PRIVATE)
                            .edit().putBoolean("launcher", index == 0)
                            .commit()) {
                        // work961: the refreshed row reverts to the
                        // stored value; say why instead of silently.
                        Toast.makeText(this,
                                "Could not save the launcher setting",
                                Toast.LENGTH_LONG).show();
                    }
                });

        LinearLayout cpuCard = settingsCard("CPU optimization",
                "Pins the render thread and its helpers to the big cores, "
                        + "pipeline compile workers to the big cores demoted, "
                        + "and other background work to the small ones. "
                        + "Applies the next time the game starts.");
        addChoiceRow(cpuCard,
                new String[]{"On", "Off"},
                flagPresent("tw2-no-thread-pin.txt") ? 1 : 0,
                index -> {
                    setFlag("tw2-no-thread-pin.txt", index == 1);
                    if (index == 0) {
                        // work882: On must also restore the worker
                        // placement/count this card describes.
                        setFlag("tw2-prebuild-workers-little.txt", false);
                        setFlag("tw2-prebuild-workers-2.txt", false);
                        setFlag("tw2-prebuild-workers-4.txt", false);
                    }
                });
        if (flagPresent("tw2-prebuild-workers-little.txt")
                || flagPresent("tw2-prebuild-workers-2.txt")
                || flagPresent("tw2-prebuild-workers-4.txt")) {
            TextView cpuEscape = settingsText(
                    "A hand-set tw2-prebuild-workers-*.txt escape is "
                            + "present: pipeline workers are not at the "
                            + "placement/count above - tap On to clear it.",
                    12f, Color.rgb(230, 90, 100), true);
            cpuEscape.setPadding(0, dp(8), 0, 0);
            cpuCard.addView(cpuEscape);
        }

        LinearLayout gpuCard = settingsCard("GPU tile mode (experimental)",
                "Default keeps Turnip's tile (GMEM) rendering; by-region "
                        + "render-pass dependencies are already on by "
                        + "default and are not a choice here. System memory "
                        + "turns tile binning off: it may smooth this many-pass "
                        + "frame or may be slower. Restart and compare the "
                        + "same spot; the log's [gpu-sysmem] / [gpu-passes] "
                        + "lines name what ran. Default clears the sysmem "
                        + "flags and the by-region escape.");
        addChoiceRow(gpuCard,
                new String[]{"Default", "System memory"},
                gpuChoiceIndex(), this::applyGpu);
        if (gpuChoiceIndex() < 0) {
            TextView manualGpu = settingsText(
                    "A hand-set GPU flag is present (prefer-sysmem, or "
                            + "tw2-no-by-region733.txt turning the default "
                            + "by-region dependencies off) - tap Default "
                            + "to clear it.",
                    12f, Color.rgb(230, 90, 100), true);
            manualGpu.setPadding(0, dp(8), 0, 0);
            gpuCard.addView(manualGpu);
        } else if (flagPresent("tw2-no-by-region733.txt")
                || (flagPresent("tw2-gpu-sysmem.txt")
                        && flagPresent("tw2-no-gpu-sysmem.txt"))) {
            // work923: gpuChoiceIndex only reads Custom for the
            // by-region escape when sysmem is not chosen, and Default
            // when the sysmem escape masks sysmem, so both hand
            // states hid behind a checkmarked row.
            TextView maskedGpu = settingsText(
                    "A hand-set GPU escape is present (tw2-no-by-region733.txt "
                            + "turning the default by-region dependencies "
                            + "off, and/or tw2-no-gpu-sysmem.txt overriding "
                            + "system memory) - tap Default to clear it.",
                    12f, Color.rgb(230, 90, 100), true);
            maskedGpu.setPadding(0, dp(8), 0, 0);
            gpuCard.addView(maskedGpu);
        }

        LinearLayout cacheCard = settingsCard("Shader / pipeline cache",
                (gameStarted || processEverBooted)
                        ? "Clearing is only offered before the game boots "
                                + "in a fresh process, so nothing deletes "
                                + "files the renderer is using. Press Play "
                                + "to restart, then reopen settings."
                        : "Clearing forces a cold recompile on the next boot "
                                + "(Wait for compile has nothing listed to "
                                + "wait for that first time). Worth trying "
                                + "after switching drivers if the picture "
                                + "glitches.");
        cacheCard.addView(settingsText(cacheStatusText(), 13f,
                Color.rgb(190, 202, 214), false));
        // work923: processEverBooted covers the finishing-exit
        // relaunch into this same process (work882): gameStarted is
        // false again there, but the old guest/renderer still lives
        // in this process, so the pre-boot-only clear must stay
        // unoffered until Play restarts into a fresh process.
        if (!gameStarted && !processEverBooted) {
            Button clearCache = new Button(this);
            clearCache.setText("Clear shader / pipeline cache");
            clearCache.setAllCaps(false);
            clearCache.setTextColor(Color.rgb(230, 90, 100));
            clearCache.setBackground(roundedBg(Color.rgb(24, 34, 46),
                    Color.rgb(38, 52, 68)));
            clearCache.setMinHeight(dp(52));
            clearCache.setOnClickListener(v -> {
                if (panelHideGateActive()) {
                    return;
                }
                new AlertDialog.Builder(this).setOnDismissListener(dialog -> armPanelHideGate())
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
                            .show();
            });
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
                        // work923: a row can appear while its import
                        // is still copying (lib exists, ELF/size check
                        // not yet run). Selecting it then left
                        // driver.cfg naming a driver the import went
                        // on to reject and delete.
                        if (importingDriver || deletingDriver) {
                            Toast.makeText(this,
                                    importingDriver
                                            ? "Driver import running - wait for it to finish"
                                            : "Driver delete running - wait for it to finish",
                                    Toast.LENGTH_LONG).show();
                            return;
                        }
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
            if (panelHideGateActive()) {
                return;
            }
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
        // silently became the test baseline. Audio ends OFF (escape
        // flags written only to veto a legacy /data/local/tmp opt-in
        // this panel cannot delete); turn it On above for sound.
        LinearLayout resetCard = settingsCard("Reset to baseline",
                "Balanced preset (1920x898, Lanczos-2, aniso 8x, shadows/bloom "
                        + "on, scene Default, Play now) plus aspect 16:9, GPU "
                        + "tile Default, audio Off (escape flags are "
                        + "written beside the game only while a legacy "
                        + "/data/local/tmp opt-in survives, so Off stays "
                        + "off; Audio On removes them), volume "
                        + "default, bundled Turnip, launcher On, FPS meter Off. "
                        + "Imported drivers and the shader cache are kept. "
                        + "Hand-set flags in /data/local/tmp and other hand "
                        + "escapes are not removed. If audio was On, the "
                        + "next Play restarts once so audio Off is on disk "
                        + "before the process starts.");
        Button resetBaseline = new Button(this);
        resetBaseline.setText("Reset all settings to baseline");
        resetBaseline.setAllCaps(false);
        resetBaseline.setTextColor(Color.WHITE);
        resetBaseline.setBackground(roundedBg(Color.rgb(190, 40, 55), 0));
        resetBaseline.setMinHeight(dp(52));
        resetBaseline.setOnClickListener(v -> {
            if (panelHideGateActive()) {
                return;
            }
            new AlertDialog.Builder(this).setOnDismissListener(dialog -> armPanelHideGate())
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
                    setFlag("tw2-no-fxaa.txt", false);  // work872
                    setFlag("tw2-no-depth-words-none.txt", false);
                    // work733 load/store contract is default-on;
                    // Reset clears all five escapes so the baseline
                    // is discard-load + store-discard +
                    // clearonly-none + renderarea + by-region on.
                    setFlag("tw2-no-discard-load733.txt", false);
                    setFlag("tw2-no-store-discard733.txt", false);
                    setFlag("tw2-no-clearonly-none733.txt", false);
                    setFlag("tw2-no-renderarea733.txt", false);
                    setFlag("tw2-no-by-region733.txt", false);
                    // work882: prebuild-worker escapes (preset above
                    // clears them too; named here so Reset's list
                    // stays the complete baseline inventory).
                    setFlag("tw2-prebuild-workers-little.txt", false);
                    setFlag("tw2-prebuild-workers-2.txt", false);
                    setFlag("tw2-prebuild-workers-4.txt", false);
                    // work733 pass census is log-only default ON;
                    // Reset clears its escape so a baseline run
                    // always prices pass merging.
                    setFlag("tw2-no-pass-census.txt", false);
                    // work1045a flag latch is default ON (presence
                    // answers latched at boot inventory); Reset
                    // clears its escape so a baseline run never
                    // pays the old per-250ms FUSE probe tax.
                    setFlag("tw2-no-flag-latch.txt", false);
                    // work872 sampler/haze: fetch-instruction census
                    // is log-only default ON and the gen-mips cap
                    // guard is default ON; Reset clears both escapes
                    // so a baseline run prices lodBias/predicated
                    // fetches and keeps capped LOD ranges whole.
                    setFlag("tw2-no-fetch-instr-census.txt", false);
                    setFlag("tw2-no-gen-mips-cap-guard.txt", false);
                    // work877 canonical 722-724 interpreter
                    // escapes are opt-in (fixed semantics and the
                    // log-only census are baseline); Reset clears
                    // them. Addic head semantics need sem723 plus
                    // interp723 escapes together.
                    setFlag("tw2-no-interp722.txt", false);
                    setFlag("tw2-no-census723.txt", false);
                    setFlag("tw2-no-sem723.txt", false);
                    setFlag("tw2-no-interp723.txt", false);
                    // work724-memexport escape is opt-in (packed
                    // memexport formats are baseline); Reset
                    // clears it.
                    setFlag("tw2-no-memexport724.txt", false);
                    // work724-heartbeat escape is opt-in (sparse
                    // heartbeat past t=90 is baseline); Reset
                    // clears it.
                    setFlag("tw2-no-heartbeat724.txt", false);
                    // work738 pass-merge defer is opt-in; Reset clears both.
                    setFlag("tw2-pass-merge-defer.txt", false);
                    setFlag("tw2-no-pass-merge-defer.txt", false);
                    // work743 plume escapes are opt-outs of default-on
                    // behaviour; Reset clears them back to baseline.
                    setFlag("tw2-no-clear-load.txt", false);
                    setFlag("tw2-no-lean-barrier.txt", false);
                    setFlag("tw2-no-pass-accounting.txt", false);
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
                    // work700 alpha-spec func7: Reset clears its escape.
                    setFlag("tw2-no-alpha-spec-vulkan.txt", false);
                    // work727 record-preserve forwarding is baseline;
                    // Reset clears its escape.
                    setFlag("tw2-no-record-preserve727.txt", false);
                    // work746: boot-thread XMA construction and the
                    // stalled status!=5 movie finish are default-on;
                    // Reset clears both escapes.
                    setFlag("tw2-xma-no-boot-construct.txt", false);
                    setFlag("tw2-movie-no-finish-nonfive.txt", false);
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
                    // work701 EDRAM clear-alias census (log-only): Reset clears its escape.
                    setFlag("tw2-no-edram-clear-census.txt", false);
                    setFlag("tw2-present-no-trim.txt", false);
                    setFlag("tw2-present-fsr-downscale.txt", false);
                    setFlag("tw2-no-gen-mips-basemap-single.txt", false);
                    setFlag("tw2-no-gen-mips-bc3-chain.txt", false);
                    // work733: semantic gen-mips admission default-on;
                    // Reset clears its escape so the baseline admits
                    // identity-host single-level textures whole.
                    setFlag("tw2-no-gen-mips-semantic.txt", false);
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
                    // work736: audio black-screen census is log-only
                    // default-on; Reset clears its escape.
                    setFlag("tw2-audio-no-black-census.txt", false);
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
                    setFlag("tw2-budget30.txt", false);
                    setFlag("tw2-no-budget30.txt", false);
                    // work1009b: budget30 census is log-only default-on;
                    // Reset clears its escape.
                    setFlag("tw2-no-budget30-census.txt", false);
                    setFlag("tw2-no-async-wait.txt", false);
                    setFlag("tw2-pipeline-list-fsync.txt", false); // work873
                    setFlag("tw2-census2.txt", false);
                    setFlag("tw2-alpha-cutout.txt", false);
                    setFlag("tw2-msaa-on.txt", false);
                    setFlag("tw2-msaa-4x.txt", false);
                    setFlag("tw2-ao-force-one.txt", false);
                    setFlag("tw2-no-ao-resolve-floor.txt", false);
                    setFlag("tw2-no-lrz-census.txt", false);
                    // work755: fog/camera + surface-transform censuses
                    // are log-only default-on; Reset clears escapes.
                    setFlag("tw2-no-fog-census.txt", false);
                    setFlag("tw2-no-surface-transform-census.txt", false);
                    // work756: robustness census is log-only
                    // default-on; Reset clears its escape.
                    setFlag("tw2-no-robustness-census.txt", false);
                    // work757: ps-mediump is opt-in default-off;
                    // Reset clears it so baseline stays FP32.
                    setFlag("tw2-ps-mediump.txt", false);
                    // work758: vertex-expand census is log-only
                    // default-on; Reset clears its escape.
                    setFlag("tw2-no-vertex-expand-census.txt", false);
                    // work1035b: vertex-expand census opt-in; Reset clears it.
                    setFlag("tw2-vertex-expand-census.txt", false);
                    // work759: unfetched-vertex census is log-only
                    // default-on; Reset clears its escape.
                    setFlag("tw2-no-unfetched-vertex-census.txt", false);
                    // work1035b: unfetched-vertex census opt-in; Reset clears it.
                    setFlag("tw2-unfetched-vertex-census.txt", false);
                    // work760: texsize census is log-only
                    // default-on; Reset clears its escape.
                    setFlag("tw2-no-texsize-census.txt", false);
                    // work761: hostcached census is log-only
                    // default-on; Reset clears its escape.
                    setFlag("tw2-no-hostcached-census.txt", false);
                    // work762: interp census is log-only
                    // default-on; Reset clears its escape.
                    setFlag("tw2-no-interp-census.txt", false);
                    // work763: vfetch census is log-only
                    // default-on; Reset clears its escape.
                    setFlag("tw2-no-vfetch-census.txt", false);
                    // work764: inert census is log-only
                    // default-on; Reset clears its escape.
                    setFlag("tw2-no-inert-census.txt", false);
                    // work1034b: inert census opt-in; Reset clears it.
                    setFlag("tw2-inert-census.txt", false);
                    // work765: packedfmt census is log-only
                    // default-on; Reset clears its escape.
                    setFlag("tw2-no-packedfmt-census.txt", false);
                    // work766: depth24 census is log-only
                    // default-on; Reset clears its escape.
                    setFlag("tw2-no-depth24-census.txt", false);
                    // work766: depth24 is opt-in default-off;
                    // Reset to baseline clears it like other opt-ins.
                    setFlag("tw2-depth24-vulkan.txt", false);
                    // work768: tile census is log-only
                    // default-on; Reset clears its escape.
                    setFlag("tw2-no-tile-census.txt", false);
                    setFlag("tw2-tile-census.txt", false);  // work1018b
                    // work769: stencil census is log-only
                    // default-on; Reset clears its escape.
                    setFlag("tw2-no-stencil-census.txt", false);
                    // work770: sparse census is log-only
                    // default-on; Reset clears its escape.
                    setFlag("tw2-no-sparse-census.txt", false);
                    // work772: bufbar census is log-only
                    // default-on; Reset clears its escape.
                    setFlag("tw2-no-bufbar-census.txt", false);
                    // work1022b: bufbar rr-drop opt-in + escape;
                    // Reset clears both.
                    setFlag("tw2-bufbar-rr-drop.txt", false);
                    setFlag("tw2-no-bufbar-rr-drop.txt", false);
                    // work1023b: plume state-cache escape;
                    // Reset clears it.
                    setFlag("tw2-no-plume-state-cache.txt", false);
                    // work772: div census is log-only
                    // default-on; Reset clears its escape.
                    setFlag("tw2-no-div-census.txt", false);
                    // work772: alloc census is log-only
                    // default-on; Reset clears its escape.
                    setFlag("tw2-no-alloc-census.txt", false);
                    // work773: prim census is log-only
                    // default-on; Reset clears its escape.
                    setFlag("tw2-no-prim-census.txt", false);
                    setFlag("tw2-prim-census.txt", false);  // work1018b
                    // work774: acmr census is log-only
                    // default-on; Reset clears its escape.
                    setFlag("tw2-no-acmr-census.txt", false);
                    setFlag("tw2-acmr-census.txt", false);  // work1017a
                    // work775: deadattach census is log-only
                    // default-on; Reset clears its escape.
                    setFlag("tw2-no-deadattach-census.txt", false);
                    // work776: inertstate census is log-only
                    // default-on; Reset clears its escape.
                    setFlag("tw2-no-inertstate-census.txt", false);
                    setFlag("tw2-inertstate-census.txt", false);  // work1018b
                    setFlag("tw2-texture-facts.txt", false);  // work1030b
                    // work1001: frame timeline census is log-only
                    // default-on; Reset clears its escape.
                    setFlag("tw2-no-frame-timeline.txt", false);
                    // work1011d: held work1009a/1009d/1010a-f escapes
                    // and opt-ins; Reset clears them so a stale copy
                    // cannot contaminate the next A/B baseline.
                    setFlag("tw2-no-repeat-census.txt", false);
                    setFlag("tw2-repeat-vulkan.txt", false);
                    setFlag("tw2-audio-no-996-census.txt", false);
                    setFlag("tw2-xma-alloc-wait-long.txt", false);
                    setFlag("tw2-xma-boot-thread-priority.txt", false);
                    setFlag("tw2-xma-construct-wait-long.txt", false);
                    setFlag("tw2-no-desc-census.txt", false);
                    setFlag("tw2-no-makekey-vulkan-skip.txt", false);
                    setFlag("tw2-no-bind-census.txt", false);
                    setFlag("tw2-no-sched-census.txt", false);
                    setFlag("tw2-sched-boost.txt", false);
                    // work1015: work1013a census escape + batch-bg
                    // opt-in, work1013c audio escapes; Reset clears
                    // all four so no stale copy contaminates a run.
                    setFlag("tw2-no-prio-census.txt", false);
                    setFlag("tw2-prio-batch-bg.txt", false);
                    // work1018c: uclamp boost opt-in; Reset clears
                    // it so a stale copy cannot contaminate a run.
                    setFlag("tw2-uclamp-boost.txt", false);
                    // work1019a: command-pool reset opt-in + escapes;
                    // Reset clears all three.
                    setFlag("tw2-cmdpool-reset.txt", false);
                    setFlag("tw2-no-cmdpool-reset.txt", false);
                    setFlag("tw2-no-cmdpool-census.txt", false);
                    // work1020b: window frame-rate 60 opt-in + escape;
                    // Reset clears both.
                    setFlag("tw2-window-framerate60.txt", false);
                    setFlag("tw2-no-window-framerate60.txt", false);
                    // work1021b: refresh-rate callback escape; Reset clears it.
                    setFlag("tw2-no-refresh-rate-cb.txt", false);
                    setFlag("tw2-xma-deferred-construct-blocking.txt", false);
                    setFlag("tw2-xma-setup-on-vblank.txt", false);
                    // work1016c: live checker/haze hand flags that
                    // were in the boot inventory (kFlags) but not
                    // Reset, so a stale copy survived a "baseline"
                    // Reset and silently changed the next checker/
                    // haze A/B (gen-mips-override admits chained
                    // BC1/2/5, no-lod-clamp/no-rehash/alias escapes
                    // restore pre-fix texture serving, exp/ao/
                    // colour-handover escapes restore pre-fix
                    // tonemap/AO/present paths; the rest are
                    // opt-in diagnostics). Same class work806/961/
                    // 999/1015 registered. Clearing returns every
                    // one to its baseline default; a hand A/B is
                    // re-set after Reset, before Play. Audio/XMA
                    // flags were audited complete already.
                    setFlag("tw2-alpha-mask-rgb.txt", false);
                    setFlag("tw2-no-alpha-mask-rgb.txt", false);
                    setFlag("tw2-full-hash.txt", false);
                    setFlag("tw2-no-full-hash.txt", false);
                    setFlag("tw2-small-full-hash.txt", false);
                    setFlag("tw2-gen-mips-override.txt", false);
                    // work1045b: chained-BC1 sidecar opt-in is
                    // default OFF; Reset clears it to baseline.
                    setFlag("tw2-gen-mips-bc1-chain.txt", false);
                    setFlag("tw2-no-alias-recency.txt", false);
                    setFlag("tw2-no-alias-refresh.txt", false);
                    setFlag("tw2-no-empty-hash-cache.txt", false);
                    setFlag("tw2-no-fresh-rehash.txt", false);
                    setFlag("tw2-no-genmips-clear-load.txt", false);
                    setFlag("tw2-no-gpu-untile.txt", false);
                    setFlag("tw2-no-lod-clamp.txt", false);
                    setFlag("tw2-no-rehash.txt", false);
                    setFlag("tw2-sign-format.txt", false);
                    setFlag("tw2-no-sign-format.txt", false);
                    setFlag("tw2-no-untile-guard.txt", false);
                    setFlag("tw2-texture-periodic.txt", false);
                    setFlag("tw2-no-texture-memo-2048.txt", false);
                    setFlag("tw2-tonemap-consts.txt", false);
                    setFlag("tw2-exposure-shadow.txt", false);
                    setFlag("tw2-no-exp-adjust.txt", false);
                    setFlag("tw2-no-exp-bias.txt", false);
                    setFlag("tw2-no-alpha-test.txt", false);
                    setFlag("tw2-force-opaque-blend.txt", false);
                    setFlag("tw2-no-ao-bind-id.txt", false);
                    setFlag("tw2-no-ao-consts.txt", false);
                    setFlag("tw2-no-ao-content.txt", false);
                    setFlag("tw2-no-ao-normal-unswap.txt", false);
                    setFlag("tw2-no-ao-overwrite-watch.txt", false);
                    setFlag("tw2-no-colour-handover.txt", false);
                    setFlag("tw2-present-last-resolve-off.txt", false);
                    setFlag("tw2-present-resolve-dest.txt", false);
                    setFlag("tw2-present-written-resolve-off.txt", false);
                    setFlag("tw2-writewatch-census.txt", false);
                    setFlag("tw2-no-camera-pose-census.txt", false);
                    // work1012b: remaining held-stack flags that were
                    // in the boot inventory but not Reset (work1000a/b
                    // opt-ins + escapes they reference); Reset clears
                    // them so a stale copy cannot contaminate a run.
                    setFlag("tw2-hash-every-frame.txt", false);
                    setFlag("tw2-no-exact-streams.txt", false);
                    setFlag("tw2-no-frame-pacing.txt", false);
                    setFlag("tw2-no-push-dedupe.txt", false);
                    setFlag("tw2-rehash-slow.txt", false);
                    // work777: degen census is log-only
                    // default-on; Reset clears its escape.
                    setFlag("tw2-no-degen-census.txt", false);
                    setFlag("tw2-degen-census.txt", false);  // work1017a
                    // work778: cullnone census is log-only
                    // default-on; Reset clears its escape.
                    setFlag("tw2-no-cullnone-census.txt", false);
                    setFlag("tw2-cullnone-census.txt", false);  // work1031b
                    setFlag("tw2-no-lrzsupp-census.txt", false);
                    setFlag("tw2-lrzsupp-census.txt", false);  // work1031b
                    // work783: earlyz census is log-only
                    // default-on; Reset clears its escape.
                    setFlag("tw2-no-earlyz-census.txt", false);
                    setFlag("tw2-earlyz-census.txt", false);  // work1018b
                    // work1033a: clip1031 (work1031d) + edram1032
                    // (work1032d) census escapes are log-only
                    // default-on; Reset clears both.
                    setFlag("tw2-no-clip1031-census.txt", false);
                    setFlag("tw2-no-edram1032-census.txt", false);
                    // work1034a: edram1033 (work1033d) census
                    // escape is log-only default-on; Reset clears it.
                    setFlag("tw2-no-edram1033-census.txt", false);
                    // work1036a: scissor1035 (work1035d) census
                    // escape is log-only default-on; Reset clears it.
                    setFlag("tw2-no-scissor1035-census.txt", false);
                    // work1037a: interp1036 (work1036d) census
                    // escape is log-only default-on; Reset clears it.
                    setFlag("tw2-no-interp1036-census.txt", false);
                    // work1038: wrap1037 (work1037d) census
                    // escape is log-only default-on; Reset clears it.
                    setFlag("tw2-no-wrap1037-census.txt", false);
                    // work1039a: param1038 (work1038) census
                    // escape is log-only default-on; Reset clears it.
                    setFlag("tw2-no-param1038-census.txt", false);
                    // work1040a: vgt1039 (work1039d) census
                    // escape is log-only default-on; Reset clears it.
                    setFlag("tw2-no-vgt1039-census.txt", false);
                    // work1041: dest1040 (work1040d) census
                    // escape is log-only default-on; Reset clears it.
                    setFlag("tw2-no-dest1040-census.txt", false);
                    // work744 heartbeat rebase of work740 fold:
                    // work738 seven default-on fix escapes, still
                    // unregistered at head 8f5bca1 (CI 700); Reset
                    // clears them so no stale copy disables the fix.
                    // (dest1040 already registered by work1041.)
                    setFlag("tw2-no-decl-memo.txt", false);
                    setFlag("tw2-no-desc-bind-cache.txt", false);
                    setFlag("tw2-no-wordfx-sparse.txt", false);
                    setFlag("tw2-no-hash-once.txt", false);
                    setFlag("tw2-audio-no-stale-callback-guard.txt", false);
                    setFlag("tw2-audio-no-start-grace.txt", false);
                    setFlag("tw2-xma-boot-construct-no-backoff.txt", false);
                    // work806 registration gaps: live default-on
                    // escapes / opt-ins that were in neither the
                    // boot inventory nor Reset, plus the texture
                    // escapes and the forbidden/picture-diagnostic
                    // hand flags of the same class Reset already
                    // cleared (alpha-cutout/MSAA/poison/checker).
                    // Other hand escapes remain kept, as disclosed.
                    setFlag("tw2-no-depth24-float.txt", false);
                    setFlag("tw2-no-display-refresh.txt", false);
                    setFlag("tw2-present-movie-flip.txt", false);
                    setFlag("tw2-vsync-timing.txt", false);
                    // work838: movie chunk-id fix is default-on;
                    // Reset clears its legacy escape.
                    setFlag("tw2-usm-legacy-chunk-id.txt", false);
                    clearTextureEscapes806();
                    setFlag("tw2-alias-decline-own-rt.txt", false);
                    setFlag("tw2-force-opaque.txt", false);
                    setFlag("tw2-no-force-opaque.txt", false);
                    setFlag("tw2-color-white.txt", false);
                    setFlag("tw2-no-color-white.txt", false);
                    setFlag("tw2-skip-flat-world.txt", false);
                    setFlag("tw2-present-split.txt", false);
                    setFlag("tw2-magenta.flag", false);
                    setFlag("tw2-resolve-magenta.txt", false);
                    setFlag("tw2-front-clear-magenta.txt", false);
                    setFlag("tw2-single-draw-set.txt", false);
                    setFlag("tw2-srgb-output.txt", false);
                    setFlag("tw2-game-gamma.txt", false);
                    setFlag("tw2-no-game-gamma.txt", false);
                    setFlag("tw2-usm-off.txt", false);
                    setFlag("tw2-ao-final-floor.txt", false);
                    setFlag("tw2-no-ao-final-floor.txt", false);
                    setFlag("tw2-present-poison.txt", false);
                    setFlag("tw2-present-checker.txt", false);
                    setFlag("tw2-present-stretch.txt", false);
                    setFlag("tw2-present-ultrawide.txt", false);
                    applyGpu(0);
                    // work806: Reset turning audio off is an audio
                    // change in this process, same as the audio row.
                    if (flagPresent("tw2-audio-output.txt")
                            || flagPresent("tw2-xma-on.txt")
                            || flagPresent("tw2-audio-virtual.txt")) {
                        audioChangedThisProcess = true;
                    }
                    setFlag("tw2-audio-output.txt", false);
                    setFlag("tw2-xma-on.txt", false);
                    setFlag("tw2-audio-virtual.txt", false);
                    // work918/953 slice C: as the audio row's
                    // Off - deleting these escapes while an
                    // opt-in hand-set in /data/local/tmp survives
                    // would make Reset's "audio Off" boot with
                    // audio on (or the silent clock running), and
                    // with no escape beside the game Reset
                    // changed nothing native reads at all. Write
                    // the escapes while a legacy opt-in survives
                    // (Audio On deletes them); with none, clear
                    // them exactly as before. Arming the latch
                    // here covers the legacy-only shape, where
                    // the beside-game opt-in check above saw
                    // nothing to turn off.
                    if (legacyFlagPresent("tw2-audio-output.txt")
                            || legacyFlagPresent("tw2-xma-on.txt")
                            || legacyFlagPresent(
                                    "tw2-audio-virtual.txt")) {
                        if (!flagPresent("tw2-audio-off.txt")
                                || !flagPresent("tw2-xma-off.txt")
                                || !flagPresent(
                                        "tw2-audio-no-virtual.txt")) {
                            audioChangedThisProcess = true;
                        }
                        setFlag("tw2-audio-off.txt", true);
                        setFlag("tw2-xma-off.txt", true);
                        setFlag("tw2-audio-no-virtual.txt", true);
                    } else {
                        setFlag("tw2-audio-off.txt", false);
                        setFlag("tw2-xma-off.txt", false);
                        setFlag("tw2-audio-no-virtual.txt", false);
                    }
                    setFlag("tw2-audio-quiet.txt", false);
                    setFlag("tw2-audio-loud.txt", false);
                    writeFlagText("tw2-volume.txt", null);
                    File cfg = new File(getFilesDir(), DRIVER_CFG);
                    if (cfg.exists() && !cfg.delete()) {
                        Toast.makeText(this, "Could not clear the driver choice",
                                Toast.LENGTH_LONG).show();
                    }
                    if (!getSharedPreferences("tw2_settings", MODE_PRIVATE).edit()
                            .putBoolean("launcher", true)
                            .putBoolean("fps_meter", false).commit()) {
                        Toast.makeText(this,
                                "Reset could not save launcher/FPS defaults",
                                Toast.LENGTH_LONG).show();
                    }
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
                .show();
        });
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
                if (panelHideGateActive()) {
                    return;
                }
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
                // work961: post() runs before the layout pass of the
                // just-rebuilt body, so driverCardView.getTop() was
                // 0 on the first Drivers open (never laid out) and
                // stale after that - the panel opened at the top.
                // Scroll from a one-shot layout listener instead;
                // pendingDriverScroll clears there, and open always
                // re-sets it, so a listener that fires late (panel
                // closed first) can only scroll a hidden panel.
                settingsScroll.getViewTreeObserver()
                        .addOnGlobalLayoutListener(
                                new android.view.ViewTreeObserver
                                        .OnGlobalLayoutListener() {
                                    @Override
                                    public void onGlobalLayout() {
                                        settingsScroll.getViewTreeObserver()
                                                .removeOnGlobalLayoutListener(this);
                                        if (pendingDriverScroll) {
                                            pendingDriverScroll = false;
                                            if (driverCardView != null) {
                                                settingsScroll.scrollTo(0,
                                                        Math.max(0, driverCardView.getTop() - dp(12)));
                                            }
                                        }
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
        // commit, not apply: a Restart tap right after this kills
        // the process before an async apply reaches disk, and the
        // relaunched process would auto-boot the custom driver.
        boolean saved = getSharedPreferences("tw2_settings", MODE_PRIVATE)
                .edit().putBoolean("launcher", true).commit();
        // work961: report the flip only if it persisted; onCreate
        // re-forces the launcher for a custom driver next launch
        // either way, so a failed commit is named, not hidden.
        logEvent(saved
                ? "settings: launcher turned On - custom driver selected"
                : "settings: launcher On could not be saved - custom "
                        + "driver selected (onCreate re-forces it)");
        return saved;
    }

    private void toastDriverSaved() {
        Toast.makeText(this, gameStarted
                ? "Driver saved - restart to apply"
                : "Driver saved - applies when you press Play",
                Toast.LENGTH_SHORT).show();
    }

    // work882: import/delete workers finish whenever they finish -
    // possibly after the panel was closed, Play was pressed, or the
    // activity was recreated/destroyed. Rebuilding the hidden/dead
    // panel then re-lists driver roots on the main thread for
    // nothing; reopening the panel refreshes it anyway.
    private void refreshSettingsPanelIfVisible() {
        if (!isDestroyed() && !isFinishing() && settingsPanel != null
                && settingsPanel.getVisibility() == View.VISIBLE) {
            refreshSettingsPanel();
        }
    }

    private void confirmDeleteDriver(String version) {
        // work923: deleting a folder an import is still writing
        // into fights the copy (rejected import, or a partial
        // folder left behind); the row is tappable as soon as the
        // partial lib exists.
        // work961: same for a delete already running (see
        // deletingDriver): a second delete, or selecting the
        // version mid-delete, raced the worker's driver.cfg check.
        if (importingDriver || deletingDriver) {
            Toast.makeText(this,
                    importingDriver
                            ? "Driver import running - wait for it to finish"
                            : "Driver delete running - wait for it to finish",
                    Toast.LENGTH_LONG).show();
            return;
        }
        new AlertDialog.Builder(this).setOnDismissListener(dialog -> armPanelHideGate())
                .setTitle("Delete driver?")
                .setMessage(version + " will be removed. If it is the selected "
                        + "driver, the bundled Turnip takes over.")
                .setPositiveButton("Delete", (dialog, which) -> {
                    if (importingDriver || deletingDriver) {
                        Toast.makeText(this,
                                "Driver import/delete running - wait for it to finish",
                                Toast.LENGTH_LONG).show();
                        return;
                    }
                    deletingDriver = true;
                    Thread worker = new Thread(() -> {
                        try {
                            if (!deleteImportedDriver(version)) {
                                toastOnUi("Could not delete " + version
                                        + " - it is still listed below");
                            }
                        } finally {
                            deletingDriver = false;
                            hudHandler.post(this::refreshSettingsPanelIfVisible);
                        }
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
        try {
            String text = readSmallTextFile(cfg, 1024);
            if (text.isEmpty()) {
                return null;
            }
            int end = text.indexOf('\n');
            return (end < 0 ? text : text.substring(0, end)).trim();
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

    // work961: the same validity bar importDriver applies before
    // selecting (size + arm64 ELF). Listing only required a
    // non-empty file, so a process death mid-import (restart tap,
    // crash, kill) left a partial lib listed as a selectable
    // driver forever - the ELF/size check that would have
    // rejected it never ran, and tapping it booted a truncated
    // driver (fallback at best). A real Turnip is ~13 MB; the
    // 1 MiB floor is import's own.
    private static boolean isListedDriverLib(File lib) {
        return lib.isFile() && lib.length() >= 1048576 && isArm64Elf(lib);
    }

    private File driverLibFile(String version) {
        for (File root : driverRoots()) {
            File candidate = new File(root, version + "/libvulkan_freedreno.so");
            // A directory or empty file with that name is not a driver:
            // native FindDriver already searches past it, so listing it
            // here would checkmark a row that can never load.
            if (isListedDriverLib(candidate)) {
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
                if (child.isDirectory() && isListedDriverLib(lib)) {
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
            if (panelHideGateActive()) {
                return;
            }
            // work961: selecting an imported row while a delete
            // worker runs races its driver.cfg cleanup (see
            // deletingDriver). Bundled (delete == null) stays safe.
            if (delete != null && deletingDriver) {
                Toast.makeText(this,
                        "Driver delete running - wait for it to finish",
                        Toast.LENGTH_LONG).show();
                return;
            }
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
            deleteButton.setOnClickListener(v -> {
                if (!panelHideGateActive()) {
                    delete.run();
                }
            });
            row.addView(deleteButton);
        }
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        params.topMargin = dp(6);
        card.addView(row, params);
    }

    // Returns true only when no listed lib for the version remains.
    // work961: delete() results used to be ignored everywhere, the
    // log claimed "deleted" regardless, and driver.cfg was cleared
    // even when the folder survived (read-only FUSE root, file in
    // use) - the row reappeared unselected with no explanation.
    private boolean deleteImportedDriver(String version) {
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
        boolean gone = true;
        for (File root : driverRoots()) {
            if (new File(root, version + "/libvulkan_freedreno.so").exists()) {
                gone = false;
            }
        }
        if (gone && version.equals(readDriverChoiceRaw())) {
            new File(getFilesDir(), DRIVER_CFG).delete();
        }
        logEvent("settings: imported driver " + version
                + (gone ? " deleted" : " DELETE FAILED - still present"));
        return gone;
    }

    // Deletes a driver folder without following symlinks out of it:
    // listFiles() happily recurses through a symlinked directory, so a
    // hand-placed driver folder containing a link to the game folder
    // would delete the game's contents when the driver row is deleted.
    // Only directories whose canonical path stays inside the canonical
    // root are recursed into; a link itself is deleted, its target is not.
    private static boolean deleteTree(File file) {
        try {
            // Expected path is parent-canonical + own name, NOT the
            // file's own canonical path: for a top-level symlinked
            // driver folder those differ, and using its own canonical
            // path made the link look like a real folder and recursed
            // into the target (e.g. a sibling imported driver).
            File parent = file.getAbsoluteFile().getParentFile();
            String expected = parent == null ? file.getCanonicalPath()
                    : parent.getCanonicalPath() + File.separator + file.getName();
            return deleteTreeInside(file, expected);
        } catch (IOException ignored) {
            return file.delete() || !file.exists();
        }
    }

    // expectedPath is where this entry must canonically live (parent
    // canonical path + its own name). A symlinked directory canonicalises
    // somewhere else, so it is deleted as a link and never recursed into,
    // even when its target is a sibling inside the same drivers root.
    private static boolean deleteTreeInside(File file, String expectedPath)
            throws IOException {
        String canonical = file.getCanonicalPath();
        boolean ok = true;
        if (canonical.equals(expectedPath) && file.isDirectory()) {
            File[] children = file.listFiles();
            if (children != null) {
                for (File child : children) {
                    ok = deleteTreeInside(child,
                            canonical + File.separator + child.getName()) && ok;
                }
            }
        }
        return (file.delete() || !file.exists()) && ok;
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

    private void importDriver(Uri uri, String choiceAtStart) {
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
                // work961: skipped entries were unbounded - only
                // copied ones counted, and getNextEntry silently
                // decompresses past a skipped entry, so a zip with
                // a huge non-.so entry (or millions of entries)
                // kept the import worker busy indefinitely with
                // importingDriver latched (select/delete refused).
                // Count every entry and drain skipped ones under
                // the same cumulative cap as copied bytes.
                int totalEntries = 0;
                long skippedBytes = 0;
                while ((entry = zip.getNextEntry()) != null) {
                    if (++totalEntries > 4096) {
                        throw new IOException("import has too many files");
                    }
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
                        byte[] drain = new byte[65536];
                        int dn;
                        while ((dn = zip.read(drain)) > 0) {
                            skippedBytes += dn;
                            if (skippedBytes > importCap) {
                                throw new IOException(
                                        "import exceeds 64 MB cap");
                            }
                        }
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
            hudHandler.post(this::refreshSettingsPanelIfVisible);
            return;
        }
        // work961: auto-select used to override an explicit
        // Bundled Turnip tap (or Reset) made while the import ran.
        // Only select if the choice is still what it was when the
        // import started; the toast then says to tap it to select.
        String choiceNow = readDriverChoiceRaw();
        boolean choiceUnchanged = choiceAtStart == null
                ? choiceNow == null : choiceAtStart.equals(choiceNow);
        boolean selected = choiceUnchanged && writeDriverChoice(version);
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
                + (selected ? ", selected"
                        : choiceUnchanged
                                ? ", NOT selected (cfg write failed)"
                                : ", NOT selected (driver choice changed during import)"));
        hudHandler.post(this::refreshSettingsPanelIfVisible);
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode == 4101 && resultCode == RESULT_OK && data != null
                && data.getData() != null) {
            if (importingDriver || deletingDriver) {
                Toast.makeText(this, importingDriver
                                ? "Driver import already running"
                                : "Driver delete running - wait for it to finish",
                        Toast.LENGTH_SHORT).show();
                return;
            }
            importingDriver = true;
            final Uri picked = data.getData();
            final String choiceAtImportStart = readDriverChoiceRaw();
            Toast.makeText(this, "Importing driver...", Toast.LENGTH_SHORT).show();
            Thread worker = new Thread(() -> {
                try {
                    importDriver(picked, choiceAtImportStart);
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
        // work882: deferredStartup posts this from a worker; if the
        // user backed out (or the activity was recreated) while it
        // scanned storage, launching Settings now pops it up over
        // whatever replaced us. The live instance's own deferred
        // startup asks instead.
        if (isFinishing() || isDestroyed()) {
            logEvent("all-files access: prompt suppressed, activity finishing/destroyed");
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
                        // work961: no Settings screen ever opened, so
                        // no onResume is coming to clear the latch;
                        // leaving it set suppressed every later
                        // prompt in this process (recreation's
                        // deferred startup included).
                        storageAskInFlight = false;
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
        try {
            String text = readSmallTextFile(cfg, 1024);
            int end = text.indexOf('\n');
            String line = (end < 0 ? text : text.substring(0, end)).trim();
            if ("turnip".equals(line)) {
                return "turnip";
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
        try {
            writeTextFileAtomic(cfg, choice);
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
        // work882: once per process. Every onCreate used to wrap the
        // previous instance's handler, so each recreation added a
        // layer that re-wrote the crash block and re-copied the log
        // (and retained the dead activity). The first instance's
        // files dir is the process's, so one handler serves all.
        if (crashHandlerInstalled) {
            return;
        }
        crashHandlerInstalled = true;
        final Thread.UncaughtExceptionHandler previous = Thread.getDefaultUncaughtExceptionHandler();
        Thread.setDefaultUncaughtExceptionHandler(new Thread.UncaughtExceptionHandler() {
            @Override
            public void uncaughtException(Thread t, Throwable e) {
                // work923: write the crash block synchronously, in
                // append mode, to the private log and the sendable
                // public one (fallback if that cannot be opened).
                // This used to call copyLogToPublic(), which spawns
                // a worker that truncate-copies the whole private
                // log - then the previous handler below kills the
                // process, racing that worker: the public log could
                // be left truncated mid-copy with the crash block
                // never reaching it. Append is also the mode the
                // native writer and logEvent already share, so it
                // is safe even when the native side owns the file.
                try {
                    StringWriter sw = new StringWriter();
                    e.printStackTrace(new PrintWriter(sw));
                    String block = "\n*** JAVA CRASH in " + t.getName()
                            + ": " + e + " ***\n" + sw + "\n";
                    appendTo(new File(getFilesDir(), LOG_NAME), block);
                    if (!appendTo(new File(PUBLIC_LOG), block)) {
                        appendTo(new File(fallbackLogPath()), block);
                    }
                } catch (Throwable ignored) {
                    // Nothing useful left to do on this path.
                }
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
    private static volatile boolean copyingLogcat = false;  // work882: static, see copying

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
        long mtime = src.lastModified();
        // work965: size alone was the identity, so a new capture of
        // the same size (native rename over the old one) was never
        // published; and the public copy was truncated in place, so
        // a death mid-copy left it torn where the previous whole
        // copy had been. Temp + rename, size+mtime identity.
        if (size <= 0 || (size == lastLogcatCopiedSize
                && mtime == lastLogcatCopiedMtime)) {
            return;
        }
        File target = new File(PUBLIC_LOGCAT);
        File tmp = new File(target.getParentFile(), LOGCAT_NAME + ".tmp");
        InputStream in = null;
        OutputStream out = null;
        try {
            in = new FileInputStream(src);
            try {
                out = new FileOutputStream(tmp, false);
            } catch (Throwable noPublic) {
                File dir = getExternalFilesDir(null);
                if (dir == null) {
                    return;
                }
                target = new File(dir, LOGCAT_NAME);
                tmp = new File(dir, LOGCAT_NAME + ".tmp");
                out = new FileOutputStream(tmp, false);
            }
            byte[] buf = new byte[8192];
            int n;
            long copied = 0;
            while ((n = in.read(buf)) > 0) {
                out.write(buf, 0, n);
                copied += n;
            }
            out.flush();
            out.close();
            out = null;
            if (!tmp.renameTo(target)) {
                // FUSE rename refusal: direct write is the old shape,
                // kept only as the fallback.
                try (InputStream again = new FileInputStream(tmp);
                     OutputStream direct = new FileOutputStream(target, false)) {
                    while ((n = again.read(buf)) > 0) {
                        direct.write(buf, 0, n);
                    }
                    direct.flush();
                } finally {
                    tmp.delete();
                }
            }
            lastLogcatCopiedSize = copied;
            lastLogcatCopiedMtime = mtime;
            logEvent("previous logcat copied to " + target.getAbsolutePath());
        } catch (Throwable ignored) {
            tmp.delete();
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
    private void copyLogToPublicNow(int generation) {
        // work882: same two-writers hazard copyLogToPublic guards:
        // deferredStartup runs on every onCreate, including a
        // recreation over a running guest (or a same-process
        // relaunch) where the native side already owns PUBLIC_LOG
        // line by line - truncating it here to copy the private log
        // over it is how a log arrives as a tail. First launch of a
        // process: native does not own it yet, copy proceeds.
        try {
            if (nativeOwnsPublicLog()) {
                lastLogTarget = PUBLIC_LOG;
                return;
            }
        } catch (Throwable ignored) {
        }
        File src = new File(getFilesDir(), LOG_NAME);
        if (!src.isFile()) {
            return;
        }
        InputStream in = null;
        OutputStream out = null;
        try {
            in = new FileInputStream(src);
            try {
                out = new FileOutputStream(PUBLIC_LOG, false);
                lastLogTarget = PUBLIC_LOG;
            } catch (Throwable noPublic) {
                // work965: with no external files dir the fallback IS
                // the private source log; opening it truncate-first
                // erased the only copy and then copied the empty file.
                if (fallbackLogPath().equals(src.getAbsolutePath())) {
                    lastLogTarget = fallbackLogPath();
                    return;
                }
                out = new FileOutputStream(fallbackLogPath(), false);
                lastLogTarget = fallbackLogPath();
            }
            byte[] buf = new byte[8192];
            int n;
            // work961: count what was actually copied. Sampling
            // src.length() after the copy claimed bytes appended
            // between the final EOF read and the sample as already
            // published, so hudTick's size check skipped them
            // until the log grew again - a last line before a
            // hang never reached the public copy.
            long copied = 0;
            while ((n = in.read(buf)) > 0) {
                // work923: boot started (or the native side opened
                // the public log) while this copy was running; its
                // offset writes would overwrite native lines.
                if (generation != logCopyGeneration
                        || nativeOwnsPublicLog()) {
                    lastCopiedSize = -1;
                    return;
                }
                out.write(buf, 0, n);
                copied += n;
            }
            out.flush();
            lastCopiedSize = copied;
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
        if (copying.get()) {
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
        // Claim atomically here (after the throwing checks): the
        // deferred thread may be starting copyLogToPublicNowAsync
        // at the same moment.
        if (!copying.compareAndSet(false, true)) {
            return;
        }
        lastCopiedSize = size;
        final int generation = logCopyGeneration;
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
                        // work965: fallback == source when there is
                        // no external files dir (see copyLogToPublicNow).
                        if (fallbackLogPath().equals(src.getAbsolutePath())) {
                            lastLogTarget = fallbackLogPath();
                            return;
                        }
                        out = new FileOutputStream(fallbackLogPath(), false);
                        lastLogTarget = fallbackLogPath();
                    }
                    byte[] buf = new byte[8192];
                    int n;
                    // work965: count what was copied, as work961 did
                    // for copyLogToPublicNow; the pre-copy size sample
                    // left lastCopiedSize behind the published bytes,
                    // so a stopped log was recopied whole once more.
                    long copied = 0;
                    while ((n = in.read(buf)) > 0) {
                        // work923: same boot/native-ownership abort
                        // as copyLogToPublicNow.
                        if (generation != logCopyGeneration
                                || nativeOwnsPublicLog()) {
                            lastCopiedSize = -1;
                            return;
                        }
                        out.write(buf, 0, n);
                        copied += n;
                    }
                    out.flush();
                    lastCopiedSize = copied;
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
                    copying.set(false);
                }
            }
        }).start();
    }

    @Override
    protected void onDestroy() {
        logEvent("onDestroy: " + lifecycleState() + "\n" + Log.getStackTraceString(new Throwable()));
        // work806: a deliberate exit relaunches through the
        // launcher; a recreation (not finishing) keeps the static
        // so the new activity does not boot the guest again.
        if (isFinishing()) {
            processGameStarted = false;
        }
        hudHandler.removeCallbacks(hudTick);
        hudHandler.removeCallbacks(fpsTick);
        hudHandler.removeCallbacks(pendingPadReplay);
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
        // work813: clear the pad on pause. Nothing else ever resets it:
        // the only nativeUpdateInput call site is the overlay callback,
        // and the native side reports the last overlay state with no
        // staleness expiry, so a pause/recreation mid-touch (finger
        // down, or the UP/CANCEL never delivered) latches buttons/stick
        // into the guest until the next touch on a recreated overlay.
        pendingPadReport = false;
        hudHandler.removeCallbacks(pendingPadReplay);
        try {
            nativeUpdateInput(0, 0f, 0f, 0f, 0f, 0f, 0f);
        } catch (Throwable ignored) {
        }
        // work961: neither tick chain paused - hudTick kept copying
        // the log and fpsTick kept querying native status every
        // 1-2 s while backgrounded, and the first FPS reading after
        // a pause divided by the whole paused interval (~0 FPS).
        hudHandler.removeCallbacks(hudTick);
        hudHandler.removeCallbacks(fpsTick);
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
        // work961: restart the tick chains onPause stopped
        // (remove first: onCreate also posts them, and a resume
        // without a pause must not duplicate a chain). FPS rebases
        // so the paused interval is not in the first reading.
        hudHandler.removeCallbacks(hudTick);
        hudHandler.postDelayed(hudTick, 500);
        hudHandler.removeCallbacks(fpsTick);
        fpsLastPresents = -1;
        if (fpsOverlay != null
                && fpsOverlay.getVisibility() == View.VISIBLE) {
            hudHandler.postDelayed(fpsTick, 100);
        }
        clearFlagSnapshot();
        // Returning from the all-files-access Settings screen (or a
        // file manager where flags/drivers changed): the cached
        // flag dirs were computed before the grant and would keep
        // describing the old state, in game as well as pre-boot.
        flagDirsCache = null;
        updateHud();
        // work923: a settings panel left open across the trip kept
        // its pre-trip rows (and the audio row's captured
        // audioOn/audioFlagsPresent, which decide whether Play must
        // restart for the change) even though the snapshot was
        // cleared. Rebuild it from storage, scroll preserved, like
        // reopening it.
        if (settingsPanel != null
                && settingsPanel.getVisibility() == View.VISIBLE) {
            refreshSettingsPanel();
        }
        if (!gameStarted) {
            final int statusGen = launcherStatusGen.incrementAndGet();
            Thread refresh = new Thread(() -> {
                final String statusLine = launcherStatusLine();
                hudHandler.post(() -> {
                    if (launcherStatus != null && !gameStarted
                            && statusGen == launcherStatusGen.get()) {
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
            armPanelHideGate();
            clearFlagSnapshot();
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

    // Truncate the digest source and, when that is the public log,
    // its private sibling too (work923): the native side appends the
    // port lines to both, but only the source was ever rolled, so
    // the private log grew by up to a run's budget on every launch
    // and each startup copied the whole accumulation back over the
    // public file. Append-mode writers (native, logEvent) simply
    // continue at the new end of either file.
    private boolean rollRawLogs(File source) {
        try {
            new FileOutputStream(source, false).close();
        } catch (Throwable ignored) {
            return false;
        }
        File priv = new File(getFilesDir(), LOG_NAME);
        if (!priv.getAbsolutePath().equals(source.getAbsolutePath())) {
            try {
                new FileOutputStream(priv, false).close();
            } catch (Throwable ignored) {
            }
        }
        return true;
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
        boolean javaCrash = false;
        int crashTail = 0;
        // work961: offset belongs to one file. digestSource()
        // re-picks public-vs-private every cycle (grant arrives,
        // native creates the public file, public deleted), and
        // the old file's offset was then applied to the new one:
        // head/run-start/crash skipped, or a shorter file reset
        // the offset without clearing the mixed state.
        String digestSourcePath = null;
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
                if (!source.getAbsolutePath().equals(digestSourcePath)) {
                    if (digestSourcePath != null) {
                        distinct.put("<digest source changed to "
                                + source.getName()
                                + "; reading it from its start>", 1);
                    }
                    digestSourcePath = source.getAbsolutePath();
                    offset = 0;
                    partial.setLength(0);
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
                    // work923: caught up by skipping, so an oversized
                    // file can roll now; without this it sat over the
                    // roll size until new data happened to arrive.
                    if (length > RAW_LOG_ROLL_BYTES
                            && rollRawLogs(source)) {
                        digestRolls++;
                        offset = 0;
                        partial.setLength(0);
                    }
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
                            // work885: a run boundary outranks crash capture. The digest
                            // re-reads the append-mode raw log from offset 0 every launch,
                            // and the run-start clear below never cleared the crash block:
                            // a clean run's digest was headed by the previous run's crash,
                            // and an incomplete crash (no end-modules marker: killed or
                            // faulted inside the report) left inCrash set so the next
                            // launch's banner and lines were swallowed into the old crash
                            // block and never reached the digest at all. Same for a banner
                            // landing inside the 60-line crash tail.
                            if (line.contains("===== run start =====")) {
                                crash.setLength(0);
                                inCrash = false;
                                javaCrash = false;
                                crashTail = 0;
                            }
                            if (line.contains("*** NATIVE CRASH")) {
                                inCrash = true;
                                javaCrash = false;
                                crashTail = 0;
                                crash.setLength(0);
                            }
                            // work961: the Java crash block was not
                            // captured at all - its header matched no
                            // essential pattern and its frames fell
                            // into the capped distinct pool, so the
                            // digest (the file that gets sent) could
                            // lose the one Java death it exists to
                            // explain. Capture it like the native
                            // block; its terminator is the blank
                            // line installCrashHandler appends.
                            if (line.contains("*** JAVA CRASH")) {
                                inCrash = true;
                                javaCrash = true;
                                crashTail = 0;
                                crash.setLength(0);
                            }
                            if (inCrash && javaCrash && line.isEmpty()) {
                                inCrash = false;
                                javaCrash = false;
                                continue;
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
                                // work885: sanitised like every other kept line; verbatim
                                // head lines bypassed the v98 size/binary cap, so one
                                // huge or NUL-filled early line could bloat the digest
                                // past every section budget below.
                                head.append(digestSanitize(line)).append('\n');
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
                                // work965: the distinct key was the raw
                                // line (kept/tail/head/crash all
                                // sanitise): up to 600 near-64 KiB
                                // lines held whole in memory, binary
                                // tails included, for a 400-char display.
                                String key = digestSanitize(digestKey(line));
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
                // work923: only once the digest has actually read to
                // the snapshot length. A cycle reads at most
                // DIGEST_MAX_READ_PER_CYCLE, so rolling on length
                // alone truncated a >64 MB log after its first 8 MB
                // were digested and threw the unread rest away
                // (the previous run's tail/crash included).
                if (length > RAW_LOG_ROLL_BYTES && offset >= length) {
                    try {
                        if (!rollRawLogs(source)) {
                            throw new IOException("raw log roll failed");
                        }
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
        // work961: build the whole digest before touching the
        // file, then publish by temp+rename. Opening the target
        // truncate-first (the old shape) destroyed the previous
        // good digest for the whole build+write window every
        // cycle; a death in that window - exactly when the
        // digest matters - left it empty or partial. Rename
        // failure (FUSE) falls back to the direct write.
        {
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
                text.append("# ").append(keptDropped).append(" essential line occurrences past the keep limit (counted per occurrence, not distinct)\n");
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
            byte[] bytes = text.toString().getBytes("UTF-8");
            File tmp = new File(target.getParentFile(), "tw2-digest.tmp");
            boolean published = false;
            try (FileOutputStream tmpOut = new FileOutputStream(tmp, false)) {
                tmpOut.write(bytes);
                tmpOut.flush();
            }
            published = tmp.renameTo(target);
            if (!published) {
                try (FileOutputStream out = new FileOutputStream(target, false)) {
                    out.write(bytes);
                    out.flush();
                } finally {
                    tmp.delete();
                }
            }
        }
    }
}
