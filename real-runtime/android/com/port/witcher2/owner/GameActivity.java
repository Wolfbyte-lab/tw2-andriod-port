package com.port.witcher2.owner;

import org.libsdl.app.SDLActivity;

/** SDL owns native surface, input and pause/resume lifecycle. */
public final class GameActivity extends SDLActivity {
    private TouchOverlay controls;
    @Override protected void onCreate(android.os.Bundle state) {
        super.onCreate(state);
        if (mLayout == null) return; // SDL can stop early after a library-load error.
        controls = new TouchOverlay(this);
        mLayout.addView(controls,new android.view.ViewGroup.LayoutParams(-1,-1));
    }
    @Override protected void onPause() {
        if(controls!=null)controls.releaseAll();
        super.onPause();
    }
    @Override protected void onDestroy() {
        org.libsdl.app.Tw2TouchPad.detach();
        super.onDestroy();
    }
    @Override protected String[] getLibraries() {
        return new String[] {"SDL3", "rexruntime", "tw2_owner_main"};
    }
}
