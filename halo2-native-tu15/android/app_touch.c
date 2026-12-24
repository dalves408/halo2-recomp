/* app_touch.c - the Android app's on-screen touch controls, native side (the user, 2026-12-15). MainActivity's
 * TouchPad view draws the controls over the game and sends what is held (nativeTouchPad) and how far a look finger
 * moved (nativeTouchLook). Here that becomes player 1's pad (the toolkit's xbox_input_touch_poll, xinput_device.c:
 * it stands in when no controller is on port 0 and is merged with one when there is) and a direct turn of the
 * player (app_touch_take_look, called by the look-stick turn hook in linux-server/server_stubs.c): a finger turns
 * the view like PC mouse aim, without the stick's acceleration. */
#include <jni.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include "input/xinput_xbox.h"

#ifndef JNIEXPORT
#define JNIEXPORT __attribute__((visibility("default")))
#endif

extern int (*xbox_input_touch_poll)(XBOX_INPUT_STATE *s);   /* toolkit xinput_device.c */
int halo2_in_play(void);                                     /* server_stubs.c: a player is in control */

static volatile int s_on;                       /* the controls are shown (on, and not put away by a controller) */
static volatile int s_buttons, s_analog, s_lx, s_ly;
static float s_look_x, s_look_y;                /* degrees not yet turned */
static long s_look_at;                          /* ms: the last turn taken */
static volatile int s_look_lock;

static long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long)(t.tv_sec * 1000 + t.tv_nsec / 1000000);
}

static int touch_poll(XBOX_INPUT_STATE *st)
{
    int i, a;
    if (!s_on) return 0;
    if (!st) return 1;
    st->Gamepad.wButtons = (WORD)(s_buttons & 0xFF);
    a = s_analog;
    for (i = 0; i < 8; i++) st->Gamepad.bAnalogButtons[i] = (a >> i) & 1 ? 255 : 0;
    st->Gamepad.sThumbLX = (SHORT)s_lx;
    st->Gamepad.sThumbLY = (SHORT)s_ly;
    return 1;
}

void app_touch_init(void)
{
    xbox_input_touch_poll = touch_poll;
}

/* the turn a look finger made since the last call, in degrees (x right, y up); 0 when none. A turn that built up
 * while nobody was in control (a menu, a cutscene) is dropped. */
int app_touch_take_look(float *dx, float *dy)
{
    long t = now_ms();
    int any;
    while (__sync_lock_test_and_set(&s_look_lock, 1)) {}
    *dx = s_look_x; *dy = s_look_y;
    s_look_x = s_look_y = 0;
    __sync_lock_release(&s_look_lock);
    any = *dx != 0 || *dy != 0;
    if (t - s_look_at > 250) { s_look_at = t; *dx = *dy = 0; return 0; }
    s_look_at = t;
    return any;
}

/* buttons: the pad's wButtons (D-pad, Start, Back, the stick clicks); analog: bit n = analog button n held (A, B,
 * X, Y, Black, White, left trigger, right trigger); lx, ly: the left stick (-32767..32767, y up); on: shown */
JNIEXPORT void JNICALL Java_org_halo2recomp_game_TouchPad_nativeTouchPad(JNIEnv *env, jclass c, jint buttons,
                                                                         jint analog, jint lx, jint ly, jboolean on)
{
    (void)env; (void)c;
    s_buttons = buttons; s_analog = analog; s_lx = lx; s_ly = ly;
    s_on = on ? 1 : 0;
}

/* degrees to turn (the view's sensitivity already applied), x right, y up */
JNIEXPORT void JNICALL Java_org_halo2recomp_game_TouchPad_nativeTouchLook(JNIEnv *env, jclass c, jfloat dx, jfloat dy)
{
    (void)env; (void)c;
    while (__sync_lock_test_and_set(&s_look_lock, 1)) {}
    s_look_x += dx; s_look_y += dy;
    if (s_look_x > 360) s_look_x = 360; else if (s_look_x < -360) s_look_x = -360;
    if (s_look_y > 180) s_look_y = 180; else if (s_look_y < -180) s_look_y = -180;
    __sync_lock_release(&s_look_lock);
}

/* The device's own gyro and accelerometer, turned to the screen's axes by MainActivity (gyro aiming, src/h2_gyro.c):
 * kind 0 gyro (rad/s, dt seconds since its last), 1 accelerometer (m/s2). */
#include "h2_gyro.h"
JNIEXPORT void JNICALL Java_org_halo2recomp_game_MainActivity_nativeGyro(JNIEnv *env, jclass c, jint kind, jfloat x,
                                                                         jfloat y, jfloat z, jfloat dt)
{
    (void)env; (void)c;
    if (kind == 0) h2_gyro_sample(x, y, z, dt);
    else h2_gyro_accel(x, y, z);
}

/* 1 = a player is in control (the play layout: stick, look, fire...), 0 = menus, cutscenes (the menu layout) */
JNIEXPORT jint JNICALL Java_org_halo2recomp_game_TouchPad_nativeTouchInPlay(JNIEnv *env, jclass c)
{
    (void)env; (void)c;
    return halo2_in_play();
}

/* the style the game's button prompts are drawn in (h2_buttons.c: 0 Xbox, 1 PlayStation 4, 2 Nintendo, 3 keyboard,
 * 4 PlayStation 5, 5 Joy-Con): the on-screen buttons take the same letters (TouchPad.java, issue #53) */
int h2_btn_style(void);
JNIEXPORT jint JNICALL Java_org_halo2recomp_game_TouchPad_nativeBtnStyle(JNIEnv *env, jclass c)
{
    (void)env; (void)c;
    return h2_btn_style();
}
