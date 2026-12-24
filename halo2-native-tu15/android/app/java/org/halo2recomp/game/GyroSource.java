package org.halo2recomp.game;

import android.app.Activity;
import android.content.Context;
import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorEventListener;
import android.hardware.SensorManager;
import android.os.Handler;
import android.os.Looper;
import android.view.Surface;

/* Gyro aiming (issue #56): this device's own gyro and accelerometer, for handhelds and phones. Their axes belong to
 * the device as it is built (a phone's upright); they are turned here to the screen's as the game shows it: x right,
 * y up, z out of the screen towards the player. src/h2_gyro.c makes the turn. The sensors run only while the Gyro
 * aim setting is on and the game is in front (they cost battery). */
final class GyroSource implements SensorEventListener {
    private final Activity mAct;
    private final SensorManager mManager;
    private final Sensor mGyro, mAccel;
    private final Handler mHandler = new Handler(Looper.getMainLooper());
    private boolean mFront, mOn;
    private int mRotation;
    private long mLast;

    GyroSource(Activity a) {
        mAct = a;
        mManager = (SensorManager) a.getSystemService(Context.SENSOR_SERVICE);
        mGyro = mManager != null ? mManager.getDefaultSensor(Sensor.TYPE_GYROSCOPE) : null;
        mAccel = mManager != null ? mManager.getDefaultSensor(Sensor.TYPE_ACCELEROMETER) : null;
    }

    boolean present() { return mGyro != null; }

    /* the game came to the front or left it */
    void front(boolean on) {
        mFront = on;
        mHandler.removeCallbacks(mCheck);
        if (mGyro != null) mCheck.run();
    }

    private final Runnable mCheck = new Runnable() {
        @Override public void run() {
            int mode = 0;
            try { mode = MainActivity.nativeSettingValue("gyro_aim"); } catch (Throwable t) { }
            boolean want = mFront && mode > 0;
            mRotation = mAct.getWindowManager().getDefaultDisplay().getRotation();
            if (want != mOn) {
                mOn = want;
                if (want) {
                    mLast = 0;
                    mManager.registerListener(GyroSource.this, mGyro, 5000);    /* 200 a second: the most without a permission */
                    if (mAccel != null) mManager.registerListener(GyroSource.this, mAccel, 20000);
                } else
                    mManager.unregisterListener(GyroSource.this);
                android.util.Log.i("halo2", "[GYRO] " + mGyro.getName() + (want ? " on" : " off"));
            }
            if (mFront) mHandler.postDelayed(this, 500);
        }
    };

    @Override public void onSensorChanged(SensorEvent e) {
        float x = e.values[0], y = e.values[1], z = e.values[2], sx, sy;
        switch (mRotation) {
        case Surface.ROTATION_90:  sx = -y; sy = x;  break;
        case Surface.ROTATION_180: sx = -x; sy = -y; break;
        case Surface.ROTATION_270: sx = y;  sy = -x; break;
        default:                   sx = x;  sy = y;  break;
        }
        try {
            if (e.sensor.getType() == Sensor.TYPE_GYROSCOPE) {
                if (mLast != 0 && e.timestamp > mLast)
                    MainActivity.nativeGyro(0, sx, sy, z, (e.timestamp - mLast) / 1e9f);
                mLast = e.timestamp;
            } else
                MainActivity.nativeGyro(1, sx, sy, z, 0);
        } catch (Throwable t) { }
    }

    @Override public void onAccuracyChanged(Sensor s, int a) { }
}
