package com.port.witcher2;

import android.app.Activity;
import android.content.Intent;
import android.graphics.Color;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.provider.Settings;
import android.view.Gravity;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.WindowManager;
import android.widget.FrameLayout;
import android.widget.TextView;

public class MainActivity extends Activity implements SurfaceHolder.Callback {

    static {
        System.loadLibrary("witcher2_port");
    }

    public native void nativeOnSurfaceCreated(Surface surface, String xexPath);
    public native void nativeOnSurfaceDestroyed();
    public native void nativeUpdateInput(int buttons, float lx, float ly, float rx, float ry, float lt, float rt);
    public native String nativeGetStatusReport();

    private TextView hudOverlay;

    private final android.os.Handler hudHandler = new android.os.Handler(android.os.Looper.getMainLooper());
    private final Runnable hudTick = new Runnable() {
        @Override
        public void run() {
            updateHud();
            hudHandler.postDelayed(this, 2000);
        }
    };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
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

        hudOverlay = new TextView(this);
        hudOverlay.setTextColor(Color.GREEN);
        hudOverlay.setTextSize(13f);
        hudOverlay.setPadding(24, 16, 24, 16);
        hudOverlay.setBackgroundColor(Color.argb(140, 0, 0, 0));
        FrameLayout.LayoutParams params = new FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.WRAP_CONTENT,
            FrameLayout.LayoutParams.WRAP_CONTENT,
            Gravity.TOP | Gravity.CENTER_HORIZONTAL
        );
        root.addView(hudOverlay, params);

        setContentView(root);
        checkStoragePermission();
        updateHud();
        // The status line has to keep moving while the guest boots: a frozen HUD
        // cannot tell a hang from a slow first frame.
        hudHandler.postDelayed(hudTick, 2000);
    }

    private void checkStoragePermission() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            if (!Environment.isExternalStorageManager()) {
                try {
                    Intent intent = new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION);
                    intent.setData(Uri.parse("package:" + getPackageName()));
                    startActivity(intent);
                } catch (Exception e) {
                    Intent intent = new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION);
                    startActivity(intent);
                }
            }
        }
    }

    private void updateHud() {
        if (hudOverlay != null) {
            hudOverlay.setText(nativeGetStatusReport());
        }
    }

    @Override
    protected void onDestroy() {
        hudHandler.removeCallbacks(hudTick);
        super.onDestroy();
    }

    @Override
    protected void onResume() {
        super.onResume();
        updateHud();
    }

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        nativeOnSurfaceCreated(holder.getSurface(), null);
        updateHud();
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        updateHud();
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        nativeOnSurfaceDestroyed();
    }
}
