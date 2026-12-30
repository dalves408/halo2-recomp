/*
 * h2_mouse.c -- mouse aim for Halo 2, and keeping it off Xbox Live.
 *
 * Hand-written. Generated code untouched apart from entry-hook calls
 * (analysis/apply-gen-patches.py), no game state written but the two
 * arguments below.
 *
 * Mouse aim is the toolkit's mouse layer (input/mkb_input.c) in its
 * mouse-only mode: raw mouse movement turns the player directly, and the
 * buttons and wheel are keys in the key map (keymap.ini: mouse1..mouse5,
 * mwheelup, mwheeldown), counted only while mouse aim is on. It is a setting
 * ([input] mouse_aim in SaveData\settings.ini, off by default; the F1 menu),
 * with a sensitivity and an inversion.
 *
 * Turning: the game's per-player control update (title update 1.5
 * 0x001898A0) turns each local player by the look stick's yaw and pitch
 * deltas (radians) through 0x0018A300(yaw_delta, pitch_delta), the local
 * player in eax, the two deltas on the stack (callee pops). That function owns the facing: it wraps the yaw, applies a
 * vehicle seat's turn limits and pins the pitch to the unit's bounds. So the
 * mouse is added to its two arguments, at its entry, when the control update
 * calls it (return address 0x00189BF3) for local player 0; recoil and other
 * callers (the weapon code's call returns to 0x001088E1) are left alone.
 * Matched by code bytes to the retail function the Halo 2 decompilation
 * documents; the TU 1.5 function is the same 1,323 bytes.
 *
 * Xbox Live on Insignia is shared with players on Xboxes and xemu, so mouse
 * aim does not go there. The game signs in to Xbox Live on its own at start,
 * so signing in is left alone; instead the mouse turns off -- aim, buttons,
 * menu clicks, the captured pointer -- once the player picks XBOX LIVE in the
 * main menu, and back on when they pick Campaign, Split Screen or System
 * Link. Entry hooks on those four menu choices (TU 1.5 0x0023737C, 0x00237324,
 * 0x00237488, 0x00237500, matched by code bytes to the retail functions the
 * decompilation documents) call h2_mouse_live_menu. As a backstop, an Xbox
 * Live match's traffic (nat_live_match_recent: a game joined from an invite
 * without the menu) turns it off too.
 */
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "h2_layout.h"
#include "gen/recomp_types.h"
#include "settings.h"
#include "overlay.h"
#include "h2_gyro.h"

extern volatile LONG g_h2_input_kind;   /* overrides/xinput_device.c: the device player 1 used last */

/* toolkit: input/mkb_input.h, input/keyboard.h, kernel/nvnet_nat.h */
extern void mkb_set_enabled(int on);
extern void mkb_set_mouse_only(int on);
extern void mkb_set_mouse_stick(int on);
extern int  mkb_take_mouse(long *dx, long *dy);
extern void mkb_set_aim(double sens, int invert_y);
extern void xbox_InputSetMouseKeys(int on);
extern int  xbox_FramebufferKeyDown(int vk);
extern int  nat_live_match_recent(unsigned ms);
extern int  nvlink_kai_playing(unsigned ms);   /* kernel/nvnet_link.h */
void h2_keys_pad(unsigned short *buttons, unsigned char *analog, int mouse_keys);   /* h2_keys.c */
void h2_keys_reload(void);

#define TURN_FROM_CONTROL_UPDATE 0x00189BF3u    /* return address of the look-stick call */
/* One count turns 0.066 degrees at 100% (Half-Life's 0.022 x 3, as
 * CounterStrikeXB): 800 counts per inch is about 53 degrees per inch. */
#define RAD_PER_COUNT (0.066f * 3.14159265f / 180.0f)

static volatile LONG s_on, s_inited;
static volatile LONG s_live_menu;   /* the player went into the Xbox Live menus */
static volatile LONG s_active;      /* mouse aim working now: on, and not in Xbox Live */
static DWORD s_last_turn;
static volatile LONG s_play_tick;   /* GetTickCount of the last control update: in play */
static volatile LONG s_live_rules;  /* refresh(): Xbox Live's rules apply now */

/* In play: the control update turned a player in the last 300 ms (it runs
 * every frame while anyone controls a unit). Menus, intros, cutscenes and
 * the pause menu are not. */
