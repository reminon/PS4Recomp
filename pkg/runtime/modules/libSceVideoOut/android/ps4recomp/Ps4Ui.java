// SPDX-License-Identifier: GPL-2.0-or-later
// The Android side of the console dialogs (MsgDialog, ErrorDialog, Ime, ImeDialog, the invitation,
// profile, store and game data dialogs) and of the store icon. ps4_android_ui.c calls these static
// methods through JNI; every method may be called from any thread and does its work on the UI
// thread. A dialog is one AlertDialog per kind, over the game window; the game keeps running
// while it is up. Button presses and text edits go back through the two native methods.
package ps4recomp;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.ComponentName;
import android.content.Context;
import android.content.DialogInterface;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.graphics.Color;
import android.graphics.drawable.GradientDrawable;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.os.VibratorManager;
import android.text.Editable;
import android.text.InputFilter;
import android.text.InputType;
import android.text.TextWatcher;
import android.util.TypedValue;
import android.view.InputDevice;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;

public final class Ps4Ui {
    private Ps4Ui() {}

    // index: the button's place in the list the dialog was shown with; caret: the text cursor of
    // a text dialog, -1 for the other kinds.
    static native void nativeButton(int kind, int serial, int index, int caret);

    static native void nativeText(int kind, int serial, String text, int caret);

    // The on-screen controls' state (button bits of TouchControls, sticks -1..1 with y up, triggers 0..1).
    static native void nativePad(int buttons, float lx, float ly, float rx, float ry, float l2, float r2);

    // The phone's gyroscope (rad/s) and accelerometer (g), in pad axes (Motion.java).
    static native void nativeMotion(float wx, float wy, float wz, float ax, float ay, float az);

    // The settings menu's game settings: bit 1 controller vibration, bit 2 PS4 Pro mode.
    static native int nativeSettings();

    static native boolean nativeSetSettings(int bits);

    private static final int KINDS = 16;
    private static final AlertDialog[] dialogs = new AlertDialog[KINDS];
    private static final TextView[] bodies = new TextView[KINDS];
    private static final ProgressBar[] bars = new ProgressBar[KINDS];
    private static final EditText[] edits = new EditText[KINDS];
    private static final boolean[] quiet = new boolean[KINDS];
    private static View icon;

