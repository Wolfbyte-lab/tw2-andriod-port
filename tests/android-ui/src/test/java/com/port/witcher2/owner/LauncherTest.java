package com.port.witcher2.owner;
import org.junit.*;import org.junit.runner.RunWith;import org.robolectric.*;import org.robolectric.annotation.*;
import android.graphics.*;import android.view.*;import android.widget.*;import java.io.*;
import static org.junit.Assert.*;
@RunWith(RobolectricTestRunner.class)
@Config(sdk=33,manifest=Config.NONE,qualifiers="en-rUS-w393dp-h851dp-xhdpi")
@GraphicsMode(GraphicsMode.Mode.NATIVE)
public class LauncherTest {
 @Test public void initialScreenIsSafeAndRenders() throws Exception {
  RuntimeEnvironment.getApplication().setTheme(android.R.style.Theme_Material_Light_NoActionBar);
  org.robolectric.android.controller.ActivityController<LauncherActivity> controller=Robolectric.buildActivity(LauncherActivity.class);
  controller.get().setTheme(android.R.style.Theme_Material_Light_NoActionBar);
  LauncherActivity a=controller.setup().get();
  ScrollView scroll=(ScrollView)((android.view.ViewGroup)a.findViewById(android.R.id.content)).getChildAt(0);
  LinearLayout layout=(LinearLayout)scroll.getChildAt(0);
  assertEquals(5,layout.getChildCount());
  assertFalse(((Button)layout.getChildAt(4)).isEnabled());assertFalse(((Button)layout.getChildAt(2)).isEnabled());
  View view=a.getWindow().getDecorView();int w=1080,h=1920;
  view.measure(View.MeasureSpec.makeMeasureSpec(w,View.MeasureSpec.EXACTLY),View.MeasureSpec.makeMeasureSpec(h,View.MeasureSpec.EXACTLY));view.layout(0,0,w,h);
  Bitmap bitmap=Bitmap.createBitmap(w,h,Bitmap.Config.ARGB_8888);view.draw(new Canvas(bitmap));
  try(FileOutputStream out=new FileOutputStream("/downloads/tw2-launcher-robolectric-api33.png")){bitmap.compress(Bitmap.CompressFormat.PNG,100,out);}
 }
}
