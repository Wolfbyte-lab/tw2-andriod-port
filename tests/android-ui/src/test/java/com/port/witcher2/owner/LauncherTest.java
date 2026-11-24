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
  assertEquals(9,layout.getChildCount());
  assertTrue(((Button)layout.getChildAt(8)).isEnabled());
  assertFalse(((Button)layout.getChildAt(7)).isEnabled());
  assertFalse(((Button)layout.getChildAt(4)).isEnabled());assertFalse(((Button)layout.getChildAt(2)).isEnabled());
  View view=a.getWindow().getDecorView();int w=1080,h=1920;
  view.measure(View.MeasureSpec.makeMeasureSpec(w,View.MeasureSpec.EXACTLY),View.MeasureSpec.makeMeasureSpec(h,View.MeasureSpec.EXACTLY));view.layout(0,0,w,h);
  Bitmap bitmap=Bitmap.createBitmap(w,h,Bitmap.Config.ARGB_8888);view.draw(new Canvas(bitmap));
  try(FileOutputStream out=new FileOutputStream("/downloads/tw2-launcher-robolectric-api33.png")){bitmap.compress(Bitmap.CompressFormat.PNG,100,out);}
 }
 @Test public void localLogIsBoundedAndIgnoresNonLogs() throws Exception {
  File root=java.nio.file.Files.createTempDirectory("local-logs").toFile();
  File log=new File(root,"runtime.log");
  try(FileOutputStream out=new FileOutputStream(log)){for(int i=0;i<2000;i++)out.write(("line "+i+"\n").getBytes("UTF-8"));}
  File unrelated=new File(root,"unrelated.bin");try(FileOutputStream out=new FileOutputStream(unrelated)){out.write("DO_NOT_READ".getBytes("UTF-8"));}
  String text=LauncherActivity.readLocalLogTail(root);
  assertTrue(text.contains("line 1999"));assertTrue(text.length()<16500);assertFalse(text.contains("DO_NOT_READ"));
 }
 @Test public void readsStageWithoutClaimingGameplay() throws Exception {
  org.robolectric.android.controller.ActivityController<LauncherActivity> c=Robolectric.buildActivity(LauncherActivity.class).setup();
  LauncherActivity a=c.get();
  try(FileOutputStream out=new FileOutputStream(new File(a.getExternalFilesDir(null),"runtime-stage.txt"))){out.write("XEX loaded, guest thread not started".getBytes(java.nio.charset.StandardCharsets.UTF_8));}
  c.pause().resume();
  java.lang.reflect.Field f=LauncherActivity.class.getDeclaredField("lastStage");f.setAccessible(true);
  String text=((TextView)f.get(a)).getText().toString();assertTrue(text.contains("not gameplay proof"));assertTrue(text.contains("not started"));
 }

 @Test public void leavingForegroundCancelsPrivateBuild() throws Exception {
  org.robolectric.android.controller.ActivityController<LauncherActivity> c=Robolectric.buildActivity(LauncherActivity.class).setup();LauncherActivity a=c.get();
  java.lang.reflect.Field busy=LauncherActivity.class.getDeclaredField("busy");busy.setAccessible(true);busy.setBoolean(a,true);
  c.pause().stop();java.lang.reflect.Field cancel=LauncherActivity.class.getDeclaredField("buildCancelled");cancel.setAccessible(true);
  assertTrue(((java.util.concurrent.atomic.AtomicBoolean)cancel.get(a)).get());
 }
}
