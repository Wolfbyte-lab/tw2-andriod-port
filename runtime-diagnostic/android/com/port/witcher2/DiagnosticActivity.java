package com.port.witcher2;

import android.app.Activity;
import android.os.Bundle;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.TextView;
import java.io.File;

/** Separate test app. No permissions, networking, game files or game launch. */
public final class DiagnosticActivity extends Activity {
    private TextView report;
    private Button run;
    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        LinearLayout layout = new LinearLayout(this);
        layout.setOrientation(LinearLayout.VERTICAL);
        int pad = Math.round(20 * getResources().getDisplayMetrics().density);
        layout.setPadding(pad, pad, pad, pad);
        report = new TextView(this);
        report.setTextSize(18);
        report.setText("TW2 runtime diagnostic\n\nThis is NOT the game. It checks native library loading and a synthetic ABI call.\n\nNo game files or storage permissions are needed. Tool-mode setup uses this app's private folders only.\n\nTap Run checks, then send a screenshot of the result.");
        run = new Button(this);
        run.setText("Run checks");
        run.setOnClickListener(v -> runChecks());
        layout.addView(report);
        layout.addView(run);
        setContentView(layout);
    }
    private void runChecks() {
        run.setEnabled(false);
        report.setText("Checking native libraries and tool-mode runtime. No game is being launched...");
        new Thread(() -> {
            String result;
            try {
                String abi = RuntimeDiagnostic.nativeAbiCheck();
                File game = new File(getFilesDir(), "empty-game");
                File user = new File(getFilesDir(), "runtime-user");
                if ((!game.isDirectory() && !game.mkdirs()) || (!user.isDirectory() && !user.mkdirs())) {
                    throw new IllegalStateException("Cannot create private test folders");
                }
                result = abi + "\n\n" + RuntimeDiagnostic.nativeToolModeCheck(game.getAbsolutePath(), user.getAbsolutePath());
            } catch (Throwable error) {
                result = "Diagnostic failed:\n" + error.getClass().getSimpleName() + ": " + error.getMessage();
            }
            final String text = result + "\n\nNo XEX loaded. No game executed.\nSend a screenshot of this result.";
            runOnUiThread(() -> report.setText(text));
        }, "tw2-runtime-check").start();
    }
}
