// SPDX-License-Identifier: GPL-2.0-or-later
// The in-game settings menu: opened by the cog at the top edge or by the Back key (Back again closes
// it). The game keeps running behind it. It has the touch controls' settings (TouchControls) and the
// two game settings the host keeps (controller vibration, applied at once, and PS4 Pro mode, which the
// game reads at startup), and ends the game.
package ps4recomp;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.DialogInterface;
import android.util.TypedValue;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.CompoundButton;
import android.widget.LinearLayout;
import android.widget.RadioButton;
import android.widget.RadioGroup;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.Switch;
import android.widget.TextView;

final class GameMenu {
    private GameMenu() {}

    private static AlertDialog dialog;

    private static int dp(Activity a, float v) {
        return Math.round(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, a.getResources().getDisplayMetrics()));
    }

    private static TextView header(Activity a, String s) {
        TextView t = new TextView(a);
        t.setText(s);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        t.setAllCaps(true);
        t.setAlpha(0.7f);
        t.setPadding(0, dp(a, 16), 0, dp(a, 4));
        return t;
    }

    private static TextView label(Activity a, String s) {
        TextView t = new TextView(a);
        t.setText(s);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16);
        t.setPadding(0, dp(a, 8), 0, 0);
        return t;
    }

    private static Switch toggle(Activity a, String s, boolean on, CompoundButton.OnCheckedChangeListener l) {
        Switch sw = new Switch(a);
        sw.setText(s);
        sw.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16);
        sw.setChecked(on);
        sw.setOnCheckedChangeListener(l);
        sw.setPadding(0, dp(a, 8), 0, dp(a, 8));
        return sw;
    }

    private static void add(LinearLayout box, View v) {
        box.addView(v, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
    }

    // Opens the menu, or closes it when it is open. UI thread.
    static void show(final Activity a) {
        if (dialog != null && dialog.isShowing()) {
            dialog.dismiss();
            return;
        }
        final TouchControls tc = TouchControls.instance();
        LinearLayout box = new LinearLayout(a);
        box.setOrientation(LinearLayout.VERTICAL);
        int pad = dp(a, 20);
        box.setPadding(pad, dp(a, 4), pad, dp(a, 8));

        if (tc != null) {
            add(box, header(a, "Touch controls"));
            RadioGroup modes = new RadioGroup(a);
            modes.setOrientation(RadioGroup.VERTICAL);
            String[] names = {"Auto: hidden while a controller is connected", "Always shown", "Never shown"};
            for (int i = 0; i < names.length; i++) {
                RadioButton r = new RadioButton(a);
                r.setId(1000 + i);
                r.setText(names[i]);
                r.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16);
                modes.addView(r);
            }
            modes.check(1000 + tc.mode);
            modes.setOnCheckedChangeListener(new RadioGroup.OnCheckedChangeListener() {
                @Override
                public void onCheckedChanged(RadioGroup g, int id) {
                    tc.mode = id - 1000;
                    tc.settingsChanged();
                }
            });
            add(box, modes);

            add(box, label(a, "Opacity"));
            SeekBar opacity = new SeekBar(a);
            opacity.setMax(80); // 20..100 percent
            opacity.setProgress(tc.opacity - 20);
            opacity.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
                @Override
                public void onProgressChanged(SeekBar s, int p, boolean user) {
                    tc.opacity = 20 + p;
                    tc.settingsChanged();
                }

                @Override
                public void onStartTrackingTouch(SeekBar s) {}

                @Override
                public void onStopTrackingTouch(SeekBar s) {}
            });
            add(box, opacity);

            add(box, label(a, "Size"));
            SeekBar size = new SeekBar(a);
            size.setMax(90); // 60..150 percent
            size.setProgress(tc.size - 60);
            size.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
                @Override
                public void onProgressChanged(SeekBar s, int p, boolean user) {
                    tc.size = 60 + p;
                    tc.settingsChanged();
                }

                @Override
                public void onStartTrackingTouch(SeekBar s) {}

                @Override
                public void onStopTrackingTouch(SeekBar s) {}
            });
            add(box, size);

            add(box, toggle(a, "Haptic feedback on touch", tc.haptics, new CompoundButton.OnCheckedChangeListener() {
                @Override
                public void onCheckedChanged(CompoundButton b, boolean on) {
                    tc.haptics = on;
                    tc.settingsChanged();
                }
            }));

            LinearLayout row = new LinearLayout(a);
            row.setOrientation(LinearLayout.HORIZONTAL);
            Button edit = new Button(a);
            edit.setText("Edit layout");
            edit.setOnClickListener(new View.OnClickListener() {
                @Override
                public void onClick(View v) {
                    if (dialog != null) dialog.dismiss();
                    tc.startEditing();
                }
            });
            Button reset = new Button(a);
            reset.setText("Reset layout");
            reset.setOnClickListener(new View.OnClickListener() {
                @Override
                public void onClick(View v) {
                    tc.resetLayout();
                }
            });
            row.addView(edit, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
            row.addView(reset, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
            add(box, row);
        }

        add(box, header(a, "Game"));
        final int[] bits = {Ps4Ui.nativeSettings()};
        add(box, toggle(a, "Controller vibration", (bits[0] & 1) != 0, new CompoundButton.OnCheckedChangeListener() {
            @Override
            public void onCheckedChanged(CompoundButton b, boolean on) {
                bits[0] = on ? bits[0] | 1 : bits[0] & ~1;
                Ps4Ui.nativeSetSettings(bits[0]);
            }
        }));
        add(box, toggle(a, "PS4 Pro mode", (bits[0] & 2) != 0,
                new CompoundButton.OnCheckedChangeListener() {
                    @Override
                    public void onCheckedChanged(CompoundButton b, boolean on) {
                        bits[0] = on ? bits[0] | 2 : bits[0] & ~2;
                        Ps4Ui.nativeSetSettings(bits[0]);
                    }
                }));
        // the explanation is its own line: in the switch's label it pushed the switch out of view
        TextView proNote = new TextView(a);
        proNote.setText("Applies after the game is restarted.");
        proNote.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        proNote.setAlpha(0.7f);
        add(box, proNote);
        if (Motion.available()) {
            final Activity act = a;
            add(box, toggle(a, "Motion controls (phone gyroscope)", Motion.enabled(a),
                    new CompoundButton.OnCheckedChangeListener() {
                        @Override
                        public void onCheckedChanged(CompoundButton b, boolean on) {
                            Motion.setEnabled(act, on);
                        }
                    }));
        }

        ScrollView scroll = new ScrollView(a);
        scroll.addView(box);
        AlertDialog.Builder b = new AlertDialog.Builder(a, AlertDialog.THEME_DEVICE_DEFAULT_DARK);
        b.setTitle("Settings");
        b.setView(scroll);
        b.setCancelable(true);
        b.setPositiveButton("Resume", null);
        b.setNegativeButton("Quit game", new DialogInterface.OnClickListener() {
            @Override
            public void onClick(DialogInterface di, int which) {
                confirmQuit(a);
            }
        });
        final AlertDialog d = b.create();
        d.setOnDismissListener(new DialogInterface.OnDismissListener() {
            @Override
            public void onDismiss(DialogInterface di) {
                if (dialog == d) dialog = null;
                Ps4Ui.immersive(a); // the dialog may have brought the system bars back
            }
        });
        dialog = d;
        d.show();
    }

    private static void confirmQuit(final Activity a) {
        new AlertDialog.Builder(a, AlertDialog.THEME_DEVICE_DEFAULT_DARK)
                .setTitle("Quit game?")
                .setMessage("Progress that the game has not saved is lost.")
                .setPositiveButton("Quit", new DialogInterface.OnClickListener() {
                    @Override
                    public void onClick(DialogInterface di, int which) {
                        a.finish(); // a user quit: the host lets a save in progress finish
                    }
                })
                .setNegativeButton("Cancel", null)
                .show();
    }
}
