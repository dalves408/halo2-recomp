/*
 * h2_gyro.c -- gyro aiming (GitHub issue #56): the view follows the tilt of the controller or the handheld.
 *
 * Fed by overrides/sdl3_pad.inc (PlayStation, Switch and other pads with a gyro, player 1's) and by the Android
 * app's MainActivity (the device's own sensor). Taken once a control update by the look-stick turn hook, beside the
 * mouse (h2_mouse.c, linux-server/server_stubs.c), so a scope slows it as it slows the stick.
 *
 * Which way is sideways depends on how the thing is held: a pad lies nearly flat, a handheld is tipped back, a phone
 * stands up. Turning left and right is therefore taken about the real vertical, found from gravity, but never more
 * than what was turned about the pad's own y and z ("player space", as Jibb Smart's GyroWiki describes it): it feels
 * the same in every grip. Up and down is the pad's own x.
 *
 * One degree of tilt turns the view GAIN degrees at 100%. Under half a degree a second it fades out, so a hand that
 * holds still holds the view still, and a pad lying still for two seconds shows its sensor's drift, which is taken
 * off from then on.
 */
#include <windows.h>
#include <math.h>
#include <stdio.h>
#include "h2_gyro.h"

#define GAIN        2.0f
#define DEG         57.2957795f
#define STILL_RATE  (0.5f / DEG)
#define DRIFT_RANGE 0.010f      /* rad/s: lying still, a sensor's readings stay within this */
#define DRIFT_MOST  0.035f      /* 2 degrees a second: a bigger steady reading is a hand turning slowly */
#define DRIFT_TIME  2.0f

static volatile LONG s_mode, s_sens = 100, s_inv_x, s_inv_y;
static volatile LONG s_lock;
static float s_dx, s_dy;                /* degrees not yet turned */
static float s_up[3];                   /* gravity's reaction, smoothed: points up */
static float s_bias[3], s_lo[3], s_hi[3], s_sum[3], s_time;
static int s_n;
static DWORD s_last_take;

static void lock(void) { while (InterlockedExchange(&s_lock, 1)) Sleep(0); }
static void unlock(void) { InterlockedExchange(&s_lock, 0); }

void h2_gyro_apply(int mode, int sens, int invert_x, int invert_y)
{
    lock();
    InterlockedExchange(&s_mode, mode < 0 || mode > 2 ? 0 : mode);
    InterlockedExchange(&s_sens, sens < 10 ? 10 : sens > 500 ? 500 : sens);
    InterlockedExchange(&s_inv_x, invert_x != 0);
    InterlockedExchange(&s_inv_y, invert_y != 0);
    s_dx = s_dy = 0;
    unlock();
}

int h2_gyro_wanted(void) { return s_mode != 0; }

void h2_gyro_accel(float x, float y, float z)
{
    float a[3] = { x, y, z }, l = sqrtf(x * x + y * y + z * z), k;
    int i;
    if (!(l > 1.0f && l < 100.0f)) return;
    lock();
    /* shaking says little about where down is: trust it by how near it is to gravity alone */
    k = fabsf(l - 9.81f) < 1.5f ? 0.05f : 0.005f;
    if (s_up[0] == 0 && s_up[1] == 0 && s_up[2] == 0) k = 1.0f;
    for (i = 0; i < 3; i++) s_up[i] += (a[i] / l - s_up[i]) * k;
    unlock();
}

/* lock held: a pad that lies still shows what its sensor reads for "not turning" */
static void drift(const float *w, float dt)
{
    int i, still = 1;
    if (!s_n) { s_time = 0; for (i = 0; i < 3; i++) { s_lo[i] = s_hi[i] = w[i]; s_sum[i] = 0; } }
    for (i = 0; i < 3; i++) {
        if (w[i] < s_lo[i]) s_lo[i] = w[i];
        if (w[i] > s_hi[i]) s_hi[i] = w[i];
        s_sum[i] += w[i];
        if (s_hi[i] - s_lo[i] > DRIFT_RANGE || fabsf(w[i]) > DRIFT_MOST) still = 0;
    }
    s_n++;
    s_time += dt;
    if (!still) { s_n = 0; return; }
    if (s_time < DRIFT_TIME) return;
    for (i = 0; i < 3; i++) s_bias[i] = s_sum[i] / (float)s_n;
    s_n = 0;
}

void h2_gyro_sample(float x, float y, float z, float dt)
{
    float w[3] = { x, y, z }, u[3], l, about, most, yaw, pitch, speed, k;
    int i;
    if (!s_mode || !(dt > 0.0f && dt < 0.1f) || !isfinite(x) || !isfinite(y) || !isfinite(z)) return;
    lock();
    {   /* once: the sensor works, how fast, and how the thing is held (a report's log) */
        static int n;
        static float time;
        if (n >= 0 && (time += dt, ++n == 200)) {
            fprintf(stderr, "[GYRO] readings arrive, %.0f a second; up is %.2f %.2f %.2f\n", n / time, s_up[0], s_up[1], s_up[2]);
            n = -1;
        }
    }
    drift(w, dt);
    for (i = 0; i < 3; i++) w[i] -= s_bias[i];
    /* up, in the pad's axes, turns the other way as the pad turns */
    for (i = 0; i < 3; i++) u[i] = s_up[i];
    s_up[0] -= (w[1] * u[2] - w[2] * u[1]) * dt;
    s_up[1] -= (w[2] * u[0] - w[0] * u[2]) * dt;
    s_up[2] -= (w[0] * u[1] - w[1] * u[0]) * dt;
    l = sqrtf(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
    if (l > 0.5f) for (i = 0; i < 3; i++) u[i] /= l;
    else { u[0] = u[2] = 0; u[1] = 1; }                 /* no accelerometer: the pad held upright */
    about = w[1] * u[1] + w[2] * u[2];
    most = sqrtf(w[1] * w[1] + w[2] * w[2]);
    yaw = fabsf(about) * 1.41f < most ? about * 1.41f : (about < 0 ? -most : most);
    pitch = w[0];
    speed = sqrtf(yaw * yaw + pitch * pitch);
    k = speed < STILL_RATE ? speed / STILL_RATE : 1.0f;
    s_dx -= yaw * k * dt * DEG;                         /* counter-clockwise is to the left */
    s_dy += pitch * k * dt * DEG;
    unlock();
}

int h2_gyro_take(int use, int zoomed, float *dx, float *dy)
{
    DWORD now = GetTickCount(), gap;
    float x, y, k;
    *dx = *dy = 0;
    lock();
    x = s_dx; y = s_dy;
    s_dx = s_dy = 0;
    unlock();
    gap = now - s_last_take;
    s_last_take = now;
    /* what built up while nobody was in control (a menu, a cutscene) is not a turn */
    if (!use || !s_mode || (s_mode == 2 && !zoomed) || gap > 250 || (x == 0 && y == 0)) return 0;
    k = GAIN * (float)s_sens / 100.0f;
    *dx = x * k * (s_inv_x ? -1.0f : 1.0f);
    *dy = y * k * (s_inv_y ? -1.0f : 1.0f);
    return 1;
}