static int in_play(void) { return GetTickCount() - (DWORD)s_play_tick < 300; }
int halo2_in_play(void) { return in_play(); }   /* for other files: a player is in control */
static volatile LONG s_play_updates;  /* control updates so far (gpu/d3d11_backend.c: did one run since a frame) */
unsigned halo2_play_updates(void) { return (unsigned)s_play_updates; }

/* Called by the pad poll (overrides/xinput_device.c) for port 0, before the
 * keyboard is read (begin) and after the state is complete (end). With mouse
 * aim on, in play the mouse buttons and wheel are the key map's; outside play
 * they are not, and left click is START and right click is B, to get through
 * the intros and menus. */
static void refresh(void)
{
    int live_match = nat_live_match_recent(10000);
    /* A System Link game over XLink Kai can have Xboxes and xemu in it too, so it gets Xbox Live's rules:
     * at most a widescreen Xbox's view (16:9, the game's field of view) and no mouse aim, from the first frame
     * a Kai player sends to this console until 10 s after the last. */
    int kai_game = nvlink_kai_playing(10000);
    int live = s_live_menu || live_match || kai_game;
    InterlockedExchange(&s_live_rules, live);
    /* Xbox Live is played with at most a widescreen Xbox's view (settings.c): from the
     * main menu's XBOX LIVE choice (its Quickmatch / Optimatch screen, parties
     * and matches) until Campaign, Split Screen or System Link is chosen --
     * signed in, those stay wide. A match's own traffic (nvnet_nat.c: 5 busy
     * seconds, not in the minute after sign-in) is the backstop, for a match
     * joined without that menu (an invite); 10 s after it stops, wide again. */
    halo2_widescreen_live(live);
    {   /* say once when a Kai game starts and ends */
        static int was_kai;
        if (kai_game != was_kai)
            fprintf(stderr, "[H2-MOUSE] XLink Kai game %s\n", kai_game
                    ? "started: Xbox Live rules (16:9 at most, game field of view, no mouse aim)"
                    : "over: settings apply again");
        was_kai = kai_game;
    }
    /* The F1 menu and the quit prompt take the pointer for clicking (overlay.c). */
    int active = s_on && !live && !halo2_overlay_active();
    static int was_live;                         /* the mouse is off because of Xbox Live */
    if (InterlockedExchange(&s_active, active) != active) {
        mkb_set_enabled(active);                 /* off: the pointer is given back */
        if (s_on && live && !was_live)
            fprintf(stderr, "[H2-MOUSE] mouse aim off in Xbox Live or an XLink Kai game (controller only there)\n");
        else if (active && was_live)
            fprintf(stderr, "[H2-MOUSE] mouse aim back on (left Xbox Live / the XLink Kai game)\n");
    }
    was_live = s_on && live;
    xbox_InputSetMouseKeys(active && in_play());
}

int h2_mouse_live_rules(void) { return (int)s_live_rules; }

/* The first player aims with the mouse, not with a controller picked up while mouse aim is on (h2_aim_assist.c). */
int h2_mouse_aiming(void) { return s_active && g_h2_input_kind == 3; }

void h2_mouse_pad_begin(void)
{
    if (s_inited)
        refresh();
}

/* Main menu choices (entry hooks, analysis/apply-gen-patches.py): 1 XBOX LIVE,
 * 0 Campaign, Split Screen or System Link. */
void h2_mouse_live_menu(int live)
{
    InterlockedExchange(&s_live_menu, live != 0);
}

void h2_mouse_pad_end(unsigned short *buttons, unsigned char *analog)
{
#ifndef H2_DOWNLOADER
    /* The grenade and left weapon keys (h2_keys.c); s_inited: the game, not the downloader. */
    if (s_inited && !halo2_overlay_active())
        h2_keys_pad(buttons, analog, s_active && in_play());
#endif
    if (!s_active || in_play())
        return;
    if (xbox_FramebufferKeyDown(VK_LBUTTON)) *buttons |= 0x0010;      /* XBOX_GAMEPAD_START */
    if (xbox_FramebufferKeyDown(VK_RBUTTON)) analog[1] = 255;         /* XBOX_BUTTON_B */
}

/* The campaign pause menu (START) sets the game time's paused byte (game_time_globals at 0x51DF54, +1; see
 * h2_coop.c patch 35). The control update still runs under it with the stick ignored, so the mouse turned the
 * player behind the menu (issue #36): drop the mouse while it is set. */
static int game_time_paused(void)
{
    uint32_t gt = MEM32(0x51DF54u);
    return gt >= 0x10000u && gt < 0x84000000u && MEM8(gt + 1) != 0;
}

