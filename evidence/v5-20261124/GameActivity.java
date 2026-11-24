package com.port.witcher2.owner;

import org.libsdl.app.SDLActivity;

/** SDL owns native surface, input and pause/resume lifecycle. */
public final class GameActivity extends SDLActivity {
    private TouchOverlay controls;
    private static native boolean nativeOpenTouchDevice();
    private static native void nativeCloseTouchDevice();
    @Override protected void onCreate(android.os.Bundle state) {
        super.onCreate(state);
        if (mLayout == null) return; // SDL can stop early after a library-load error.
        controls = new TouchOverlay(this);
        controls.setEnabled(false);
        mLayout.addView(controls,new android.view.ViewGroup.LayoutParams(-1,-1));
    }
    /** Called only after native runtime input is attached to its SDL window. */
    public void onNativeInputReady() {
        runOnUiThread(() -> {
            if (isFinishing() || isDestroyed() || controls == null) return;
            org.libsdl.app.Tw2TouchPad.attach();
            // Keep a native joystick handle open before accepting first input.
            controls.setEnabled(nativeOpenTouchDevice());
            org.libsdl.app.Tw2TouchPad.reset();
        });
    }
    /** SDL picks portrait from window w/h; this game is landscape only. */
    @Override public void setOrientationBis(int w,int h,boolean resizable,String hint) {
        setRequestedOrientation(android.content.pm.ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE);
    }
    @Override protected void onPause() {
        if(controls!=null)controls.releaseAll();
        super.onPause();
    }
    @Override protected void onDestroy() {
        if (controls != null) {
            controls.releaseAll();
            nativeCloseTouchDevice();
            org.libsdl.app.Tw2TouchPad.detach();
        }
        super.onDestroy();
    }
    @Override protected String[] getLibraries() {
        return new String[] {"SDL3", "rexruntime", "tw2_owner_main"};
    }
}
