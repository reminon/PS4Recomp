// SPDX-License-Identifier: GPL-2.0-or-later
// The on-screen gamepad: sticks, D-pad, face buttons, shoulder buttons, Share and Options, drawn over
// the game window. It is one more gamepad for the pad module (Ps4Ui.nativePad): the console pad the
// game sees is the one used last, so a physical pad and the touch controls can both be there.
//
// Shown by the setting "Touch controls": Auto (hidden while a physical gamepad is connected), Always
// or Never. The settings button (a small cog at the top edge, GameMenu) is always there. Opacity, size,
// haptic feedback and where each group of controls sits are kept in the app's preferences and changed
// in the settings menu; "Edit layout" lets the groups be dragged.
package ps4recomp;

import android.app.Activity;
import android.app.Dialog;
import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.drawable.ColorDrawable;
import android.graphics.Path;
import android.graphics.RectF;
import android.hardware.input.InputManager;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.HapticFeedbackConstants;
import android.view.InputDevice;
import android.view.MotionEvent;
import android.view.Window;
import android.view.WindowManager;
import android.view.View;
import android.view.ViewGroup;
import android.widget.FrameLayout;

final class TouchControls extends View {
    // The button bits sent to the pad module (the same as VB_* in ps4_pad_android.c).
    static final int CROSS = 1, CIRCLE = 2, SQUARE = 4, TRIANGLE = 8, L1 = 16, R1 = 32, L3 = 64, R3 = 128, OPTIONS = 256,
            SHARE = 512, UP = 1024, DOWN = 2048, LEFT = 4096, RIGHT = 8192, L2 = 16384, R2 = 32768;

    static final int MODE_AUTO = 0, MODE_ALWAYS = 1, MODE_NEVER = 2;

    // The groups of controls, each moved as one in the layout editor.
    private static final int G_LS = 0, G_RS = 1, G_DPAD = 2, G_FACE = 3, G_L = 4, G_R = 5, G_CENTER = 6, G_L3 = 7, G_R3 = 8,
            GROUPS = 9;
    private static final String[] GROUP_KEY = {"ls", "rs", "dpad", "face", "l", "r", "center", "l3", "r3"};
    // Where each group sits at the start, as a fraction of the window (centre of the group).
    private static final float[] BASE_X = {0.14f, 0.86f, 0.15f, 0.85f, 0.10f, 0.90f, 0.50f, 0.27f, 0.73f};
    private static final float[] BASE_Y = {0.76f, 0.76f, 0.43f, 0.43f, 0.09f, 0.09f, 0.91f, 0.88f, 0.88f};
    // How far from the centre a touch still picks the group in the layout editor, in units.
    private static final float[] GRAB = {70, 70, 65, 80, 75, 75, 75, 28, 28};

    private static final String PREFS = "ps4recomp_ui";

    private static TouchControls instance;
    private static InputManager.InputDeviceListener deviceListener;

    private final Activity activity;
    private final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint line = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint text = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Path path = new Path();
    private final RectF rect = new RectF();

    // Settings.
    int mode = MODE_AUTO;
    int opacity = 60; // percent, 20..100
    int size = 100;   // percent, 60..150
    boolean haptics = true;
    private final float[] offX = new float[GROUPS];
    private final float[] offY = new float[GROUPS];

    // Layout, from the window size and the settings.
    private float unit;
    private final float[] cx = new float[GROUPS];
    private final float[] cy = new float[GROUPS];

    // Touch state.
    private final int[] stickPointer = {-1, -1};
    private final float[] stickX = new float[2];
    private final float[] stickY = new float[2]; // y down, as on the screen
    private int pressed;
    private int sentButtons = -1;
    private float sentLx, sentLy, sentRx, sentRy;

    // Layout editor.
    private boolean editing;
    private int dragGroup = -1, dragPointer = -1;
    private float dragStartX, dragStartY, dragOffX, dragOffY;
    private final RectF doneRect = new RectF();
    private final RectF resetRect = new RectF();

