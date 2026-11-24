package com.port.witcher2.owner;
import org.junit.*;import org.junit.runner.RunWith;import org.robolectric.*;import org.robolectric.annotation.*;
import android.graphics.*;import android.view.*;import java.io.*;import static org.junit.Assert.*;import org.libsdl.app.*;
@RunWith(RobolectricTestRunner.class) @Config(sdk=33,manifest=Config.NONE) @GraphicsMode(GraphicsMode.Mode.NATIVE)
public class TouchOverlayTest {
 @Test public void actualMotionEventsReleaseButtonsAndCancelStick()throws Exception{
  TouchOverlay v=new TouchOverlay(RuntimeEnvironment.getApplication());v.layout(0,0,2400,1080);
  v.setEnabled(false);
  MotionEvent blocked=MotionEvent.obtain(0,0,MotionEvent.ACTION_DOWN,2160,778,0);v.onTouchEvent(blocked);blocked.recycle();assertFalse(PadCapture.held(96));
  v.setEnabled(true);
  MotionEvent down=MotionEvent.obtain(1,1,MotionEvent.ACTION_DOWN,2160,778,0);v.onTouchEvent(down);down.recycle();assertTrue(PadCapture.held(96));
  MotionEvent up=MotionEvent.obtain(1,2,MotionEvent.ACTION_UP,2160,778,0);v.onTouchEvent(up);up.recycle();assertFalse(PadCapture.held(96));
  MotionEvent stick=MotionEvent.obtain(3,3,MotionEvent.ACTION_DOWN,400,700,0);v.onTouchEvent(stick);stick.recycle();assertTrue(PadCapture.axis(0)>0);assertTrue(PadCapture.axis(1)<0);
  MotionEvent cancel=MotionEvent.obtain(3,4,MotionEvent.ACTION_CANCEL,400,700,0);v.onTouchEvent(cancel);cancel.recycle();assertEquals(0f,PadCapture.axis(0),0f);assertEquals(-1f,PadCapture.axis(4),0f);
  Bitmap b=Bitmap.createBitmap(2400,1080,Bitmap.Config.ARGB_8888);Canvas c=new Canvas(b);c.drawColor(Color.rgb(45,55,65));v.draw(c);
  try(FileOutputStream out=new FileOutputStream("/downloads/tw2-overlay-robolectric-api33.png")){b.compress(Bitmap.CompressFormat.PNG,100,out);}
  Tw2TouchPad.detach();
 }
}
