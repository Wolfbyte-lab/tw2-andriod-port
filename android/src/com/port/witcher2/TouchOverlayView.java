package com.port.witcher2;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.view.MotionEvent;
import android.view.View;

public class TouchOverlayView extends View {
    public interface InputListener {
        void onInputChanged(int buttons, float lx, float ly, float rx, float ry, float lt, float rt);
    }

    // XInput Button Bitmasks
    public static final int XINPUT_DPAD_UP    = 0x0001;
    public static final int XINPUT_DPAD_DOWN  = 0x0002;
    public static final int XINPUT_DPAD_LEFT  = 0x0004;
    public static final int XINPUT_DPAD_RIGHT = 0x0008;
    public static final int XINPUT_START      = 0x0010;
    public static final int XINPUT_BACK       = 0x0020;
    public static final int XINPUT_LB         = 0x0100;
    public static final int XINPUT_RB         = 0x0200;
    public static final int XINPUT_A          = 0x1000;
    public static final int XINPUT_B          = 0x2000;
    public static final int XINPUT_X          = 0x4000;
    public static final int XINPUT_Y          = 0x8000;

    private final Paint circlePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint fillPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint textPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final InputListener listener;

    private int activeButtons = 0;
    private float leftStickX = 0f, leftStickY = 0f;
    private float rightStickX = 0f, rightStickY = 0f;
    private float leftTrigger = 0f, rightTrigger = 0f;

    private int leftPointerId = -1;
    private int rightPointerId = -1;

    public TouchOverlayView(Context context, InputListener listener) {
        super(context);
        this.listener = listener;

        circlePaint.setStyle(Paint.Style.STROKE);
        circlePaint.setStrokeWidth(4f);
        circlePaint.setColor(Color.argb(150, 220, 220, 220));

        fillPaint.setStyle(Paint.Style.FILL);
        fillPaint.setColor(Color.argb(70, 255, 255, 255));

        textPaint.setColor(Color.WHITE);
        textPaint.setTextSize(34f);
        textPaint.setTextAlign(Paint.Align.CENTER);
    }

    @Override
    protected void onDraw(Canvas canvas) {
        super.onDraw(canvas);
        float w = getWidth();
        float h = getHeight();

        // عصا الحركة اليسرى (Left Analog)
        float lBaseX = w * 0.14f, lBaseY = h * 0.72f, stickR = h * 0.15f;
        canvas.drawCircle(lBaseX, lBaseY, stickR, circlePaint);
        canvas.drawCircle(lBaseX + leftStickX * stickR * 0.6f, lBaseY + leftStickY * stickR * 0.6f, stickR * 0.4f, fillPaint);

        // عصا الكاميرا اليمنى (Right Analog)
        float rBaseX = w * 0.68f, rBaseY = h * 0.78f, rStickR = h * 0.11f;
        canvas.drawCircle(rBaseX, rBaseY, rStickR, circlePaint);
        canvas.drawCircle(rBaseX + rightStickX * rStickR * 0.6f, rBaseY + rightStickY * rStickR * 0.6f, rStickR * 0.4f, fillPaint);

        // أزرار A, B, X, Y
        float btnCenterX = w * 0.86f, btnCenterY = h * 0.68f, offset = h * 0.14f, btnR = h * 0.065f;
        drawBtn(canvas, "Y", btnCenterX, btnCenterY - offset, btnR, XINPUT_Y);
        drawBtn(canvas, "A", btnCenterX, btnCenterY + offset, btnR, XINPUT_A);
        drawBtn(canvas, "X", btnCenterX - offset, btnCenterY, btnR, XINPUT_X);
        drawBtn(canvas, "B", btnCenterX + offset, btnCenterY, btnR, XINPUT_B);

        // أزرار الكتف والزناد (LB / LT / RB / RT)
        drawBtn(canvas, "LT", w * 0.09f, h * 0.22f, btnR * 0.9f, -1);
        drawBtn(canvas, "LB", w * 0.20f, h * 0.22f, btnR * 0.9f, XINPUT_LB);
        drawBtn(canvas, "RB", w * 0.80f, h * 0.22f, btnR * 0.9f, XINPUT_RB);
        drawBtn(canvas, "RT", w * 0.91f, h * 0.22f, btnR * 0.9f, -2);

        // أزرار Start و Back
        drawBtn(canvas, "BACK", w * 0.43f, h * 0.14f, btnR * 0.75f, XINPUT_BACK);
        drawBtn(canvas, "START", w * 0.57f, h * 0.14f, btnR * 0.75f, XINPUT_START);
    }

