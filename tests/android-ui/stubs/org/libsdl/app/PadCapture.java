package org.libsdl.app;
public final class PadCapture {
 public static boolean held(int key){return SDLControllerManager.buttons.contains(key);}
 public static float axis(int axis){return SDLControllerManager.axes[axis];}
}
