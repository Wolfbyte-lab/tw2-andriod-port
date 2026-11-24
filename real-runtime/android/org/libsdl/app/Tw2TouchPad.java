package org.libsdl.app;

/** Independent virtual SDL pad for the phone overlay. No guest memory writes. */
public final class Tw2TouchPad {
    private static final int ID = 0x0F207701;
    private static boolean added;
    private Tw2TouchPad() {}
    private static void ready() {
        if (added) return;
        SDLControllerManager.nativeAddJoystick(ID,"TW2 phone touch pad","tw2-touch-pad",0,0,0x7fff,6,0x3f,0,false,false,false,false);
        SDLControllerManager.onNativeJoy(ID,4,-1f);
        SDLControllerManager.onNativeJoy(ID,5,-1f);
        added = true;
    }
    public static synchronized void attach() { ready(); }
    public static synchronized void button(int key, boolean held) {
        ready();
        if (held) SDLControllerManager.onNativePadDown(ID,key,0);
        else SDLControllerManager.onNativePadUp(ID,key,0);
    }
    public static synchronized void stick(boolean right,float x,float y) {
        ready(); int axis = right ? 2 : 0;
        SDLControllerManager.onNativeJoy(ID,axis,Math.max(-1f,Math.min(1f,x)));
        SDLControllerManager.onNativeJoy(ID,axis+1,Math.max(-1f,Math.min(1f,y)));
    }
    public static synchronized void trigger(boolean right,boolean held) {
        ready(); SDLControllerManager.onNativeJoy(ID,right ? 5 : 4,held ? 1f : -1f);
    }
    public static synchronized void detach() {
        if (!added) return;
        reset(); SDLControllerManager.nativeRemoveJoystick(ID); added = false;
    }
    public static synchronized void reset() {
        if (!added) return;
        int[] keys = {96,97,99,100,102,103,106,107,108,109,19,20,21,22};
        for (int key : keys) SDLControllerManager.onNativePadUp(ID,key,0);
        for (int axis=0;axis<4;axis++) SDLControllerManager.onNativeJoy(ID,axis,0f);
        SDLControllerManager.onNativeJoy(ID,4,-1f); SDLControllerManager.onNativeJoy(ID,5,-1f);
    }
}