    private static int dp(Activity a, float v) {
        return Math.round(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, a.getResources().getDisplayMetrics()));
    }

    // Closes the dialog of this kind, if one is up. UI thread.
    private static void closeNow(int kind) {
        AlertDialog d = dialogs[kind];
        dialogs[kind] = null;
        bodies[kind] = null;
        bars[kind] = null;
        edits[kind] = null;
        if (d != null) {
            d.setOnDismissListener(null);
            d.dismiss();
        }
    }

    private static void finishLayout(final Activity a, final int kind, AlertDialog.Builder b, View content, final int serial,
                                     String[] buttons, int focus, boolean soft) {
        b.setView(content);
        b.setCancelable(false);
        final int[] ids = {AlertDialog.BUTTON_POSITIVE, AlertDialog.BUTTON_NEGATIVE, AlertDialog.BUTTON_NEUTRAL};
        for (int i = 0; i < buttons.length && i < ids.length; i++) {
            final int index = i;
            DialogInterface.OnClickListener l = new DialogInterface.OnClickListener() {
                @Override
                public void onClick(DialogInterface di, int which) {
                    EditText e = edits[kind];
                    nativeButton(kind, serial, index, e != null ? e.getSelectionStart() : -1);
                }
            };
            if (i == 0) {
                b.setPositiveButton(buttons[i], l);
            } else if (i == 1) {
                b.setNegativeButton(buttons[i], l);
            } else {
                b.setNeutralButton(buttons[i], l);
            }
        }
        final AlertDialog d = b.create();
        if (soft && d.getWindow() != null) {
            d.getWindow().setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_STATE_VISIBLE
                    | WindowManager.LayoutParams.SOFT_INPUT_ADJUST_PAN);
        }
        d.setOnDismissListener(new DialogInterface.OnDismissListener() {
            @Override
            public void onDismiss(DialogInterface di) {
                if (dialogs[kind] == d) {
                    dialogs[kind] = null;
                    bodies[kind] = null;
                    bars[kind] = null;
                    edits[kind] = null;
                }
            }
        });
        dialogs[kind] = d;
        d.show();
        if (focus >= 0 && focus < buttons.length && focus < ids.length) {
            View v = d.getButton(ids[focus]);
            if (v != null) v.requestFocus();
        }
    }

    private static LinearLayout column(Activity a) {
        LinearLayout box = new LinearLayout(a);
        box.setOrientation(LinearLayout.VERTICAL);
        int pad = dp(a, 20);
        box.setPadding(pad, dp(a, 12), pad, 0);
        return box;
    }

    // A message dialog: title (may be null), the message, up to three buttons (the first one is the
    // default for focus = 0), and an optional progress bar.
    public static void panel(final Activity a, final int kind, final int serial, final String title, final String message,
                             final String[] buttons, final int focus, final boolean bar, final int value) {
        a.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                closeNow(kind);
                LinearLayout box = column(a);
                TextView body = new TextView(a);
                body.setText(message);
                body.setTextSize(TypedValue.COMPLEX_UNIT_SP, 17);
                body.setTextIsSelectable(true);
                ScrollView scroll = new ScrollView(a);
                scroll.addView(body);
                box.addView(scroll, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                        ViewGroup.LayoutParams.WRAP_CONTENT));
                ProgressBar pb = null;
                if (bar) {
                    pb = new ProgressBar(a, null, android.R.attr.progressBarStyleHorizontal);
                    pb.setMax(100);
                    pb.setProgress(Math.max(0, Math.min(100, value)));
                    LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                            ViewGroup.LayoutParams.WRAP_CONTENT);
                    lp.topMargin = dp(a, 12);
                    box.addView(pb, lp);
                }
                AlertDialog.Builder b = new AlertDialog.Builder(a);
                if (title != null) b.setTitle(title);
                bodies[kind] = body;
                bars[kind] = pb;
                finishLayout(a, kind, b, box, serial, buttons, focus, false);
            }
        });
    }

    // A progress bar dialog's message or value changed.
    public static void progress(final Activity a, final int kind, final int serial, final String message, final int value) {
        a.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                if (dialogs[kind] == null) return;
                if (bodies[kind] != null && message != null) bodies[kind].setText(message);
                if (bars[kind] != null) bars[kind].setProgress(Math.max(0, Math.min(100, value)));
            }
        });
    }

    // A text dialog: an edit field with the initial text, caret and length limit; the first button
    // confirms, the second cancels. Every edit is reported through nativeText.
    public static void text(final Activity a, final int kind, final int serial, final String title, final String hint,
                            final String initial, final int maxLen, final int caret, final boolean multiline,
                            final boolean password, final boolean numeric, final String ok, final String cancel) {
        a.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                closeNow(kind);
                final EditText e = new EditText(a);
                int type = numeric ? InputType.TYPE_CLASS_NUMBER : InputType.TYPE_CLASS_TEXT;
                if (multiline) type |= InputType.TYPE_TEXT_FLAG_MULTI_LINE;
                if (password) type |= numeric ? InputType.TYPE_NUMBER_VARIATION_PASSWORD : InputType.TYPE_TEXT_VARIATION_PASSWORD;
                e.setInputType(type);
                if (hint != null) e.setHint(hint);
                if (maxLen > 0) e.setFilters(new InputFilter[] {new InputFilter.LengthFilter(maxLen)});
                quiet[kind] = true;
                e.setText(initial);
                e.setSelection(Math.max(0, Math.min(caret, e.length())));
                quiet[kind] = false;
                e.addTextChangedListener(new TextWatcher() {
                    @Override
                    public void beforeTextChanged(CharSequence s, int st, int c, int af) {}

                    @Override
                    public void onTextChanged(CharSequence s, int st, int b, int c) {}

                    @Override
                    public void afterTextChanged(Editable s) {
                        if (!quiet[kind]) nativeText(kind, serial, s.toString(), e.getSelectionStart());
                    }
                });
                LinearLayout box = column(a);
                box.addView(e, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                        ViewGroup.LayoutParams.WRAP_CONTENT));
                AlertDialog.Builder b = new AlertDialog.Builder(a);
                if (title != null && title.length() > 0) b.setTitle(title);
                edits[kind] = e;
                finishLayout(a, kind, b, box, serial, new String[] {ok, cancel}, -1, true);
                e.requestFocus();
            }
        });
    }

    // The title called sceImeSetText / sceImeSetCaret or a text filter changed the text.
    public static void setText(final Activity a, final int kind, final String text, final int caret) {
        a.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                EditText e = edits[kind];
                if (e == null) return;
                quiet[kind] = true;
                e.setText(text);
                e.setSelection(Math.max(0, Math.min(caret, e.length())));
                quiet[kind] = false;
            }
        });
    }

    public static void setCaret(final Activity a, final int kind, final int caret) {
        a.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                EditText e = edits[kind];
                if (e != null) e.setSelection(Math.max(0, Math.min(caret, e.length())));
            }
        });
    }

    public static void dismiss(final Activity a, final int kind) {
        a.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                closeNow(kind);
            }
        });
    }

    // Whether the app has the runtime permission; when it has not, the system's request is shown
    // (the answer is not waited for: the caller asks again later).
    public static boolean permission(final Activity a, final String permission) {
        if (a.checkSelfPermission(permission) == PackageManager.PERMISSION_GRANTED) return true;
        a.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                a.requestPermissions(new String[] {permission}, 1);
            }
        });
        return false;
    }

    // The store icon: a 52 dp badge at the bottom edge of the game window. pos: 0 centre, 1 left,
    // 2 right; scale: the part of the window the layout keeps (1.0, 0.95 or 0.90).
    public static void icon(final Activity a, final boolean shown, final int pos, final float scale) {
        a.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                if (icon != null && icon.getParent() instanceof ViewGroup) ((ViewGroup) icon.getParent()).removeView(icon);
                icon = null;
                if (!shown) return;
                TextView t = new TextView(a);
                t.setText("Store");
                t.setTextColor(Color.WHITE);
                t.setGravity(Gravity.CENTER);
                t.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11);
                GradientDrawable g = new GradientDrawable();
                g.setColor(Color.argb(230, 0, 55, 145));
                g.setCornerRadius(dp(a, 10));
                g.setStroke(dp(a, 2), Color.argb(210, 255, 255, 255));
                t.setBackground(g);
                t.setClickable(false);
                t.setFocusable(false);
                int size = dp(a, 52);
                int pad = dp(a, 8);
                int width = a.getResources().getDisplayMetrics().widthPixels;
                int height = a.getResources().getDisplayMetrics().heightPixels;
                int insetX = Math.round(width * (1 - scale) / 2);
                int insetY = Math.round(height * (1 - scale) / 2);
                FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(size, size);
                if (pos == 1) {
                    lp.gravity = Gravity.BOTTOM | Gravity.LEFT;
                    lp.leftMargin = insetX + pad;
                } else if (pos == 2) {
                    lp.gravity = Gravity.BOTTOM | Gravity.RIGHT;
                    lp.rightMargin = insetX + pad;
                } else {
                    lp.gravity = Gravity.BOTTOM | Gravity.CENTER_HORIZONTAL;
                }
                lp.bottomMargin = insetY + pad;
                a.addContentView(t, lp);
                icon = t;
            }
        });
    }

    // ---- On-screen controls and the settings menu ----------------------------------------------------

    // Adds the touch controls and the settings button to the game window (once).
    public static void controls(final Activity a) {
        a.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                TouchControls.install(a);
                Motion.start(a);
            }
        });
    }

    // Opens the settings menu, or closes it when it is open.
    public static void menu(final Activity a) {
        a.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                GameMenu.show(a);
            }
        });
    }

    // ---- Starting another executable of the game (sceSystemServiceLoadExec) -------------------------

    // The name part of an application id: lower case, other characters to "_", no leading digits or "_"
    // (the same rule as scripts/build-android-apk.sh).
    static String idPart(String s) {
        StringBuilder b = new StringBuilder();
        for (int i = 0; i < s.length(); i++) {
            char c = Character.toLowerCase(s.charAt(i));
            b.append((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ? c : '_');
        }
        int k = 0;
        while (k < b.length() && (b.charAt(k) == '_' || Character.isDigit(b.charAt(k)))) k++;
        return b.substring(k);
    }

    // Starts the executable `path` (a guest path such as /app0/Journey/Journey.elf): an activity of this
    // app named Exe_<file name without extension, lower case>, in a process of its own (built into the APK by
    // build-android-apk.sh with name=<out dir>). Ends this activity when it starts. False, after telling the
    // player what is missing, when this app has no such executable.
    public static boolean loadExec(final Activity a, String path) {
        String file = path.substring(path.lastIndexOf('/') + 1);
        int ext = file.lastIndexOf('.');
        final String exe = idPart(ext > 0 ? file.substring(0, ext) : file);
        final ComponentName target = new ComponentName(a.getPackageName(), "ps4recomp.Exe_" + exe);
        try {
            a.getPackageManager().getActivityInfo(target, 0);
        } catch (PackageManager.NameNotFoundException e) {
            final String shown = path;
            a.runOnUiThread(new Runnable() {
                @Override
                public void run() {
                    new AlertDialog.Builder(a)
                            .setTitle("Executable not in this app")
                            .setMessage(shown + " was not built into this app. Add it with scripts/build-android-apk.sh <out dir> <title> "
                                    + exe + "=<out dir of " + exe + ">.")
                            .setPositiveButton("OK", null)
                            .show();
                }
            });
            return false;
        }
        final Intent intent = new Intent().setComponent(target);
        intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK);
        intent.putExtra("ps4recomp.exec", path);
        a.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                a.startActivity(intent);
                a.finish();
            }
        });
        return true;
    }

    // ---- Vibration -----------------------------------------------------------------------------

    private static Vibrator[] rumbling = new Vibrator[0];

    // Vibrates the motors of the gamepad with this input device id: large and small are the
    // strengths 0..255 of the console's two motors, both 0 stops. A pad with two motors plays one
    // each; with one motor, or none (the phone itself plays, also for deviceId < 0), the stronger.
    // Called from the game's threads only when the values change.
    // Hides the status and navigation bars (they come back on a swipe from the edge and hide again)
    // and lets the game window run into the display cutout, so the picture has the whole panel.
    public static void immersive(final Activity a) {
        a.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                android.view.Window w = a.getWindow();
                if (w == null) return;
                WindowManager.LayoutParams lp = w.getAttributes();
                lp.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
                w.setAttributes(lp);
                w.setDecorFitsSystemWindows(false); // minSdk is 33
                android.view.WindowInsetsController c = w.getInsetsController();
                if (c != null) {
                    c.hide(android.view.WindowInsets.Type.systemBars());
                    c.setSystemBarsBehavior(android.view.WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
                }
            }
        });
    }

    public static synchronized void rumble(Activity a, int deviceId, int large, int small) {
        for (Vibrator v : rumbling) v.cancel();
        rumbling = new Vibrator[0];
        if (large <= 0 && small <= 0) return;
        Vibrator[] targets = null;
        int[] amplitude = null;
        InputDevice dev = deviceId >= 0 ? InputDevice.getDevice(deviceId) : null;
        if (dev != null) {
            VibratorManager padManager = dev.getVibratorManager();
            int[] ids = padManager.getVibratorIds();
            if (ids.length >= 2) {
                targets = new Vibrator[] {padManager.getVibrator(ids[0]), padManager.getVibrator(ids[1])};
                amplitude = new int[] {large, small};
            } else if (ids.length == 1) {
                targets = new Vibrator[] {padManager.getVibrator(ids[0])};
                amplitude = new int[] {Math.max(large, small)};
            }
        }
        if (targets == null) {
            VibratorManager phone = (VibratorManager) a.getSystemService(Context.VIBRATOR_MANAGER_SERVICE);
            if (phone == null) return;
            targets = new Vibrator[] {phone.getDefaultVibrator()};
            amplitude = new int[] {Math.max(large, small)};
        }
        for (int i = 0; i < targets.length; i++) {
            if (amplitude[i] <= 0 || !targets[i].hasVibrator()) continue;
            // A long one-shot: the game sets the motors again when it wants them changed, and
            // rumble() stops this one first.
            targets[i].vibrate(VibrationEffect.createOneShot(60000, Math.min(255, amplitude[i])));
        }
        rumbling = targets;
    }
}