    private TouchControls(Activity a) {
        super(a);
        activity = a;
        setClickable(false);
        setFocusable(false);
        load();
        text.setTextAlign(Paint.Align.CENTER);
        text.setFakeBoldText(true);
        line.setStyle(Paint.Style.STROKE);
    }

    static TouchControls instance() {
        return instance;
    }

    // Adds the controls and the settings button to the game window. UI thread; once.
    static void install(final Activity a) {
        if (instance != null) return;
        TouchControls t = new TouchControls(a);
        instance = t;
        // The game's window surface belongs to the native renderer, so views added to the activity's own
        // window are never drawn. The controls live in a window of their own, over the game: transparent,
        // not focusable (keys, including Back, still reach the activity), and touches outside our views
        // pass through.
        FrameLayout root = new FrameLayout(a);
        root.addView(t, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        View gear = new Gear(a);
        int gs = Math.round(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, 44, a.getResources().getDisplayMetrics()));
        FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(gs, gs);
        lp.gravity = Gravity.TOP | Gravity.CENTER_HORIZONTAL;
        root.addView(gear, lp);
        Dialog d = new Dialog(a, android.R.style.Theme_Translucent_NoTitleBar_Fullscreen);
        d.requestWindowFeature(Window.FEATURE_NO_TITLE);
        d.setContentView(root);
        d.setCancelable(false);
        Window w = d.getWindow();
        w.setBackgroundDrawable(new ColorDrawable(Color.TRANSPARENT));
        w.clearFlags(WindowManager.LayoutParams.FLAG_DIM_BEHIND);
        w.addFlags(WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE | WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL
                | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN | WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS
                | WindowManager.LayoutParams.FLAG_HARDWARE_ACCELERATED);
        WindowManager.LayoutParams wl = w.getAttributes();
        wl.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
        wl.width = WindowManager.LayoutParams.MATCH_PARENT;
        wl.height = WindowManager.LayoutParams.MATCH_PARENT;
        w.setAttributes(wl);
        w.getDecorView().setSystemUiVisibility(View.SYSTEM_UI_FLAG_LAYOUT_STABLE | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                | View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY);
        d.show();
        InputManager im = (InputManager) a.getSystemService(Context.INPUT_SERVICE);
        if (im != null) {
            deviceListener = new InputManager.InputDeviceListener() {
                @Override
                public void onInputDeviceAdded(int id) {
                    if (instance != null) instance.refreshVisibility();
                }

                @Override
                public void onInputDeviceRemoved(int id) {
                    if (instance != null) instance.refreshVisibility();
                }

                @Override
                public void onInputDeviceChanged(int id) {
                    if (instance != null) instance.refreshVisibility();
                }
            };
            im.registerInputDeviceListener(deviceListener, null);
        }
        t.refreshVisibility();
        t.send(0, 0, 0, 0, 0, true); // the pad module lists the touch controls as a gamepad from the start
    }

    // ---- Settings --------------------------------------------------------------------------------

    private SharedPreferences prefs() {
        return activity.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }

    private void load() {
        SharedPreferences p = prefs();
        mode = Math.max(0, Math.min(2, p.getInt("tc_mode", MODE_AUTO)));
        opacity = Math.max(20, Math.min(100, p.getInt("tc_opacity", 60)));
        size = Math.max(60, Math.min(150, p.getInt("tc_size", 100)));
        haptics = p.getBoolean("tc_haptics", true);
        for (int g = 0; g < GROUPS; g++) {
            offX[g] = p.getFloat("tc_" + GROUP_KEY[g] + "_x", 0f);
            offY[g] = p.getFloat("tc_" + GROUP_KEY[g] + "_y", 0f);
        }
    }

