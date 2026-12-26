package com.port.witcher2;

import android.app.Activity;
import android.app.PendingIntent;  // tw2de (2026-12-16): the restart that applies a driver change
import android.content.Intent;
import android.graphics.Color;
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
import android.view.WindowManager;
import android.widget.Button;
import android.widget.FrameLayout;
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
    private static String lastLogTarget = "";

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
    // tw2de (2026-12-14, Turnip import): the driver this boot uses. "system" is the phone's own driver;
    // "turnip" is the folder <files>/drivers/turnip with libvulkan_freedreno.so and vulkan.adrenotools.json.
    // The choice is a file the native side reads once at startup, so switching it needs a restart.
    private Button driverButton;
    private static final String DRIVER_CFG = "driver.cfg";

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
    private String crashTail = "";
    private long lastCopiedSize = -1;
    private long lastLogcatCopiedSize = -1;
    private volatile boolean copying = false;

    private final Handler hudHandler = new Handler(Looper.getMainLooper());
    private final Runnable hudTick = new Runnable() {
        @Override
        public void run() {
            updateHud();
            copyLogToPublic();
            copyPreviousLogcat();
            hudHandler.postDelayed(this, 2000);
        }
    };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        logEvent("onCreate: " + lifecycleState());

        File logFile = new File(getFilesDir(), LOG_NAME);
        crashTail = lastRunReport(logFile);
        // Publish the previous run's private log before anything else can die.
        // The native side now writes the public file line by line as well, but
        // this covers a run that ended before that file could be opened.
        copyLogToPublicNow();
        installCrashHandler();
        startLogDigest();
        nativeInit(getFilesDir().getAbsolutePath());

        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);

        FrameLayout root = new FrameLayout(this);
        root.setBackgroundColor(Color.BLACK);

        SurfaceView surfaceView = new SurfaceView(this);
        surfaceView.getHolder().addCallback(this);
        root.addView(surfaceView);

        TouchOverlayView touchOverlay = new TouchOverlayView(this,
            (buttons, lx, ly, rx, ry, lt, rt) -> {
                nativeUpdateInput(buttons, lx, ly, rx, ry, lt, rt);
                updateHud();
            }
        );
        root.addView(touchOverlay);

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

        driverButton = new Button(this);
        driverButton.setTextSize(12f);
        driverButton.setAlpha(0.75f);
        driverButton.setText(driverButtonLabel(readDriverChoice()));
        FrameLayout.LayoutParams driverParams = new FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.WRAP_CONTENT,
            FrameLayout.LayoutParams.WRAP_CONTENT,
            Gravity.BOTTOM | Gravity.START
        );
        driverButton.setOnClickListener(v -> {
            String next = "system".equals(readDriverChoice()) ? "turnip" : "system";
            writeDriverChoice(next);
            driverButton.setText(driverButtonLabel(next));
            logEvent("driver switched to " + next + " (restarting to apply)");
            updateHud();
            restartToApplyDriver();
        });
        root.addView(driverButton, driverParams);

        setContentView(root);
        checkStoragePermission();
        updateHud();
        // The status line has to keep moving while the guest boots: a frozen HUD
        // cannot tell a hang from a slow first frame.
        hudHandler.postDelayed(hudTick, 500);
        copyLogToPublic();
    }

    private void checkStoragePermission() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            if (!Environment.isExternalStorageManager()) {
                // tw2de (2026-12-11, v88): starting another activity stops this one, and a stopped activity loses its
                // surface. If the runs that die at three seconds are dying because of this line, this is the line that
                // says so.
                logEvent("all-files access NOT granted: starting the Settings screen, which stops this activity");
                try {
                    Intent intent = new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION);
                    intent.setData(Uri.parse("package:" + getPackageName()));
                    startActivity(intent);
                } catch (Exception e) {
                    Intent intent = new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION);
                    startActivity(intent);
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
    }

    // tw2de (2026-12-14, Turnip import): the driver choice lives in one line of a file the native side reads
    // before it touches Vulkan. Nothing here can break a boot: an unreadable or unknown value means the
    // system driver, which is what every build before this one used.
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
            // No file yet, or unreadable: the system driver.
        }
        return "system";
    }

    private void writeDriverChoice(String choice) {
        File cfg = new File(getFilesDir(), DRIVER_CFG);
        try (FileWriter writer = new FileWriter(cfg, false)) {
            writer.write(choice);
            writer.write("\n");
        } catch (IOException e) {
            logEvent("could not write " + DRIVER_CFG + ": " + e.getMessage());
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
        if ("system".equals(choice)) {
            return "Driver: System";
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
            in.skip(from);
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
        updateHud();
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
