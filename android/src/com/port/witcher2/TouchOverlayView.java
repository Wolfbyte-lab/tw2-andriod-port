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

    public static final int XINPUT_DPAD_UP    = 0x0001;
    public static final int XINPUT_DPAD_DOWN  = 0x0002;
    public static final int XINPUT_DPAD_LEFT  = 0x0004;
    public static final int XINPUT_DPAD_RIGHT = 0x0008;
    public static final int XINPUT_START      = 0x0010;
    public static final int XINPUT_BACK       = 0x0020;
    // Batch 9 (audit N): stick clicks. XINPUT_GAMEPAD_LEFT_THUMB / RIGHT_THUMB.
    public static final int XINPUT_L3         = 0x0040;
    public static final int XINPUT_R3         = 0x0080;
    public static final int XINPUT_LB         = 0x0100;
    public static final int XINPUT_RB         = 0x0200;
    public static final int XINPUT_A          = 0x1000;
    public static final int XINPUT_B          = 0x2000;
    public static final int XINPUT_X          = 0x4000;
    public static final int XINPUT_Y          = 0x8000;

    // Batch 9 layout for the controls audit N found missing. Fractions of width
    // (x) / height (y, radii), same convention as the rest of the overlay.
    // D-pad: a cross right of the left stick, clear of its capture circle on a
    // landscape phone; arm offset vs hit radius lets a thumb resting between
    // two arms register the diagonal (both bits), sliding between arms works
    // because every non-stick pointer is rescanned on every event.
    private static final float DPAD_CX = 0.315f, DPAD_CY = 0.70f;
    private static final float DPAD_OFF = 0.095f, DPAD_R = 0.052f, DPAD_HIT = 0.080f;
    // L3/R3: small buttons above their stick (the click lives with the stick).
    private static final float L3_CX = 0.14f, L3_CY = 0.44f;
    private static final float R3_CX = 0.68f, R3_CY = 0.52f;
    private static final float THUMB_R = 0.050f, THUMB_HIT = 0.075f;

    // Packed into buttonMaskAt's return above the 16 button bits.
    private static final int HIT_LT = 1 << 16;
    private static final int HIT_RT = 1 << 17;

    private final Paint circlePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint fillPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint textPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final InputListener listener;

    private int activeButtons = 0;
    // Screen-space stick offsets (touch down = +Y) for drawing the knob. The
    // listener is reported XInput convention (up = +Y); see reportInput().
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
        textPaint.setTextSize(32f);
        textPaint.setTextAlign(Paint.Align.CENTER);
    }

    @Override
    protected void onDraw(Canvas canvas) {
        super.onDraw(canvas);
        float w = getWidth();
        float h = getHeight();

        float lBaseX = w * 0.14f, lBaseY = h * 0.72f, stickR = h * 0.15f;
        canvas.drawCircle(lBaseX, lBaseY, stickR, circlePaint);
        canvas.drawCircle(lBaseX + leftStickX * stickR * 0.6f, lBaseY + leftStickY * stickR * 0.6f, stickR * 0.4f, fillPaint);

        float rBaseX = w * 0.68f, rBaseY = h * 0.78f, rStickR = h * 0.11f;
        canvas.drawCircle(rBaseX, rBaseY, rStickR, circlePaint);
        canvas.drawCircle(rBaseX + rightStickX * rStickR * 0.6f, rBaseY + rightStickY * rStickR * 0.6f, rStickR * 0.4f, fillPaint);

        float btnCenterX = w * 0.86f, btnCenterY = h * 0.68f, offset = h * 0.14f, btnR = h * 0.065f;
        drawBtn(canvas, "Y", btnCenterX, btnCenterY - offset, btnR, XINPUT_Y);
        drawBtn(canvas, "A", btnCenterX, btnCenterY + offset, btnR, XINPUT_A);
        drawBtn(canvas, "X", btnCenterX - offset, btnCenterY, btnR, XINPUT_X);
        drawBtn(canvas, "B", btnCenterX + offset, btnCenterY, btnR, XINPUT_B);

        drawBtn(canvas, "LT", w * 0.09f, h * 0.25f, btnR * 0.9f, -1);
        drawBtn(canvas, "LB", w * 0.20f, h * 0.25f, btnR * 0.9f, XINPUT_LB);
        drawBtn(canvas, "RB", w * 0.80f, h * 0.25f, btnR * 0.9f, XINPUT_RB);
        drawBtn(canvas, "RT", w * 0.91f, h * 0.25f, btnR * 0.9f, -2);

        drawBtn(canvas, "BACK", w * 0.43f, h * 0.25f, btnR * 0.75f, XINPUT_BACK);
        drawBtn(canvas, "START", w * 0.57f, h * 0.25f, btnR * 0.75f, XINPUT_START);

        // Batch 9: D-pad cross and stick clicks.
        float dpadX = w * DPAD_CX, dpadY = h * DPAD_CY, dpadOff = h * DPAD_OFF, dpadR = h * DPAD_R;
        drawBtn(canvas, "^", dpadX, dpadY - dpadOff, dpadR, XINPUT_DPAD_UP);
        drawBtn(canvas, "v", dpadX, dpadY + dpadOff, dpadR, XINPUT_DPAD_DOWN);
        drawBtn(canvas, "<", dpadX - dpadOff, dpadY, dpadR, XINPUT_DPAD_LEFT);
        drawBtn(canvas, ">", dpadX + dpadOff, dpadY, dpadR, XINPUT_DPAD_RIGHT);
        drawBtn(canvas, "L3", w * L3_CX, h * L3_CY, h * THUMB_R, XINPUT_L3);
        drawBtn(canvas, "R3", w * R3_CX, h * R3_CY, h * THUMB_R, XINPUT_R3);
    }

    private void drawBtn(Canvas canvas, String label, float cx, float cy, float r, int mask) {
        boolean pressed = (mask > 0 && (activeButtons & mask) != 0)
                || (mask == -1 && leftTrigger > 0.05f)
                || (mask == -2 && rightTrigger > 0.05f);
        if (pressed) {
            fillPaint.setColor(Color.argb(150, 200, 45, 45));
            canvas.drawCircle(cx, cy, r, fillPaint);
            fillPaint.setColor(Color.argb(70, 255, 255, 255));
        } else {
            canvas.drawCircle(cx, cy, r, fillPaint);
        }
        canvas.drawCircle(cx, cy, r, circlePaint);
        canvas.drawText(label, cx, cy + 11f, textPaint);
    }

    // Every button/trigger whose hit circle contains (x, y), as XInput bits
    // plus HIT_LT/HIT_RT. One geometry source for the per-event scan and
    // stick-capture exclusion, so they cannot drift from the drawn positions.
    private int buttonMaskAt(float x, float y, float w, float h) {
        int mask = 0;
        float btnCenterX = w * 0.86f, btnCenterY = h * 0.68f, offset = h * 0.14f, hitR = h * 0.085f;
        if (dist(x, y, btnCenterX, btnCenterY - offset) < hitR) mask |= XINPUT_Y;
        if (dist(x, y, btnCenterX, btnCenterY + offset) < hitR) mask |= XINPUT_A;
        if (dist(x, y, btnCenterX - offset, btnCenterY) < hitR) mask |= XINPUT_X;
        if (dist(x, y, btnCenterX + offset, btnCenterY) < hitR) mask |= XINPUT_B;
        if (dist(x, y, w * 0.20f, h * 0.25f) < hitR) mask |= XINPUT_LB;
        if (dist(x, y, w * 0.80f, h * 0.25f) < hitR) mask |= XINPUT_RB;
        if (dist(x, y, w * 0.43f, h * 0.25f) < hitR) mask |= XINPUT_BACK;
        if (dist(x, y, w * 0.57f, h * 0.25f) < hitR) mask |= XINPUT_START;
        if (dist(x, y, w * 0.09f, h * 0.25f) < hitR) mask |= HIT_LT;
        if (dist(x, y, w * 0.91f, h * 0.25f) < hitR) mask |= HIT_RT;

        float dpadX = w * DPAD_CX, dpadY = h * DPAD_CY, dpadOff = h * DPAD_OFF, dpadHit = h * DPAD_HIT;
        if (dist(x, y, dpadX, dpadY - dpadOff) < dpadHit) mask |= XINPUT_DPAD_UP;
        if (dist(x, y, dpadX, dpadY + dpadOff) < dpadHit) mask |= XINPUT_DPAD_DOWN;
        if (dist(x, y, dpadX - dpadOff, dpadY) < dpadHit) mask |= XINPUT_DPAD_LEFT;
        if (dist(x, y, dpadX + dpadOff, dpadY) < dpadHit) mask |= XINPUT_DPAD_RIGHT;
        if (dist(x, y, w * L3_CX, h * L3_CY) < h * THUMB_HIT) mask |= XINPUT_L3;
        if (dist(x, y, w * R3_CX, h * R3_CY) < h * THUMB_HIT) mask |= XINPUT_R3;
        return mask;
    }

    // Batch 9: analogue triggers from touch pressure. Devices with no real
    // pressure sensor report a constant (usually 1.0, sometimes size-derived),
    // which degrades to the old binary behaviour; where pressure varies, a
    // harder press pulls the trigger further. The 0.25 floor keeps a light
    // touch clearly past the guest's trigger threshold instead of feeling
    // dead, and a reported 0 (no pressure data) means a full press, as before.
    private float triggerFromPressure(float pressure) {
        if (pressure <= 0f) return 1.0f;
        return Math.min(1.0f, 0.25f + 0.75f * pressure);
    }

    private void reportInput() {
        if (listener != null) {
            // Batch 9 (audit N): XInput convention is stick up = +Y; the touch
            // offsets above are screen-space (down = +Y) and were passed
            // through, so both sticks reported inverted. Negate at this one
            // boundary: native state, the legacy HLE path and the HUD all
            // read the corrected sign, the knob drawing keeps screen-space.
            listener.onInputChanged(activeButtons, leftStickX, -leftStickY,
                    rightStickX, -rightStickY, leftTrigger, rightTrigger);
        }
    }

    @Override
    public boolean onTouchEvent(MotionEvent event) {
        float w = getWidth();
        float h = getHeight();
        int action = event.getActionMasked();
        int actionIndex = event.getActionIndex();
        int pointerId = event.getPointerId(actionIndex);

        if (action == MotionEvent.ACTION_CANCEL) {
            // The gesture is gone (system took it): nothing may stay pressed.
            // The old code rescanned the cancelled pointers and left buttons on.
            leftPointerId = -1;
            rightPointerId = -1;
            leftStickX = 0f;
            leftStickY = 0f;
            rightStickX = 0f;
            rightStickY = 0f;
            activeButtons = 0;
            leftTrigger = 0f;
            rightTrigger = 0f;
            invalidate();
            reportInput();
            return true;
        }

        if (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN) {
            float x = event.getX(actionIndex);
            float y = event.getY(actionIndex);
            // A finger landing on a button (D-pad/L3/R3 included) is a button
            // press, never a stick grab, even where a stick capture circle
            // overlaps it on a narrower screen.
            if (buttonMaskAt(x, y, w, h) == 0) {
                if (dist(x, y, w * 0.14f, h * 0.72f) < h * 0.20f && leftPointerId == -1) {
                    leftPointerId = pointerId;
                } else if (dist(x, y, w * 0.68f, h * 0.78f) < h * 0.16f && rightPointerId == -1) {
                    rightPointerId = pointerId;
                }
            }
        } else if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_POINTER_UP) {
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
                int mask = buttonMaskAt(x, y, w, h);
                newButtons |= mask & 0xFFFF;
                if ((mask & HIT_LT) != 0) {
                    newLT = Math.max(newLT, triggerFromPressure(event.getPressure(i)));
                }
                if ((mask & HIT_RT) != 0) {
                    newRT = Math.max(newRT, triggerFromPressure(event.getPressure(i)));
                }
            }
        }

        activeButtons = newButtons;
        leftTrigger = newLT;
        rightTrigger = newRT;
        invalidate();
        reportInput();
        return true;
    }

    private float dist(float x1, float y1, float x2, float y2) {
        float dx = x1 - x2, dy = y1 - y2;
        return (float) Math.sqrt(dx * dx + dy * dy);
    }
}