    private void drawBtn(Canvas canvas, String label, float cx, float cy, float r, int mask) {
        boolean pressed = (mask > 0 && (activeButtons & mask) != 0)
                || (mask == -1 && leftTrigger > 0.5f)
                || (mask == -2 && rightTrigger > 0.5f);
        if (pressed) {
            fillPaint.setColor(Color.argb(150, 200, 45, 45));
            canvas.drawCircle(cx, cy, r, fillPaint);
            fillPaint.setColor(Color.argb(70, 255, 255, 255));
        } else {
            canvas.drawCircle(cx, cy, r, fillPaint);
        }
        canvas.drawCircle(cx, cy, r, circlePaint);
        canvas.drawText(label, cx, cy + 12f, textPaint);
    }

    @Override
    public boolean onTouchEvent(MotionEvent event) {
        float w = getWidth();
        float h = getHeight();
        int action = event.getActionMasked();
        int actionIndex = event.getActionIndex();
        int pointerId = event.getPointerId(actionIndex);

        if (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN) {
            float x = event.getX(actionIndex);
            float y = event.getY(actionIndex);
            if (dist(x, y, w * 0.14f, h * 0.72f) < h * 0.20f && leftPointerId == -1) {
                leftPointerId = pointerId;
            } else if (dist(x, y, w * 0.68f, h * 0.78f) < h * 0.16f && rightPointerId == -1) {
                rightPointerId = pointerId;
            }
        } else if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_POINTER_UP || action == MotionEvent.ACTION_CANCEL) {
            if (pointerId == leftPointerId) {
                leftPointerId = -1;
                leftStickX = 0f;
                leftStickY = 0f;
            } else if (pointerId == rightPointerId) {
                rightPointerId = -1;
                rightStickX = 0f;
                rightStickY = 0f;
            }
        }

        int newButtons = 0;
        float newLT = 0f, newRT = 0f;
        float btnCenterX = w * 0.86f, btnCenterY = h * 0.68f, offset = h * 0.14f, hitR = h * 0.085f;

        for (int i = 0; i < event.getPointerCount(); i++) {
            int id = event.getPointerId(i);
            if ((action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_POINTER_UP) && i == actionIndex) {
                continue;
            }
            float x = event.getX(i);
            float y = event.getY(i);

            if (id == leftPointerId) {
                float maxR = h * 0.15f;
                leftStickX = Math.max(-1f, Math.min(1f, (x - w * 0.14f) / maxR));
                leftStickY = Math.max(-1f, Math.min(1f, (y - h * 0.72f) / maxR));
            } else if (id == rightPointerId) {
                float maxR = h * 0.11f;
                rightStickX = Math.max(-1f, Math.min(1f, (x - w * 0.68f) / maxR));
                rightStickY = Math.max(-1f, Math.min(1f, (y - h * 0.78f) / maxR));
            } else {
                if (dist(x, y, btnCenterX, btnCenterY - offset) < hitR) newButtons |= XINPUT_Y;
                if (dist(x, y, btnCenterX, btnCenterY + offset) < hitR) newButtons |= XINPUT_A;
                if (dist(x, y, btnCenterX - offset, btnCenterY) < hitR) newButtons |= XINPUT_X;
                if (dist(x, y, btnCenterX + offset, btnCenterY) < hitR) newButtons |= XINPUT_B;
                if (dist(x, y, w * 0.20f, h * 0.22f) < hitR) newButtons |= XINPUT_LB;
                if (dist(x, y, w * 0.80f, h * 0.22f) < hitR) newButtons |= XINPUT_RB;
                if (dist(x, y, w * 0.43f, h * 0.14f) < hitR) newButtons |= XINPUT_BACK;
                if (dist(x, y, w * 0.57f, h * 0.14f) < hitR) newButtons |= XINPUT_START;
                if (dist(x, y, w * 0.09f, h * 0.22f) < hitR) newLT = 1.0f;
                if (dist(x, y, w * 0.91f, h * 0.22f) < hitR) newRT = 1.0f;
            }
        }

        activeButtons = newButtons;
        leftTrigger = newLT;
        rightTrigger = newRT;
        invalidate();

        if (listener != null) {
            listener.onInputChanged(activeButtons, leftStickX, leftStickY, rightStickX, rightStickY, leftTrigger, rightTrigger);
        }
        return true;
    }

    private float dist(float x1, float y1, float x2, float y2) {
        float dx = x1 - x2, dy = y1 - y2;
        return (float) Math.sqrt(dx * dx + dy * dy);
    }
}