/* In multiplayer the START menu does not pause the clock, and the control update keeps running with the player's pad
 * given to the menu, so the mouse still turned the player (user, 2026-12-17: menus take the controls until closed).
 * The menu is screen 195, built by sub_0014A0D9 (TU 1.5): the screen constructor sub_00236071 (this in edi; its entry
 * hook is h2_diag_screen) and then the menu's own vtable 0x45F568 written over the base one. Its destructor puts the
 * base vtable back, so the object still carrying 0x45F568 means the menu is up (sub-screens opened from it, such as
 * its settings, stay on top of it and count too). */
#define PAUSE_MENU_SCREEN 195u
#define PAUSE_MENU_VTABLE 0x0045F568u
static volatile LONG s_pause_screen;   /* guest address of the last START menu built */
void h2_mouse_screen_opened(uint32_t id)
{
    if (id == PAUSE_MENU_SCREEN)
        InterlockedExchange(&s_pause_screen, (LONG)g_edi);
}
static int game_menu_open(void)
{
    uint32_t o = (uint32_t)s_pause_screen;
    if (o < 0x10000u || o >= 0x84000000u)
        return 0;
    return MEM32(o) == PAUSE_MENU_VTABLE;
}
/* a menu of the game's holds the controls in play (h2_padmap.c) */
int h2_mouse_menu_open(void) { return game_menu_open() || game_time_paused(); }

static float getf(uint32_t va) { uint32_t u = MEM32(va); float f; memcpy(&f, &u, 4); return f; }
static void putf(uint32_t va, float f) { uint32_t u; memcpy(&u, &f, 4); MEM32(va) = u; }

/* Scoped aim (GitHub issue #23: "aiming feels sluggish/floaty when using sniper rifle scopes"). The game divides
 * the look stick's turn by the zoom's magnification (retail 0x185BE0: 1 / function_c8880(unit, zoom level)), so a
 * scope turns the view as fast on screen as without it. The mouse is added after that, so through a 5x or 10x scope
 * it turned 5 or 10 times as fast on screen and every small correction overshot. Here it is divided the same way:
 * by how much narrower the view is than unzoomed, tan(v/2) / tan(v0/2), v the first player's vertical field of view
 * (observer camera 0x48BA34 + 0x28) and v0 the last one seen unzoomed. The zoom level is the player's look entry's
 * +0x2E (-1: not zoomed; entries 0x94 bytes from *0x4F9B54 + 0x14, as sub_0018A300 itself reads them). A ratio of
 * tangents is the same whether or not the field of view setting widened both (h2_interp.c view_adjust). */
#define LOOK_ENTRIES_PTR 0x4F9B54u
#define LOOK_ZOOM_LEVEL  0x2Eu
#define PLAYER0_FOV      (0x48BA34u + 0x28u)
static float s_unzoomed_fov;
static float zoom_scale(void)
{
    uint32_t look = MEM32(LOOK_ENTRIES_PTR);
    float v = getf(PLAYER0_FOV), r;
    int16_t zoom;
    if (look < 0x10000u || !(v > 0.02f && v < 3.0f))
        return 1.0f;
    zoom = (int16_t)MEM16(look + 0x14u + LOOK_ZOOM_LEVEL);
    if (zoom == -1) {
        s_unzoomed_fov = v;
        return 1.0f;
    }
    if (!(s_unzoomed_fov > 0.02f) || v >= s_unzoomed_fov)
        return 1.0f;
    r = tanf(v * 0.5f) / tanf(s_unzoomed_fov * 0.5f);
    {   /* say each new zoom once (a test can read the log) */
        static int16_t said = -1;
        if (zoom != said) {
            said = zoom;
            fprintf(stderr, "[H2-MOUSE] zoom level %d: mouse turn x%.3f (field of view %.4f, unzoomed %.4f)\n",
                    zoom, r, v, s_unzoomed_fov);
        }
    }
    return r < 0.02f ? 0.02f : r;
}

/* Entry hook of the generated sub_0018A300 (its first line). The local player
 * comes in eax (the TU 1.5 build passes it in a register: `mov ecx, eax;
 * imul ecx, 0x94`); the stack is the caller's: [esp] return address,
 * [esp+4] yaw delta, [esp+8] pitch delta. No register is changed. */
