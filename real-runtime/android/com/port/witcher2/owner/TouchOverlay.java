package com.port.witcher2.owner;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.view.MotionEvent;
import android.view.View;
import android.view.KeyEvent;
import android.util.SparseIntArray;
import org.libsdl.app.Tw2TouchPad;

/** Multitouch overlay prototype. Geometry scales with the actual landscape view. */
final class TouchOverlay extends View {
    private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final SparseIntArray pointerControl = new SparseIntArray();
    //0/1 sticks;2.. buttons/triggers. All positions normalized to landscape size.
    private static final float[][] POS = {
        {.14f,.70f},{.72f,.76f},{.90f,.72f},{.96f,.56f},{.84f,.56f},{.90f,.40f},
        {.12f,.13f},{.25f,.13f},{.75f,.13f},{.88f,.13f},{.43f,.10f},{.57f,.10f},
        {.36f,.70f},{.36f,.89f},{.29f,.80f},{.43f,.80f},{.14f,.38f},{.76f,.38f}
    };
    private static final String[] LABEL = {"L","R","A","B","X","Y","LB","LT","RT","RB","Back","Start","Up","Down","Left","Right","L3","R3"};
    private static final int[] KEYS = {0,0,KeyEvent.KEYCODE_BUTTON_A,KeyEvent.KEYCODE_BUTTON_B,KeyEvent.KEYCODE_BUTTON_X,KeyEvent.KEYCODE_BUTTON_Y,
        KeyEvent.KEYCODE_BUTTON_L1,0,0,KeyEvent.KEYCODE_BUTTON_R1,KeyEvent.KEYCODE_BUTTON_SELECT,KeyEvent.KEYCODE_BUTTON_START,
        KeyEvent.KEYCODE_DPAD_UP,KeyEvent.KEYCODE_DPAD_DOWN,KeyEvent.KEYCODE_DPAD_LEFT,KeyEvent.KEYCODE_DPAD_RIGHT,KeyEvent.KEYCODE_BUTTON_THUMBL,KeyEvent.KEYCODE_BUTTON_THUMBR};
    private final float[] axis = new float[4];
    TouchOverlay(Context context) { super(context); setFocusable(false); setContentDescription("Experimental touch gamepad controls"); }
    private float radius(int control) { return Math.min(getWidth(),getHeight()) * (control<2 ? .13f : .063f); }
    @Override protected void onDraw(Canvas canvas) {
        super.onDraw(canvas);
        for(int i=0;i<POS.length;i++) {
            float x=POS[i][0]*getWidth(), y=POS[i][1]*getHeight(),r=radius(i);
            paint.setStyle(Paint.Style.FILL); paint.setColor(Color.argb(70,20,20,20)); canvas.drawCircle(x,y,r,paint);
            paint.setStyle(Paint.Style.STROKE);paint.setStrokeWidth(2);paint.setColor(Color.argb(170,255,255,255));canvas.drawCircle(x,y,r,paint);
            paint.setStyle(Paint.Style.FILL);paint.setTextAlign(Paint.Align.CENTER);paint.setTextSize(r*.65f);canvas.drawText(LABEL[i],x,y+r*.22f,paint);
            if(i<2){paint.setColor(Color.argb(140,255,255,255));canvas.drawCircle(x+axis[i*2]*r*.65f,y+axis[i*2+1]*r*.65f,r*.28f,paint);}
        }
    }
    private int hit(float x,float y) {
        for(int i=POS.length-1;i>=0;i--) {float dx=x-POS[i][0]*getWidth(),dy=y-POS[i][1]*getHeight(),r=radius(i);if(dx*dx+dy*dy<=r*r)return i;}
        return -1;
    }
    private void updateStick(int control,float x,float y) {
        float r=radius(control),dx=(x-POS[control][0]*getWidth())/r,dy=(y-POS[control][1]*getHeight())/r;
        float length=(float)Math.sqrt(dx*dx+dy*dy);if(length>1){dx/=length;dy/=length;}
        axis[control*2]=dx;axis[control*2+1]=dy;Tw2TouchPad.stick(control==1,dx,dy);invalidate();
    }
    private void press(int control,boolean held) {
        if(control<2){if(!held){axis[control*2]=axis[control*2+1]=0;Tw2TouchPad.stick(control==1,0,0);invalidate();}}
        else if(control==7||control==8)Tw2TouchPad.trigger(control==8,held);
        else Tw2TouchPad.button(KEYS[control],held);
    }
    void releaseAll() { pointerControl.clear();for(int i=0;i<axis.length;i++)axis[i]=0;Tw2TouchPad.reset();invalidate(); }
    @Override public boolean onTouchEvent(MotionEvent event) {
        if (!isEnabled()) return true;
        int action=event.getActionMasked(),index=event.getActionIndex();
        if(action==MotionEvent.ACTION_CANCEL){releaseAll();return true;}
        if(action==MotionEvent.ACTION_DOWN||action==MotionEvent.ACTION_POINTER_DOWN){
            int control=hit(event.getX(index),event.getY(index));
            if(control>=0){
                // A control may be owned by only one pointer, preventing stuck releases.
                boolean owned=false;for(int i=0;i<pointerControl.size();i++)if(pointerControl.valueAt(i)==control)owned=true;
                if(!owned){pointerControl.put(event.getPointerId(index),control);press(control,true);if(control<2)updateStick(control,event.getX(index),event.getY(index));}
            }
            return true;
        }
        if(action==MotionEvent.ACTION_MOVE){for(int i=0;i<event.getPointerCount();i++){int c=pointerControl.get(event.getPointerId(i),-1);if(c>=0&&c<2)updateStick(c,event.getX(i),event.getY(i));}return true;}
        if(action==MotionEvent.ACTION_UP||action==MotionEvent.ACTION_POINTER_UP){int id=event.getPointerId(index),c=pointerControl.get(id,-1);if(c>=0){press(c,false);pointerControl.delete(id);}if(action==MotionEvent.ACTION_UP)performClick();return true;}
        return true;
    }
    @Override public boolean performClick(){super.performClick();return true;}
}
