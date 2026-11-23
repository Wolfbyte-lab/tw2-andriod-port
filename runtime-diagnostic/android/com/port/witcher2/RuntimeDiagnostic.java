package com.port.witcher2;

public final class RuntimeDiagnostic {
    static {
        System.loadLibrary("SDL3");
        org.libsdl.app.SDL.initialize();
        org.libsdl.app.SDL.setupJNI();
        System.loadLibrary("mspack");
        System.loadLibrary("libavutil");
        System.loadLibrary("libavcodec");
        System.loadLibrary("rexruntime");
        System.loadLibrary("tw2_rex_diagnostic");
    }
    private RuntimeDiagnostic() {}
    public static native String nativeAbiCheck();
    public static native String nativeToolModeCheck(String gameRoot, String userRoot);
}