    void save() {
        SharedPreferences.Editor e = prefs().edit();
        e.putInt("tc_mode", mode);
        e.putInt("tc_opacity", opacity);
        e.putInt("tc_size", size);
        e.putBoolean("tc_haptics", haptics);
        for (int g = 0; g < GROUPS; g++) {
            e.putFloat("tc_" + GROUP_KEY[g] + "_x", offX[g]);
            e.putFloat("tc_" + GROUP_KEY[g] + "_y", offY[g]);
        }
        e.apply();
    }

    // A setting changed: keep it, lay the controls out again and show or hide them.
    void settingsChanged() {
        save();
        layout();
        refreshVisibility();
        invalidate();
    }

    void resetLayout() {
        for (int g = 0; g < GROUPS; g++) offX[g] = offY[g] = 0f;
        settingsChanged();
    }

    void startEditing() {
        editing = true;
        refreshVisibility();
        invalidate();
    }

    // ---- Visibility ------------------------------------------------------------------------------

    private static boolean physicalGamepad() {
        for (int id : InputDevice.getDeviceIds()) {
            InputDevice d = InputDevice.getDevice(id);
            if (d == null || d.isVirtual()) continue;
            int src = d.getSources();
            if ((src & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
                    || (src & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK) return true;
        }
        return false;
    }

    void refreshVisibility() {
        boolean show = editing || mode == MODE_ALWAYS || (mode == MODE_AUTO && !physicalGamepad());
        setVisibility(show ? View.VISIBLE : View.GONE);
        if (!show) releaseAll();
    }

    private void releaseAll() {
        stickPointer[0] = stickPointer[1] = -1;
        stickX[0] = stickY[0] = stickX[1] = stickY[1] = 0;
        pressed = 0;
        dragGroup = dragPointer = -1;
        send(0, 0, 0, 0, 0, false);
    }

    // ---- Layout ----------------------------------------------------------------------------------

    @Override
    protected void onSizeChanged(int w, int h, int ow, int oh) {
        layout();
    }

    private void layout() {
        float w = getWidth(), h = getHeight();
        unit = TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, 1, getResources().getDisplayMetrics()) * size / 100f;
        for (int g = 0; g < GROUPS; g++) {
            cx[g] = Math.max(0, Math.min(w, (BASE_X[g] + offX[g]) * w));
            cy[g] = Math.max(0, Math.min(h, (BASE_Y[g] + offY[g]) * h));
        }
        float pill = 36 * unit / Math.max(0.6f, size / 100f); // the editor's buttons keep their size
        float pw = 90 * unit / Math.max(0.6f, size / 100f);
        float mid = w / 2;
        doneRect.set(mid - pw - 8, 12, mid - 8, 12 + pill);
        resetRect.set(mid + 8, 12, mid + pw + 8, 12 + pill);
    }

    // The size of a control, in pixels.
    private float stickRadius() { return 58 * unit; }
    private float thumbRadius() { return 26 * unit; }
    private float faceOffset() { return 46 * unit; }
    private float faceRadius() { return 26 * unit; }

    // The centre of a shoulder or centre button: group centre plus an offset in units.
    private void buttonRect(RectF r, int group, float dx, float w, float h) {
        r.set(cx[group] + dx * unit - w * unit / 2, cy[group] - h * unit / 2, cx[group] + dx * unit + w * unit / 2,
                cy[group] + h * unit / 2);
    }

    // ---- Touch -----------------------------------------------------------------------------------

    @Override
    public boolean onTouchEvent(MotionEvent ev) {
        if (editing) return editTouch(ev);
        int action = ev.getActionMasked();
        int index = ev.getActionIndex();
        boolean down = action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN;
        boolean cancel = action == MotionEvent.ACTION_CANCEL;
        boolean up = action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_POINTER_UP;
        if (down) {
            int id = ev.getPointerId(index);
            float x = ev.getX(index), y = ev.getY(index);
            for (int s = 0; s < 2; s++) {
                int g = s == 0 ? G_LS : G_RS;
                if (stickPointer[s] == -1 && Math.hypot(x - cx[g], y - cy[g]) <= stickRadius() * 1.5) {
                    stickPointer[s] = id;
                    break;
                }
            }
        }
        int liftedId = up ? ev.getPointerId(index) : -2;
        int buttons = 0;
        float[] sx = new float[2];
        float[] sy = new float[2];
        if (cancel) {
            stickPointer[0] = stickPointer[1] = -1;
        } else {
            for (int i = 0; i < ev.getPointerCount(); i++) {
                int id = ev.getPointerId(i);
                if (id == liftedId) continue;
                float x = ev.getX(i), y = ev.getY(i);
                int s = id == stickPointer[0] ? 0 : id == stickPointer[1] ? 1 : -1;
                if (s >= 0) {
                    int g = s == 0 ? G_LS : G_RS;
                    float dx = (x - cx[g]) / stickRadius(), dy = (y - cy[g]) / stickRadius();
                    float len = (float) Math.hypot(dx, dy);
                    if (len > 1f) {
                        dx /= len;
                        dy /= len;
                    }
                    sx[s] = dx;
                    sy[s] = dy;
                } else {
                    buttons |= hit(x, y);
                }
            }
            if (up) {
                if (stickPointer[0] == liftedId) stickPointer[0] = -1;
                if (stickPointer[1] == liftedId) stickPointer[1] = -1;
            }
        }
        stickX[0] = sx[0];
        stickY[0] = sy[0];
        stickX[1] = sx[1];
        stickY[1] = sy[1];
        int newly = buttons & ~pressed;
        pressed = buttons;
        if (newly != 0 && haptics) performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY);
        send(buttons, sx[0], -sy[0], sx[1], -sy[1], false);
        invalidate();
        return true;
    }

