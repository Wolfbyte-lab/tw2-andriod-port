package org.libsdl.app;
import java.util.*;
final class SDLControllerManager {
 static int adds; static final float[] axes=new float[6];static final Set<Integer> buttons=new HashSet<>();
 static void nativeAddJoystick(int id,String n,String d,int a,int b,int c,int count,int mask,int hats,boolean x,boolean y,boolean z,boolean w){adds++;if(count!=6||mask!=0x3f)throw new AssertionError();}
 static void nativeRemoveJoystick(int id){}
 static boolean onNativePadDown(int id,int key,int scan){buttons.add(key);return true;}
 static boolean onNativePadUp(int id,int key,int scan){buttons.remove(key);return true;}
 static void onNativeJoy(int id,int axis,float value){axes[axis]=value;}
}
