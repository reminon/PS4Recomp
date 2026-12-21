// SPDX-License-Identifier: GPL-2.0-or-later
//
// Motion controls: the phone's gyroscope and accelerometer are the pad's motion sensors (scePadReadState's
// angular velocity, acceleration and orientation). The sensors are read in the phone's own axes and turned
// into the pad's, for the way the screen is turned now:
//   pad x = screen right, pad y = out of the screen, pad z = toward the player (the screen's bottom edge).
// A phone lying flat reads 1 g along pad y, as a DualShock 4 does. Sensor events stop with the activity
// (onPause) and when the player turns motion controls off; the pad module treats a silent sensor as a pad at rest.
package ps4recomp;

import android.app.Activity;
import android.app.Application;
import android.content.Context;
import android.content.SharedPreferences;
import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorEventListener;
import android.hardware.SensorManager;
import android.os.Bundle;
import android.view.Surface;

final class Motion implements SensorEventListener {
    private static final String PREFS = "ps4recomp";
    private static final String KEY = "motion";
    private static final float G = 9.80665f;

    private static Motion instance;

    private final Activity activity;
    private final SensorManager sm;
    private final Sensor gyro, accel;
    private boolean running;
    // the latest reading of each sensor, in pad axes; one native call per gyroscope event
    private final float[] rate = new float[3];
    private final float[] acc = new float[3];

    private Motion(Activity a) {
        activity = a;
        sm = (SensorManager) a.getSystemService(Context.SENSOR_SERVICE);
        gyro = sm.getDefaultSensor(Sensor.TYPE_GYROSCOPE);
        accel = sm.getDefaultSensor(Sensor.TYPE_ACCELEROMETER);
    }

    // Once, on the UI thread: starts reading the sensors when the player has not turned them off.
    static void start(Activity a) {
        if (instance != null) return;
        final Motion m = new Motion(a);
        instance = m;
        if (m.gyro == null || m.accel == null) return;
        a.getApplication().registerActivityLifecycleCallbacks(new Application.ActivityLifecycleCallbacks() {
            @Override public void onActivityResumed(Activity x) { if (x == m.activity) m.apply(); }
            @Override public void onActivityPaused(Activity x) { if (x == m.activity) m.stop(); }
            @Override public void onActivityCreated(Activity x, Bundle b) {}
            @Override public void onActivityStarted(Activity x) {}
            @Override public void onActivityStopped(Activity x) {}
            @Override public void onActivitySaveInstanceState(Activity x, Bundle b) {}
            @Override public void onActivityDestroyed(Activity x) {}
        });
        m.apply();
    }

    static boolean available() {
        return instance != null && instance.gyro != null && instance.accel != null;
    }

    static boolean enabled(Activity a) {
        return a.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getBoolean(KEY, true);
    }

    static void setEnabled(Activity a, boolean on) {
        a.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().putBoolean(KEY, on).apply();
        if (instance != null) instance.apply();
    }

    private void apply() {
        if (enabled(activity)) begin();
        else stop();
    }

    private void begin() {
        if (running) return;
        running = true;
        sm.registerListener(this, accel, SensorManager.SENSOR_DELAY_GAME);
        sm.registerListener(this, gyro, SensorManager.SENSOR_DELAY_GAME);
    }

    private void stop() {
        if (!running) return;
        running = false;
        sm.unregisterListener(this);
    }

    // Phone axes (x right, y up the portrait screen, z out of it) -> the screen as it is turned now
    // (sx right, sy up, sz out), then -> the pad's (sx, sz, -sy). Both are proper rotations, so rates
    // and accelerations map the same way.
    private void toPad(float[] v, float[] out) {
        float sx, sy;
        switch (activity.getWindowManager().getDefaultDisplay().getRotation()) {
            case Surface.ROTATION_90: sx = -v[1]; sy = v[0]; break;
            case Surface.ROTATION_180: sx = -v[0]; sy = -v[1]; break;
            case Surface.ROTATION_270: sx = v[1]; sy = -v[0]; break;
            default: sx = v[0]; sy = v[1]; break;
        }
        out[0] = sx;
        out[1] = v[2];
        out[2] = -sy;
    }

    @Override
    public void onSensorChanged(SensorEvent e) {
        if (e.sensor == accel) {
            toPad(e.values, acc);
            for (int i = 0; i < 3; i++) acc[i] /= G;
        } else if (e.sensor == gyro) {
            toPad(e.values, rate);
            Ps4Ui.nativeMotion(rate[0], rate[1], rate[2], acc[0], acc[1], acc[2]);
        }
    }

    @Override
    public void onAccuracyChanged(Sensor s, int accuracy) {}
}