void sub_0018A300_enter(void)
{
    const Halo2Settings *s;
    long dx, dy;
    DWORD now;
    float scale;
    uint32_t esp = g_esp;

    if (MEM32(esp) != TURN_FROM_CONTROL_UPDATE)
        return;
    InterlockedExchange(&s_play_tick, (LONG)GetTickCount());   /* a player is in control */
    InterlockedIncrement(&s_play_updates);
    {   /* say when a menu starts or stops holding the mouse back (a test can read the log) */
        static int said = -1;
        int held = (game_menu_open() ? 1 : 0) | (game_time_paused() ? 2 : 0);
        if (held != said) {
            said = held;
            fprintf(stderr, "[H2-MOUSE] START menu %s, game time %s\n", held & 1 ? "open" : "closed",
                    held & 2 ? "paused" : "running");
        }
    }
    if (g_eax != 0)
        return;
    {   /* gyro aiming (h2_gyro.c), with or without the mouse; Xbox Live and Kai games get neither */
        float right, up, k;
        int zoomed;
        k = zoom_scale();
        zoomed = MEM32(LOOK_ENTRIES_PTR) >= 0x10000u && (int16_t)MEM16(MEM32(LOOK_ENTRIES_PTR) + 0x14u + LOOK_ZOOM_LEVEL) != -1;
        if (h2_gyro_take(!s_live_rules && !halo2_overlay_active() && !game_time_paused() && !game_menu_open(),
                         zoomed, &right, &up)) {
            k *= 3.14159265f / 180.0f;
            putf(esp + 4, getf(esp + 4) - right * k);
            putf(esp + 8, getf(esp + 8) + up * k);
        }
    }
    if (!s_active)
        return;
    now = GetTickCount();
    if (!mkb_take_mouse(&dx, &dy) || halo2_overlay_active() || game_time_paused() || game_menu_open()) {
        s_last_turn = now;
        return;
    }
    if (dx || dy)
        InterlockedExchange(&g_h2_input_kind, 3);   /* button prompts: keyboard and mouse (h2_buttons.c) */
    /* Movement made while not playing (menus, a cutscene, a pause) is not a
     * turn: drop what built up before the first control update after it. */
    if (now - s_last_turn > 250) {
        s_last_turn = now;
        return;
    }
    s_last_turn = now;
    s = halo2_settings_get();
    scale = RAD_PER_COUNT * (float)s->mouse_sens / 100.0f * zoom_scale();
    /* Halo's yaw grows to the left and its pitch upwards; the mouse's x grows
     * to the right and its y downwards. */
    putf(esp + 4, getf(esp + 4) - (float)dx * scale);
    putf(esp + 8, getf(esp + 8) + (float)dy * scale * (s->mouse_invert ? 1.0f : -1.0f));
}

/* The F1 menu or quit prompt opened or closed: give the pointer to the menu,
 * or back to mouse aim. */
void h2_mouse_overlay_changed(void)
{
    if (s_inited)
        refresh();
}

void h2_mouse_apply(void)
{
    const Halo2Settings *s = halo2_settings_get();
    int on = s->mouse_aim != 0;
    if (!s_inited)               /* the downloader, or before h2_mouse_init: not ours */
        return;
    h2_gyro_apply(s->gyro_aim, s->gyro_sens, s->gyro_invert_x, s->gyro_invert_y);
    mkb_set_aim(s->mouse_sens / 100.0, s->mouse_invert);
    if (InterlockedExchange(&s_on, on) != on)
        fprintf(stderr, "[H2-MOUSE] mouse aim %s (sensitivity %d%%%s)\n", on ? "on" : "off",
                s->mouse_sens, s->mouse_invert ? ", inverted" : "");
    refresh();
}

/* The F1 menu saved new mouse bindings to SaveData\keymap.ini: use that file
 * from now on and read it again on the next poll. */
void h2_mouse_binds_changed(void)
{
    extern void xbox_InputKeymapReload(void);
    char root[MAX_PATH], km[MAX_PATH];
    halo2_install_root(root, sizeof root);
    h2_data_path(root, "keymap.ini", km, sizeof km);
    _putenv_s("RECOMP_KEYMAP", km);
    xbox_InputKeymapReload();
#ifndef H2_DOWNLOADER
    h2_keys_reload();
#endif
}

void h2_mouse_init(void)
{
    mkb_set_mouse_only(1);       /* the keyboard stays the key map's */
    mkb_set_mouse_stick(0);      /* the mouse turns the player, not the stick */
    InterlockedExchange(&s_inited, 1);
    h2_mouse_apply();
}