    // The buttons under a finger at (x, y).
    private int hit(float x, float y) {
        int b = 0;
        // Face buttons: a finger between two presses both.
        float fo = faceOffset(), fr = faceRadius() * 1.35f;
        if (Math.hypot(x - cx[G_FACE], y - (cy[G_FACE] + fo)) < fr) b |= CROSS;
        if (Math.hypot(x - (cx[G_FACE] + fo), y - cy[G_FACE]) < fr) b |= CIRCLE;
        if (Math.hypot(x - (cx[G_FACE] - fo), y - cy[G_FACE]) < fr) b |= SQUARE;
        if (Math.hypot(x - cx[G_FACE], y - (cy[G_FACE] - fo)) < fr) b |= TRIANGLE;
        // D-pad: eight directions by angle.
        float dx = x - cx[G_DPAD], dy = y - cy[G_DPAD];
        float dist = (float) Math.hypot(dx, dy);
        if (dist < 70 * unit && dist > 14 * unit) {
            double a = Math.toDegrees(Math.atan2(dy, dx)); // 0 right, 90 down
            if (Math.abs(a) < 67.5) b |= RIGHT;
            if (a > 22.5 && a < 157.5) b |= DOWN;
            if (Math.abs(a) > 112.5) b |= LEFT;
            if (a < -22.5 && a > -157.5) b |= UP;
        }
        float m = 8 * unit;
        buttonRect(rect, G_L, -38, 64, 34);
        if (inflated(rect, m, x, y)) b |= L2;
        buttonRect(rect, G_L, 38, 64, 34);
        if (inflated(rect, m, x, y)) b |= L1;
        buttonRect(rect, G_R, -38, 64, 34);
        if (inflated(rect, m, x, y)) b |= R1;
        buttonRect(rect, G_R, 38, 64, 34);
        if (inflated(rect, m, x, y)) b |= R2;
        buttonRect(rect, G_CENTER, -38, 60, 28);
        if (inflated(rect, m, x, y)) b |= SHARE;
        buttonRect(rect, G_CENTER, 38, 60, 28);
        if (inflated(rect, m, x, y)) b |= OPTIONS;
        if (Math.hypot(x - cx[G_L3], y - cy[G_L3]) < 20 * unit + m) b |= L3;
        if (Math.hypot(x - cx[G_R3], y - cy[G_R3]) < 20 * unit + m) b |= R3;
        return b;
    }

