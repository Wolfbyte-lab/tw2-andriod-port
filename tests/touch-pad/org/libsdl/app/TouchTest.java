package org.libsdl.app;
public class TouchTest {
 public static void main(String[]args){
  Tw2TouchPad.button(96,true);
  if(SDLControllerManager.adds!=1||SDLControllerManager.axes[4]!=-1||SDLControllerManager.axes[5]!=-1)throw new AssertionError("neutral triggers");
  Tw2TouchPad.stick(false,2,-2);
  if(SDLControllerManager.axes[0]!=1||SDLControllerManager.axes[1]!=-1)throw new AssertionError("clamp");
  Tw2TouchPad.trigger(true,true);if(SDLControllerManager.axes[5]!=1)throw new AssertionError("RT");
  Tw2TouchPad.button(106,true);Tw2TouchPad.button(107,true);
  Tw2TouchPad.reset();if(!SDLControllerManager.buttons.isEmpty())throw new AssertionError("stuck button");
  for(int i=0;i<4;i++)if(SDLControllerManager.axes[i]!=0)throw new AssertionError("stuck axis");
  if(SDLControllerManager.axes[4]!=-1||SDLControllerManager.axes[5]!=-1||SDLControllerManager.adds!=1)throw new AssertionError("reset");
  System.out.println("PASS virtual pad registers once, triggers neutral, axes clamp and reset releases held state. JNI/device unverified.");
 }
}
