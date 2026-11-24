package com.port.witcher2.owner;

import org.libsdl.app.SDLActivity;

/** SDL owns native surface, input and pause/resume lifecycle. */
public final class GameActivity extends SDLActivity {
    @Override protected String[] getLibraries() {
        return new String[] {"SDL3", "rexruntime", "tw2_owner_main"};
    }
}