    private static boolean inflated(RectF r, float m, float x, float y) {
        return x >= r.left - m && x <= r.right + m && y >= r.top - m && y <= r.bottom + m;
    }

    // Sends the state to the pad module when it changed. y up positive.
    private void send(int buttons, float lx, float ly, float rx, float ry, boolean force) {
        if (!force && buttons == sentButtons && lx == sentLx && ly == sentLy && rx == sentRx && ry == sentRy) return;
        sentButtons = buttons;
        sentLx = lx;
        sentLy = ly;
        sentRx = rx;
        sentRy = ry;
        Ps4Ui.nativePad(buttons, lx, ly, rx, ry, (buttons & L2) != 0 ? 1f : 0f, (buttons & R2) != 0 ? 1f : 0f);
    }

    // ---- Layout editor ---------------------------------------------------------------------------

    private boolean editTouch(MotionEvent ev) {
        int action = ev.getActionMasked();
        int index = ev.getActionIndex();
        float x = ev.getX(index), y = ev.getY(index);
        if (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN) {
            if (doneRect.contains(x, y)) {
                editing = false;
                save();
                refreshVisibility();
                invalidate();
                return true;
            }
            if (resetRect.contains(x, y)) {
                resetLayout();
                return true;
            }
            if (dragGroup < 0) {
                int best = -1;
                float bestDist = Float.MAX_VALUE;
                for (int g = 0; g < GROUPS; g++) {
                    float d = (float) Math.hypot(x - cx[g], y - cy[g]);
                    if (d <= GRAB[g] * unit && d < bestDist) {
                        best = g;
                        bestDist = d;
                    }
                }
                if (best >= 0) {
                    dragGroup = best;
                    dragPointer = ev.getPointerId(index);
                    dragStartX = x;
                    dragStartY = y;
                    dragOffX = offX[best];
                    dragOffY = offY[best];
                }
            }
        } else if (action == MotionEvent.ACTION_MOVE && dragGroup >= 0) {
            int i = ev.findPointerIndex(dragPointer);
            if (i >= 0) {
                offX[dragGroup] = dragOffX + (ev.getX(i) - dragStartX) / getWidth();
                offY[dragGroup] = dragOffY + (ev.getY(i) - dragStartY) / getHeight();
                layout();
                invalidate();
            }
        } else if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_POINTER_UP
                || action == MotionEvent.ACTION_CANCEL) {
            if (dragGroup >= 0 && ev.getPointerId(index) == dragPointer) {
                dragGroup = dragPointer = -1;
                save();
            }
        }
        return true;
    }

    // ---- Drawing ---------------------------------------------------------------------------------

    private int alpha(float scale) {
        return Math.max(0, Math.min(255, Math.round(255 * opacity / 100f * scale)));
    }

    private void setFill(boolean on, float base) {
        fill.setStyle(Paint.Style.FILL);
        fill.setColor(Color.argb(alpha(on ? base + 0.45f : base), 255, 255, 255));
    }

    private void setLine(boolean on) {
        line.setStrokeWidth(Math.max(2f, 2.5f * unit));
        line.setColor(Color.argb(alpha(on ? 1.2f : 0.8f), 255, 255, 255));
    }

    private void label(Canvas c, String s, float x, float y, float sizeUnits, boolean on) {
        text.setTextSize(sizeUnits * unit);
        text.setColor(Color.argb(alpha(on ? 1.4f : 1.0f), 255, 255, 255));
        c.drawText(s, x, y + sizeUnits * unit * 0.35f, text);
    }

    private void pill(Canvas c, int group, float dx, float w, float h, String s, boolean on) {
        buttonRect(rect, group, dx, w, h);
        setFill(on, 0.18f);
        c.drawRoundRect(rect, 8 * unit, 8 * unit, fill);
        setLine(on);
        c.drawRoundRect(rect, 8 * unit, 8 * unit, line);
        label(c, s, rect.centerX(), rect.centerY(), 13, on);
    }

    private void faceButton(Canvas c, float x, float y, int glyph, boolean on) {
        float r = faceRadius();
        setFill(on, 0.18f);
        c.drawCircle(x, y, r, fill);
        setLine(on);
        c.drawCircle(x, y, r, line);
        float g = r * 0.5f;
        line.setStrokeWidth(Math.max(2f, 3f * unit));
        line.setColor(Color.argb(alpha(on ? 1.4f : 1.0f), 255, 255, 255));
        if (glyph == CROSS) {
            c.drawLine(x - g, y - g, x + g, y + g, line);
            c.drawLine(x - g, y + g, x + g, y - g, line);
        } else if (glyph == CIRCLE) {
            c.drawCircle(x, y, g, line);
        } else if (glyph == SQUARE) {
            c.drawRect(x - g, y - g, x + g, y + g, line);
        } else {
            path.reset();
            path.moveTo(x, y - g * 1.1f);
            path.lineTo(x + g * 1.05f, y + g * 0.8f);
            path.lineTo(x - g * 1.05f, y + g * 0.8f);
            path.close();
            c.drawPath(path, line);
        }
    }

    private void stick(Canvas c, int s, int group) {
        float r = stickRadius();
        boolean on = stickPointer[s] != -1;
        setFill(false, 0.10f);
        c.drawCircle(cx[group], cy[group], r, fill);
        setLine(on);
        c.drawCircle(cx[group], cy[group], r, line);
        setFill(on, 0.28f);
        c.drawCircle(cx[group] + stickX[s] * (r - thumbRadius() * 0.3f), cy[group] + stickY[s] * (r - thumbRadius() * 0.3f),
                thumbRadius(), fill);
    }

    private void dpad(Canvas c) {
        float arm = 52 * unit, half = 17 * unit;
        float x = cx[G_DPAD], y = cy[G_DPAD];
        setFill(false, 0.14f);
        rect.set(x - half, y - arm, x + half, y + arm);
        c.drawRoundRect(rect, 8 * unit, 8 * unit, fill);
        rect.set(x - arm, y - half, x + arm, y + half);
        c.drawRoundRect(rect, 8 * unit, 8 * unit, fill);
        setLine(false);
        rect.set(x - half, y - arm, x + half, y + arm);
        c.drawRoundRect(rect, 8 * unit, 8 * unit, line);
        rect.set(x - arm, y - half, x + arm, y + half);
        c.drawRoundRect(rect, 8 * unit, 8 * unit, line);
        setFill(true, 0.0f);
        float t = 12 * unit;
        if ((pressed & UP) != 0) arrow(c, x, y - arm + t, 0, -1, t);
        if ((pressed & DOWN) != 0) arrow(c, x, y + arm - t, 0, 1, t);
        if ((pressed & LEFT) != 0) arrow(c, x - arm + t, y, -1, 0, t);
        if ((pressed & RIGHT) != 0) arrow(c, x + arm - t, y, 1, 0, t);
    }

    // A filled triangle at (x, y) pointing along (dx, dy).
    private void arrow(Canvas c, float x, float y, int dx, int dy, float t) {
        path.reset();
        path.moveTo(x + dx * t, y + dy * t);
        path.lineTo(x - dx * t * 0.2f + dy * t, y - dy * t * 0.2f + dx * t);
        path.lineTo(x - dx * t * 0.2f - dy * t, y - dy * t * 0.2f - dx * t);
        path.close();
        c.drawPath(path, fill);
    }

    @Override
    protected void onDraw(Canvas c) {
        if (unit == 0) layout();
        stick(c, 0, G_LS);
        stick(c, 1, G_RS);
        dpad(c);
        float fo = faceOffset();
        faceButton(c, cx[G_FACE], cy[G_FACE] + fo, CROSS, (pressed & CROSS) != 0);
        faceButton(c, cx[G_FACE] + fo, cy[G_FACE], CIRCLE, (pressed & CIRCLE) != 0);
        faceButton(c, cx[G_FACE] - fo, cy[G_FACE], SQUARE, (pressed & SQUARE) != 0);
        faceButton(c, cx[G_FACE], cy[G_FACE] - fo, TRIANGLE, (pressed & TRIANGLE) != 0);
        pill(c, G_L, -38, 64, 34, "L2", (pressed & L2) != 0);
        pill(c, G_L, 38, 64, 34, "L1", (pressed & L1) != 0);
        pill(c, G_R, -38, 64, 34, "R1", (pressed & R1) != 0);
        pill(c, G_R, 38, 64, 34, "R2", (pressed & R2) != 0);
        pill(c, G_CENTER, -38, 60, 28, "Share", (pressed & SHARE) != 0);
        pill(c, G_CENTER, 38, 60, 28, "Options", (pressed & OPTIONS) != 0);
        for (int g = G_L3; g <= G_R3; g++) {
            boolean on = (pressed & (g == G_L3 ? L3 : R3)) != 0;
            setFill(on, 0.18f);
            c.drawCircle(cx[g], cy[g], 20 * unit, fill);
            setLine(on);
            c.drawCircle(cx[g], cy[g], 20 * unit, line);
            label(c, g == G_L3 ? "L3" : "R3", cx[g], cy[g], 13, on);
        }
        if (editing) drawEditor(c);
    }

    private void drawEditor(Canvas c) {
        for (int g = 0; g < GROUPS; g++) {
            fill.setStyle(Paint.Style.STROKE);
            fill.setStrokeWidth(2f);
            fill.setColor(g == dragGroup ? Color.argb(255, 255, 210, 80) : Color.argb(170, 255, 210, 80));
            c.drawCircle(cx[g], cy[g], GRAB[g] * unit, fill);
        }
        fill.setStyle(Paint.Style.FILL);
        fill.setColor(Color.argb(220, 20, 20, 20));
        c.drawRoundRect(doneRect, 10, 10, fill);
        c.drawRoundRect(resetRect, 10, 10, fill);
        text.setTextSize(doneRect.height() * 0.42f);
        text.setColor(Color.WHITE);
        c.drawText("Done", doneRect.centerX(), doneRect.centerY() + doneRect.height() * 0.15f, text);
        c.drawText("Reset", resetRect.centerX(), resetRect.centerY() + resetRect.height() * 0.15f, text);
        text.setTextSize(doneRect.height() * 0.38f);
        c.drawText("Drag the controls where you want them", getWidth() / 2f, doneRect.bottom + doneRect.height() * 0.8f, text);
    }

    // ---- The settings button ---------------------------------------------------------------------

    // A small cog at the top edge, always there; it opens the settings menu.
    static final class Gear extends View {
        private final Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Activity a;

        Gear(Activity a) {
            super(a);
            this.a = a;
            setClickable(true);
            setFocusable(false);
            setOnClickListener(new View.OnClickListener() {
                @Override
                public void onClick(View v) {
                    GameMenu.show(Gear.this.a);
                }
            });
            p.setStyle(Paint.Style.STROKE);
            p.setStrokeCap(Paint.Cap.ROUND);
        }

        @Override
        protected void onDraw(Canvas c) {
            float w = getWidth(), h = getHeight(), r = Math.min(w, h) * 0.2f, x = w / 2, y = h / 2;
            p.setStrokeWidth(Math.max(2f, w * 0.06f));
            p.setColor(Color.argb(110, 255, 255, 255));
            c.drawCircle(x, y, r, p);
            for (int i = 0; i < 8; i++) {
                double t = Math.PI / 4 * i;
                c.drawLine(x + (float) Math.cos(t) * r * 1.25f, y + (float) Math.sin(t) * r * 1.25f,
                        x + (float) Math.cos(t) * r * 1.65f, y + (float) Math.sin(t) * r * 1.65f, p);
            }
        }
    }
}
